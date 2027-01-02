/* SPDX-License-Identifier: GPL-2.0-only */

#include <assert.h>
#include <math.h>
#include <stddef.h>
#include <stdlib.h>
#include <stdio.h>
#include <time.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/render/pass.h>
#include "common/macros.h"
#include "wex-scene.h"
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_foreign_toplevel_management_v1.h>
#include <linux/input-event-codes.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/util/addon.h>
#include <wlr/util/transform.h>
#include <wlr/util/log.h>
#include "protocols/wex-surface.h"
#include "protocols/wex-exclusive.h"
#include "protocols/toplevel-icon.h"
#include "protocols/wex-window.h"
#include "wex-shadow.h"
#include "protocols/xx-zones.h"
#include "wex-window-v1-protocol.h"
#include "input/key-state.h"
#include "labwc.h"
#include "node.h"
#if HAVE_XWAYLAND
#include <wlr/xwayland.h>
#endif
#include "view.h"
#include "workspaces.h"
#include "common/mem.h"
#include "foreign-toplevel-internal.h"

static const struct wex_window_manager_v1_interface wex_manager_impl;
static const struct wex_window_v1_interface wex_window_impl;
static void handle_manager_get_render_surface(struct wl_client *, struct wl_resource *, uint32_t, struct wl_resource *);
static void handle_manager_get_surface_effects(struct wl_client *, struct wl_resource *, uint32_t, struct wl_resource *);
static void drop_render_children(struct wex_window *);
static void handle_window_surface_commit(struct wl_listener *, void *);
static void drop_corner_pieces(struct wex_window *);
static void drop_effects(struct wex_window *);
static void adopt_retry(struct wex_window *);
static void handle_manager_set_effects(struct wl_client *, struct wl_resource *,
	const char *, uint32_t, uint32_t, uint32_t, uint32_t, int32_t, int32_t, int32_t, int32_t);
static void handle_manager_set_material(struct wl_client *, struct wl_resource *,
	const char *, uint32_t, uint32_t, uint32_t);
static void handle_manager_set_thumbnails(struct wl_client *, struct wl_resource *, struct wl_array *);
static void handle_manager_set_peek(struct wl_client *, struct wl_resource *, const char *, struct wl_array *);

static bool
generate_window_handle(char handle[33])
{
    unsigned char bytes[16];
    FILE *file = fopen("/dev/urandom", "rb");
    if (!file) return false;
    bool ok = fread(bytes, 1, sizeof(bytes), file) == sizeof(bytes);
    fclose(file);
    if (!ok) return false;
    for (unsigned i = 0; i < sizeof(bytes); ++i)
        snprintf(handle + 2 * i, 3, "%02x", bytes[i]);
    return true;
}

static void wex_window_resource_destroy(struct wl_resource *resource);

void
wex_window_release_pointer_capture(struct wex_window *frame)
{
	if (frame->manager->pointer_capture != frame) return;
	frame->manager->pointer_capture = NULL;
	if (frame->scene) wex_scene_capture_lost(frame->scene);
	wex_window_v1_send_foreign_pointer_capture(frame->resource, frame->capture_epoch, 0);
	cursor_update_focus(frame->manager->server);
}

void
wex_window_send_foreign_focus(struct wex_window *frame)
{
	if (!frame->scene || wex_scene_focus_target(frame->scene) != WEX_WINDOW_V1_FOCUS_TARGET_FRAME)
		wex_window_release_pointer_capture(frame);
	if (wl_resource_get_version(frame->resource) >= 6) {
		wex_window_v1_send_foreign_focus(frame->resource, frame->focus_epoch,
			frame->scene ? wex_scene_focus_target(frame->scene) : WEX_WINDOW_V1_FOCUS_TARGET_NONE);
	}
}

struct wex_foreign_window {
	struct wl_list link;
	struct wex_window_manager *manager;
	struct view *view;
	struct wl_resource *resource;
	struct wl_listener toplevel_destroy;
	struct wl_listener constraints_commit;
	struct view_size_hints last_hints;
	struct wex_window *frame;
	char controller_handle[33];
};

/* no adoption pending any more (a group was created, Wine detached, the association or the window ended) */
static void
adopt_clear(struct wex_window *frame)
{
	frame->adopt_pending = false;
	frame->adopt_on_restore = false;
	if (frame->adopt_timer) {
		wl_event_source_remove(frame->adopt_timer);
		frame->adopt_timer = NULL;
	}
}

/* An adoption that ends without a group (its bound, Wine's own detach): the native's geometry, withheld while it was
 * pending (BINT-6), is reported now, before the group's status. */
static void
adopt_end(struct wex_window *frame)
{
	bool was_pending = frame->adopt_pending;
	adopt_clear(frame);
	if (was_pending && !frame->scene && frame->foreign && frame->foreign->view)
		wex_foreign_window_update(frame->foreign->view);
}

static int adopt_timeout(void *data);

/* Every pending adoption ends within ADOPT_CAP_MS of its beginning, however often adopt_converge re-arms the 2 s bound
 * (it does at each configure it sends): a Wine that resent the same box without end, or a native that answered every
 * configure with a size that never matched, would otherwise hold the native's geometry back for good (BINT-6 note). */
#define ADOPT_CAP_MS 10000

static int64_t
adopt_now_ms(void)
{
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

/* (Re)arms the bound of a pending adoption: 2 s, the same as a layout transaction's, and never beyond the hard cap */
static void
adopt_arm(struct wex_window *frame)
{
	if (!frame->adopt_timer)
		frame->adopt_timer = wl_event_loop_add_timer(wl_display_get_event_loop(
			frame->manager->server->wl_display), adopt_timeout, frame);
	if (!frame->adopt_timer) return;
	int64_t left = frame->adopt_begin_ms + ADOPT_CAP_MS - adopt_now_ms();
	if (left < 1) left = 1;
	wl_event_source_timer_update(frame->adopt_timer, left < 2000 ? (int)left : 2000);
}

/* An adoption begins with its bound armed: the native's geometry is withheld while it is pending (BINT-6), so every
 * pending adoption must end within 2 s (adopt_retry, adopt_end, an uncommit), also one that adopt_converge cannot
 * configure yet (the native or the frame unmapped, a frame minimized while the group was dropped). */
static void
adopt_begin(struct wex_window *frame)
{
	if (!frame->adopt_pending) frame->adopt_begin_ms = adopt_now_ms();   /* a second begin does not restart the cap */
	frame->adopt_pending = true;
	adopt_arm(frame);
}

static void
release_foreign_association(struct wex_window *frame, bool notify)
{
	struct wex_foreign_window *foreign = frame->foreign;
	if (!foreign) {
		return;
	}
	bool was_pending = frame->adopt_pending && !frame->scene;
	struct view *native = foreign->view;
	if (frame->scene) {
		struct wex_scene *scene = frame->scene;
		frame->scene = NULL;
		frame->effects_valid = false;
		wex_scene_destroy(scene);
		if (notify && frame->view) {
			wex_window_send_foreign_focus(frame);
			wex_window_v1_send_foreign_group(frame->resource,
				WEX_WINDOW_V1_GROUP_STATUS_DETACHED);
		}
	}
	if (foreign->view && foreign->view->wex_foreign_frame == frame) {
		foreign->view->wex_foreign_frame = NULL;
	}
	foreign->frame = NULL;
	frame->foreign = NULL;
	adopt_clear(frame);
	/* a native that outlives the association has its geometry, withheld while the adoption was pending (BINT-6),
	 * reported now */
	if (was_pending && native && native->mapped)
		wex_foreign_window_update(native);
	if (notify && frame->view) {
		wex_window_v1_send_foreign_association(frame->resource,
			WEX_WINDOW_V1_ASSOCIATION_STATUS_UNBOUND);
	}
}

void
wex_window_drop_scene(struct wex_window *frame)
{
	struct wex_scene *scene = frame->scene;
	if (!scene) return;
	frame->scene = NULL;
	frame->effects_valid = false;
	wex_scene_destroy(scene);
	wex_window_send_foreign_focus(frame);
	if (frame->view) wex_window_v1_send_foreign_group(frame->resource,
		WEX_WINDOW_V1_GROUP_STATUS_DETACHED);
}

/* BINT-3: after a drop the compositor decided, the native client stays where wex_scene_destroy left it, at its own
 * size, which is often another scale's logical place and never the frame's client box; and a group is only created
 * again (wex_scene_create) when the native's size equals the box. Nothing asked the native for that size, so the
 * frame stayed hidden (its proxy is disabled until a group holds) and the native stood alone (B234), or stayed at the
 * other scale's place (the 779,456 family). Configure the native to the frame's newest client box, placed in the
 * current scale as wex_scene_reconfigure places it; its answer retries the group (adopt_retry). */
/* A native that does not answer the configure in 2 s (the transaction's bound) stands alone: the group is not adopted
 * again until Wine commits it anew, and Wine is told (DETACHED). Unbounded, only Wine's next request ended the wait. */
static int
adopt_timeout(void *data)
{
	struct wex_window *frame = data;
	int64_t age = adopt_now_ms() - frame->adopt_begin_ms;
	/* Test hook (wayland-group-drop-cases.sh ADOPTCAP=1, BINT-6 note): WEX_TEST_ADOPT_REARM=1 re-arms the bound at every
	 * expiry while the cap is not reached, as a Wine that resent its box every 2 s would (each configure adopt_converge
	 * sends re-arms it); with the commit's hold below, only the hard cap ends the adoption, and adopt_arm's clamp makes
	 * the timer fire at 10 s, not at the next 2 s step after it. */
	if (frame->adopt_pending && !frame->scene && getenv("WEX_TEST_ADOPT_REARM") && age < ADOPT_CAP_MS) {
		wlr_log(WLR_ERROR, "wex: test hook: the adoption's bound is re-armed at %lld ms", (long long)age);
		adopt_arm(frame);
		return 0;
	}
	if (frame->adopt_pending && !frame->scene) {
		if (age >= ADOPT_CAP_MS)
			wlr_log(WLR_ERROR, "wex: adoption pending for %lld ms, the hard cap (10 s); the native stands alone", (long long)age);
		else
			wlr_log(WLR_ERROR, "wex: native did not answer its frame's client box in 2 s; it stands alone");
		adopt_end(frame);
		if (frame->view) {
			frame->adopt_on_restore = frame->view->minimized && frame->foreign && frame->foreign->view;
			wex_window_v1_send_foreign_group(frame->resource, WEX_WINDOW_V1_GROUP_STATUS_DETACHED);
			wex_window_send_foreign_focus(frame);
		}
	}
	return 0;
}

static void adopt_converge(struct wex_window *frame);

/* A frame restored after the bound ended its adoption while it was minimized: its native is restored with it and the
 * group adopted again at the newest client box, bounded as any adoption. Wine does not send the box again for a restore
 * to the same box, so without this the native stood alone until the frame's next change of size (BINT-6 review). */
void
wex_window_frame_restored(struct wex_window *frame)
{
	if (!frame->adopt_on_restore || frame->scene || frame->adopt_pending) {
		frame->adopt_on_restore = false;
		return;
	}
	frame->adopt_on_restore = false;
	struct view *native = frame->foreign ? frame->foreign->view : NULL;
	/* a native its client unmapped itself is not waited for: Wine already has DETACHED */
	if (!native || !frame->view || (!native->mapped && !native->minimized)) return;
	wlr_log(WLR_ERROR, "wex: frame restored after its adoption ended while minimized; adopting the group again at %d,%d %dx%d",
		frame->adopt_rect.x, frame->adopt_rect.y, frame->adopt_rect.width, frame->adopt_rect.height);
	/* pending before the native is restored: the geometry its restore and placement report is its standalone place
	 * with the group's last size, not an answer (BINT-6, as in wex_window_drop_scene_recover) */
	adopt_begin(frame);
	frame->adopt_configure_serial = 0;
	if (native->minimized) view_minimize(native, false);
	adopt_converge(frame);
}

static void
adopt_converge(struct wex_window *frame)
{
	struct view *native = frame->foreign ? frame->foreign->view : NULL;
	if (!frame->adopt_pending || frame->scene || !native || !native->mapped || !native->surface ||
			!frame->view || !frame->view->mapped || frame->adopt_rect.width <= 0 || frame->adopt_rect.height <= 0)
		return;
	if (!wex_scene_hostable(frame, native, &frame->adopt_rect)) {
		/* never hosted at this box (its decorations): it keeps its own size and stands alone now, not after the bound */
		wlr_log(WLR_ERROR, "wex: native cannot be hosted at its frame's client box %d,%d %dx%d; it stands alone",
			frame->adopt_rect.x, frame->adopt_rect.y, frame->adopt_rect.width, frame->adopt_rect.height);
		adopt_end(frame);
		wex_window_v1_send_foreign_group(frame->resource, WEX_WINDOW_V1_GROUP_STATUS_DETACHED);
		wex_window_send_foreign_focus(frame);
		return;
	}
	struct wlr_box geometry = {0};
	wlr_xdg_surface_get_geometry(xdg_surface_from_view(frame->view), &geometry);
	struct wlr_box target = {
		frame->view->pending.x + frame->adopt_rect.x - geometry.x,
		frame->view->pending.y + frame->adopt_rect.y - geometry.y,
		frame->adopt_rect.width, frame->adopt_rect.height};
	struct wlr_xdg_surface *xdg = wlr_xdg_surface_try_from_wlr_surface(native->surface);
	frame->adopt_configure_serial = xdg && xdg->toplevel ?
		wlr_xdg_toplevel_set_size(xdg->toplevel, target.width, target.height) : 0;
	view_move_resize(native, target);
	adopt_arm(frame);   /* the native has 2 s to answer this configure */
	wlr_log(WLR_INFO, "wex: native configured to its frame's client box %d,%d %dx%d to adopt the group again",
		target.x, target.y, target.width, target.height);
}

void
wex_window_drop_scene_recover(struct wex_window *frame)
{
	struct wex_scene *scene = frame->scene;
	if (!scene) return;
	struct wlr_box client;
	uint32_t serial;
	bool has_serial;
	wex_scene_latest_client(scene, &client, &serial, &has_serial);
	wlr_log(WLR_ERROR, "wex: hosted group dropped by the compositor; adopting it again at %d,%d %dx%d",
		client.x, client.y, client.width, client.height);
	/* pending before the drop: wex_scene_destroy gives the native its decorations and place back, and the geometry
	 * that reports is the hosted position with the group's last size, not an answer (BINT-6) */
	adopt_begin(frame);
	wex_window_drop_scene(frame);
	frame->adopt_rect = client;
	frame->adopt_serial = serial;
	frame->adopt_has_serial = has_serial;
	adopt_converge(frame);
}

/* A commit of the native while a group is to be adopted again: once it has acknowledged the configure, the group is
 * created with the size the native chose (a terminal answers with whole cells), inside the frame's client area. */
static void
adopt_retry(struct wex_window *frame)
{
	struct view *native = frame->foreign ? frame->foreign->view : NULL;
	if (!frame->adopt_pending || frame->scene || !native || !native->surface || !native->surface->buffer ||
			!frame->view || !frame->view->surface)
		return;
	struct wlr_xdg_surface *xdg = wlr_xdg_surface_try_from_wlr_surface(native->surface);
	if (xdg && frame->adopt_configure_serial &&
			(int32_t)(xdg->current.configure_serial - frame->adopt_configure_serial) < 0)
		return;
	struct wlr_box rect = frame->adopt_rect;
	int width = native->current.width, height = native->current.height;
	/* A maximized frame's client box is the output's: the native was asked for it, and one that rounds (whole cells)
	 * stays inside it, with no foreign update, so the frame stays at the output's size (insisting on the exact size
	 * left the frame hidden, B234's shape). Elsewhere the frame follows the size the native chose. */
	bool maximized = wex_view_fills_output(frame->view) == VIEW_AXIS_BOTH;
	/* Only an answer within the box: a larger size answers another configure (labwc's own maximize, a transaction's
	 * request racing the adoption), and adopting it made the shell's frame follow a size nobody asked for (a frame
	 * being maximized was taken for a restored one, then restored to the maximized size). Wait for the answer to the
	 * box, or for the bound. */
	if (width <= 0 || height <= 0 || width > rect.width || height > rect.height ||
			width > frame->view->surface->current.width - rect.x ||
			height > frame->view->surface->current.height - rect.y)
		return;
	rect.width = width;
	rect.height = height;
	frame->scene = wex_scene_create(frame, native, &rect, frame->adopt_has_serial ? frame->adopt_serial : 0);
	if (!frame->scene) return;
	adopt_clear(frame);
	frame->effects_valid = false;
	wlr_log(WLR_ERROR, "wex: hosted group adopted again, client %d,%d %dx%d", rect.x, rect.y, rect.width, rect.height);
	wex_scene_view_moved(frame->view);
	if (!maximized) wex_foreign_window_update(native);
	wex_window_v1_send_foreign_group(frame->resource, WEX_WINDOW_V1_GROUP_STATUS_ACTIVE);
	wex_window_send_foreign_focus(frame);
}

static uint32_t
foreign_geometry_scale(struct view *view)
{
	struct output *output = NULL;
	if (view->wex_foreign_frame && view->wex_foreign_frame->scene &&
			view->wex_foreign_frame->view &&
			output_is_usable(view->wex_foreign_frame->view->output)) {
		output = view->wex_foreign_frame->view->output;
	} else if (output_is_usable(view->output)) {
		output = view->output;
	} else {
		output = output_nearest_to(view->server,
			view->current.x + view->current.width / 2,
			view->current.y + view->current.height / 2);
	}
	float scale = (output && output->wlr_output && output->wlr_output->scale > 0.0f)
		? output->wlr_output->scale : 1.0f;
	return (uint32_t)lround(scale * 120.0);
}

static void
foreign_send_snapshot(struct wex_foreign_window *foreign)
{
	struct view *view = foreign->view;
	if (!view) {
		return;
	}
	uint32_t mode = WEX_FOREIGN_WINDOW_V1_DECORATION_NONE;
	if (view->ssd_preference == LAB_SSD_PREF_CLIENT) {
		mode = WEX_FOREIGN_WINDOW_V1_DECORATION_CLIENT;
	} else if (view_get_ssd_mode(view) != LAB_SSD_MODE_NONE ||
			(view->wex_foreign_frame && view->wex_foreign_frame->scene &&
			wex_scene_server_decorated(view->wex_foreign_frame->scene))) {
		mode = WEX_FOREIGN_WINDOW_V1_DECORATION_SERVER;
	}
	struct view_size_hints hints = view_get_size_hints(view);
	if (wl_resource_get_version(foreign->resource) >= 18) {
		wex_foreign_window_v1_send_geometry_source(foreign->resource,
			view->wex_geometry_serial, foreign_geometry_scale(view));
	}
	wex_foreign_window_v1_send_geometry(foreign->resource,
		view->current.x, view->current.y, view->current.width,
		view->current.height);
	wex_foreign_window_v1_send_decoration(foreign->resource, mode);
	wex_foreign_window_v1_send_size_hints(foreign->resource,
		hints.min_width, hints.min_height, hints.width_inc, hints.height_inc,
		hints.base_width, hints.base_height);
	if (wl_resource_get_version(foreign->resource) >= 9) {
		wex_foreign_window_v1_send_maximum_size(foreign->resource,
			hints.max_width, hints.max_height);
	}
	wex_foreign_window_v1_send_done(foreign->resource);
	foreign->last_hints = hints;
}

/* BINT-6: a native whose group is being adopted reports no geometry (wex_foreign_window_update_min_version); nor
 * does one whose layout was kept before it answered (D6 follow-up 1, N2), for the same reason: it is at the box's
 * place with its old size until it answers */
static bool
foreign_adopting(struct view *view)
{
	struct wex_window *frame = view->wex_foreign_frame;
	if (!frame) return false;
	if (frame->scene) return wex_scene_withholds_native(frame->scene);
	return frame->adopt_pending;
}

static void
foreign_constraints_committed(struct wl_listener *listener, void *data)
{
	struct wex_foreign_window *foreign = wl_container_of(listener, foreign, constraints_commit);
	/* the commit may end the adoption first; while it is still pending, new size hints wait (last_hints unchanged)
	 * for the snapshot the adoption's end sends, since a snapshot carries the withheld geometry too (BINT-6) */
	if (foreign->frame) adopt_retry(foreign->frame);
	if (!foreign->view || foreign_adopting(foreign->view)) {
		return;
	}
	struct view_size_hints hints = view_get_size_hints(foreign->view);
	if (memcmp(&hints, &foreign->last_hints, sizeof(hints))) {
		foreign_send_snapshot(foreign);
	}
}

static void
wex_foreign_window_update_min_version(struct view *view, int min_version)
{
	struct wex_window_manager *manager = view->server->wex_window_manager;
	if (!manager) {
		return;
	}
	/* BINT-6: while a group is being adopted (BINT-3, BINT-5) the native has been moved to its frame's client box but
	 * not yet answered the configure, so its rectangle is the box's position with its old size, a geometry nobody asked
	 * for. A shell whose request has waited out its bound (2 s, the same as a layout transaction's) took that rectangle
	 * for the native's answer and resized a restored frame to the maximized size. The geometry is reported when the
	 * adoption ends: with the group (adopt_retry, the commit that creates it) or without it (adopt_end). */
	if (foreign_adopting(view)) {
		return;
	}
	struct wex_foreign_window *foreign;
	wl_list_for_each(foreign, &manager->foreign_windows, link) {
		if (foreign->view == view &&
				wl_resource_get_version(foreign->resource) >= min_version) {
			foreign_send_snapshot(foreign);
		}
	}
}

/* BINT-24: a native hosted by a Wine frame asked for window states (xdg set_fullscreen and the like). The frame decides, so
 * the shell is told and no view changes. False when nobody was told (no frame, or no observer of version 20): the request
 * is then the native's own, as it was. */
bool
wex_foreign_can_request_state(struct view *view)
{
	struct wex_window_manager *manager = view->server->wex_window_manager;
	if (!manager || !view->wex_foreign_frame) {
		return false;
	}
	struct wex_foreign_window *foreign;
	wl_list_for_each(foreign, &manager->foreign_windows, link) {
		if (foreign->view == view &&
				wl_resource_get_version(foreign->resource) >= 20) {
			return true;
		}
	}
	return false;
}

bool
wex_foreign_request_state(struct view *view, uint32_t states, uint32_t value)
{
	struct wex_window_manager *manager = view->server->wex_window_manager;
	if (!manager || !view->wex_foreign_frame) {
		return false;
	}
	bool sent = false;
	struct wex_foreign_window *foreign;
	wl_list_for_each(foreign, &manager->foreign_windows, link) {
		if (foreign->view == view &&
				wl_resource_get_version(foreign->resource) >= 20) {
			wlr_log(WLR_DEBUG, "wex: state_request states %u value %u to a native observer (native fullscreen %d maximized %d)",
				states, value, view->fullscreen, view->maximized);
			wex_foreign_window_v1_send_state_request(foreign->resource, states, value);
			sent = true;
		}
	}
	return sent;
}

bool
wex_foreign_request_fullscreen(struct view *view, bool fullscreen, struct wlr_output *wlr_output)
{
	struct wex_window_manager *manager = view->server->wex_window_manager;
	struct output *output = fullscreen && wlr_output
		? output_from_wlr_output(view->server, wlr_output) : NULL;
	if (manager && view->wex_foreign_frame && output_is_usable(output)) {
		struct wlr_box box;
		wlr_output_layout_get_box(view->server->output_layout, wlr_output, &box);
		struct wex_foreign_window *foreign;
		wl_list_for_each(foreign, &manager->foreign_windows, link) {
			if (foreign->view == view &&
					wl_resource_get_version(foreign->resource) >= 24) {
				wex_foreign_window_v1_send_fullscreen_output(foreign->resource, box.x, box.y);
			}
		}
	}
	return wex_foreign_request_state(view, 1, fullscreen);
}

void
wex_foreign_window_update(struct view *view)
{
	wex_foreign_window_update_min_version(view, 1);
}

static void
foreign_resource_destroy(struct wl_resource *resource)
{
	struct wex_foreign_window *foreign = wl_resource_get_user_data(resource);
	/* off the list first: the release may report the native's geometry to the other foreign windows of its view */
	wl_list_remove(&foreign->link);
	if (foreign->frame) {
		release_foreign_association(foreign->frame, true);
	}
	if (foreign->view) {
		wl_list_remove(&foreign->toplevel_destroy.link);
		wl_list_remove(&foreign->constraints_commit.link);
	}
	free(foreign);
}

static void
handle_foreign_toplevel_destroy(struct wl_listener *listener, void *data)
{
	struct wex_foreign_window *foreign =
		wl_container_of(listener, foreign, toplevel_destroy);
	if (foreign->frame) {
		release_foreign_association(foreign->frame, true);
	}
	wl_list_remove(&foreign->toplevel_destroy.link);
	wl_list_remove(&foreign->constraints_commit.link);
	foreign->view = NULL;
	wex_foreign_window_v1_send_closed(foreign->resource);
}

static void
handle_foreign_destroy(struct wl_client *client, struct wl_resource *resource)
{
	wl_resource_destroy(resource);
}

static void
handle_foreign_refresh(struct wl_client *client, struct wl_resource *resource)
{
	foreign_send_snapshot(wl_resource_get_user_data(resource));
}

static const struct wex_foreign_window_v1_interface foreign_impl = {
	.destroy = handle_foreign_destroy,
	.refresh = handle_foreign_refresh,
};

static void
handle_manager_get_foreign(struct wl_client *client,
		struct wl_resource *resource, uint32_t id,
		struct wl_resource *toplevel_resource)
{
	struct wex_window_manager *manager = wl_resource_get_user_data(resource);
	struct view *view, *found = NULL;
	/* wlroots exposes the handle resource list. Resolve by resource identity,
	 * rather than depending on its implementation-private user data layout. */
	wl_list_for_each(view, &manager->server->views, link) {
		if (view_is_wex(view) || !view->foreign_toplevel
				|| !view->foreign_toplevel->wlr_toplevel.handle) {
			continue;
		}
		struct wl_resource *candidate;
		wl_resource_for_each(candidate,
				&view->foreign_toplevel->wlr_toplevel.handle->resources) {
			if (candidate == toplevel_resource) {
				found = view;
				break;
			}
		}
		if (found) {
			break;
		}
	}
	struct wex_foreign_window *foreign = znew(*foreign);
	foreign->manager = manager;
	uint32_t manager_version = wl_resource_get_version(resource);
	foreign->resource = wl_resource_create(client,
		&wex_foreign_window_v1_interface,
		manager_version >= 27 ? 27 :
		manager_version >= 24 ? 24 :
		manager_version >= 20 ? 20 :
		manager_version >= 18 ? 18 :
		manager_version >= 9 ? 9 :
		manager_version >= 4 ? 4 : 1, id);
	if (!foreign->resource) {
		free(foreign);
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(foreign->resource, &foreign_impl,
		foreign, foreign_resource_destroy);
	wl_list_insert(manager->foreign_windows.prev, &foreign->link);
	if (!found) {
		wex_foreign_window_v1_send_closed(foreign->resource);
		return;
	}
	if (!found->wex_foreign_token[0]
			&& !generate_window_handle(found->wex_foreign_token)) {
		wl_client_post_implementation_error(client, "cannot generate native token");
		return;
	}
	foreign->view = found;
	if (wl_resource_get_version(foreign->resource) >= 4) {
		if (!generate_window_handle(foreign->controller_handle)) {
			foreign->view = NULL;
			wl_client_post_implementation_error(client, "cannot generate controller handle");
			return;
		}
		wex_foreign_window_v1_send_controller_handle(foreign->resource,
			foreign->controller_handle);
	}
	foreign->toplevel_destroy.notify = handle_foreign_toplevel_destroy;
	wl_signal_add(&found->foreign_toplevel->events.toplevel_destroy,
		&foreign->toplevel_destroy);
	foreign->constraints_commit.notify = foreign_constraints_committed;
	wl_signal_add(&found->surface->events.commit, &foreign->constraints_commit);
	wex_foreign_window_v1_send_token(foreign->resource,
		found->wex_foreign_token);
	foreign_send_snapshot(foreign);
}

bool
wex_client_is_privileged(const struct wl_client *client, struct server *server)
{
	if (!client || !server || !server->wex_socket_name) {
		return false;
	}
	int fd = wl_client_get_fd((struct wl_client *)client);
	if (fd < 0) {
		return false;
	}
	struct sockaddr_un addr = { 0 };
	socklen_t len = sizeof(addr);
	if (getsockname(fd, (struct sockaddr *)&addr, &len) != 0 || len <= offsetof(struct sockaddr_un, sun_path)) {
		return false;
	}
	addr.sun_path[sizeof(addr.sun_path) - 1] = 0;
	/*
	 * The whole name must match: a socket name (wl_display_add_socket) is the last part of the path, an absolute
	 * one the path itself. A part match would let the ordinary socket count as private when the runtime directory's
	 * path contains the private socket's name.
	 */
	const char *name = addr.sun_path;
	if (!strchr(server->wex_socket_name, '/')) {
		const char *slash = strrchr(name, '/');
		if (slash) {
			name = slash + 1;
		}
	}
	return !strcmp(name, server->wex_socket_name);
}

static void
handle_manager_destroy(struct wl_client *client, struct wl_resource *resource)
{
	wl_resource_destroy(resource);
}

static void
handle_manager_get_window(struct wl_client *client,
		struct wl_resource *resource, uint32_t id,
		struct wl_resource *toplevel_resource)
{
	struct wex_window_manager *manager = wl_resource_get_user_data(resource);
	if (!wex_client_is_privileged(client, manager->server)) {
		return;
	}

	struct wlr_xdg_toplevel *toplevel =
		wlr_xdg_toplevel_from_resource(toplevel_resource);
	if (!toplevel || !toplevel->base) {
		return;
	}

	struct view *view = toplevel->base->data;
	if (!view) {
		view = lookup_view_by_xdg_toplevel_public(manager->server, toplevel);
	}
	if (!view) {
		return;
	}
	if (view->wex_window) {
		wl_resource_post_error(resource, WL_DISPLAY_ERROR_INVALID_OBJECT,
			"toplevel already has a wex_window");
		return;
	}

	uint32_t version = wl_resource_get_version(resource);
	struct wex_window *win = znew(*win);
	if (!generate_window_handle(win->handle)) {
        free(win);
        wl_client_post_implementation_error(client, "cannot generate window handle");
        return;
    }
	win->resource = wl_resource_create(client,
		&wex_window_v1_interface, version, id);
	if (!win->resource) {
		free(win);
		wl_client_post_no_memory(client);
		return;
	}
    win->manager = manager;
	win->view = view;
	view->wex_window = win;
	view_set_ssd_mode(view, LAB_SSD_MODE_NONE);

	wl_resource_set_implementation(win->resource, &wex_window_impl, win, wex_window_resource_destroy);
	wl_list_insert(manager->windows.prev, &win->link);
	wl_list_init(&win->surface_commit.link);
	wl_list_init(&win->not_topmost);
	if (view->surface) {
		win->surface_commit.notify = handle_window_surface_commit;
		wl_signal_add(&view->surface->events.commit, &win->surface_commit);
	}
    if (version >= 2) wex_window_v1_send_handle(win->resource, win->handle);
}

static void handle_manager_set_shell_keys(struct wl_client *client, struct wl_resource *resource,
	struct wl_array *keys);
static void handle_manager_hold_keyboard(struct wl_client *client, struct wl_resource *resource);
static void handle_manager_release_keyboard(struct wl_client *client, struct wl_resource *resource);
static void handle_manager_set_frame_events(struct wl_client *client, struct wl_resource *resource, uint32_t enabled);

static void
handle_manager_get_exclusive(struct wl_client *client, struct wl_resource *resource, uint32_t id)
{
	struct wex_window_manager *manager = wl_resource_get_user_data(resource);
	wex_exclusive_request(manager->server, client, 1, id);
}

static void
handle_manager_get_pointer_position(struct wl_client *client, struct wl_resource *resource, uint32_t id)
{
	struct wex_window_manager *manager = wl_resource_get_user_data(resource);
	struct wlr_cursor *cursor = manager->server->seat.cursor;
	struct wl_resource *position = wl_resource_create(client, &wex_pointer_position_v1_interface, 1, id);
	if (!position) {
		wl_client_post_no_memory(client);
		return;
	}
	wex_pointer_position_v1_send_position(position, wl_fixed_from_double(cursor->x), wl_fixed_from_double(cursor->y));
	wl_resource_destroy(position);
}

static struct wex_window *find_window_handle(struct wex_window_manager *manager, const char *handle);

static void
handle_manager_get_window_icon(struct wl_client *client, struct wl_resource *resource, uint32_t id,
		const char *handle, uint32_t size)
{
	struct wex_window_manager *manager = wl_resource_get_user_data(resource);
	struct wl_resource *icon = wl_resource_create(client, &wex_window_icon_v1_interface, 1, id);
	if (!icon) {
		wl_client_post_no_memory(client);
		return;
	}
	struct wex_window *win = find_window_handle(manager, handle);
	struct view *found = win ? win->view : NULL, *view;
	if (!found && *handle) {
		wl_list_for_each(view, &manager->server->views, link) {
			if (!strcmp(view->wex_foreign_token, handle)) {
				found = view;
				break;
			}
		}
	}
	lab_toplevel_icon_send(found, icon, size);
	wex_window_icon_v1_send_done(icon);
	wl_resource_destroy(icon);
}

void
wex_window_icon_changed(struct view *view)
{
	struct wex_window_manager *manager = view->server->wex_window_manager;
	struct wex_foreign_window *foreign;
	if (!manager) {
		return;
	}
	wl_list_for_each(foreign, &manager->foreign_windows, link) {
		if (foreign->view == view && wl_resource_get_version(foreign->resource) >= 27) {
			wex_foreign_window_v1_send_icon_changed(foreign->resource);
		}
	}
}

static const struct wex_window_manager_v1_interface wex_manager_impl = {
	.destroy = handle_manager_destroy,
	.get_window = handle_manager_get_window,
	.get_foreign = handle_manager_get_foreign,
	.get_render_surface = handle_manager_get_render_surface,
	.set_effects = handle_manager_set_effects,
	.set_thumbnails = handle_manager_set_thumbnails,
	.set_peek = handle_manager_set_peek,
	.set_shell_keys = handle_manager_set_shell_keys,
	.hold_keyboard = handle_manager_hold_keyboard,
	.release_keyboard = handle_manager_release_keyboard,
	.set_material = handle_manager_set_material,
	.get_surface_effects = handle_manager_get_surface_effects,
	.set_frame_events = handle_manager_set_frame_events,
	.get_exclusive = handle_manager_get_exclusive,
	.get_pointer_position = handle_manager_get_pointer_position,
	.get_window_icon = handle_manager_get_window_icon,
};

static void
handle_wex_window_destroy(struct wl_client *client, struct wl_resource *resource)
{
	wl_resource_destroy(resource);
}

/* set_topmost (v21): a shell window that is not topmost on its output stacks in the workspace like a normal window (Wine's
 * z-order requests apply to it), below a full-screen view that covers it; topmost, it is among the topmost windows */
static bool
win_not_topmost(const struct wex_window *win)
{
	if (win->layer != WEX_WINDOW_V1_LAYER_SHELL || !win->view || !win->view->output) {
		return false;
	}
	struct wex_notopmost *entry;
	wl_list_for_each(entry, &win->not_topmost, link) {
		if (entry->output == win->view->output->wlr_output) {
			return true;
		}
	}
	return false;
}

/* The layer the stacking requests compare. A shell window that is topmost is one of the topmost windows, as the taskbar is on
 * Windows: the one raised last is in front (BINT-66). */
static uint32_t
win_stack_layer(const struct wex_window *win)
{
	if (win->layer != WEX_WINDOW_V1_LAYER_SHELL) {
		return win->layer;
	}
	return win_not_topmost(win) ? WEX_WINDOW_V1_LAYER_NORMAL : WEX_WINDOW_V1_LAYER_TOPMOST;
}

static void
restack_shell(struct wex_window *win)
{
	if (win->layer != WEX_WINDOW_V1_LAYER_SHELL || !win->view || !win->view->scene_tree) {
		return;
	}
	struct server *server = win->manager->server;
	struct wlr_scene_tree *want = server->view_tree_always_on_top;
	if (win_not_topmost(win)) {
		struct workspace *workspace = win->view->workspace
			? win->view->workspace : server->workspaces.current;
		if (workspace) {
			want = workspace->tree;
		}
	}
	if (win->view->scene_tree->node.parent != want) {
		wlr_log(WLR_DEBUG, "wex: shell window %s", want == server->view_tree_always_on_top ? "topmost" : "not topmost");
		wlr_scene_node_reparent(&win->view->scene_tree->node, want);
		/* a taskbar that is not topmost exists because a window covers it: the bottom of the normal stack is right for it,
		 * and the stacking requests of the shell put it exactly where Wine's order has it when there is an addressable sibling */
		if (want != server->view_tree_always_on_top) {
			wlr_scene_node_lower_to_bottom(&win->view->scene_tree->node);
		}
		wex_exclusive_place_view(win->view);
	}
}

struct output *
wex_lab_notopmost_output(struct server *server)
{
	struct output *output;
	wl_list_for_each(output, &server->outputs, link) {
		struct view *v;
		wl_list_for_each(v, &server->views, link) {
			struct wex_window *win = v->wex_window;
			struct wex_notopmost *entry;
			if (!win) {
				continue;
			}
			wl_list_for_each(entry, &win->not_topmost, link) {
				if (entry->output == output->wlr_output) {
					return output;
				}
			}
		}
	}
	return NULL;
}

void
wex_view_output_changed(struct view *view)
{
	if (view && view->wex_window) {
		restack_shell(view->wex_window);
		/* a bar takes the room it reserves along to its new output */
		if (view->wex_window->exclusive_size > 0) {
			output_update_all_usable_areas(view->server, false);
		}
	}
}

static void
notopmost_drop(struct wex_notopmost *entry)
{
	wl_list_remove(&entry->link);
	wl_list_remove(&entry->destroy.link);
	free(entry);
}

static void
handle_notopmost_output_destroy(struct wl_listener *listener, void *data)
{
	struct wex_notopmost *entry = wl_container_of(listener, entry, destroy);
	struct wex_window *win = entry->win;
	notopmost_drop(entry);
	restack_shell(win);
}

static void
handle_wex_window_set_topmost(struct wl_client *client, struct wl_resource *resource,
		struct wl_resource *output_resource, uint32_t topmost)
{
	struct wex_window *win = wl_resource_get_user_data(resource);
	struct wlr_output *output = output_resource ? wlr_output_from_resource(output_resource) : NULL;
	if (!win || !win->view || !output) {
		return;
	}
	struct wex_notopmost *entry, *found = NULL;
	wl_list_for_each(entry, &win->not_topmost, link) {
		if (entry->output == output) {
			found = entry;
			break;
		}
	}
	if (topmost && found) {
		notopmost_drop(found);
	} else if (!topmost && !found) {
		entry = znew(*entry);
		entry->win = win;
		entry->output = output;
		entry->destroy.notify = handle_notopmost_output_destroy;
		wl_signal_add(&output->events.destroy, &entry->destroy);
		wl_list_insert(&win->not_topmost, &entry->link);
	}
	/* a layer other than shell keeps the set and does nothing with it until it is a shell window again */
	restack_shell(win);
}

static void
handle_wex_window_place_above(struct wl_client *client,
		struct wl_resource *resource,
		struct wl_resource *sibling_resource)
{
	struct wex_window *win = wl_resource_get_user_data(resource);
	struct wex_window *sibling = wl_resource_get_user_data(sibling_resource);

	if (!win || !sibling || win == sibling || !win->view || !sibling->view
        || win_stack_layer(win) != win_stack_layer(sibling)
        || win->view->scene_tree->node.parent != sibling->view->scene_tree->node.parent) {
		return;
	}

	wlr_scene_node_place_above(&win->view->scene_tree->node,
		&sibling->view->scene_tree->node);
	wl_list_remove(&win->view->link);
	wl_list_insert(sibling->view->link.prev, &win->view->link);
}

static void
handle_wex_window_place_below(struct wl_client *client,
		struct wl_resource *resource,
		struct wl_resource *sibling_resource)
{
	struct wex_window *win = wl_resource_get_user_data(resource);
	struct wex_window *sibling = wl_resource_get_user_data(sibling_resource);

	if (!win || !sibling || win == sibling || !win->view || !sibling->view
        || win_stack_layer(win) != win_stack_layer(sibling)
        || win->view->scene_tree->node.parent != sibling->view->scene_tree->node.parent) {
		return;
	}

	wlr_scene_node_place_below(&win->view->scene_tree->node,
		&sibling->view->scene_tree->node);
	wl_list_remove(&win->view->link);
	wl_list_insert(&sibling->view->link, &win->view->link);
}

static void
handle_wex_window_place_bottom(struct wl_client *client,
		struct wl_resource *resource)
{
	struct wex_window *win = wl_resource_get_user_data(resource);
	if (!win || !win->view) {
		return;
	}

	wlr_scene_node_lower_to_bottom(&win->view->scene_tree->node);
	wl_list_remove(&win->view->link);
	wl_list_insert(win->manager->server->views.prev, &win->view->link);
}

static void
place_in_layer(struct wex_window *win)
{
	struct server *server = win->manager->server;

	switch (win->layer) {
	case WEX_WINDOW_V1_LAYER_TOPMOST:
		wlr_scene_node_reparent(&win->view->scene_tree->node,
			server->view_tree_always_on_top);
		break;
	case WEX_WINDOW_V1_LAYER_DESKTOP:
		wlr_scene_node_reparent(&win->view->scene_tree->node,
			server->desktop_tree);
#if HAVE_SCENEFX
		/* Keep Mica's cached blur above every desktop window it samples. */
		if (server->mica_blur) {
			wlr_scene_node_raise_to_top(&server->mica_blur->node);
			wlr_scene_optimized_blur_mark_dirty(server->mica_blur);
		}
#endif
		view_set_ssd_mode(win->view, LAB_SSD_MODE_NONE);
		break;
	case WEX_WINDOW_V1_LAYER_SHELL:
		wlr_scene_node_reparent(&win->view->scene_tree->node,
			server->view_tree_always_on_top);
		restack_shell(win);   /* not topmost on its output: the set is kept across set_layer */
		view_set_ssd_mode(win->view, LAB_SSD_MODE_NONE);
		break;
	case WEX_WINDOW_V1_LAYER_NORMAL:
	default:
		if (win->view->workspace) {
			wlr_scene_node_reparent(&win->view->scene_tree->node,
				win->view->workspace->tree);
		} else if (server->workspaces.current) {
			wlr_scene_node_reparent(&win->view->scene_tree->node,
				server->workspaces.current->tree);
		}
		break;
	}
	/* the consent prompt's window stays above the cover, whatever layer it has */
	wex_exclusive_place_view(win->view);
}

static void
handle_wex_window_set_layer(struct wl_client *client,
		struct wl_resource *resource,
		uint32_t layer)
{
	struct wex_window *win = wl_resource_get_user_data(resource);
	if (!win || !win->view) {
		return;
	}

	win->layer = layer;
	if (win->foreign && layer != WEX_WINDOW_V1_LAYER_NORMAL
			&& layer != WEX_WINDOW_V1_LAYER_TOPMOST) {
		release_foreign_association(win, true);
	}
	place_in_layer(win);
}

void
wex_window_restore_layer(struct view *view)
{
	if (view->wex_window) {
		place_in_layer(view->wex_window);
		return;
	}
	struct workspace *workspace = view->workspace
		? view->workspace : view->server->workspaces.current;
	wlr_scene_node_reparent(&view->scene_tree->node, workspace->tree);
}

static void
handle_wex_window_set_exclusive_edge(struct wl_client *client,
		struct wl_resource *resource,
		uint32_t edge, uint32_t size)
{
	struct wex_window *win = wl_resource_get_user_data(resource);
	if (!win || !win->view) {
		return;
	}

	win->exclusive_edge = edge;
	win->exclusive_size = size;

	if (win->view->output) {
		output_update_usable_area(win->view->output);
	} else {
		output_update_all_usable_areas(win->manager->server, false);
	}
}

static void
handle_wex_window_activate(struct wl_client *client,
		struct wl_resource *resource)
{
	struct wex_window *win = wl_resource_get_user_data(resource);
	if (!win || !win->view) {
		return;
	}
	if (!wex_exclusive_allows_view(win->view)) {
		return;   /* covered by the consent prompt: not even the active window changes */
	}

	if (win->view->minimized) {
		view_minimize(win->view, false);
	}
	if (win->scene) {
		desktop_focus_view_forced(wex_scene_native(win->scene), true);
		return;
	}

	desktop_focus_view_forced(win->view, /*raise*/ true);
	struct view *old_view = win->manager->server->active_view;
	win->manager->server->active_view = win->view;
	wex_window_active_changed(old_view, win->view);
}

static struct wex_window *
find_window_handle(struct wex_window_manager *manager, const char *handle)
{
    if (!handle || !*handle) return NULL;
    struct wex_window *win;
    wl_list_for_each(win, &manager->windows, link) {
        if (win->view && !strcmp(win->handle, handle)) return win;
    }
    return NULL;
}

/* nobody else changes how the consent prompt looks */
static bool
is_foreign_prompt(struct wex_window *win, struct wl_client *client)
{
	return win->view && wex_exclusive_is_holder_view(win->view)
		&& wl_resource_get_client(win->resource) != client;
}

struct wex_surface_effects_state {
	uint32_t corner_radius;
	uint32_t corners;
	enum wlr_scale_filter_mode filter_mode;
	bool corner_radius_set;
	bool reset_corner_radius;
};

struct wex_surface_effects {
	struct wl_list link;
	struct wex_window_manager *manager;
	struct wlr_surface *surface;
	struct wl_resource *resource;
	struct wlr_addon addon;
	struct wlr_surface_synced synced;
	struct wl_listener surface_commit;
	struct wl_listener surface_map;
	struct wex_surface_effects_state pending;
	struct wex_surface_effects_state current;
	/* State last pushed to the buffers by a commit. */
	struct wex_surface_effects_state applied;
	/* Scene buffers showing this surface (wex_surface_effects_buffer.link). */
	struct wl_list buffers;
	/* A buffer could not be tracked: the next apply walks the scene. */
	bool rediscover;
};

/* Tracks one scene buffer of an effects surface; an addon on the buffer
 * node, so it goes away with the node. */
struct wex_surface_effects_buffer {
	struct wl_list link;
	struct wlr_addon addon;
	struct wlr_scene_buffer *buf;
	/* A thumbnail mirror: corner clip only, it always filters linearly. */
	bool mirror;
};

static void surface_effects_addon_destroy(struct wlr_addon *addon);

static const struct wlr_addon_interface surface_effects_addon_impl = {
	.name = "wex_surface_effects_v1",
	.destroy = surface_effects_addon_destroy,
};

static void
surface_effects_state_init(void *data)
{
	struct wex_surface_effects_state *state = data;
	*state = (struct wex_surface_effects_state){
		.filter_mode = WLR_SCALE_FILTER_BILINEAR,
	};
}

static void
surface_effects_state_move(void *dst_ptr, void *src_ptr)
{
	struct wex_surface_effects_state *dst = dst_ptr;
	struct wex_surface_effects_state *src = src_ptr;
	*dst = *src;
	src->reset_corner_radius = false;
}

static const struct wlr_surface_synced_impl surface_effects_synced_impl = {
	.state_size = sizeof(struct wex_surface_effects_state),
	.init_state = surface_effects_state_init,
	.move_state = surface_effects_state_move,
};

static struct wex_surface_effects *
find_surface_effects(struct wlr_surface *surface)
{
	if (!surface) {
		return NULL;
	}
	struct wlr_addon *addon = wlr_addon_find(&surface->addons,
		&surface_effects_addon_impl, &surface_effects_addon_impl);
	if (!addon) {
		return NULL;
	}
	struct wex_surface_effects *fx = wl_container_of(addon, fx, addon);
	return fx;
}

static void
apply_surface_effects_to_buffer(struct wex_surface_effects *fx,
		struct wlr_scene_buffer *buf, bool mirror)
{
	if (!fx || !buf) {
		return;
	}
	if (!mirror) {
		wlr_scene_buffer_set_filter_mode(buf, fx->current.filter_mode);
	}
#if HAVE_SCENEFX
	struct server *server = fx->manager ? fx->manager->server : NULL;
	if (server && server->fx_renderer) {
		if (fx->current.corner_radius_set) {
			int r = (fx->current.corner_radius > 0 && fx->current.corners != 0)
				? (int)fx->current.corner_radius : 0;
			enum corner_location corners = r > 0
				? (enum corner_location)fx->current.corners : CORNER_LOCATION_NONE;
			wlr_scene_buffer_set_corner_radius(buf, r, corners);
		} else if (fx->current.reset_corner_radius) {
			wlr_scene_buffer_set_corner_radius(buf, 0, CORNER_LOCATION_NONE);
		}
	}
#endif
}

static void
surface_effects_buffer_addon_destroy(struct wlr_addon *addon)
{
	struct wex_surface_effects_buffer *ref = wl_container_of(addon, ref, addon);
	wlr_addon_finish(&ref->addon);
	wl_list_remove(&ref->link);
	free(ref);
}

static const struct wlr_addon_interface surface_effects_buffer_addon_impl = {
	.name = "wex_surface_effects_v1_buffer",
	.destroy = surface_effects_buffer_addon_destroy,
};

/* Remember buf as one of fx's scene buffers and apply the effects to it.
 * mirror only counts when buf is new: a tracked buffer keeps its kind. */
static void
surface_effects_add_buffer(struct wex_surface_effects *fx, struct wlr_scene_buffer *buf,
		bool mirror)
{
	struct wlr_addon *addon = wlr_addon_find(&buf->node.addons, fx,
		&surface_effects_buffer_addon_impl);
	if (addon) {
		struct wex_surface_effects_buffer *ref = wl_container_of(addon, ref, addon);
		mirror = ref->mirror;
	} else {
		struct wex_surface_effects_buffer *ref = calloc(1, sizeof(*ref));
		if (ref) {
			ref->buf = buf;
			ref->mirror = mirror;
			wlr_addon_init(&ref->addon, &buf->node.addons, fx,
				&surface_effects_buffer_addon_impl);
			wl_list_insert(&fx->buffers, &ref->link);
		} else {
			fx->rediscover = true;
		}
	}
	apply_surface_effects_to_buffer(fx, buf, mirror);
}

static void
apply_surface_effects_for_surface_in_tree(struct wlr_scene_node *node,
		struct wex_surface_effects *fx)
{
	if (!node || !fx || !fx->surface) {
		return;
	}
	if (node->type == WLR_SCENE_NODE_BUFFER) {
		struct wlr_scene_buffer *buf = wlr_scene_buffer_from_node(node);
		if (wex_surface_from_buffer(buf) == fx->surface) {
			surface_effects_add_buffer(fx, buf, false);
		}
		return;
	}
	if (node->type == WLR_SCENE_NODE_TREE) {
		struct wlr_scene_node *child;
		wl_list_for_each(child, &wlr_scene_tree_from_node(node)->children, link) {
			apply_surface_effects_for_surface_in_tree(child, fx);
		}
	}
}

static void
apply_all_surface_effects_in_tree(struct wlr_scene_node *node)
{
	if (!node) {
		return;
	}
	if (node->type == WLR_SCENE_NODE_BUFFER) {
		struct wlr_scene_buffer *buf = wlr_scene_buffer_from_node(node);
		struct wlr_surface *buf_surface = wex_surface_from_buffer(buf);
		if (buf_surface) {
			struct wex_surface_effects *fx = find_surface_effects(buf_surface);
			if (fx) {
				surface_effects_add_buffer(fx, buf, false);
			}
		}
		return;
	}
	if (node->type == WLR_SCENE_NODE_TREE) {
		struct wlr_scene_node *child;
		wl_list_for_each(child, &wlr_scene_tree_from_node(node)->children, link) {
			apply_all_surface_effects_in_tree(child);
		}
	}
}

void
wex_window_manager_apply_surface_effects_tree(struct wex_window_manager *manager,
		struct wlr_scene_node *node)
{
	if (!manager || !node || wl_list_empty(&manager->surface_effects)) {
		return;
	}
	apply_all_surface_effects_in_tree(node);
}

static void
surface_effects_apply(struct wex_surface_effects *fx)
{
	if (!fx || !fx->manager || !fx->manager->server || !fx->manager->server->scene) {
		return;
	}
	if (!wl_list_empty(&fx->buffers) && !fx->rediscover) {
		struct wex_surface_effects_buffer *ref;
		wl_list_for_each(ref, &fx->buffers, link) {
			apply_surface_effects_to_buffer(fx, ref->buf, ref->mirror);
		}
		return;
	}
	/* ponytail: no hook has seen a buffer of this surface yet (a tree the
	 * subtree hooks do not cover, e.g. a top-level popup), so find it by a
	 * scene walk. Runs only on map or a state change while nothing is
	 * tracked (or after a failed allocation left a buffer untracked); hook
	 * more trees if that ever shows up in a profile. The walk sets
	 * rediscover again if an allocation fails once more. */
	fx->rediscover = false;
	apply_surface_effects_for_surface_in_tree(&fx->manager->server->scene->tree.node, fx);
}

static bool
surface_effects_state_equal(const struct wex_surface_effects_state *a,
		const struct wex_surface_effects_state *b)
{
	return a->corner_radius == b->corner_radius && a->corners == b->corners
		&& a->filter_mode == b->filter_mode
		&& a->corner_radius_set == b->corner_radius_set
		&& a->reset_corner_radius == b->reset_corner_radius;
}

static void
surface_effects_handle_commit(struct wl_listener *listener, void *data)
{
	struct wex_surface_effects *fx = wl_container_of(listener, fx, surface_commit);
	/* Buffers created later get the effects from the subtree hooks and the
	 * map handler, so a commit only has to push a changed state. */
	if (!surface_effects_state_equal(&fx->current, &fx->applied)) {
		surface_effects_apply(fx);
	}
	fx->current.reset_corner_radius = false;
	fx->applied = fx->current;
}

static void
surface_effects_handle_map(struct wl_listener *listener, void *data)
{
	struct wex_surface_effects *fx = wl_container_of(listener, fx, surface_map);
	surface_effects_apply(fx);
}

static void
surface_effects_destroy_internal(struct wex_surface_effects *fx)
{
	wl_list_remove(&fx->link);
	wl_list_remove(&fx->surface_commit.link);
	wl_list_remove(&fx->surface_map.link);
	struct wex_surface_effects_buffer *ref, *ref_tmp;
	wl_list_for_each_safe(ref, ref_tmp, &fx->buffers, link) {
		surface_effects_buffer_addon_destroy(&ref->addon);
	}
	wlr_surface_synced_finish(&fx->synced);
	wlr_addon_finish(&fx->addon);
	if (fx->resource) {
		wl_resource_set_user_data(fx->resource, NULL);
		fx->resource = NULL;
	}
	fx->surface = NULL;
	free(fx);
}

static void
surface_effects_addon_destroy(struct wlr_addon *addon)
{
	struct wex_surface_effects *fx = wl_container_of(addon, fx, addon);
	surface_effects_destroy_internal(fx);
}

static void
surface_effects_destroy_resource(struct wl_resource *resource)
{
	struct wex_surface_effects *fx = wl_resource_get_user_data(resource);
	if (!fx) {
		return;
	}
	fx->resource = NULL;
	bool had_radius = fx->current.corner_radius_set || fx->pending.corner_radius_set;
	fx->pending = (struct wex_surface_effects_state){
		.filter_mode = WLR_SCALE_FILTER_BILINEAR,
		.reset_corner_radius = had_radius,
	};
}

static void
surface_effects_destroy(struct wl_client *client, struct wl_resource *resource)
{
	wl_resource_destroy(resource);
}

static void
surface_effects_set_corner_radius(struct wl_client *client, struct wl_resource *resource,
		uint32_t radius, uint32_t corners)
{
	struct wex_surface_effects *fx = wl_resource_get_user_data(resource);
	if (!fx || !fx->surface) {
		wl_resource_post_error(resource,
			WEX_SURFACE_EFFECTS_V1_ERROR_SURFACE_DESTROYED,
			"associated wl_surface was destroyed");
		return;
	}
	if (!wex_client_is_privileged(client, fx->manager->server)) {
		wl_resource_post_error(resource, 0, "permission denied");
		return;
	}
	if (radius > 16384) {
		radius = 16384;
	}
	corners &= WEX_SURFACE_EFFECTS_V1_CORNER_ALL;
	if (radius == 0 || corners == 0) {
		radius = 0;
		corners = 0;
	}
	fx->pending.corner_radius = radius;
	fx->pending.corners = corners;
	fx->pending.corner_radius_set = true;
	fx->pending.reset_corner_radius = false;
}

static void
surface_effects_set_filter(struct wl_client *client, struct wl_resource *resource,
		uint32_t mode)
{
	struct wex_surface_effects *fx = wl_resource_get_user_data(resource);
	if (!fx || !fx->surface) {
		wl_resource_post_error(resource,
			WEX_SURFACE_EFFECTS_V1_ERROR_SURFACE_DESTROYED,
			"associated wl_surface was destroyed");
		return;
	}
	if (!wex_client_is_privileged(client, fx->manager->server)) {
		wl_resource_post_error(resource, 0, "permission denied");
		return;
	}
	enum wlr_scale_filter_mode filter_mode;
	switch (mode) {
	case WEX_SURFACE_EFFECTS_V1_FILTER_LINEAR:
		filter_mode = WLR_SCALE_FILTER_BILINEAR;
		break;
	case WEX_SURFACE_EFFECTS_V1_FILTER_NEAREST:
		filter_mode = WLR_SCALE_FILTER_NEAREST;
		break;
	default:
		wl_resource_post_error(resource,
			WEX_SURFACE_EFFECTS_V1_ERROR_INVALID_FILTER,
			"unknown filter mode %u", mode);
		return;
	}
	fx->pending.filter_mode = filter_mode;
}

static const struct wex_surface_effects_v1_interface surface_effects_impl = {
	.destroy = surface_effects_destroy,
	.set_corner_radius = surface_effects_set_corner_radius,
	.set_filter = surface_effects_set_filter,
};

static void
handle_manager_get_surface_effects(struct wl_client *client, struct wl_resource *resource,
		uint32_t id, struct wl_resource *surface_resource)
{
	struct wex_window_manager *manager = wl_resource_get_user_data(resource);
	if (!wex_client_is_privileged(client, manager->server)) {
		wl_resource_post_error(resource, 0, "permission denied");
		return;
	}
	struct wlr_surface *surface = wlr_surface_from_resource(surface_resource);
	struct wex_surface_effects *fx = find_surface_effects(surface);
	if (fx && fx->resource) {
		wl_resource_post_error(resource,
			WEX_WINDOW_MANAGER_V1_ERROR_ALREADY_EXISTS,
			"surface already has a wex_surface_effects_v1 object");
		return;
	}
	struct wl_resource *fx_res = wl_resource_create(client,
		&wex_surface_effects_v1_interface, 1, id);
	if (!fx_res) {
		wl_client_post_no_memory(client);
		return;
	}
	if (!fx) {
		fx = calloc(1, sizeof(*fx));
		if (!fx) {
			wl_resource_destroy(fx_res);
			wl_client_post_no_memory(client);
			return;
		}
		fx->manager = manager;
		fx->surface = surface;
		wl_list_init(&fx->buffers);
		surface_effects_state_init(&fx->applied);
		if (!wlr_surface_synced_init(&fx->synced, surface,
				&surface_effects_synced_impl, &fx->pending, &fx->current)) {
			free(fx);
			wl_resource_destroy(fx_res);
			wl_client_post_no_memory(client);
			return;
		}
		wlr_addon_init(&fx->addon, &surface->addons,
			&surface_effects_addon_impl, &surface_effects_addon_impl);
		fx->surface_commit.notify = surface_effects_handle_commit;
		wl_signal_add(&surface->events.commit, &fx->surface_commit);
		fx->surface_map.notify = surface_effects_handle_map;
		wl_signal_add(&surface->events.map, &fx->surface_map);
		wl_list_insert(manager->surface_effects.prev, &fx->link);
	}
	fx->resource = fx_res;
	wl_resource_set_implementation(fx_res, &surface_effects_impl,
		fx, surface_effects_destroy_resource);
}

struct wex_render_surface {
	struct wl_list link;
	struct wex_window_manager *manager;
	struct wl_resource *resource;
	struct wlr_surface *surface;
	struct wex_window *parent;
	struct wlr_scene_tree *tree;
	struct wl_listener surface_destroy, tree_destroy, parent_commit;
	int x, y, width, height;
};

static void render_detach(struct wex_render_surface *render)
{
	if (render->parent) wl_list_remove(&render->parent_commit.link);
	render->parent = NULL;
	if (render->tree) {
		wl_list_remove(&render->tree_destroy.link);
		wlr_scene_node_destroy(&render->tree->node);
		render->tree = NULL;
	}
	if (render->surface) wlr_surface_unmap(render->surface);
}

static void render_tree_destroy(struct wl_listener *listener, void *data)
{
	struct wex_render_surface *render = wl_container_of(listener, render, tree_destroy);
	wl_list_remove(&render->tree_destroy.link);
	render->tree = NULL;
}

static void render_update_clip(struct wex_render_surface *render)
{
	if (!render->parent || !render->tree) return;
	struct wlr_surface *parent = render->parent->view->surface;
	int left = render->x < 0 ? -render->x : 0;
	int top = render->y < 0 ? -render->y : 0;
	int right = parent->current.width - render->x;
	int bottom = parent->current.height - render->y;
	if (right > render->width) right = render->width;
	if (bottom > render->height) bottom = render->height;
	struct wlr_box clip = {left, top, right > left ? right - left : 0, bottom > top ? bottom - top : 0};
	/* wlroots treats an empty clip as "no clip", not "draw nothing". */
	wlr_scene_node_set_enabled(&render->tree->node, clip.width > 0 && clip.height > 0);
	wlr_scene_subsurface_tree_set_clip(&render->tree->node, &clip);
}

static void render_parent_commit(struct wl_listener *listener, void *data)
{
	struct wex_render_surface *render = wl_container_of(listener, render, parent_commit);
	render_update_clip(render);
}

static void render_role_commit(struct wlr_surface *surface)
{
	struct wex_render_surface *render = surface->role_resource ? wl_resource_get_user_data(surface->role_resource) : NULL;
	/* Rendering content never owns frame input or keyboard focus. */
	pixman_region32_clear(&surface->input_region);
	if (render && render->tree && wlr_surface_has_buffer(surface)) wlr_surface_map(surface);
	else wlr_surface_unmap(surface);
}

static const struct wlr_surface_role render_role = {
	.name = "wex_render_surface_v1",
	.commit = render_role_commit,
};

static void render_destroy_resource(struct wl_resource *resource)
{
	struct wex_render_surface *render = wl_resource_get_user_data(resource);
	if (!render) return;
	render_detach(render);
	if (render->surface) wl_list_remove(&render->surface_destroy.link);
	wl_list_remove(&render->link);
	free(render);
}

static void render_surface_destroy(struct wl_listener *listener, void *data)
{
	struct wex_render_surface *render = wl_container_of(listener, render, surface_destroy);
	wl_list_remove(&render->surface_destroy.link);
	render->surface = NULL;
	wl_resource_destroy(render->resource);
}

static void render_destroy(struct wl_client *client, struct wl_resource *resource)
{
	wl_resource_destroy(resource);
}

/* The frame's own process makes render surfaces only of what lies above another process's window (winewayland): a title bar over
 * an embedded web page, which may be attached again at any time. */
static void raise_own_render_surfaces(struct wex_window *parent)
{
	struct wex_render_surface *render;
	wl_list_for_each(render, &parent->manager->render_surfaces, link)
		if (render->parent == parent && render->tree &&
				wl_resource_get_client(render->resource) == wl_resource_get_client(parent->resource))
			wlr_scene_node_raise_to_top(&render->tree->node);
}

static void render_set_parent(struct wl_client *client, struct wl_resource *resource,
		const char *handle, int32_t x, int32_t y, int32_t width, int32_t height)
{
	struct wex_render_surface *render = wl_resource_get_user_data(resource);
	struct wex_window *parent = NULL;
	if (wex_client_is_privileged(client, render->manager->server) && strlen(handle) == 32 &&
		width > 0 && width <= 16384 && height > 0 && height <= 16384 &&
		x >= -65536 && x <= 65536 && y >= -65536 && y <= 65536)
		parent = find_window_handle(render->manager, handle);
	/* nobody else draws into the consent prompt */
	if (parent && is_foreign_prompt(parent, client))
		parent = NULL;
	if (!parent || !parent->view || !parent->view->surface) {
		render_detach(render);
		return;
	}
	if (parent != render->parent || !render->tree) {
		render_detach(render);
		render->tree = wlr_scene_subsurface_tree_create(parent->view->content_tree, render->surface);
		if (!render->tree) { wl_resource_post_no_memory(resource); return; }
		render->tree_destroy.notify = render_tree_destroy;
		wl_signal_add(&render->tree->node.events.destroy, &render->tree_destroy);
		render->parent = parent;
		render->parent_commit.notify = render_parent_commit;
		wl_signal_add(&parent->view->surface->events.commit, &render->parent_commit);
		if (client != wl_resource_get_client(parent->resource)) raise_own_render_surfaces(parent);
	}
	render->x = x; render->y = y; render->width = width; render->height = height;
	wlr_scene_node_set_position(&render->tree->node, x, y);
	render_update_clip(render);
	render_role_commit(render->surface);
	wex_window_manager_apply_surface_effects_tree(render->manager, &render->tree->node);
}

static const struct wex_render_surface_v1_interface render_impl = {
	.destroy = render_destroy,
	.set_parent = render_set_parent,
};

static void handle_manager_get_render_surface(struct wl_client *client, struct wl_resource *resource,
		uint32_t id, struct wl_resource *surface_resource)
{
	struct wex_window_manager *manager = wl_resource_get_user_data(resource);
	if (!wex_client_is_privileged(client, manager->server)) {
		wl_resource_post_error(resource, 0, "permission denied");
		return;
	}
	struct wlr_surface *surface = wlr_surface_from_resource(surface_resource);
	if (!wlr_surface_set_role(surface, &render_role, resource, 0) || surface->role_resource) {
		if (surface->role_resource) wl_resource_post_error(resource, 0, "render surface already has a role object");
		return;
	}
	struct wex_render_surface *render = calloc(1, sizeof(*render));
	if (!render) { wl_client_post_no_memory(client); return; }
	render->resource = wl_resource_create(client, &wex_render_surface_v1_interface, 1, id);
	if (!render->resource) { free(render); wl_client_post_no_memory(client); return; }
	render->manager = manager; render->surface = surface;
	wl_resource_set_implementation(render->resource, &render_impl, render, render_destroy_resource);
	wlr_surface_set_role_object(surface, render->resource);
	render->surface_destroy.notify = render_surface_destroy;
	wl_signal_add(&surface->events.destroy, &render->surface_destroy);
	wl_list_insert(manager->render_surfaces.prev, &render->link);
}

/* what others drew into a window before it became the consent prompt's */
void wex_window_drop_foreign_content(struct wex_window *parent)
{
	struct wex_render_surface *render;
	wl_list_for_each(render, &parent->manager->render_surfaces, link)
		if (render->parent == parent && wl_resource_get_client(render->resource) != wl_resource_get_client(parent->resource))
			render_detach(render);
}

static void drop_render_children(struct wex_window *parent)
{
	struct wex_render_surface *render;
	wl_list_for_each(render, &parent->manager->render_surfaces, link)
		if (render->parent == parent) render_detach(render);
}

static void
handle_wex_window_place_above_handle(struct wl_client *client,
        struct wl_resource *resource, const char *handle)
{
    struct wex_window *win = wl_resource_get_user_data(resource);
    struct wex_window *sibling = find_window_handle(win->manager, handle);
    if (sibling) handle_wex_window_place_above(client, resource, sibling->resource);
}

static void
handle_wex_window_place_below_handle(struct wl_client *client,
        struct wl_resource *resource, const char *handle)
{
    struct wex_window *win = wl_resource_get_user_data(resource);
    struct wex_window *sibling = find_window_handle(win->manager, handle);
    if (sibling) handle_wex_window_place_below(client, resource, sibling->resource);
}

static void
handle_wex_window_restore(struct wl_client *client, struct wl_resource *resource)
{
    struct wex_window *win = wl_resource_get_user_data(resource);
    if (win && win->view && win->view->minimized) view_minimize(win->view, false);
}

static void
handle_wex_window_associate_foreign(struct wl_client *client,
		struct wl_resource *resource, const char *token, const char *handle)
{
	struct wex_window *frame = wl_resource_get_user_data(resource);
	struct wex_foreign_window *foreign;
	if (!*token && !*handle) {
		release_foreign_association(frame, false);
		wex_window_v1_send_foreign_association(resource,
			WEX_WINDOW_V1_ASSOCIATION_STATUS_UNBOUND);
		return;
	}
	if (!frame->view || (frame->layer != WEX_WINDOW_V1_LAYER_NORMAL
			&& frame->layer != WEX_WINDOW_V1_LAYER_TOPMOST)) {
		goto unavailable;
	}
	wl_list_for_each(foreign, &frame->manager->foreign_windows, link) {
		struct view *view = foreign->view;
		if (!view || view_is_wex(view) || view == frame->view
				|| strcmp(view->wex_foreign_token, token)
				|| !foreign->controller_handle[0]
				|| strcmp(foreign->controller_handle, handle)) {
			continue;
		}
		if (view->wex_foreign_frame && view->wex_foreign_frame != frame) {
			goto unavailable;
		}
		if (frame->foreign != foreign) {
			release_foreign_association(frame, false);
			frame->foreign = foreign;
			foreign->frame = frame;
			view->wex_foreign_frame = frame;
		}
		wex_window_v1_send_foreign_association(resource,
			WEX_WINDOW_V1_ASSOCIATION_STATUS_PREPARED);
		return;
	}
unavailable:
	wex_window_v1_send_foreign_association(resource,
		WEX_WINDOW_V1_ASSOCIATION_STATUS_UNAVAILABLE);
}

static void
commit_foreign_internal(struct wex_window *frame, struct wl_resource *resource,
		uint32_t serial, bool has_serial, const struct wlr_box *rect)
{
	bool created = false;
	/* test hook WEX_TEST_ADOPT_REARM (see adopt_timeout): a native that never matches the box, so Wine's commit does not
	 * end the pending adoption either, for 13 s */
	bool hold = frame->adopt_pending && getenv("WEX_TEST_ADOPT_REARM") && adopt_now_ms() - frame->adopt_begin_ms < 13000;
	if (frame->foreign && frame->foreign->view && !frame->scene && !hold) {
		frame->scene = wex_scene_create(frame, frame->foreign->view, rect,
			has_serial ? serial : 0);
		if (frame->scene) {
			created = true;
			if (frame->adopt_pending)
				wlr_log(WLR_ERROR, "wex: hosted group adopted again by Wine's commit, client %d,%d %dx%d",
					rect->x, rect->y, rect->width, rect->height);
			adopt_clear(frame);
			frame->effects_valid = false;
			wex_scene_view_moved(frame->view);
			wex_foreign_window_update(frame->foreign->view);
		}
	}
	struct view *own = frame->foreign ? frame->foreign->view : NULL;
	if (!frame->scene && frame->adopt_pending) {
		/* a newer client box while the group is to be adopted again: the native is configured to that one */
		frame->adopt_rect = *rect;
		frame->adopt_serial = serial;
		frame->adopt_has_serial = has_serial;
		adopt_converge(frame);
	} else if (!frame->scene && own && own->ssd_preference != LAB_SSD_PREF_CLIENT &&
			(own->current.width != rect->width || own->current.height != rect->height) &&
			wex_scene_hostable(frame, own, rect)) {
		/* BINT-5: the first group, when the native is not at the frame's client box. A native that answers its first
		 * placement with a size of its own (a terminal rounding to whole cells) never matched the box, so the group
		 * was never created; under WINE_EXPERIMENTAL=waylanddpi its size came as a change of its own (serial 0) that
		 * the shell does not follow while its request is unanswered, and the shell gave up after its retries (the
		 * native stood alone). Adopt the group as a dropped one is adopted again (BINT-3): the native is configured
		 * to the box, an answer within it creates the group with the native's size, tagged as the answer to this
		 * request, and the shell's frame follows that answer. Only a native at another size that can be hosted at
		 * the box (wex_scene_hostable): one without server decorations whose box is not the whole frame would be
		 * resized and still never hosted. One that draws its own decorations is left as before BINT-5. */
		adopt_begin(frame);
		frame->adopt_rect = *rect;
		frame->adopt_serial = serial;
		frame->adopt_has_serial = has_serial;
		frame->adopt_configure_serial = 0;
		wlr_log(WLR_ERROR, "wex: native %dx%d not at its frame's first client box %dx%d; adopting the group",
			own->current.width, own->current.height, rect->width, rect->height);
		adopt_converge(frame);
	}
	bool active = frame->scene && wex_scene_matches(frame->scene, rect);
	if (active && !created && has_serial && !wex_scene_is_resizing(frame->scene)) {
		struct view *native = wex_scene_native(frame->scene);
		native->wex_geometry_serial = serial;
		wex_foreign_window_update_min_version(native, 18);
	}
	wex_window_v1_send_foreign_group(resource, active ?
		WEX_WINDOW_V1_GROUP_STATUS_ACTIVE : WEX_WINDOW_V1_GROUP_STATUS_NOT_READY);
	wex_window_send_foreign_focus(frame);
}

static void
handle_wex_window_commit_foreign(struct wl_client *client, struct wl_resource *resource,
		int32_t x, int32_t y, int32_t width, int32_t height)
{
	struct wex_window *frame = wl_resource_get_user_data(resource);
	struct wlr_box rect = {x, y, width, height};
	commit_foreign_internal(frame, resource, 0, false, &rect);
}

static void
handle_wex_window_set_foreign_focus(struct wl_client *client, struct wl_resource *resource,
		uint32_t epoch, uint32_t target)
{
	struct wex_window *frame = wl_resource_get_user_data(resource);
	frame->focus_epoch = epoch;
	if (frame->scene && !frame->view->minimized && !wex_scene_native(frame->scene)->minimized) {
		uint32_t current = wex_scene_focus_target(frame->scene);
		if (target == WEX_WINDOW_V1_FOCUS_TARGET_NATIVE) {
			desktop_focus_view_forced(wex_scene_native(frame->scene), true);
		} else if (current != WEX_WINDOW_V1_FOCUS_TARGET_NONE) {
			if (target == WEX_WINDOW_V1_FOCUS_TARGET_FRAME)
				desktop_focus_view_forced(frame->view, false);
			else if (target == WEX_WINDOW_V1_FOCUS_TARGET_RESTORE_NATIVE)
				desktop_focus_view_forced(wex_scene_native(frame->scene), false);
		}
	}
	wex_window_send_foreign_focus(frame);
}

static void
handle_wex_window_uncommit_foreign(struct wl_client *client, struct wl_resource *resource, uint32_t serial)
{
	struct wex_window *frame = wl_resource_get_user_data(resource);
	adopt_end(frame);   /* Wine's own detach: no adoption follows */
	if (frame->scene) wex_window_drop_scene(frame);
	else {
		wex_window_v1_send_foreign_group(resource, WEX_WINDOW_V1_GROUP_STATUS_DETACHED);
		wex_window_send_foreign_focus(frame);
	}
	wex_window_v1_send_configured_foreign(resource, serial, WEX_WINDOW_V1_GROUP_STATUS_DETACHED);
}

static void
handle_wex_window_configure_foreign(struct wl_client *client, struct wl_resource *resource,
		uint32_t serial, int32_t x, int32_t y, int32_t width, int32_t height)
{
	struct wex_window *frame = wl_resource_get_user_data(resource);
	struct wlr_box rect = {x, y, width, height};
	if (wex_scene_reconfigure(frame, serial, &rect, NULL)) return;
	commit_foreign_internal(frame, resource, serial, true, &rect);
	wex_window_v1_send_configured_foreign(resource, serial,
		frame->scene && wex_scene_matches(frame->scene, &rect) ?
		WEX_WINDOW_V1_GROUP_STATUS_ACTIVE : WEX_WINDOW_V1_GROUP_STATUS_NOT_READY);
}

static void configure_foreign_frame(struct wex_window *frame, struct wl_resource *resource, uint32_t serial,
	int32_t x, int32_t y, int32_t width, int32_t height, int32_t frame_width, int32_t frame_height, uint32_t scale);

/* Test hook WEX_TEST_STALE_LAYOUT=2 (D6 follow-up 2): Wine's held layout request is processed 6 s late */
static int
test_hold_fired(void *data)
{
	struct wex_window *frame = data;
	if (!frame->test_held.queued) return 0;
	frame->test_held.queued = false;
	wlr_log(WLR_ERROR, "wex: test hook: processing the held layout request %u", frame->test_held.serial);
	configure_foreign_frame(frame, frame->resource, frame->test_held.serial, frame->test_held.x, frame->test_held.y,
		frame->test_held.width, frame->test_held.height, frame->test_held.frame_width, frame->test_held.frame_height,
		frame->test_held.scale);
	return 0;
}

/* configure_foreign with the frame's extent and scale (version 19, D6 follow-up 1). An extent that does not hold the box,
 * or a scale of 0, is no extent: an extent Wine never paints would only end in the transaction's timeout. */
static void
handle_wex_window_configure_foreign_frame(struct wl_client *client, struct wl_resource *resource,
		uint32_t serial, int32_t x, int32_t y, int32_t width, int32_t height,
		int32_t frame_width, int32_t frame_height, uint32_t scale)
{
	struct wex_window *frame = wl_resource_get_user_data(resource);
	if (frame->test_hold && !frame->test_held.queued) {
		/* test hook WEX_TEST_STALE_LAYOUT=2: hold this request 6 s, so the refused stale layout meets S2's bound (4 s) */
		frame->test_hold = false;
		if (!frame->test_hold_timer)
			frame->test_hold_timer = wl_event_loop_add_timer(wl_display_get_event_loop(
				frame->manager->server->wl_display), test_hold_fired, frame);
		if (frame->test_hold_timer) {
			frame->test_held.queued = true;
			frame->test_held.serial = serial;
			frame->test_held.scale = scale;
			frame->test_held.x = x;
			frame->test_held.y = y;
			frame->test_held.width = width;
			frame->test_held.height = height;
			frame->test_held.frame_width = frame_width;
			frame->test_held.frame_height = frame_height;
			wl_event_source_timer_update(frame->test_hold_timer, 6000);
			wlr_log(WLR_ERROR, "wex: test hook: holding layout request %u for 6 s", serial);
			return;
		}
	}
	configure_foreign_frame(frame, resource, serial, x, y, width, height, frame_width, frame_height, scale);
}

static void
configure_foreign_frame(struct wex_window *frame, struct wl_resource *resource, uint32_t serial,
		int32_t x, int32_t y, int32_t width, int32_t height, int32_t frame_width, int32_t frame_height, uint32_t scale)
{
	struct wlr_box rect = {x, y, width, height};
	struct wex_layout_extent extent = {frame_width, frame_height, scale};
	/* At any scale but 1 the driver maps the box from window-relative coordinates and the extent from absolute ones,
	 * each edge rounded on its own, so a box with no margin on a side (borderless, fullscreen) can overhang the extent
	 * by 1, never more (review C2: 853 against 852 at 1.5, 640 against 639 at 2); that margin counts as 0
	 * (wex_scene_reconfigure clamps it). */
	int slack = scale != 120 ? 1 : 0;
	bool valid = scale > 0 && frame_width <= 32768 && frame_height <= 32768 &&
		(int64_t)x + width <= (int64_t)frame_width + slack && (int64_t)y + height <= (int64_t)frame_height + slack;
	if (!valid && !frame->extent_warned) {
		frame->extent_warned = true;
		wlr_log(WLR_ERROR, "wex: configure_foreign_frame with an extent %dx%d (scale %u/120) that does not hold the "
			"client %d,%d %dx%d; inferring the frame's margins", frame_width, frame_height, scale, x, y, width, height);
	}
	if (wex_scene_reconfigure(frame, serial, &rect, valid ? &extent : NULL)) return;
	commit_foreign_internal(frame, resource, serial, true, &rect);
	wex_window_v1_send_configured_foreign(resource, serial,
		frame->scene && wex_scene_matches(frame->scene, &rect) ?
		WEX_WINDOW_V1_GROUP_STATUS_ACTIVE : WEX_WINDOW_V1_GROUP_STATUS_NOT_READY);
}

static void
handle_wex_window_capture_foreign_pointer(struct wl_client *client, struct wl_resource *resource,
		uint32_t epoch, uint32_t capture)
{
	struct wex_window *frame = wl_resource_get_user_data(resource);
	bool allowed = capture == 1 && frame->scene && frame->view && frame->view->mapped &&
		wex_exclusive_allows_view(frame->view) &&
		epoch == frame->focus_epoch &&
		wex_scene_focus_target(frame->scene) == WEX_WINDOW_V1_FOCUS_TARGET_FRAME;
	if (!capture && epoch == frame->capture_epoch) wex_window_release_pointer_capture(frame);
	else if (allowed) {
		if (frame->manager->pointer_capture && frame->manager->pointer_capture != frame)
			wex_window_release_pointer_capture(frame->manager->pointer_capture);
		frame->manager->pointer_capture = frame;
		frame->capture_epoch = epoch;
		cursor_update_focus(frame->manager->server);
	}
	wex_window_v1_send_foreign_pointer_capture(resource, epoch, allowed);
}

static void
handle_wex_window_resize_foreign(struct wl_client *client, struct wl_resource *resource,
		uint32_t serial, uint32_t edges, int32_t x, int32_t y, int32_t width, int32_t height)
{
	struct wlr_box rect = {x, y, width, height};
	wex_scene_resize(wl_resource_get_user_data(resource), serial, edges, &rect);
}

static void
handle_wex_window_commit_foreign_resize(struct wl_client *client, struct wl_resource *resource,
		uint32_t serial, int32_t x, int32_t y, int32_t width, int32_t height)
{
	struct wlr_box rect = {x, y, width, height};
	wex_scene_commit_resize(wl_resource_get_user_data(resource), serial, &rect);
}

static void
handle_wex_window_cancel_foreign_resize(struct wl_client *client, struct wl_resource *resource,
		uint32_t serial)
{
	wex_scene_cancel_resize(wl_resource_get_user_data(resource), serial);
}

struct wex_corner_piece {
	struct wlr_scene_buffer *buffer;
	struct wlr_box box;
	struct wl_listener destroy;
	struct wex_window *win;
};

static inline int
compute_corner_inset(int r, int y)
{
	int k = r - y;
	int m = 4 * (r * r - k * (k - 1)) - 1;
	int s = 0;
	while ((s + 1) * (s + 1) <= m) s++;
	int inset = r - (s + 1) / 2;
	return inset > 0 ? inset : 0;
}

static bool
corner_piece_accepts_input(struct wlr_scene_buffer *buffer, double *sx, double *sy)
{
	struct node_descriptor *desc = buffer->node.data;
	struct view *view = desc ? desc->data : NULL;
	struct wex_window *win = view ? view->wex_window : NULL;
	if (!win || !view || !view->surface) {
		return false;
	}
	for (size_t i = 0; i < win->num_corner_pieces; ++i) {
		if (win->corner_pieces[i].buffer == buffer) {
			*sx += win->corner_pieces[i].box.x;
			*sy += win->corner_pieces[i].box.y;
			return wlr_surface_point_accepts_input(view->surface, *sx, *sy);
		}
	}
	return false;
}

static bool
wex_window_point_accepts_input(struct wlr_scene_buffer *buffer, double *sx, double *sy)
{
	struct node_descriptor *desc = buffer->node.data;
	struct view *view = desc ? desc->data : NULL;
	struct wlr_surface *surface = view ? view->surface : NULL;
	if (!surface) {
		surface = wex_surface_from_buffer(buffer);
	}
	if (!surface) {
		return false;
	}

	if (!view) {
		struct wlr_surface *root_surface = wlr_surface_get_root_surface(surface);
		if (root_surface) {
			view = view_from_wlr_surface(root_surface);
		}
	}

	int r = wex_view_corner_radius(view);

	int width = surface->current.width;
	int height = surface->current.height;
	if (r * 2 > width) r = width / 2;
	if (r * 2 > height) r = height / 2;

	if (r > 0) {
		double x = *sx;
		double y = *sy;
		double dx = 0, dy = 0;
		bool in_corner = false;
		if (x < r && y < r) {
			dx = r - x;
			dy = r - y;
			in_corner = true;
		} else if (x >= width - r && y < r) {
			dx = x - (width - r);
			dy = r - y;
			in_corner = true;
		} else if (x < r && y >= height - r) {
			dx = r - x;
			dy = y - (height - r);
			in_corner = true;
		} else if (x >= width - r && y >= height - r) {
			dx = x - (width - r);
			dy = y - (height - r);
			in_corner = true;
		}
		if (in_corner && (dx * dx + dy * dy > (double)r * r)) {
			return false;
		}
	}

	return wlr_surface_point_accepts_input(surface, *sx, *sy);
}

#if HAVE_SCENEFX
static void
apply_scenefx_corner_radius_tree(struct wlr_scene_node *node, int radius, int win_w, int win_h)
{
	if (!node) return;
	if (node->type == WLR_SCENE_NODE_BUFFER) {
		struct wlr_scene_buffer *buf = wlr_scene_buffer_from_node(node);
		struct wlr_surface *buf_surface = wex_surface_from_buffer(buf);
		if (buf_surface) {
			struct wex_surface_effects *fx = find_surface_effects(buf_surface);
			if (fx && fx->current.corner_radius_set) {
				return;
			}
		}
		int bw = buf->dst_width > 0 ? buf->dst_width : buf->buffer_width;
		int bh = buf->dst_height > 0 ? buf->dst_height : buf->buffer_height;
		if (node->x == 0 && node->y == 0 && (bw == win_w || bw <= 0) && (bh == win_h || bh <= 0)) {
			wlr_scene_buffer_set_corner_radius(buf, radius,
				radius > 0 ? CORNER_LOCATION_ALL : CORNER_LOCATION_NONE);
			buf->point_accepts_input = radius > 0 ? wex_window_point_accepts_input : NULL;
		}
	} else if (node->type == WLR_SCENE_NODE_TREE) {
		struct wlr_scene_node *child;
		wl_list_for_each(child, &wlr_scene_tree_from_node(node)->children, link) {
			apply_scenefx_corner_radius_tree(child, radius, win_w, win_h);
		}
	}
}
#endif

static void
corner_piece_destroyed(struct wl_listener *listener, void *data)
{
	struct wex_corner_piece *piece = wl_container_of(listener, piece, destroy);
	wl_list_remove(&piece->destroy.link);
	piece->buffer = NULL;
}

static void
scene_node_set_enabled(struct wlr_scene_node *node, bool enabled)
{
	if (node && node->enabled != enabled) {
		wlr_scene_node_set_enabled(node, enabled);
	}
}

/* The frame of a hosted group stays as wex-scene.c has it: hidden, its pieces are the ring. Shown for a moment here, it said
 * at every commit that the frame is on the output it is moving to, while the group was held on the one before (BINT-101). */
static void
show_root(struct wex_window *win, struct wlr_scene_buffer *root)
{
	if (!win->scene) {
		wex_surface_show_root(root, win->view->content_tree);
	}
}

static void
scene_tree_destroy_and_null(struct wlr_scene_tree **tree)
{
	if (tree && *tree) {
		wlr_scene_node_destroy(&(*tree)->node);
		*tree = NULL;
	}
}

static void
drop_corner_pieces(struct wex_window *win)
{
	wex_surface_voter_detach(&win->corner_voter);
	if (win->corner_pieces) {
		for (size_t i = 0; i < win->num_corner_pieces; ++i) {
			if (win->corner_pieces[i].buffer) {
				wl_list_remove(&win->corner_pieces[i].destroy.link);
			}
		}
		free(win->corner_pieces);
		win->corner_pieces = NULL;
	}
	win->num_corner_pieces = 0;
	win->corner_frame = false;
	scene_tree_destroy_and_null(&win->corner_tree);
	/* Re-enable the original unclipped root buffer node that was disabled
	 * when the corner slices were created. */
	if (win->view && win->view->surface && win->view->content_tree) {
		struct wlr_scene_buffer *root =
			wex_surface_find_buffer(&win->view->content_tree->node, win->view->surface);
		if (root) {
			show_root(win, root);
#if HAVE_SCENEFX
			struct server *server = win->manager ? win->manager->server : (win->view ? win->view->server : NULL);
			if (server && server->fx_renderer) {
				wlr_scene_buffer_set_corner_radius(root, 0, CORNER_LOCATION_NONE);
				root->point_accepts_input = NULL;
				apply_scenefx_corner_radius_tree(&win->view->content_tree->node, 0, win->view->current.width, win->view->current.height);
			}
#endif
		}
	}
}

static void
drop_effects(struct wex_window *win)
{
	scene_tree_destroy_and_null(&win->backdrop_tree);
	scene_tree_destroy_and_null(&win->shadow_tree);
	scene_tree_destroy_and_null(&win->border_tree);
	win->effects_valid = false;
}

/* The shared Mica blur node blurs the whole desktop layer while it exists: drop it when no window shows Mica. */
static void
mica_blur_release_if_unused(struct wex_window_manager *manager)
{
#if HAVE_SCENEFX
	struct server *server = manager->server;
	struct wex_window *win;
	if (!server->mica_blur) {
		return;
	}
	wl_list_for_each(win, &manager->windows, link) {
		if (win->backdrop_tree && win->effects_backdrop == WEX_WINDOW_MANAGER_V1_BACKDROP_MICA) {
			return;
		}
	}
	wlr_scene_node_destroy(&server->mica_blur->node);
	server->mica_blur = NULL;
#else
	(void)manager;
#endif
}

static size_t
compute_corner_slices(int width, int height, int r, struct wlr_box slices[65])
{
	if (r > 32) r = 32;
	if (r * 2 > width) r = width / 2;
	if (r * 2 > height) r = height / 2;
	if (r <= 0) return 0;

	size_t count = 0;

	/* Top slices: y = 0 .. r - 1 */
	int cur_inset = -1;
	int cur_start_y = 0;
	int cur_height = 0;
	for (int y = 0; y < r; y++) {
		int inset = compute_corner_inset(r, y);
		if (cur_inset == -1) {
			cur_inset = inset;
			cur_start_y = y;
			cur_height = 1;
		} else if (inset == cur_inset) {
			cur_height++;
		} else {
			if (width > 2 * cur_inset) {
				slices[count++] = (struct wlr_box){
					.x = cur_inset,
					.y = cur_start_y,
					.width = width - 2 * cur_inset,
					.height = cur_height,
				};
			}
			cur_inset = inset;
			cur_start_y = y;
			cur_height = 1;
		}
	}
	if (cur_height > 0 && width > 2 * cur_inset) {
		slices[count++] = (struct wlr_box){
			.x = cur_inset,
			.y = cur_start_y,
			.width = width - 2 * cur_inset,
			.height = cur_height,
		};
	}

	/* Middle slice */
	if (height > 2 * r) {
		slices[count++] = (struct wlr_box){
			.x = 0,
			.y = r,
			.width = width,
			.height = height - 2 * r,
		};
	}

	/* Bottom slices: y = height - r .. height - 1 */
	cur_inset = -1;
	cur_start_y = 0;
	cur_height = 0;
	for (int y = height - r; y < height; y++) {
		int y_from_bottom = height - 1 - y;
		int inset = compute_corner_inset(r, y_from_bottom);
		if (cur_inset == -1) {
			cur_inset = inset;
			cur_start_y = y;
			cur_height = 1;
		} else if (inset == cur_inset) {
			cur_height++;
		} else {
			if (width > 2 * cur_inset) {
				slices[count++] = (struct wlr_box){
					.x = cur_inset,
					.y = cur_start_y,
					.width = width - 2 * cur_inset,
					.height = cur_height,
				};
			}
			cur_inset = inset;
			cur_start_y = y;
			cur_height = 1;
		}
	}
	if (cur_height > 0 && width > 2 * cur_inset) {
		slices[count++] = (struct wlr_box){
			.x = cur_inset,
			.y = cur_start_y,
			.width = width - 2 * cur_inset,
			.height = cur_height,
		};
	}

	return count;
}

/* A shadow layer of the renderer-less fallbacks: the rectangle (x, y, w, h) minus the window's own box (0, 0, ww, wh),
 * as up to four strips. A whole rectangle would darken whatever shows through a translucent window (Mica, Acrylic,
 * glass), where the SceneFX shadow and the X11 compositor's are clipped to outside the window. */
static void
shadow_layer_outside(struct wlr_scene_tree *parent, const float color[4], int x, int y, int w, int h, int ww, int wh)
{
	int x1 = x + w, y1 = y + h;
	struct wlr_box strips[4] = {
		{ x, y, w, 0 - y },                                      /* above the window */
		{ x, wh, w, y1 - wh },                                   /* below */
		{ x, y > 0 ? y : 0, 0 - x, (y1 < wh ? y1 : wh) - (y > 0 ? y : 0) },  /* left of it */
		{ ww, y > 0 ? y : 0, x1 - ww, (y1 < wh ? y1 : wh) - (y > 0 ? y : 0) },  /* right of it */
	};
	for (int i = 0; i < 4; i++) {
		if (strips[i].width <= 0 || strips[i].height <= 0) {
			continue;
		}
		struct wlr_scene_rect *rect = wlr_scene_rect_create(parent, strips[i].width, strips[i].height, color);
		if (rect) {
			wlr_scene_node_set_position(&rect->node, strips[i].x, strips[i].y);
		}
	}
}

static void
compute_backdrop_color(uint32_t backdrop, uint32_t flags, uint32_t tint, float color[4])
{
	/* The tint remains a scene-agnostic fallback: SceneFX adds the blur behind
	 * this rect when the optional renderer is active, while the default build
	 * continues to draw tint only. */
	float r, g, b, a;

	if (flags & WEX_WINDOW_MANAGER_V1_EFFECT_FLAGS_TINT) {
		/* Tint is straight 0xAARRGGBB */
		a = ((tint >> 24) & 0xFF) / 255.0f;
		r = ((tint >> 16) & 0xFF) / 255.0f;
		g = ((tint >> 8) & 0xFF) / 255.0f;
		b = (tint & 0xFF) / 255.0f;
	} else {
		bool dark = (flags & WEX_WINDOW_MANAGER_V1_EFFECT_FLAGS_DARK) != 0;
		switch (backdrop) {
		case WEX_WINDOW_MANAGER_V1_BACKDROP_MICA:
			if (dark) {
				r = g = b = 0x20 / 255.0f;
				a = 0.80f;
			} else {
				r = g = b = 0xF3 / 255.0f;
				a = 0.50f;
			}
			break;
		case WEX_WINDOW_MANAGER_V1_BACKDROP_ACRYLIC:
			if (dark) {
				r = g = b = 0x20 / 255.0f;
				a = 0.70f;
			} else {
				r = g = b = 0xF3 / 255.0f;
				a = 0.70f;
			}
			break;
		case WEX_WINDOW_MANAGER_V1_BACKDROP_BLUR:
		case WEX_WINDOW_MANAGER_V1_BACKDROP_GRADIENT:
		default:
			/* As on Windows: blur behind (DwmEnableBlurBehindWindow) and an accent gradient without a colour draw
			 * no tint of their own; an app that wants one sends it (EFFECT_FLAGS_TINT). The X11 compositor does
			 * the same. The Mica and Acrylic values above match the shell's table (wex_material_default_tint in its wexhost.h), which sends
			 * them as a tint; they stay here for clients that do not. */
			r = g = b = 0.0f;
			a = 0.0f;
			break;
		}
	}

	/* Premultiplied float colour for wlr_scene_rect */
	color[0] = r * a;
	color[1] = g * a;
	color[2] = b * a;
	color[3] = a;
}

#if HAVE_SCENEFX
/* set_material (v16): a mica or acrylic rect with a blurred backdrop draws it through the luminosity and colour blend
 * of the SceneFX tex shader instead of a tint over the blur; the rect's own colour is then transparent. The tint's
 * colour is the one of set_effects (0xAARRGGBB), else the gray default of the material. */
static void
apply_backdrop_material(struct wex_window *win, struct wlr_scene_rect *rect)
{
	if (!(win->effects_blend & 0x80000000u) ||
	    (win->effects_backdrop != WEX_WINDOW_MANAGER_V1_BACKDROP_MICA &&
	     win->effects_backdrop != WEX_WINDOW_MANAGER_V1_BACKDROP_ACRYLIC)) {
		return;
	}
	float tint[3] = { 0.9529f, 0.9529f, 0.9529f };
	if (win->effects_flags & WEX_WINDOW_MANAGER_V1_EFFECT_FLAGS_TINT) {
		tint[0] = ((win->effects_tint >> 16) & 0xFF) / 255.0f;
		tint[1] = ((win->effects_tint >> 8) & 0xFF) / 255.0f;
		tint[2] = (win->effects_tint & 0xFF) / 255.0f;
	} else if (win->effects_flags & WEX_WINDOW_MANAGER_V1_EFFECT_FLAGS_DARK) {
		tint[0] = tint[1] = tint[2] = 0x20 / 255.0f;
	}
	static const float clear[4] = { 0.f, 0.f, 0.f, 0.f };
	wlr_scene_rect_set_backdrop_material(rect, true, (win->effects_blend & 0xFF) / 255.0f,
		((win->effects_blend >> 8) & 0xFF) / 255.0f, ((win->effects_blend >> 16) & 0xFF) / 255.0f, tint);
	wlr_scene_rect_set_color(rect, clear);
}
#endif

/* Stacking order below content_tree:
 * shadow_tree -> backdrop_tree -> corner_tree -> content_tree, and border_tree above it
 */
static void
window_restack_decorations(struct wex_window *win)
{
	if (!win->view || !win->view->content_tree) {
		return;
	}
	struct wlr_scene_node *content = &win->view->content_tree->node;
	if (win->border_tree) {
		wlr_scene_node_place_above(&win->border_tree->node, content);
	}
	/* from the top: a new tree is above content_tree until it has been placed */
	struct wlr_scene_tree *below[] = { win->corner_tree, win->backdrop_tree, win->shadow_tree };
	struct wlr_scene_node *upper = content;
	for (size_t i = 0; i < ARRAY_SIZE(below); i++) {
		if (below[i]) {
			wlr_scene_node_place_below(&below[i]->node, upper);
			upper = &below[i]->node;
		}
	}
}

/* what the three parts of wex_window_update_effects share: the surface and its size, and the corner slices the
 * corner part computed for the backdrop part */
struct effects_ctx {
	struct wlr_surface *surface;
	struct wlr_scene_buffer *root;
	int width, height;
	bool has_buffer;
	struct wlr_box geometry;
	/* what the corners, the shadow and the backdrop apply to: the window, or its visible frame (set_frame) */
	struct wlr_box frame;
	bool has_frame;      /* set_frame, and not maximized */
	int radius;
	/* the frame's border is one pixel wide and translucent: the content begins within it, with its own corners */
	bool border;
	struct wlr_box inner;
	int inner_radius;
	int corner;          /* the frame's sides begin after so much of a corner */
	/* with a scale the frame can begin within the first pixels of its box; place is for the pictures of shadow and border */
	double scale;
	int origin_x, origin_y;   /* of the surface, on its output */
	struct wex_frame_place place;
	struct wlr_box slices[70];
	size_t count;
#if HAVE_SCENEFX
	struct server *server;
	bool scenefx_active;
	bool blur_enabled;
#endif
};

static bool
frame_piece_accepts_input(struct wlr_scene_buffer *buffer, double *sx, double *sy)
{
	return false;
}

/* compute_corner_slices() for a scale that is no whole number: the steps are whole logical pixels, one or two of the output,
 * and end as near to the border's circle as these allow. The boxes are relative to ctx->inner. Their number depends on the
 * radius only, not on where the window is, so that the pieces stay when it moves: those not needed are empty. */
static size_t
frame_corner_slices(const struct effects_ctx *ctx, struct wlr_box slices[65])
{
	const struct wex_frame_place *place = &ctx->place;
	const struct wlr_box in = { ctx->inner.x - ctx->frame.x, ctx->inner.y - ctx->frame.y, ctx->inner.width, ctx->inner.height };
	const double scale = ctx->scale, radius = ctx->radius * scale - 1;
	/* the inner edge of the border, in pixels */
	int left = place->off[0] + 1, right = wex_surface_pixels(scale, place->origin_x, place->width) - place->off[2] - 1;
	int top = place->off[1] + 1, bottom = wex_surface_pixels(scale, place->origin_y, place->height) - place->off[3] - 1;
	/* the inner box begins at most one logical pixel before the border's inner edge */
	const size_t steps = MIN(ctx->radius + 2, 32);
	size_t count = 0;
	int first = 0, last = in.height;

	for (int side = 0; side < 2; side++) {
		for (size_t i = 0; i < steps && last > first; i++) {
			int row = side ? last - 1 : first;
			int y1 = wex_surface_pixels(scale, place->origin_y, in.y + row);
			int y2 = wex_surface_pixels(scale, place->origin_y, in.y + row + 1);
			double inset = 0;

			if (side ? bottom - y2 >= radius : y1 - top >= radius) {
				break;
			}
			for (int y = y1; y < y2; y++) {
				double depth = radius - fmax(side ? bottom - y - 0.5 : y + 0.5 - top, 0);
				if (depth > 0) {
					inset += (radius - sqrt(fmax(radius * radius - depth * depth, 0))) / (y2 - y1);
				}
			}
			int x1 = in.x, x2 = in.x + in.width;
			while (x1 < x2 && wex_surface_pixels(scale, place->origin_x, x1 + 1) <= left + inset + 0.5) x1++;
			while (x2 > x1 && wex_surface_pixels(scale, place->origin_x, x2 - 1) >= right - inset - 0.5) x2--;
			slices[count++] = (struct wlr_box){ x1 - in.x, row, x2 - x1, 1 };
			if (side) last--; else first++;
		}
		while (count < (side + 1) * steps) {
			slices[count++] = (struct wlr_box){0};
		}
	}
	slices[count++] = (struct wlr_box){ 0, first, in.width, last - first };
	return count;
}

/* The corners of a visible frame: the parts of the window that are seen, and above them the whole window, invisible, which
 * takes the input (also in the bands around the frame) and speaks for the surface on outputs and scale. */
static void
effects_frame(struct wex_window *win, struct effects_ctx *ctx)
{
	struct wlr_box *slices = ctx->slices, f = ctx->frame, in = ctx->inner;
	size_t count = 0;
	int n = ctx->corner;
	bool scenefx = false;

#if HAVE_SCENEFX
	scenefx = ctx->scenefx_active;
#endif
	if (scenefx) {
		slices[count++] = (struct wlr_box){ 0, 0, ctx->inner.width, ctx->inner.height };
	} else {
		count = ctx->border && ctx->scale != round(ctx->scale) ? frame_corner_slices(ctx, slices) :
			compute_corner_slices(ctx->inner.width, ctx->inner.height, ctx->inner_radius, slices);
	}
	for (size_t i = 0; i < count; i++) {
		slices[i].x += ctx->inner.x;
		slices[i].y += ctx->inner.y;
	}
	ctx->count = count;   /* the backdrop is below these */
	if (ctx->border && !(win->frame_flags & WEX_WINDOW_V1_FRAME_FLAGS_OWN)) {
		int right = in.x + in.width, bottom = in.y + in.height;
		slices[count++] = (struct wlr_box){ f.x + n, f.y, f.width - 2 * n, in.y - f.y };
		slices[count++] = (struct wlr_box){ f.x + n, bottom, f.width - 2 * n, f.y + f.height - bottom };
		slices[count++] = (struct wlr_box){ f.x, f.y + n, in.x - f.x, f.height - 2 * n };
		slices[count++] = (struct wlr_box){ right, f.y + n, f.x + f.width - right, f.height - 2 * n };
	}
	slices[count++] = (struct wlr_box){ 0, 0, ctx->width, ctx->height };

	if (!win->corner_tree || !win->corner_frame || win->num_corner_pieces != count) {
		drop_corner_pieces(win);
		win->effects_valid = false;
		win->corner_tree = wlr_scene_tree_create(win->view->scene_tree);
		win->corner_pieces = win->corner_tree ? calloc(count, sizeof(*win->corner_pieces)) : NULL;
		if (!win->corner_pieces) {
			drop_corner_pieces(win);
			ctx->count = 0;
			return;
		}
		win->corner_frame = true;
		win->num_corner_pieces = count;
		for (size_t i = 0; i < count; i++) {
			struct wlr_scene_buffer *piece = wex_surface_piece_create(win->corner_tree, ctx->surface);
			if (!piece) {
				drop_corner_pieces(win);
				ctx->count = 0;
				return;
			}
			win->corner_pieces[i].buffer = piece;
			win->corner_pieces[i].win = win;
			win->corner_pieces[i].destroy.notify = corner_piece_destroyed;
			wl_signal_add(&piece->node.events.destroy, &win->corner_pieces[i].destroy);
			node_descriptor_create(&piece->node, LAB_NODE_DESC_VIEW, win->view);
			piece->point_accepts_input = i + 1 < count ? frame_piece_accepts_input : corner_piece_accepts_input;
			if (i + 1 == count) {
				wex_surface_piece_set_invisible(piece);
			}
		}
	}
	bool root_was_shown = wex_surface_hide_root(ctx->root, win->view->content_tree);
	wlr_scene_node_set_position(&win->corner_tree->node, -ctx->geometry.x, -ctx->geometry.y);
	for (size_t i = 0; i < count; i++) {
		win->corner_pieces[i].box = slices[i];
		if (win->corner_pieces[i].buffer) {
			wex_surface_piece_set_crop(win->corner_pieces[i].buffer, slices[i]);
		}
	}
#if HAVE_SCENEFX
	if (scenefx) {
		if (win->corner_pieces[0].buffer) {
			wlr_scene_buffer_set_corner_radius(win->corner_pieces[0].buffer, ctx->inner_radius, CORNER_LOCATION_ALL);
		}
		/* what is drawn into the window by others and fills it: only a frame of the window's own has that */
		apply_scenefx_corner_radius_tree(&win->view->content_tree->node, ctx->radius, ctx->width, ctx->height);
	}
#endif
	if (win->corner_pieces[count - 1].buffer) {
		wex_surface_voter_attach(&win->corner_voter, win->view->server->scene,
			win->corner_pieces[count - 1].buffer, ctx->surface);
		if (root_was_shown) {
			wex_surface_voter_assert(&win->corner_voter);
		}
	}
}

/* The mouse can move a window several times in one frame of the output: it is only marked here, and what depends on its place
 * is done once, by wex_window_manager_before_frame(). */
void
wex_window_view_moved(struct view *view)
{
	struct wex_window *win = view->wex_window;
	double scale = view->output && view->output->wlr_output ? view->output->wlr_output->scale : 1;

	/* with whole numbers every place is alike */
	if (win && win->num_corner_pieces && scale != round(scale)) {
		win->moved = win->manager->moved = true;
	}
}

void
wex_window_manager_before_frame(struct wex_window_manager *manager)
{
	struct wex_window *win;

	if (!manager || !manager->moved) {
		return;
	}
	manager->moved = false;
	wl_list_for_each(win, &manager->windows, link) {
		if (win->moved) {
			wex_window_update_effects(win);
		}
	}
}

/* 1. Corner radius clipping */
static void
effects_corners(struct wex_window *win, struct effects_ctx *ctx)
{
	if (ctx->has_frame && ctx->radius > 0 && !win->scene && ctx->has_buffer && ctx->root) {
		effects_frame(win, ctx);
		return;
	}
	if (win->corner_frame) {
		drop_corner_pieces(win);
		win->effects_valid = false;
	}

	/* a frame without round corners, and one that is maximized: the bands around it are transparent */
	int radius = win->frame_flags ? 0 : win->corner_radius;
	struct wlr_surface *surface = ctx->surface;
	struct wlr_scene_buffer *root = ctx->root;
	int width = ctx->width, height = ctx->height;
	bool has_buffer = ctx->has_buffer;
	struct wlr_box geometry = ctx->geometry;
	struct wlr_box *slices = ctx->slices;
	size_t count = 0;
#if HAVE_SCENEFX
	bool scenefx_active = ctx->scenefx_active;
#endif

#if HAVE_SCENEFX
	if (scenefx_active) {
		if (win->corner_pieces || win->corner_tree) {
			drop_corner_pieces(win);
		}
		int r = (win->scene || !has_buffer) ? 0 : radius;
		if (root) {
			show_root(win, root);
			wlr_scene_buffer_set_corner_radius(root, r,
				r > 0 ? CORNER_LOCATION_ALL : CORNER_LOCATION_NONE);
			if (!root->node.data) {
				node_descriptor_create(&root->node, LAB_NODE_DESC_VIEW, win->view);
			}
			root->point_accepts_input = r > 0 ? wex_window_point_accepts_input : NULL;
		}
		if (win->view->content_tree) {
			apply_scenefx_corner_radius_tree(&win->view->content_tree->node, r, width, height);
		}
		if (win->scene) {
			struct view *native = wex_scene_native(win->scene);
			if (native && native->surface && native->content_tree) {
				struct wlr_scene_buffer *native_root =
					wex_surface_find_buffer(&native->content_tree->node, native->surface);
				if (native_root) {
					struct wlr_box full = {0, 0, width, height};
					if (radius > 0 && has_buffer &&
					    wex_scene_matches(win->scene, &full)) {
						wlr_scene_buffer_set_corner_radius(native_root, radius, CORNER_LOCATION_ALL);
						native_root->point_accepts_input = wex_window_point_accepts_input;
					} else {
						wlr_scene_buffer_set_corner_radius(native_root, 0, CORNER_LOCATION_NONE);
						native_root->point_accepts_input = NULL;
					}
				}
			}
		}
	} else
#endif
	{
		if (radius == 0 || win->scene || !has_buffer) {
			drop_corner_pieces(win);
			if (root) {
				show_root(win, root);
			}
		} else if (root) {
			if (win->corner_frame) {
				drop_corner_pieces(win);
			}
			bool root_was_enabled = root->node.enabled;
			scene_node_set_enabled(&root->node, false);
			count = compute_corner_slices(width, height, radius, slices);

			if (!win->corner_tree || win->num_corner_pieces != count) {
				drop_corner_pieces(win);
				win->effects_valid = false;
				win->corner_tree = wlr_scene_tree_create(win->view->scene_tree);
				if (win->corner_tree) {
					wlr_scene_node_set_position(&win->corner_tree->node, -geometry.x, -geometry.y);

					win->corner_pieces = calloc(count, sizeof(*win->corner_pieces));
					if (win->corner_pieces) {
						win->num_corner_pieces = count;
						for (size_t i = 0; i < count; i++) {
							/* a plain buffer fed from the surface, not another scene surface of it: wlroots
							 * gives every scene surface a vote on the surface's output scale (BINT-27), and
							 * the piece keeps its own crop across commits */
							struct wlr_scene_buffer *piece =
								wex_surface_piece_create(win->corner_tree, surface);
							if (!piece) {
								break;
							}
							win->corner_pieces[i].buffer = piece;
							win->corner_pieces[i].win = win;
							win->corner_pieces[i].destroy.notify = corner_piece_destroyed;
							wl_signal_add(&piece->node.events.destroy,
								&win->corner_pieces[i].destroy);
							node_descriptor_create(&piece->node, LAB_NODE_DESC_VIEW, win->view);
							piece->point_accepts_input = corner_piece_accepts_input;
						}
					}
				}
			}

			if (win->corner_pieces) {
				size_t best = 0;
				for (size_t i = 0; i < count; i++) {
					win->corner_pieces[i].box = slices[i];
					if (win->corner_pieces[i].buffer) {
						wex_surface_piece_set_crop(win->corner_pieces[i].buffer, slices[i]);
					}
					if ((int64_t)slices[i].width * slices[i].height > (int64_t)slices[best].width * slices[best].height) {
						best = i;
					}
				}
				wlr_log(WLR_DEBUG, "wex-window: %zu corner pieces, the voter is piece %zu", count, best);
				/* The window's own scene surface is disabled while it has corner pieces, and wlroots takes a disabled
				 * node for one on no output: the piece that covers most of the window speaks for the surface on
				 * outputs and scale, and says so again when the root has just been disabled (BINT-27) */
				if (win->corner_pieces[best].buffer) {
					wex_surface_voter_attach(&win->corner_voter, win->view->server->scene,
						win->corner_pieces[best].buffer, surface);
					if (root_was_enabled) {
						wex_surface_voter_assert(&win->corner_voter);
					}
				}
			}
		}
	}

	ctx->count = count;
}

/* 2. Backdrop */
static void
effects_backdrop(struct wex_window *win, struct effects_ctx *ctx, bool want_backdrop)
{
	struct wlr_box geometry = ctx->geometry, area = ctx->inner;
	struct wlr_box *slices = ctx->slices;
	size_t count = ctx->count;
	struct wlr_box region = { win->effects_left, win->effects_top,
		win->effects_right - win->effects_left, win->effects_bottom - win->effects_top };
	bool has_region = win->effects_flags & WEX_WINDOW_MANAGER_V1_EFFECT_FLAGS_REGION;

	if (has_region && win->frame_flags) {
		/* not in the bands around the frame; and all of the frame has its corners */
		struct wlr_box clipped;
		if (!wlr_box_intersection(&clipped, &region, &area)) {
			clipped = (struct wlr_box){0};
		}
		region = clipped;
		has_region = !wlr_box_equal(&region, &area);
	}
#if HAVE_SCENEFX
	struct server *server = ctx->server;
	bool scenefx_active = ctx->scenefx_active;
	bool blur_enabled = ctx->blur_enabled;
#endif

	scene_tree_destroy_and_null(&win->backdrop_tree);

#if HAVE_SCENEFX
	if (blur_enabled && server->scene) {
		/* SceneFX stores one blur_data in the scene, not in each blur node.
		 * Keep the shared parameters at the Acrylic quality level; changing
		 * this per window would make the last committing window affect every
		 * other window. Mica is separated below by sampling from desktop_tree. */
		/* The blur is the backdrop blurred and nothing else, as the X11 composer draws it: SceneFX's own post effects
		 * (brightness 0.85, saturation 1.25, noise 0.03 before) dimmed every blurred surface, a Glass window over a white
		 * wall read 215, not 255 (B151), and the material blend is fitted to the plain blurred backdrop. With every
		 * effect neutral SceneFX skips its effects pass. */
		wlr_scene_set_blur_data(server->scene, (struct blur_data) {
			.num_passes = 4,
			.radius = 12,
			.noise = 0.0f,
			.brightness = 1.0f,
			.contrast = 1.0f,
			.saturation = 1.0f,
		});
	}
#endif

	if (want_backdrop) {
#if HAVE_SCENEFX
		if (blur_enabled && win->effects_backdrop == WEX_WINDOW_MANAGER_V1_BACKDROP_MICA) {
			/* Mica rects use the optimized blur: SceneFX draws the cached blur
			 * of everything below this node, so it sits on top of desktop_tree
			 * (wallpaper and desktop windows) and under every other view.
			 * ponytail: refreshed when a Mica window updates, not on every
			 * desktop-layer commit. */
			struct wlr_box layout;
			wlr_output_layout_get_box(server->output_layout, NULL, &layout);
			if (!server->mica_blur) {
				server->mica_blur = wlr_scene_optimized_blur_create(server->desktop_tree,
					layout.width, layout.height);
				/* SceneFX creates the node clean: without this the cache is never drawn until the next wallpaper
				 * commit or resize, and Mica falls back to a live blur of every window below it */
				if (server->mica_blur) {
					wlr_scene_optimized_blur_mark_dirty(server->mica_blur);
				}
			} else {
				wlr_scene_optimized_blur_set_size(server->mica_blur, layout.width, layout.height);
			}
			if (server->mica_blur) {
				wlr_scene_node_set_position(&server->mica_blur->node, layout.x, layout.y);
				wlr_scene_node_raise_to_top(&server->mica_blur->node);
			}
		}
#endif
		win->backdrop_tree = wlr_scene_tree_create(win->view->scene_tree);
		if (win->backdrop_tree) {
			wlr_scene_node_set_position(&win->backdrop_tree->node, -geometry.x, -geometry.y);

			float bcolor[4];
			compute_backdrop_color(win->effects_backdrop, win->effects_flags,
				win->effects_tint, bcolor);

			if (has_region) {
				if (region.width > 0 && region.height > 0) {
					struct wlr_scene_rect *rect = wlr_scene_rect_create(
						win->backdrop_tree, region.width, region.height, bcolor);
					if (rect) {
						wlr_scene_node_set_position(&rect->node, region.x, region.y);
#if HAVE_SCENEFX
						if (blur_enabled) {
							wlr_scene_rect_set_backdrop_blur(rect, true);
							if (win->effects_backdrop == WEX_WINDOW_MANAGER_V1_BACKDROP_MICA) {
								wlr_scene_rect_set_backdrop_blur_optimized(rect, true);
							}
							apply_backdrop_material(win, rect);
						}
#endif
					}
				}
#if HAVE_SCENEFX
			} else if (scenefx_active && ctx->inner_radius > 0) {
				struct wlr_scene_rect *rect = wlr_scene_rect_create(
					win->backdrop_tree, area.width, area.height, bcolor);
				if (rect) {
					wlr_scene_node_set_position(&rect->node, area.x, area.y);
					wlr_scene_rect_set_corner_radius(rect, ctx->inner_radius, CORNER_LOCATION_ALL);
					if (blur_enabled) {
						wlr_scene_rect_set_backdrop_blur(rect, true);
						if (win->effects_backdrop == WEX_WINDOW_MANAGER_V1_BACKDROP_MICA) {
							wlr_scene_rect_set_backdrop_blur_optimized(rect, true);
						}
						apply_backdrop_material(win, rect);
					}
				}
#endif
			} else if (count > 0) {
				for (size_t i = 0; i < count; i++) {
					if (wlr_box_empty(&slices[i])) {
						continue;
					}
					struct wlr_scene_rect *rect = wlr_scene_rect_create(
						win->backdrop_tree, slices[i].width, slices[i].height, bcolor);
					if (rect) {
						wlr_scene_node_set_position(&rect->node, slices[i].x, slices[i].y);
					}
				}
			} else {
				struct wlr_scene_rect *rect = wlr_scene_rect_create(
					win->backdrop_tree, area.width, area.height, bcolor);
				if (rect) {
					wlr_scene_node_set_position(&rect->node, area.x, area.y);
#if HAVE_SCENEFX
					if (blur_enabled) {
						wlr_scene_rect_set_backdrop_blur(rect, true);
						if (win->effects_backdrop == WEX_WINDOW_MANAGER_V1_BACKDROP_MICA) {
							wlr_scene_rect_set_backdrop_blur_optimized(rect, true);
						}
						apply_backdrop_material(win, rect);
					}
#endif
				}
			}
		}
	}
}

static bool
frame_is_active(struct wex_window *win)
{
	struct view *active = win->manager ? win->manager->server->active_view : NULL;
	return active && (active == win->view || wex_scene_group_root(active) == win->view);
}

/* 3. Shadow, and the border of a visible frame */
static void
effects_shadow(struct wex_window *win, struct effects_ctx *ctx)
{
	int width = ctx->width, height = ctx->height;
	bool has_buffer = ctx->has_buffer;
	struct wlr_box geometry = ctx->geometry;
#if HAVE_SCENEFX
	bool scenefx_active = ctx->scenefx_active;
#endif

	scene_tree_destroy_and_null(&win->shadow_tree);
	scene_tree_destroy_and_null(&win->border_tree);

	if (win->frame_flags) {
		if (!ctx->has_frame || !has_buffer) {
			return;
		}
		double scale = win->view->output ? win->view->output->wlr_output->scale : 1.0;
		int x = ctx->frame.x - geometry.x, y = ctx->frame.y - geometry.y;
		enum wex_shadow_kind kind = win->frame_flags & WEX_WINDOW_V1_FRAME_FLAGS_AERO ? WEX_SHADOW_AERO :
			!win->corner_radius ? WEX_SHADOW_SQUARE :
			win->corner_radius * scale < 4.5 ? WEX_SHADOW_SMALL :
			win->frame_flags & WEX_WINDOW_V1_FRAME_FLAGS_DARK ? WEX_SHADOW_DARK : WEX_SHADOW_ROUND;
		if (!frame_is_active(win) && kind != WEX_SHADOW_SMALL) {
			kind++;
		}
		if ((win->effects_flags & WEX_WINDOW_MANAGER_V1_EFFECT_FLAGS_SHADOW) &&
				(win->shadow_tree = wlr_scene_tree_create(win->view->scene_tree))) {
			wlr_scene_node_set_position(&win->shadow_tree->node, x, y);
			wex_shadow_create(win->shadow_tree, kind, &ctx->place);
		}
		if (ctx->border && ctx->count > 0 && !(win->frame_flags & WEX_WINDOW_V1_FRAME_FLAGS_NO_BORDER) &&
				(win->border_tree = wlr_scene_tree_create(win->view->scene_tree))) {
			/* #757575 at 40 %, as uxtheme draws it into other frames, or as DWMWA_BORDER_COLOR has it */
			uint32_t color = win->frame_flags & WEX_WINDOW_V1_FRAME_FLAGS_BORDER_COLOR ?
				0xff000000 | win->frame_color : 0x66757575;
			/* what a gap between border and content shows; a title of another colour has a wrong pixel or two */
			struct wlr_box boxes[ARRAY_SIZE(ctx->slices)];
			struct wex_border_content content = { boxes, ctx->count,
				win->frame_flags & WEX_WINDOW_V1_FRAME_FLAGS_DARK ? 0xff202020 : 0xffffffff };
			for (size_t i = 0; i < ctx->count; i++) {
				boxes[i] = ctx->slices[i];
				boxes[i].x -= ctx->frame.x;
				boxes[i].y -= ctx->frame.y;
			}
			bool gaps = ctx->scale != round(ctx->scale) && !win->effects_backdrop;
#if HAVE_SCENEFX
			gaps = gaps && !ctx->scenefx_active;
#endif
			wlr_scene_node_set_position(&win->border_tree->node, x, y);
			wex_border_create(win->border_tree, color, &ctx->place, ctx->radius * ctx->scale, ctx->corner,
				win->frame_flags & WEX_WINDOW_V1_FRAME_FLAGS_OWN, gaps ? &content : NULL);
		}
		return;
	}

	if ((win->effects_flags & WEX_WINDOW_MANAGER_V1_EFFECT_FLAGS_SHADOW) && has_buffer) {
		win->shadow_tree = wlr_scene_tree_create(win->view->scene_tree);
		if (win->shadow_tree) {
			wlr_scene_node_set_position(&win->shadow_tree->node, -geometry.x, -geometry.y);

#if HAVE_SCENEFX
			if (scenefx_active) {
				float blur_sigma;
				float shadow_color[4] = { 0.f, 0.f, 0.f, 0.f };
				if (win->effects_backdrop == WEX_WINDOW_MANAGER_V1_BACKDROP_BLUR) {
					/* Aero: ~8-10 px blur */
					blur_sigma = 8.0f;
					shadow_color[3] = 0.35f;
				} else {
					/* Windows 10/11: soft ~20-30 px blur shadow with low opacity */
					blur_sigma = 24.0f;
					shadow_color[3] = 0.22f;
				}
				int pad = (int)blur_sigma;
				int sw = width + 2 * pad;
				int sh = height + 2 * pad;
				struct wlr_scene_shadow *shadow = wlr_scene_shadow_create(
					win->shadow_tree, sw, sh, win->corner_radius, blur_sigma, shadow_color);
				if (shadow) {
					wlr_scene_node_set_position(&shadow->node, -pad, -pad + 2);
					struct clipped_region clip = {
						.area = (struct wlr_box){ pad, pad - 2, width, height },
						.corner_radius = win->corner_radius,
						.corners = win->corner_radius > 0 ? CORNER_LOCATION_ALL : CORNER_LOCATION_NONE,
					};
					wlr_scene_shadow_set_clipped_region(shadow, clip);
				}
			} else
#endif
			{
				static const int shadow_spreads[6] = { 2, 4, 6, 8, 10, 12 };
				float shadow_color[4] = { 0.f, 0.f, 0.f, 0.025f };

				for (int i = 0; i < 6; i++) {
					int s = shadow_spreads[i];
					shadow_layer_outside(win->shadow_tree, shadow_color, -s, -s + 2,
						width + 2 * s, height + 2 * s, width, height);
				}
			}
		}
	}

	/* 3b. The shadow of a CS_DROPSHADOW class, right of and below the window */
	if ((win->effects_flags & WEX_WINDOW_MANAGER_V1_EFFECT_FLAGS_CLASS_SHADOW) && has_buffer) {
		if (!win->shadow_tree) {
			win->shadow_tree = wlr_scene_tree_create(win->view->scene_tree);
			if (win->shadow_tree) {
				wlr_scene_node_set_position(&win->shadow_tree->node, -geometry.x, -geometry.y);
			}
		}
		if (win->shadow_tree) {
			struct wex_frame_place place = { .width = width, .height = height, .scale = ctx->scale };
			wex_shadow_create(win->shadow_tree, WEX_SHADOW_CLASS, &place);
		}
	}
}

/* The visible frame (set_frame) in the window: the smallest box of logical pixels around it, and its place in that */
static void
effects_place(struct wex_window *win, struct effects_ctx *ctx)
{
	struct view *view = win->view;
	const int length[2] = { ctx->width, ctx->height };
	int from[2] = {0}, to[2] = { ctx->width, ctx->height }, off[4] = {0};
	struct wlr_box area = {0};
	struct wlr_fbox source;

	ctx->scale = 1;
	if (view->output && view->output->wlr_output) {
		wlr_output_layout_get_box(view->server->output_layout, view->output->wlr_output, &area);
		ctx->scale = view->output->wlr_output->scale;
	}
	ctx->origin_x = view->current.x - ctx->geometry.x - area.x;
	ctx->origin_y = view->current.y - ctx->geometry.y - area.y;
	if (win->frame_flags) {
		bool fits = ctx->has_buffer && wex_surface_fits_scale(ctx->surface, ctx->scale, &source);

		for (int d = 0; d < 2; d++) {
			int origin = d ? ctx->origin_y : ctx->origin_x;
			double first = win->frame_insets[d], last = win->frame_insets[d + 2];

			from[d] = fits ? ceil(first) : round(first);
			to[d] = length[d] - (fits ? ceil(last) : round(last));
			if (!fits) {
				continue;
			}
			int begin = round(first * ctx->scale), end = (d ? source.height : source.width) - round(last * ctx->scale);
			while (from[d] > 0 && wex_surface_pixels(ctx->scale, origin, from[d]) > begin) from[d]--;
			while (to[d] < length[d] && wex_surface_pixels(ctx->scale, origin, to[d]) < end) to[d]++;
			off[d] = MAX(begin - wex_surface_pixels(ctx->scale, origin, from[d]), 0);
			off[d + 2] = MAX(wex_surface_pixels(ctx->scale, origin, to[d]) - end, 0);
		}
	}
	if (to[0] <= from[0] || to[1] <= from[1]) {
		from[0] = from[1] = 0;
		to[0] = length[0];
		to[1] = length[1];
		memset(off, 0, sizeof(off));
	}
	ctx->frame = (struct wlr_box){ from[0], from[1], to[0] - from[0], to[1] - from[1] };
	ctx->place = (struct wex_frame_place){
		.width = ctx->frame.width, .height = ctx->frame.height, .scale = ctx->scale,
		.origin_x = ctx->origin_x + ctx->frame.x, .origin_y = ctx->origin_y + ctx->frame.y,
	};
	memcpy(ctx->place.off, off, sizeof(off));
}

/* The content within the frame's border of one pixel. Where no logical pixel begins just there it begins with the border:
 * better that than a gap at the corners. Its own corners are rounder then, so that nothing is seen outside of the border's. */
static void
effects_inner(struct effects_ctx *ctx)
{
	const struct wex_frame_place *place = &ctx->place;
	const int length[2] = { place->width, place->height }, origin[2] = { place->origin_x, place->origin_y };
	int from[2], to[2], beyond = 0, deepest = 0;

	for (int d = 0; d < 2; d++) {
		int begin = place->off[d] + 1, end = wex_surface_pixels(ctx->scale, origin[d], length[d]) - place->off[d + 2] - 1;

		for (from[d] = 0; wex_surface_pixels(ctx->scale, origin[d], from[d] + 1) <= begin; from[d]++) {
		}
		for (to[d] = length[d]; wex_surface_pixels(ctx->scale, origin[d], to[d] - 1) >= end; to[d]--) {
		}
		beyond = MAX(beyond, begin - wex_surface_pixels(ctx->scale, origin[d], from[d]));
		beyond = MAX(beyond, wex_surface_pixels(ctx->scale, origin[d], to[d]) - end);
		deepest = MAX(deepest, MAX(place->off[d], place->off[d + 2]));
	}
	ctx->inner = (struct wlr_box){ ctx->frame.x + from[0], ctx->frame.y + from[1], to[0] - from[0], to[1] - from[1] };
	double radius = ctx->radius * ctx->scale - 1;
	ctx->inner_radius = beyond ? ceil((radius + 1.7 * beyond) / ctx->scale) : round(radius / ctx->scale);
	ctx->corner = ceil(ctx->radius + deepest / ctx->scale);
}

void
wex_window_update_effects(struct wex_window *win)
{
	if (!win) {
		return;
	}
	win->moved = false;
	if (!win->view || !win->view->surface) {
		drop_corner_pieces(win);
		drop_effects(win);
		return;
	}

	struct wlr_surface *surface = win->view->surface;
	struct wlr_scene_buffer *root = wex_surface_find_buffer(&win->view->content_tree->node, surface);

	int width = surface->current.width;
	int height = surface->current.height;
	bool has_buffer = (surface->buffer && width > 0 && height > 0);

	struct wlr_box geometry = {0};
	struct wlr_xdg_surface *xdg = xdg_surface_from_view(win->view);
	if (xdg) {
		wlr_xdg_surface_get_geometry(xdg, &geometry);
	}

#if HAVE_SCENEFX
	struct server *server = win->manager ? win->manager->server : (win->view ? win->view->server : NULL);
	bool scenefx_active = (server && server->fx_renderer);
	bool is_blur_kind = (win->effects_backdrop == WEX_WINDOW_MANAGER_V1_BACKDROP_BLUR ||
	                     win->effects_backdrop == WEX_WINDOW_MANAGER_V1_BACKDROP_ACRYLIC ||
	                     win->effects_backdrop == WEX_WINDOW_MANAGER_V1_BACKDROP_MICA);
	bool blur_enabled = (scenefx_active && is_blur_kind);
#endif

	struct effects_ctx ctx = {
		.surface = surface, .root = root, .width = width, .height = height, .has_buffer = has_buffer,
		.geometry = geometry,
#if HAVE_SCENEFX
		.server = server, .scenefx_active = scenefx_active, .blur_enabled = blur_enabled,
#endif
	};
	effects_place(win, &ctx);
	ctx.has_frame = win->frame_flags && !(win->frame_flags & WEX_WINDOW_V1_FRAME_FLAGS_FULL);
	ctx.radius = win->frame_flags && !ctx.has_frame ? 0 : (int)win->corner_radius;
	if (ctx.has_frame) {
		if (ctx.radius * 2 > ctx.frame.width) ctx.radius = ctx.frame.width / 2;
		if (ctx.radius * 2 > ctx.frame.height) ctx.radius = ctx.frame.height / 2;
	}
	/* small corners, square ones and Aero's have it in the window's picture; without one the title goes on to the edge */
	ctx.border = ctx.has_frame && ctx.radius > 0 && !(win->frame_flags & WEX_WINDOW_V1_FRAME_FLAGS_AERO) &&
		win->corner_radius * (win->view->output ? win->view->output->wlr_output->scale : 1.0f) >= 4.5f &&
		(win->frame_flags & WEX_WINDOW_V1_FRAME_FLAGS_OWN || !(win->frame_flags & WEX_WINDOW_V1_FRAME_FLAGS_NO_BORDER));
	ctx.inner = ctx.frame;
	ctx.inner_radius = ctx.corner = ctx.radius;
	if (ctx.border) {
		effects_inner(&ctx);
	}
	effects_corners(win, &ctx);
	for (size_t i = 0; i < win->num_corner_pieces; i++) {
		if (win->corner_pieces[i].buffer) {
			wex_surface_piece_set_grid(win->corner_pieces[i].buffer, ctx.scale, ctx.origin_x, ctx.origin_y);
		}
	}
	size_t count = ctx.count;

	struct wex_effects_key key;
	memset(&key, 0, sizeof(key));
	key.backdrop = win->effects_backdrop;
	key.flags = win->effects_flags;
	key.tint = win->effects_tint;
	key.blend = win->effects_blend;
	key.left = win->effects_left;
	key.top = win->effects_top;
	key.right = win->effects_right;
	key.bottom = win->effects_bottom;
	key.corner_radius = win->corner_radius;
	key.width = width;
	key.height = height;
	key.geom_x = geometry.x;
	key.geom_y = geometry.y;
	key.frame_flags = win->frame_flags;
	key.frame_color = win->frame_color;
	key.frame = ctx.frame;
	memcpy(key.frame_off, ctx.place.off, sizeof(key.frame_off));
	key.phase_x = fmod(ctx.origin_x * ctx.scale, 1);
	key.phase_y = fmod(ctx.origin_y * ctx.scale, 1);
	key.active = win->frame_flags && frame_is_active(win);
	key.corner_slice_count = (uint32_t)count;
	key.buffer_scale = surface->current.scale;
	key.output_scale = (win->view->output && win->view->output->wlr_output)
		? win->view->output->wlr_output->scale : 0.0f;
	key.has_buffer = has_buffer;
	key.mapped = win->view->mapped;
#if HAVE_SCENEFX
	key.scenefx_active = scenefx_active;
	if (blur_enabled && win->effects_backdrop == WEX_WINDOW_MANAGER_V1_BACKDROP_MICA && has_buffer) {
		struct wlr_box layout = {0};
		if (server->output_layout) {
			wlr_output_layout_get_box(server->output_layout, NULL, &layout);
		}
		key.mica_x = layout.x;
		key.mica_y = layout.y;
		key.mica_width = layout.width;
		key.mica_height = layout.height;
		key.has_mica_blur = (server->mica_blur != NULL);
	}
#endif

	bool want_backdrop = (win->effects_backdrop != WEX_WINDOW_MANAGER_V1_BACKDROP_NONE && has_buffer);
	bool want_shadow = ((win->effects_flags &
		(WEX_WINDOW_MANAGER_V1_EFFECT_FLAGS_SHADOW | WEX_WINDOW_MANAGER_V1_EFFECT_FLAGS_CLASS_SHADOW))
		&& has_buffer);
	if (win->frame_flags) {
		want_shadow = (win->effects_flags & WEX_WINDOW_MANAGER_V1_EFFECT_FLAGS_SHADOW) && ctx.has_frame && has_buffer;
	}
	bool key_matches = win->effects_valid && memcmp(&key, &win->effects_key, sizeof(key)) == 0;
	bool need_backdrop = !key_matches || ((win->backdrop_tree != NULL) != want_backdrop);
	bool need_shadow = !key_matches || ((win->shadow_tree != NULL) != want_shadow);

	if (!need_backdrop && !need_shadow) {
		return;
	}

	if (need_backdrop) {
		effects_backdrop(win, &ctx, want_backdrop);
	}

	if (need_shadow) {
		effects_shadow(win, &ctx);
	}

	window_restack_decorations(win);

	mica_blur_release_if_unused(win->manager);
#if HAVE_SCENEFX
	if (blur_enabled && win->effects_backdrop == WEX_WINDOW_MANAGER_V1_BACKDROP_MICA && has_buffer) {
		key.has_mica_blur = (server->mica_blur != NULL);
	}
#endif
	memcpy(&win->effects_key, &key, sizeof(key));
	win->effects_valid = ((!want_backdrop || win->backdrop_tree != NULL) &&
		(!want_shadow || win->shadow_tree != NULL));
	if (win->view->output) {
		wlr_output_schedule_frame(win->view->output->wlr_output);
	}
}

static void
handle_window_surface_commit(struct wl_listener *listener, void *data)
{
	struct wex_window *win = wl_container_of(listener, win, surface_commit);
	adopt_retry(win);   /* the native may have answered before the frame reached its new size (BINT-3) */
	wex_window_update_effects(win);
	if (win->view && win->view->scene_tree) {
		wex_window_manager_apply_surface_effects_tree(
			win->manager, &win->view->scene_tree->node);
	}
#if HAVE_SCENEFX
	/* New wallpaper or desktop pixels: Mica's cached blur samples them. */
	struct server *server = win->manager->server;
	if (server->mica_blur && win->view &&
	    win->view->scene_tree->node.parent == server->desktop_tree) {
		wlr_scene_optimized_blur_mark_dirty(server->mica_blur);
	}
#endif
}

static void
handle_wex_window_set_corner_radius(struct wl_client *client,
		struct wl_resource *resource, uint32_t radius)
{
	struct wex_window *win = wl_resource_get_user_data(resource);
	if (!win) {
		return;
	}
	if (!wex_client_is_privileged(client, win->manager->server)) {
		wl_resource_post_error(resource, 0, "permission denied");
		return;
	}
	if (!win->view || !win->view->surface || wl_resource_get_client(win->view->surface->resource) != client) {
		wl_resource_post_error(resource, 0, "permission denied: not surface owner");
		return;
	}
	if (radius > 32) {
		radius = 32;
	}
	win->corner_radius = radius;
	win->effects_valid = false;
	wex_window_update_effects(win);
}

static void
handle_wex_window_set_frame(struct wl_client *client, struct wl_resource *resource, uint32_t flags, uint32_t color,
		wl_fixed_t left, wl_fixed_t top, wl_fixed_t right, wl_fixed_t bottom)
{
	const wl_fixed_t insets[4] = { left, top, right, bottom };
	struct wex_window *win = wl_resource_get_user_data(resource);
	if (!win) {
		return;
	}
	if (!wex_client_is_privileged(client, win->manager->server)) {
		wl_resource_post_error(resource, 0, "permission denied");
		return;
	}
	if (!win->view || !win->view->surface || wl_resource_get_client(win->view->surface->resource) != client) {
		wl_resource_post_error(resource, 0, "permission denied: not surface owner");
		return;
	}
	if (!(flags & WEX_WINDOW_V1_FRAME_FLAGS_VISIBLE)) {
		flags = 0;
	}
	for (int i = 0; i < 4; i++) {
		if (insets[i] < 0 || insets[i] > wl_fixed_from_int(1000)) {
			return;
		}
	}
	win->frame_flags = flags;
	win->frame_color = color & 0xffffff;
	for (int i = 0; i < 4; i++) {
		win->frame_insets[i] = wl_fixed_to_double(insets[i]);
	}
	win->effects_valid = false;
	wex_window_update_effects(win);
}

void
wex_window_active_changed(struct view *old_view, struct view *new_view)
{
	struct view *views[2] = { old_view, new_view };

	if (old_view == new_view) {
		return;
	}
	for (int i = 0; i < 2; i++) {
		struct view *root = views[i] ? wex_scene_group_root(views[i]) : NULL;
		if (root && root->wex_window && root->wex_window->frame_flags) {
			wex_window_update_effects(root->wex_window);
		}
	}
}

static void
handle_manager_set_effects(struct wl_client *client,
		struct wl_resource *resource,
		const char *handle,
		uint32_t corner_radius,
		uint32_t backdrop,
		uint32_t flags,
		uint32_t tint,
		int32_t left,
		int32_t top,
		int32_t right,
		int32_t bottom)
{
	struct wex_window_manager *manager = wl_resource_get_user_data(resource);
	if (!wex_client_is_privileged(client, manager->server)) {
		wl_resource_post_error(resource, 0, "permission denied");
		return;
	}
	struct wex_window *win = find_window_handle(manager, handle);
	if (!win || is_foreign_prompt(win, client)) {
		return;
	}

	win->effects_backdrop = backdrop;
	win->effects_flags = flags;
	win->effects_tint = tint;
	win->effects_blend = 0;   /* set_effects replaces everything, the material comes after it */
	win->effects_left = left;
	win->effects_top = top;
	win->effects_right = right;
	win->effects_bottom = bottom;

	if (flags & WEX_WINDOW_MANAGER_V1_EFFECT_FLAGS_REGION) {
		int64_t rw = (int64_t)right - left;
		int64_t rh = (int64_t)bottom - top;
		if (rw <= 0 || rh <= 0 || rw > INT32_MAX || rh > INT32_MAX ||
		    rw > (1 << 20) || rh > (1 << 20)) {
			/* invalid region: ignore it, fall back to full-window backdrop */
			win->effects_flags &= ~WEX_WINDOW_MANAGER_V1_EFFECT_FLAGS_REGION;
		}
	}

	if (corner_radius > 32) {
		corner_radius = 32;
	}
	win->corner_radius = corner_radius;

	win->effects_valid = false;
	wex_window_update_effects(win);
}

/* The luminosity and colour blend of a mica or acrylic backdrop (v16): see the protocol's description. Values above 255
 * are clamped. A window without a mica or acrylic backdrop keeps the values but draws nothing different. */
static void
handle_manager_set_material(struct wl_client *client,
		struct wl_resource *resource,
		const char *handle,
		uint32_t lum_y,
		uint32_t lum_opacity,
		uint32_t tint_alpha)
{
	struct wex_window_manager *manager = wl_resource_get_user_data(resource);
	if (!wex_client_is_privileged(client, manager->server)) {
		wl_resource_post_error(resource, 0, "permission denied");
		return;
	}
	struct wex_window *win = find_window_handle(manager, handle);
	if (!win || is_foreign_prompt(win, client)) {
		return;
	}
	if (lum_y > 255) lum_y = 255;
	if (lum_opacity > 255) lum_opacity = 255;
	if (tint_alpha > 255) tint_alpha = 255;
	win->effects_blend = 0x80000000u | lum_y | lum_opacity << 8 | tint_alpha << 16;
	win->effects_valid = false;
	wex_window_update_effects(win);
}

struct wex_manager_bound {
	struct wl_list link; /* manager->manager_resources */
	struct wl_resource *resource;
	struct wex_window_manager *manager;
	struct wl_listener destroy;
	bool frame_events;   /* set_frame_events(1): a binding at 19 or later receives the frame event */
};

/* Before any native has a foreign window object (a request made before the first map): is an observer bound that could
 * take a state hand-over? */
bool
wex_foreign_observer_can_request_state(struct server *server)
{
	struct wex_window_manager *manager = server->wex_window_manager;
	if (!manager) {
		return false;
	}
	struct wex_manager_bound *bound;
	wl_list_for_each(bound, &manager->manager_resources, link) {
		if (wl_resource_get_version(bound->resource) >= 20) {
			return true;
		}
	}
	return false;
}

/* The frame event goes to every binding at 14 to 18 and, from 19 (D6 follow-up 1), only to one that asked for it: the
 * driver binds 19 for configure_foreign_frame and must not wake up on every frame. */
static bool
bound_wants_frames(struct wex_manager_bound *bound)
{
	uint32_t version = wl_resource_get_version(bound->resource);
	return version >= 14 && (version < 19 || bound->frame_events);
}

static void
handle_manager_set_frame_events(struct wl_client *client, struct wl_resource *resource, uint32_t enabled)
{
	struct wex_window_manager *manager = wl_resource_get_user_data(resource);
	struct wex_manager_bound *bound;
	if (!manager) return;
	wl_list_for_each(bound, &manager->manager_resources, link) {
		if (bound->resource == resource) {
			bound->frame_events = enabled != 0;
			return;
		}
	}
}

struct wex_thumbnail_record {
	char dest[32];
	char src[32];
	uint32_t flags;
	uint32_t opacity;
	int32_t dest_rect[4];
	int32_t source_rect[4];
};

struct wex_thumb_mirror {
	struct wl_list link; /* entry->mirrors */
	struct wlr_surface *surface;
	struct wlr_scene_buffer *buffer; /* a piece (wex_surface_piece_create): no scale vote (BINT-27) */
	struct wl_listener node_destroy;
	bool seen;
};

struct wex_thumbnail_entry {
	struct wl_list link; /* manager->thumbnails */
	struct wex_window_manager *manager;
	struct wex_window *dest_win;
	struct wex_window *src_win;
	struct wl_list mirrors; /* struct wex_thumb_mirror.link */
	struct wl_listener dest_commit;
	struct wl_listener src_commit;

	uint32_t flags;
	uint32_t opacity;
	int32_t dest_rect[4];
	int32_t src_rect[4];
};

static bool
thumbnail_point_accepts_input(struct wlr_scene_buffer *buffer, double *sx, double *sy)
{
	(void)buffer;
	(void)sx;
	(void)sy;
	return false;
}

/* Recurse depth-first in child order (bottom-to-top = paint order) and append
 * every scene surface. The enabled flag is ignored so that a minimized or
 * corner-clipped source is still mirrored; the corner and thumbnail trees are
 * skipped. A hosted native's scene tree is a child of the frame's scene tree
 * (see wex_scene_create), so it is covered by this walk. */
static void
thumbnail_collect(struct wlr_scene_node *node, struct wex_window *src_win, struct wl_array *out)
{
	if (node->type == WLR_SCENE_NODE_BUFFER) {
		struct wlr_scene_buffer *buffer = wlr_scene_buffer_from_node(node);
		struct wlr_scene_surface *scene_surface = wlr_scene_surface_try_from_buffer(buffer);
		if (scene_surface) {
			struct wlr_scene_surface **slot = wl_array_add(out, sizeof(*slot));
			if (slot) {
				*slot = scene_surface;
			}
		}
		return;
	}
	if (node->type != WLR_SCENE_NODE_TREE) {
		return;
	}
	struct wlr_scene_tree *tree = wlr_scene_tree_from_node(node);
	if (tree == src_win->corner_tree || tree == src_win->thumbnail_tree) {
		return;
	}
	struct wlr_scene_node *child;
	wl_list_for_each(child, &tree->children, link) {
		thumbnail_collect(child, src_win, out);
	}
}

/* Compute the buffer source box for a sub-rect (x, y, w, h) of an arbitrary
 * surface's logical area, accounting for the surface transform. */
static void
thumbnail_source_box(struct wlr_surface *surface, double x, double y, double w, double h,
		struct wlr_fbox *out)
{
	struct wlr_fbox source;
	wlr_surface_get_buffer_source_box(surface, &source);
	int bwidth = surface->current.buffer_width;
	int bheight = surface->current.buffer_height;
	wlr_fbox_transform(&source, &source, surface->current.transform, bwidth, bheight);
	wlr_output_transform_coords(surface->current.transform, &bwidth, &bheight);
	double sw = source.width, sh = source.height;
	source.x += x * sw / surface->current.width;
	source.y += y * sh / surface->current.height;
	source.width = w * sw / surface->current.width;
	source.height = h * sh / surface->current.height;
	wlr_fbox_transform(&source, &source, wlr_output_transform_invert(surface->current.transform),
		bwidth, bheight);
	*out = source;
}

static void
handle_mirror_node_destroy(struct wl_listener *listener, void *data)
{
	struct wex_thumb_mirror *mirror = wl_container_of(listener, mirror, node_destroy);
	wl_list_remove(&mirror->link);
	free(mirror);
}

static void
thumbnail_mirror_destroy(struct wex_thumb_mirror *mirror)
{
	if (!mirror) {
		return;
	}
	if (mirror->node_destroy.link.prev) {
		wl_list_remove(&mirror->node_destroy.link);
		wl_list_init(&mirror->node_destroy.link);
	}
	if (mirror->buffer) {
		wlr_scene_node_destroy(&mirror->buffer->node);
	}
	wl_list_remove(&mirror->link);
	free(mirror);
}

static struct wex_thumb_mirror *
thumbnail_mirror_get(struct wex_thumbnail_entry *entry, struct wlr_surface *surface)
{
	struct wex_thumb_mirror *mirror;
	wl_list_for_each(mirror, &entry->mirrors, link) {
		if (mirror->surface == surface) {
			return mirror;
		}
	}
	struct wlr_scene_buffer *piece =
		wex_surface_piece_create(entry->dest_win->thumbnail_tree, surface);
	if (!piece) {
		return NULL;
	}
	/* A mirror keeps the surface's corner clip; thumbnails always filter linearly. */
	struct wex_surface_effects *fx = find_surface_effects(surface);
	if (fx) {
		surface_effects_add_buffer(fx, piece, true);
	}
	wlr_scene_buffer_set_filter_mode(piece, WLR_SCALE_FILTER_BILINEAR);
	mirror = znew(*mirror);
	if (!mirror) {
		wlr_scene_node_destroy(&piece->node);
		return NULL;
	}
	mirror->surface = surface;
	mirror->buffer = piece;
	mirror->node_destroy.notify = handle_mirror_node_destroy;
	wl_signal_add(&piece->node.events.destroy, &mirror->node_destroy);
	wl_list_insert(&entry->mirrors, &mirror->link);
	return mirror;
}

static void
thumbnail_entry_disable_all(struct wex_thumbnail_entry *entry)
{
	struct wex_thumb_mirror *mirror;
	wl_list_for_each(mirror, &entry->mirrors, link) {
		if (mirror->buffer) {
			scene_node_set_enabled(&mirror->buffer->node, false);
		}
	}
}

struct thumbnail_piece_layout {
	bool visible;
	int x, y;
	int width, height;
	struct wlr_fbox src_box;
};

static void
thumbnail_layout(const struct wex_thumbnail_entry *entry,
		const struct wl_array *surfaces, int ox, int oy,
		struct thumbnail_piece_layout *layouts)
{
	struct wlr_surface *dest_surf = entry->dest_win->view->surface;
	struct wlr_surface *src_surf = entry->src_win->view->surface;

	int dw_total = dest_surf->current.width;
	int dh_total = dest_surf->current.height;
	int dest_w = entry->dest_rect[2] - entry->dest_rect[0];
	int dest_h = entry->dest_rect[3] - entry->dest_rect[1];

	int src_x = 0, src_y = 0;
	int src_w = src_surf->current.width;
	int src_h = src_surf->current.height;

	if (entry->flags & WEX_WINDOW_MANAGER_V1_THUMBNAIL_FLAGS_HAS_SOURCE) {
		src_x = entry->src_rect[0];
		src_y = entry->src_rect[1];
		src_w = entry->src_rect[2] - entry->src_rect[0];
		src_h = entry->src_rect[3] - entry->src_rect[1];
	}

	struct wlr_box S = { src_x, src_y, src_w, src_h };
	double sx = (double)dest_w / (double)src_w;
	double sy = (double)dest_h / (double)src_h;

	struct wlr_scene_surface **ss;
	size_t idx = 0;
	wl_array_for_each(ss, surfaces) {
		struct wlr_scene_surface *s = *ss;
		struct wlr_surface *W = s->surface;
		struct thumbnail_piece_layout *piece = &layouts[idx++];
		piece->visible = false;

		if (!wlr_surface_has_buffer(W) || W->current.width <= 0 || W->current.height <= 0) {
			continue;
		}

		int bx, by;
		wlr_scene_node_coords(&s->buffer->node, &bx, &by);
		struct wlr_box R = { bx - ox, by - oy, W->current.width, W->current.height };

		struct wlr_box inter;
		if (!wlr_box_intersection(&inter, &R, &S)) {
			continue;
		}

		double P_x = entry->dest_rect[0] + (inter.x - src_x) * sx;
		double P_y = entry->dest_rect[1] + (inter.y - src_y) * sy;
		double P_w = inter.width * sx;
		double P_h = inter.height * sy;

		double cl_left = P_x < 0 ? 0 : P_x;
		double cl_top = P_y < 0 ? 0 : P_y;
		double cl_right = P_x + P_w > dw_total ? dw_total : P_x + P_w;
		double cl_bottom = P_y + P_h > dh_total ? dh_total : P_y + P_h;
		double cl_w = cl_right - cl_left;
		double cl_h = cl_bottom - cl_top;
		if (cl_w <= 0 || cl_h <= 0) {
			continue;
		}

		int dest_size_w = (int)(cl_w + 0.5);
		if (dest_size_w < 1) dest_size_w = 1;
		int dest_size_h = (int)(cl_h + 0.5);
		if (dest_size_h < 1) dest_size_h = 1;
		int pos_x = (int)(cl_left + 0.5);
		int pos_y = (int)(cl_top + 0.5);

		double sub_x = src_x + (cl_left - entry->dest_rect[0]) / sx - R.x;
		double sub_y = src_y + (cl_top - entry->dest_rect[1]) / sy - R.y;
		double sub_w = cl_w / sx;
		double sub_h = cl_h / sy;

		thumbnail_source_box(W, sub_x, sub_y, sub_w, sub_h, &piece->src_box);
		piece->x = pos_x;
		piece->y = pos_y;
		piece->width = dest_size_w;
		piece->height = dest_size_h;
		piece->visible = true;
	}
}

static void
thumbnail_apply_piece(struct wex_thumb_mirror *mirror,
		const struct thumbnail_piece_layout *layout, float opacity)
{
	if (!mirror || !mirror->buffer) {
		return;
	}

	struct wlr_scene_buffer *sb = mirror->buffer;
	if (!layout->visible) {
		scene_node_set_enabled(&sb->node, false);
		return;
	}

	if (sb->dst_width != layout->width || sb->dst_height != layout->height) {
		wlr_scene_buffer_set_dest_size(sb, layout->width, layout->height);
	}
	if (sb->node.x != layout->x || sb->node.y != layout->y) {
		wlr_scene_node_set_position(&sb->node, layout->x, layout->y);
	}
	if (!wlr_fbox_equal(&sb->src_box, &layout->src_box)) {
		wlr_scene_buffer_set_source_box(sb, &layout->src_box);
	}
	if (sb->opacity != opacity) {
		wlr_scene_buffer_set_opacity(sb, opacity);
	}
	if (sb->filter_mode != WLR_SCALE_FILTER_BILINEAR) {
		wlr_scene_buffer_set_filter_mode(sb, WLR_SCALE_FILTER_BILINEAR);
	}
	sb->point_accepts_input = thumbnail_point_accepts_input;
	scene_node_set_enabled(&sb->node, true);
}

static void
thumbnail_prune_unseen(struct wex_thumbnail_entry *entry)
{
	struct wex_thumb_mirror *mirror, *tmp;
	wl_list_for_each_safe(mirror, tmp, &entry->mirrors, link) {
		if (!mirror->seen) {
			thumbnail_mirror_destroy(mirror);
		}
	}
}

static void
apply_thumbnail_geometry(struct wex_thumbnail_entry *entry)
{
	if (!entry || !entry->dest_win || !entry->dest_win->view ||
	    !entry->dest_win->view->surface || !entry->src_win || !entry->src_win->view ||
	    !entry->src_win->view->surface) {
		return;
	}

	struct wlr_surface *src_surf = entry->src_win->view->surface;

	if (!wlr_surface_has_buffer(src_surf) || src_surf->current.width <= 0 || src_surf->current.height <= 0) {
		thumbnail_entry_disable_all(entry);
		return;
	}

	int dest_w = entry->dest_rect[2] - entry->dest_rect[0];
	int dest_h = entry->dest_rect[3] - entry->dest_rect[1];
	if (dest_w <= 0 || dest_h <= 0) {
		thumbnail_entry_disable_all(entry);
		return;
	}

	int src_w = src_surf->current.width;
	int src_h = src_surf->current.height;
	if (entry->flags & WEX_WINDOW_MANAGER_V1_THUMBNAIL_FLAGS_HAS_SOURCE) {
		src_w = entry->src_rect[2] - entry->src_rect[0];
		src_h = entry->src_rect[3] - entry->src_rect[1];
	}
	if (src_w <= 0 || src_h <= 0) {
		thumbnail_entry_disable_all(entry);
		return;
	}

	struct wlr_scene_buffer *root_buffer =
		wex_surface_find_buffer(&entry->src_win->view->scene_tree->node, src_surf);
	if (!root_buffer) {
		thumbnail_entry_disable_all(entry);
		return;
	}
	int ox, oy;
	wlr_scene_node_coords(&root_buffer->node, &ox, &oy);

	struct wl_array surfaces;
	wl_array_init(&surfaces);
	thumbnail_collect(&entry->src_win->view->scene_tree->node, entry->src_win, &surfaces);

	struct wex_thumb_mirror *mirror;
	wl_list_for_each(mirror, &entry->mirrors, link) {
		mirror->seen = false;
	}

	size_t num_surfaces = surfaces.size / sizeof(struct wlr_scene_surface *);
	if (num_surfaces == 0) {
		thumbnail_entry_disable_all(entry);
		thumbnail_prune_unseen(entry);
		wl_array_release(&surfaces);
		return;
	}

	/*
	 * The source client decides how many subsurfaces it has, so the
	 * layouts go on the heap, not the stack.
	 */
	struct thumbnail_piece_layout *layouts = calloc(num_surfaces, sizeof(*layouts));
	if (!layouts) {
		thumbnail_entry_disable_all(entry);
		thumbnail_prune_unseen(entry);
		wl_array_release(&surfaces);
		return;
	}
	thumbnail_layout(entry, &surfaces, ox, oy, layouts);

	uint32_t op = entry->opacity > 255 ? 255 : entry->opacity;
	float opacity = (float)op / 255.0f;

	struct wlr_scene_surface **ss;
	struct wex_thumb_mirror *prev_mirror = NULL;
	size_t idx = 0;
	wl_array_for_each(ss, &surfaces) {
		struct wlr_scene_surface *s = *ss;
		const struct thumbnail_piece_layout *layout = &layouts[idx++];

		mirror = thumbnail_mirror_get(entry, s->surface);
		if (!mirror) {
			continue;
		}
		mirror->seen = true;

		/* Keep the mirrors in paint order (bottom-to-top). */
		if (prev_mirror) {
			wlr_scene_node_place_above(&mirror->buffer->node,
				&prev_mirror->buffer->node);
		}
		prev_mirror = mirror;

		thumbnail_apply_piece(mirror, layout, opacity);
	}

	free(layouts);
	thumbnail_prune_unseen(entry);
	wl_array_release(&surfaces);
}

static void
thumbnail_entry_destroy(struct wex_thumbnail_entry *entry)
{
	if (!entry) return;
	if (entry->dest_commit.link.prev) {
		wl_list_remove(&entry->dest_commit.link);
		wl_list_init(&entry->dest_commit.link);
	}
	if (entry->src_commit.link.prev) {
		wl_list_remove(&entry->src_commit.link);
		wl_list_init(&entry->src_commit.link);
	}
	struct wex_thumb_mirror *mirror, *mirror_tmp;
	wl_list_for_each_safe(mirror, mirror_tmp, &entry->mirrors, link) {
		thumbnail_mirror_destroy(mirror);
	}
	wl_list_remove(&entry->link);
	free(entry);
}

void
wex_window_drop_thumbnails(struct wex_window *win)
{
	if (!win || !win->manager) return;
	struct wex_thumbnail_entry *entry, *tmp;
	wl_list_for_each_safe(entry, tmp, &win->manager->thumbnails, link) {
		if (entry->dest_win == win || entry->src_win == win) {
			thumbnail_entry_destroy(entry);
		}
	}
	scene_tree_destroy_and_null(&win->thumbnail_tree);
}

static void
manager_clear_all_thumbnails(struct wex_window_manager *manager)
{
	struct wex_thumbnail_entry *entry, *tmp;
	wl_list_for_each_safe(entry, tmp, &manager->thumbnails, link) {
		thumbnail_entry_destroy(entry);
	}
	struct wex_window *win;
	wl_list_for_each(win, &manager->windows, link) {
		if (win->thumbnail_tree) {
			wlr_scene_node_destroy(&win->thumbnail_tree->node);
			win->thumbnail_tree = NULL;
		}
	}
}

static void
handle_thumbnail_src_commit(struct wl_listener *listener, void *data)
{
	struct wex_thumbnail_entry *entry = wl_container_of(listener, entry, src_commit);
	apply_thumbnail_geometry(entry);
}

static void
handle_thumbnail_dest_commit(struct wl_listener *listener, void *data)
{
	struct wex_thumbnail_entry *entry = wl_container_of(listener, entry, dest_commit);
	if (entry->dest_win && entry->dest_win->thumbnail_tree && entry->dest_win->view) {
		struct wlr_box geom = {0};
		struct wlr_xdg_surface *xdg = xdg_surface_from_view(entry->dest_win->view);
		if (xdg) wlr_xdg_surface_get_geometry(xdg, &geom);
		wlr_scene_node_set_position(&entry->dest_win->thumbnail_tree->node, -geom.x, -geom.y);
	}
	apply_thumbnail_geometry(entry);
}

static void
handle_manager_set_thumbnails(struct wl_client *client,
		struct wl_resource *resource,
		struct wl_array *records)
{
	struct wex_window_manager *manager = wl_resource_get_user_data(resource);
	if (!wex_client_is_privileged(client, manager->server)) {
		wl_resource_post_error(resource, 0, "permission denied");
		return;
	}
	manager->thumbnail_resource = resource;

	if (!records || records->size == 0) {
		manager_clear_all_thumbnails(manager);
		return;
	}

	if (records->size % sizeof(struct wex_thumbnail_record) != 0) {
		/* malformed array size => ignore whole request, no crash */
		return;
	}

	manager_clear_all_thumbnails(manager);

	size_t count = records->size / sizeof(struct wex_thumbnail_record);
	if (count > 80) count = 80;

	const struct wex_thumbnail_record *recs = (const struct wex_thumbnail_record *)records->data;

	for (size_t i = 0; i < count; i++) {
		const struct wex_thumbnail_record *rec = &recs[i];
		char d_handle[33], s_handle[33];
		memcpy(d_handle, rec->dest, 32);
		d_handle[32] = '\0';
		memcpy(s_handle, rec->src, 32);
		s_handle[32] = '\0';

		if (strcmp(d_handle, s_handle) == 0) continue;

		struct wex_window *dest_win = find_window_handle(manager, d_handle);
		struct wex_window *src_win = find_window_handle(manager, s_handle);
		if (!dest_win || !dest_win->view || !dest_win->view->surface ||
		    !src_win || !src_win->view || !src_win->view->surface) {
			continue;
		}
		/* no picture of the consent prompt, and none in it */
		if (wex_exclusive_is_holder_view(dest_win->view) ||
		    wex_exclusive_is_holder_view(src_win->view)) {
			continue;
		}

		int64_t dw = (int64_t)rec->dest_rect[2] - rec->dest_rect[0];
		int64_t dh = (int64_t)rec->dest_rect[3] - rec->dest_rect[1];
		if (dw <= 0 || dh <= 0 ||
		    dw > INT32_MAX || dh > INT32_MAX ||
		    dw > (1 << 20) || dh > (1 << 20)) {
			continue;
		}
		if (rec->flags & WEX_WINDOW_MANAGER_V1_THUMBNAIL_FLAGS_HAS_SOURCE) {
			int64_t sw = (int64_t)rec->source_rect[2] - rec->source_rect[0];
			int64_t sh = (int64_t)rec->source_rect[3] - rec->source_rect[1];
			if (sw <= 0 || sh <= 0 ||
			    sw > INT32_MAX || sh > INT32_MAX ||
			    sw > (1 << 20) || sh > (1 << 20)) {
				continue;
			}
		}

		if (!(rec->flags & WEX_WINDOW_MANAGER_V1_THUMBNAIL_FLAGS_VISIBLE)) continue;

		if (!dest_win->thumbnail_tree) {
			dest_win->thumbnail_tree = wlr_scene_tree_create(dest_win->view->scene_tree);
			if (!dest_win->thumbnail_tree) continue;
			wlr_scene_node_place_above(&dest_win->thumbnail_tree->node, &dest_win->view->content_tree->node);
			struct wlr_box geom = {0};
			struct wlr_xdg_surface *xdg = xdg_surface_from_view(dest_win->view);
			if (xdg) wlr_xdg_surface_get_geometry(xdg, &geom);
			wlr_scene_node_set_position(&dest_win->thumbnail_tree->node, -geom.x, -geom.y);
		}

		struct wex_thumbnail_entry *entry = znew(*entry);
		entry->manager = manager;
		entry->dest_win = dest_win;
		entry->src_win = src_win;
		wl_list_init(&entry->mirrors);
		entry->flags = rec->flags;
		entry->opacity = rec->opacity;
		memcpy(entry->dest_rect, rec->dest_rect, sizeof(entry->dest_rect));
		memcpy(entry->src_rect, rec->source_rect, sizeof(entry->src_rect));

		wl_list_init(&entry->dest_commit.link);
		entry->dest_commit.notify = handle_thumbnail_dest_commit;
		wl_signal_add(&dest_win->view->surface->events.commit, &entry->dest_commit);

		wl_list_init(&entry->src_commit.link);
		entry->src_commit.notify = handle_thumbnail_src_commit;
		wl_signal_add(&src_win->view->surface->events.commit, &entry->src_commit);

		wl_list_insert(&manager->thumbnails, &entry->link);
		apply_thumbnail_geometry(entry);
	}
}

static void
manager_apply_peek_to_view(struct wex_window_manager *manager, struct view *view)
{
	if (!view || !view->scene_tree) return;

	/* A native client view hosted by a Wine frame belongs to the frame's
	 * group; the whole group shares one visibility decision. */
	struct view *root = wex_scene_group_root(view);

	if (!manager->peek_active || wex_exclusive_is_holder_view(root)) {
		scene_node_set_enabled(&view->scene_tree->node, view->mapped && !view->minimized);
		return;
	}

	struct wex_window *win = root->wex_window;
	bool always_show = false;
	bool show_if_mapped = false;

	/* 1. Target window is ALWAYS shown (even if minimized) */
	if (win && strcmp(win->handle, manager->peek_target) == 0) {
		always_show = true;
	} else if (wex_view_exclusive_edge(root) != 0 ||
	    wex_view_is_shell_layer(root)) {
		/* 2. Shell windows (desktop, taskbars, exclusive edges) stay visible */
		show_if_mapped = true;
	} else if (win) {
		/* 3. Windows in keep list stay visible */
		for (size_t i = 0; i < manager->peek_keep_count; i++) {
			if (strcmp(win->handle, manager->peek_keep[i]) == 0) {
				show_if_mapped = true;
				break;
			}
		}
	}

	bool visible = always_show || (show_if_mapped && view->mapped && !view->minimized);
	scene_node_set_enabled(&view->scene_tree->node, visible);
}

static void
manager_apply_peek(struct wex_window_manager *manager)
{
	struct view *view;
	wl_list_for_each(view, &manager->server->views, link) {
		manager_apply_peek_to_view(manager, view);
	}
	/* Peek hides or shows views on any output, so each output draws it: not only the active view's, and not the
	 * newest output as a fallback (the output list has the newest first) */
	struct output *out;
	wl_list_for_each(out, &manager->server->outputs, link) {
		if (out->wlr_output) {
			wlr_output_schedule_frame(out->wlr_output);
		}
	}
}

static void
manager_end_peek(struct wex_window_manager *manager)
{
	if (!manager->peek_active) return;
	manager->peek_active = false;
	manager->peek_target[0] = '\0';
	manager->peek_keep_count = 0;
	manager->peek_resource = NULL;
	manager->peek_client = NULL;
	manager_apply_peek(manager);
}

static void
handle_manager_set_peek(struct wl_client *client,
		struct wl_resource *resource,
		const char *target,
		struct wl_array *keep)
{
	struct wex_window_manager *manager = wl_resource_get_user_data(resource);
	if (!wex_client_is_privileged(client, manager->server)) {
		wl_resource_post_error(resource, 0, "permission denied");
		return;
	}

	if (!target || target[0] == '\0') {
		manager_end_peek(manager);
		return;
	}

	manager->peek_active = true;
	snprintf(manager->peek_target, sizeof(manager->peek_target), "%s", target);
	manager->peek_resource = resource;
	manager->peek_client = client;
	manager->peek_keep_count = 0;

	if (keep && keep->size > 0) {
		size_t num = keep->size / 32;
		if (num > 64) num = 64;
		const char *ptr = keep->data;
		for (size_t i = 0; i < num; i++) {
			memcpy(manager->peek_keep[i], ptr + i * 32, 32);
			manager->peek_keep[i][32] = '\0';
		}
		manager->peek_keep_count = num;
	}

	manager_apply_peek(manager);
}

void
wex_window_manager_on_view_map(struct view *view)
{
	if (!view || !view->server || !view->server->wex_window_manager) return;
	if (view->wex_window) {
		view->wex_window->effects_valid = false;
	}
	struct wex_window_manager *manager = view->server->wex_window_manager;
	if (view->scene_tree) {
		wex_window_manager_apply_surface_effects_tree(manager, &view->scene_tree->node);
	}
	if (manager->peek_active) {
		manager_apply_peek_to_view(manager, view);
	}
}

static void
handle_manager_resource_destroy(struct wl_listener *listener, void *data)
{
	struct wex_manager_bound *bound = wl_container_of(listener, bound, destroy);
	struct wex_window_manager *manager = bound->manager;
	if (manager->peek_active && manager->peek_resource == bound->resource) {
		manager_end_peek(manager);
	}
	if (manager->thumbnail_resource == bound->resource) {
		manager_clear_all_thumbnails(manager);
		manager->thumbnail_resource = NULL;
	}
	if (manager->shell_keys_resource == bound->resource) {
		manager->shell_keys_resource = NULL;
		manager->shell_keys_refused_pid = 0;
		manager->shell_keys_refusals = 0;
		manager->shell_keys_count = 0;
		manager->shell_keys_sending = false;
		manager->shell_keys_held = false;
		manager->shell_keys_late = false;
	}
	wl_list_remove(&bound->destroy.link);
	wl_list_remove(&bound->link);
	free(bound);
}

void
wex_window_manager_refresh_thumbnails(struct wex_window_manager *manager)
{
	if (!manager) {
		return;
	}
	struct wex_thumbnail_entry *entry;
	wl_list_for_each(entry, &manager->thumbnails, link) {
		apply_thumbnail_geometry(entry);
	}
}

void
wex_window_manager_on_output_commit(struct wex_window_manager *manager, const struct timespec *when)
{
	if (!manager || wl_list_empty(&manager->manager_resources)) {
		return;
	}

	bool has_v14 = false;
	struct wex_manager_bound *bound;
	wl_list_for_each(bound, &manager->manager_resources, link) {
		if (bound_wants_frames(bound)) {
			has_v14 = true;
			break;
		}
	}
	if (!has_v14) {
		return;
	}

	/* Refresh the live thumbnails before emitting the frame event so that
	 * commits of subsurfaces and hosted natives (whose surfaces the entries
	 * do not listen to) are picked up. Identical geometry causes no scene
	 * changes, so this cannot loop. */
	wex_window_manager_refresh_thumbnails(manager);

	struct timespec now = {0};
	if (when) {
		now = *when;
	} else {
		clock_gettime(CLOCK_MONOTONIC, &now);
	}

	manager->frame_counter++;
	uint32_t frame_lo = (uint32_t)(manager->frame_counter & 0xFFFFFFFF);
	uint32_t sec_hi = (uint32_t)(((uint64_t)now.tv_sec >> 32) & 0xFFFFFFFF);
	uint32_t sec_lo = (uint32_t)((uint64_t)now.tv_sec & 0xFFFFFFFF);
	uint32_t nsec = (uint32_t)now.tv_nsec;

	wl_list_for_each(bound, &manager->manager_resources, link) {
		if (bound_wants_frames(bound)) {
			wex_window_manager_v1_send_frame(bound->resource, frame_lo, sec_hi, sec_lo, nsec);
		}
	}
}

/* Shell keys (v15): the shell's combinations, taken from native clients as X11 passive key grabs take them */
#define SHELL_KEY_ANY_MODIFIERS 0xffffffffu
#define SHELL_KEY_MODIFIERS (WLR_MODIFIER_SHIFT | WLR_MODIFIER_CTRL | WLR_MODIFIER_ALT | WLR_MODIFIER_LOGO)

static void
handle_manager_set_shell_keys(struct wl_client *client, struct wl_resource *resource, struct wl_array *keys)
{
	struct wex_window_manager *manager = wl_resource_get_user_data(resource);
	if (!manager || !wex_client_is_privileged(client, manager->server)) {
		return;
	}
	/*
	 * The first caller keeps the list until its connection ends (BINT-54): the shell sets it once, and every Windows
	 * program could replace it here. An error would end the caller's connection and take its windows along.
	 */
	struct wl_client *owner = manager->shell_keys_resource ? wl_resource_get_client(manager->shell_keys_resource) : NULL;
	if (owner && owner != client) {
		pid_t pid = 0, owner_pid = 0;
		wl_client_get_credentials(client, &pid, NULL, NULL);
		wl_client_get_credentials(owner, &owner_pid, NULL, NULL);
		if (pid != manager->shell_keys_refused_pid && manager->shell_keys_refusals < 10) {
			manager->shell_keys_refusals++;
			manager->shell_keys_refused_pid = pid;
			/* an error, so that the session log explains a shell without its keys */
			wlr_log(WLR_ERROR, "shell keys: refused for process %d, process %d has them", (int)pid, (int)owner_pid);
		}
		return;
	}
	manager->shell_keys_count = 0;
	const uint32_t *record = keys->data;
	size_t records = keys->size / (2 * sizeof(uint32_t));
	for (size_t i = 0; i < records && manager->shell_keys_count < 32; i++) {
		manager->shell_keys[manager->shell_keys_count][0] = record[2 * i];
		manager->shell_keys[manager->shell_keys_count][1] = record[2 * i + 1];
		manager->shell_keys_count++;
	}
	manager->shell_keys_resource = manager->shell_keys_count ? resource : NULL;
	manager->shell_keys_sending = false;
	manager->shell_keys_held = false;
	manager->shell_keys_late = false;
	wlr_log(WLR_DEBUG, "shell keys: %zu combinations", manager->shell_keys_count);
}

static void
handle_manager_hold_keyboard(struct wl_client *client, struct wl_resource *resource)
{
	struct wex_window_manager *manager = wl_resource_get_user_data(resource);
	if (!manager || manager->shell_keys_resource != resource) {
		return;
	}
	/* a quick Tab can be up again before the shell's answer to its press gets here */
	if (manager->shell_keys_sending || manager->shell_keys_late) {
		manager->shell_keys_sending = true;
		manager->shell_keys_held = true;
		manager->shell_keys_late = false;
	}
}

static void
handle_manager_release_keyboard(struct wl_client *client, struct wl_resource *resource)
{
	struct wex_window_manager *manager = wl_resource_get_user_data(resource);
	if (!manager || manager->shell_keys_resource != resource) {
		return;
	}
	manager->shell_keys_held = false;
	if (!manager->shell_keys_start_down) {
		manager->shell_keys_sending = false;
	}
}

bool
wex_window_manager_has_shell_keys(struct wex_window_manager *manager)
{
	return manager && manager->shell_keys_resource;
}

/* the modifiers left once a key is up: at its release they still contain the key's own one (wlr_keyboard_notify_key) */
static uint32_t
modifiers_without_key(uint32_t modifiers, uint32_t keysym)
{
	switch (keysym) {
	case XKB_KEY_Shift_L: case XKB_KEY_Shift_R:
		return modifiers & ~WLR_MODIFIER_SHIFT;
	case XKB_KEY_Control_L: case XKB_KEY_Control_R:
		return modifiers & ~WLR_MODIFIER_CTRL;
	case XKB_KEY_Alt_L: case XKB_KEY_Alt_R: case XKB_KEY_Meta_L: case XKB_KEY_Meta_R:
		return modifiers & ~WLR_MODIFIER_ALT;
	case XKB_KEY_Super_L: case XKB_KEY_Super_R:
		return modifiers & ~WLR_MODIFIER_LOGO;
	}
	return modifiers;
}

bool
wex_window_manager_shell_key(struct wex_window_manager *manager, struct wlr_surface *focused,
		uint32_t keycode, uint32_t keysym, uint32_t modifiers, bool pressed)
{
	if (!manager || !manager->shell_keys_resource) {
		return false;
	}
	modifiers &= SHELL_KEY_MODIFIERS;
	if (!manager->shell_keys_sending) {
		/*
		 * Only a press of a listed combination, while a native client has the keyboard or nobody has it (the
		 * program in front died): with no surface to send it to, the key would be lost, Alt+Tab included.
		 */
		if (!pressed) {
			/*
			 * The shell has not had its chance to hold the keyboard yet: without this release (Alt after a
			 * quick Tab) its Alt+Tab would never end. The focused client gets it too, as after any combination.
			 */
			if (manager->shell_keys_late) {
				wex_window_manager_v1_send_shell_key(manager->shell_keys_resource, keysym, modifiers,
					WL_KEYBOARD_KEY_STATE_RELEASED);
				/* all up: the shell ends by itself, a hold that is still on its way must not take the keyboard */
				manager->shell_keys_late = modifiers_without_key(modifiers, keysym) != 0;
			}
			return false;
		}
		if (!modifiers) {
			manager->shell_keys_late = false;
		}
		if (focused && focused->resource && wex_client_is_privileged(wl_resource_get_client(focused->resource), manager->server)) {
			return false;
		}
		bool listed = false;
		for (size_t i = 0; i < manager->shell_keys_count && !listed; i++) {
			listed = manager->shell_keys[i][0] == keysym &&
				(manager->shell_keys[i][1] == SHELL_KEY_ANY_MODIFIERS ||
				manager->shell_keys[i][1] == modifiers);
		}
		if (!listed) {
			return false;
		}
		manager->shell_keys_sending = true;
		manager->shell_keys_held = false;
		manager->shell_keys_late = false;
		manager->shell_keys_start = keycode;
		manager->shell_keys_start_sym = keysym;
		manager->shell_keys_start_down = true;
	}
	wex_window_manager_v1_send_shell_key(manager->shell_keys_resource, keysym, modifiers,
		pressed ? WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED);
	if (!pressed && keycode == manager->shell_keys_start) {
		manager->shell_keys_start_down = false;
	}
	if (!manager->shell_keys_start_down && !manager->shell_keys_held) {
		manager->shell_keys_sending = false;
		manager->shell_keys_late = modifiers_without_key(modifiers, keysym) != 0;
	}
	return true;
}

void
wex_window_manager_stop_input(struct wex_window_manager *manager)
{
	if (!manager) {
		return;
	}
	if (manager->pointer_capture) {
		wex_window_release_pointer_capture(manager->pointer_capture);
	}
	if (manager->shell_keys_resource && (manager->shell_keys_sending || manager->shell_keys_late)) {
		/* the shell plays the keys into Wine: they come up there, and its Alt+Tab ends with Alt */
		wex_window_manager_v1_send_shell_key(manager->shell_keys_resource, manager->shell_keys_start_sym, 0,
			WL_KEYBOARD_KEY_STATE_RELEASED);
		wex_window_manager_v1_send_shell_key(manager->shell_keys_resource, XKB_KEY_Alt_L, WLR_MODIFIER_ALT,
			WL_KEYBOARD_KEY_STATE_RELEASED);
	}
	manager->shell_keys_sending = false;
	manager->shell_keys_held = false;
	manager->shell_keys_start_down = false;
	manager->shell_keys_late = false;
}

static const struct wex_window_v1_interface wex_window_impl = {
	.destroy = handle_wex_window_destroy,
	.place_above = handle_wex_window_place_above,
	.place_below = handle_wex_window_place_below,
	.place_bottom = handle_wex_window_place_bottom,
	.set_layer = handle_wex_window_set_layer,
	.set_exclusive_edge = handle_wex_window_set_exclusive_edge,
	.activate = handle_wex_window_activate,
    .place_above_handle = handle_wex_window_place_above_handle,
    .place_below_handle = handle_wex_window_place_below_handle,
    .restore = handle_wex_window_restore,
	.associate_foreign = handle_wex_window_associate_foreign,
	.commit_foreign = handle_wex_window_commit_foreign,
	.set_foreign_focus = handle_wex_window_set_foreign_focus,
	.uncommit_foreign = handle_wex_window_uncommit_foreign,
	.configure_foreign = handle_wex_window_configure_foreign,
	.configure_foreign_frame = handle_wex_window_configure_foreign_frame,
	.set_topmost = handle_wex_window_set_topmost,
	.set_frame = handle_wex_window_set_frame,
	.capture_foreign_pointer = handle_wex_window_capture_foreign_pointer,
	.resize_foreign = handle_wex_window_resize_foreign,
	.commit_foreign_resize = handle_wex_window_commit_foreign_resize,
	.cancel_foreign_resize = handle_wex_window_cancel_foreign_resize,
	.set_corner_radius = handle_wex_window_set_corner_radius,
};

static void
wex_window_resource_destroy(struct wl_resource *resource)
{
	struct wex_window *win = wl_resource_get_user_data(resource);
	if (win) {
		if (win->surface_commit.link.prev) {
			wl_list_remove(&win->surface_commit.link);
			wl_list_init(&win->surface_commit.link);
		}
		win->corner_radius = 0;
		win->frame_flags = 0;
		win->effects_backdrop = 0;
		win->effects_flags = 0;
		drop_corner_pieces(win);
		drop_effects(win);
		drop_render_children(win);
		wex_window_drop_thumbnails(win);
		release_foreign_association(win, false);
		adopt_clear(win);
		while (!wl_list_empty(&win->not_topmost)) {
			struct wex_notopmost *top = wl_container_of(win->not_topmost.next, top, link);
			notopmost_drop(top);
		}
		if (win->test_hold_timer) wl_event_source_remove(win->test_hold_timer);
		struct view *view = win->view;
		if (view) {
			view->wex_window = NULL;
			/* the zone it reserved goes with it */
			if (win->exclusive_size > 0 && view->output) {
				output_update_usable_area(view->output);
			}
		}
		struct wex_window_manager *manager = win->manager;
		wl_list_remove(&win->link);
		free(win);
		mica_blur_release_if_unused(manager);
	}
}

bool
wex_window_manager_handle_key(struct server *server, uint32_t keycode,
	uint32_t keysym, uint32_t modifiers, bool pressed, bool locked)
{
	if (locked) {
		return false;
	}
	/*
	 * The shell's key combinations (wex_window_manager_v1 v15): while a
	 * native client has the keyboard, a listed combination and every key
	 * after it until it ends go to Explorer, as X11 passive grabs give them
	 * to its window manager, never to a locked seat.
	 */
	if (!wex_window_manager_shell_key(server->wex_window_manager,
			server->seat.seat->keyboard_state.focused_surface,
			keycode, keysym, modifiers, pressed)) {
		return false;
	}
	if (pressed) {
		key_state_store_pressed_key_as_bound(keycode);
	} else {
		key_state_bound_key_remove(keycode);
	}
	return true;
}

bool
wex_window_manager_redirect_key(struct server *server, uint32_t keycode,
	uint32_t modifiers, bool locked)
{
	/* Explorer owns shell shortcuts for private Wine views and their hosted
	 * native clients. Real xterm/foot Alt+Tab must enter the existing Win32
	 * switcher, not labwc's cycle action or the terminal's input. Transfer
	 * physical focus to the already-associated Wine frame, then deliver the
	 * key through the ordinary wl_keyboard path. Never redirect a locked seat
	 * or an unrelated native window on a stock labwc session. A shell that
	 * sets its keys (v15, above) takes them instead; this is for older ones. */
	if (locked || wex_window_manager_has_shell_keys(server->wex_window_manager) ||
			!(keycode == KEY_LEFTMETA || keycode == KEY_RIGHTMETA ||
			(keycode == KEY_TAB && (modifiers & WLR_MODIFIER_ALT)))) {
		return false;
	}
	struct wlr_surface *surface = server->seat.seat->keyboard_state.focused_surface;
	struct view *focused = surface ? view_from_wlr_surface(surface) : NULL;
	struct view *frame = focused ? wex_scene_group_root(focused) : NULL;
	if (!frame || !frame->wex_window) {
		return false;
	}
	if (frame != focused) {
		desktop_focus_view_forced(frame, false);
	}
	return true;
}

bool
wex_view_is_shell_layer(const struct view *view)
{
	const struct wex_window *win = view ? view->wex_window : NULL;
	return win && (win->layer == WEX_WINDOW_V1_LAYER_DESKTOP
		|| win->layer == WEX_WINDOW_V1_LAYER_SHELL);
}

uint32_t
wex_view_exclusive_edge(const struct view *view)
{
	const struct wex_window *win = view ? view->wex_window : NULL;
	return win ? win->exclusive_edge : 0;
}

int
wex_view_corner_radius(const struct view *view)
{
	if (!view) {
		return 0;
	}
	int r = view->wex_window ? (int)view->wex_window->corner_radius : 0;
	if (r == 0 && view->wex_foreign_frame) {
		r = (int)view->wex_foreign_frame->corner_radius;
	}
	return r > 32 ? 32 : r;
}

void
wex_window_manager_apply_exclusive(struct output *output, struct wlr_box *usable_area)
{
	struct view *v;
	wl_list_for_each(v, &output->server->views, link) {
		struct wex_window *win = v->wex_window;
		if (v->output != output || !win || win->layer != WEX_WINDOW_V1_LAYER_SHELL
				|| win->exclusive_size == 0) {
			continue;
		}
		int size = (int)win->exclusive_size;
		switch (win->exclusive_edge) {
		case WEX_WINDOW_V1_EDGE_TOP:
			usable_area->y += size;
			usable_area->height -= size;
			break;
		case WEX_WINDOW_V1_EDGE_BOTTOM:
			usable_area->height -= size;
			break;
		case WEX_WINDOW_V1_EDGE_LEFT:
			usable_area->x += size;
			usable_area->width -= size;
			break;
		case WEX_WINDOW_V1_EDGE_RIGHT:
			usable_area->width -= size;
			break;
		}
	}
}

void
wex_window_on_view_destroy(struct wex_window *win)
{
	if (!win) {
		return;
	}
	if (win->surface_commit.link.prev) {
		wl_list_remove(&win->surface_commit.link);
		wl_list_init(&win->surface_commit.link);
	}
	drop_corner_pieces(win);
	drop_effects(win);
	drop_render_children(win);
	wex_window_drop_thumbnails(win);
	release_foreign_association(win, false);
	win->view = NULL;
	mica_blur_release_if_unused(win->manager);
}

static void
handle_wex_manager_bind(struct wl_client *client, void *data,
		uint32_t version, uint32_t id)
{
	struct wex_window_manager *manager = data;
	if (!wex_client_is_privileged(client, manager->server)) {
		wl_resource_post_error(wl_client_get_object(client, id),
			WL_DISPLAY_ERROR_INVALID_OBJECT, "permission denied");
		return;
	}

	struct wl_resource *resource = wl_resource_create(client,
		&wex_window_manager_v1_interface, version, id);
	if (!resource) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(resource, &wex_manager_impl, manager, NULL);

	struct wex_manager_bound *bound = znew(*bound);
	bound->resource = resource;
	bound->manager = manager;
	bound->destroy.notify = handle_manager_resource_destroy;
	wl_resource_add_destroy_listener(resource, &bound->destroy);
	wl_list_insert(&manager->manager_resources, &bound->link);

	if (version >= 3) {
		const char *xdisplay = "";
#if HAVE_XWAYLAND
		if (manager->server->xwayland) {
			xdisplay = manager->server->xwayland->display_name;
		}
#endif
		wex_window_manager_v1_send_native_environment(resource,
			manager->server->wex_native_socket_name, xdisplay);
	}
}

static void
handle_display_destroy(struct wl_listener *listener, void *data)
{
	struct wex_window_manager *manager =
		wl_container_of(listener, manager, display_destroy);
	wex_window_manager_finish(manager->server);
}

void
wex_window_manager_init(struct server *server)
{
	struct wex_window_manager *manager = znew(*manager);
	manager->server = server;
	wl_list_init(&manager->windows);
	wl_list_init(&manager->foreign_windows);
	wl_list_init(&manager->render_surfaces);
	wl_list_init(&manager->surface_effects);
	wl_list_init(&manager->thumbnails);
	wl_list_init(&manager->manager_resources);

	manager->global = wl_global_create(server->wl_display,
		&wex_window_manager_v1_interface, 27, manager, handle_wex_manager_bind);
	if (!manager->global) {
		wlr_log(WLR_ERROR, "failed to create wex_window_manager_v1 global");
		free(manager);
		return;
	}

	manager->display_destroy.notify = handle_display_destroy;
	wl_display_add_destroy_listener(server->wl_display, &manager->display_destroy);

	server->wex_window_manager = manager;
}

void
wex_window_manager_finish(struct server *server)
{
	struct wex_window_manager *manager = server->wex_window_manager;
	if (!manager) {
		return;
	}

	manager_clear_all_thumbnails(manager);
	manager_end_peek(manager);
	wex_shadow_finish();

	struct wex_manager_bound *bound, *bound_tmp;
	wl_list_for_each_safe(bound, bound_tmp, &manager->manager_resources, link) {
		wl_list_remove(&bound->destroy.link);
		wl_list_remove(&bound->link);
		free(bound);
	}

	struct wex_window *win, *win_tmp;
	struct wex_surface_effects *fx, *fx_tmp;
	wl_list_for_each_safe(fx, fx_tmp, &manager->surface_effects, link) {
		surface_effects_destroy_internal(fx);
	}
	struct wex_render_surface *render, *render_tmp;
	wl_list_for_each_safe(render, render_tmp, &manager->render_surfaces, link)
		wl_resource_destroy(render->resource);
	struct wex_foreign_window *foreign, *foreign_tmp;
	wl_list_for_each_safe(foreign, foreign_tmp, &manager->foreign_windows, link) {
		wl_resource_destroy(foreign->resource);
	}
	wl_list_for_each_safe(win, win_tmp, &manager->windows, link) {
		if (win->view) {
			win->view->wex_window = NULL;
		}
		adopt_clear(win);
		drop_corner_pieces(win);
		drop_effects(win);
		wl_list_remove(&win->link);
		free(win);
	}

	wl_global_destroy(manager->global);
	wl_list_remove(&manager->display_destroy.link);
	free(manager);
	server->wex_window_manager = NULL;
}

/* A full-screen frame covers its output as a maximized one does, and a native hosted in it stays inside the box it was asked
 * for instead of the frame following the size the native snapped to (BINT-23: the full-screen frame's layout timed out
 * after 2 s on 1278x793 against 1280x800). The compositor sets one state or the other, not both. */
int
wex_view_fills_output(struct view *view)
{
	return view->fullscreen ? VIEW_AXIS_BOTH : view->maximized;
}
