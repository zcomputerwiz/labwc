/* SPDX-License-Identifier: GPL-2.0-only */
#include <time.h>
#include <assert.h>
#include <stdlib.h>
#include <math.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_fractional_scale_v1.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/transform.h>
#include <wlr/util/log.h>
#include "common/mem.h"
#include "labwc.h"
#include "node.h"
#include "view.h"
#include "workspaces.h"
#include "protocols/wex-surface.h"
#include "protocols/wex-window.h"

struct buffer_watch {
	struct wlr_scene_buffer *buffer;
	struct wl_listener destroy;
	struct wex_scene *owner;
	struct wl_listener *extra;
};
/* Plain scene buffers retain immutable references. Do not replace buffers on
 * wlr_scene_surface nodes: those own wlroots' mutable-client-buffer bookkeeping.
 * The live surface trees keep their listeners, popups and frame callbacks. */
struct resize_snapshot {
	struct wlr_scene_buffer *node;
	struct wlr_buffer *buffer;
};
struct resize_transaction {
	struct wex_scene *scene;
	uint32_t serial, configure_serial, edges;
	bool acknowledged, ready, rollback;
	bool automatic, frame_seen;
	bool kept_size;                  /* the native acknowledged the layout with a commit that has no content (BINT-101) */
	uint32_t group_serial;
	struct wlr_box client;
	int extent_tolerance;
	struct wlr_box original, requested, actual;
	int frame_width, frame_height;
	int frame_right, frame_bottom;   /* the frame's extent right of and below the client (automatic transactions) */
	unsigned adjustments;            /* the client size taken over from the native client's own commit */
	float scale;                     /* the output scale the requested layout is for (automatic transactions) */
	bool has_extent;                 /* frame_width/frame_height are Wine's (configure_foreign_frame), not inferred */
	struct wlr_box wine_client;      /* the client box as Wine asked for it (client follows the native's answer) */
	bool test_stuck;                 /* test hook WEX_TEST_FRAME_STUCK: the wait after the timeout ignores the frame */
	bool no_reply;                   /* a refused layout run by S2: Wine had its reply at the refusal (B2) */
	uint32_t frame_serial;           /* the configure that asked the frame for its size; 0: not asked, a drag's newer one was on its way */
	const char *passed_by;           /* why the frame will not come to this size: the layout ends without its time limit */
	int frame_x, frame_y, frame_content_x, frame_content_y;
	int native_content_x, native_content_y;
	struct wlr_box native_geometry;   /* the native's window geometry that the retained picture has */
	int native_x, native_y;
	struct resize_snapshot ring[4], native;
	struct wl_listener ack;
	struct wl_listener frame_done;
	struct wl_event_source *timeout;
};
struct wex_scene {
	struct wex_window *frame;
	struct view *native;
	struct wlr_box client;
	struct wlr_scene_tree *restore_parent;
	struct wlr_scene_tree *ring_tree;
	struct wl_listener parent_destroy;
	struct buffer_watch root, native_root, ring[4];
	struct wlr_box pieces[4];
	struct wl_listener commit, native_frame_done;
	/* the native's root is the frame's one voter on outputs and scale while the group is hosted (the frame's own root is
	 * disabled and its pieces are plain buffers): BINT-27 review M1 */
	struct wex_surface_voter voter;
	struct wl_listener focus_change;
	struct wl_listener native_commit;
	enum ssd_mode restore_decor;
	bool state_sync;
	float scale;
	int frame_width, frame_height;   /* the last frame size that matched the client box (apply_ring) */
	enum view_axis laid_out_fills;   /* the frame's fills-the-output state (maximized or full screen) when `client` was set */
	uint64_t keep_since;   /* msec of the first native commit that found the frame's state changed since `client` (0: none) */
	struct wl_event_source *keep_timer;   /* safety cap timer for the kept group: fires 2 s after the first such commit (NULL: none) */
	struct resize_transaction *resize;
	struct wlr_box asked;   /* the maximized client box the native was last asked for (scene_take_native_size) */
	int kept_width, kept_height;   /* the native's size the group was last kept with inside `asked` */
	/* D6 follow-up 1: frame_width/frame_height came from Wine's request (configure_foreign_frame), so they are written
	 * only from requests and the native-size adjustments that keep their margins, never from the frame's buffer */
	bool extent_known;
	/* A layout timed out before the frame answered and the group was kept at its box (N2): the frame is on its way to
	 * frame_width x frame_height. Bounded by await_timer (2 s), separate from keep_timer. */
	bool await_extent, await_stuck;
	int await_tolerance;
	struct wl_event_source *await_timer;
	/* The same layout's native had not answered at the timeout (N2): it still has the previous layout's size at the
	 * new place, a geometry nobody asked for, so it is withheld from the shell (as during an adoption, BINT-6) until a
	 * commit acknowledges await_native_serial, then reported as the answer to await_group_serial. Bounded by
	 * await_timer. */
	bool await_native;
	uint32_t await_native_serial, await_group_serial;
	/* D6 follow-up 2 (BINT-4), S1/S2: a layout for the scale the frame has left, refused and kept (the newest) until a
	 * transaction begins or refused_timer runs it, 4 s after the first refusal */
	uint32_t laid_told120;   /* the frame's scale when the group was laid out for scene->scale (scene_lay_scale) */
	/* review S3: a change of the frame's scale that no layout follows (a window dragged across outputs: Wine's scale
	 * and its mapped box stay, so Wine sends nothing) ends after 4 s, armed by the commit branches, disarmed by
	 * scene_lay_scale */
	struct wl_event_source *change_timer;
	bool change_armed;
	bool refused;
	uint32_t refused_serial;
	struct wlr_box refused_client;
	struct wex_layout_extent refused_extent;
	struct wl_event_source *refused_timer;
	/* test hook WEX_TEST_STALE_LAYOUT: the last layout run with an extent, replayed once after a scale change */
	bool last_valid, test_replayed;
	struct wlr_box last_client;
	struct wex_layout_extent last_extent;
};

static void resize_rollback(struct wex_scene *scene);
static void resize_native_committed(struct wex_scene *scene);
static void resize_hold(struct wex_scene *scene);
static void resize_finish(struct wex_scene *scene, uint32_t stage);
static void reconfigure_commit(struct wex_scene *scene);
static bool scene_take_native_size(struct wex_scene *scene, float scale, const char *why);
static void await_clear(struct wex_scene *scene, const char *why);
static bool frame_at_extent(struct wex_scene *scene);
static void refused_clear(struct wex_scene *scene, const char *why);
static void apply_ring(struct wex_scene *scene);
static bool scene_reconfigure(struct wex_window *frame, uint32_t serial, const struct wlr_box *client,
	const struct wex_layout_extent *extent, bool from_bound);

static bool test_scale_late_on;   /* test hook WEX_TEST_FRAME_SCALE_LATE: on after the first completed layout */

/* Scales are compared in 120ths, never as floats (D6 follow-up 2, B3) */
static uint32_t
scale120(float scale)
{
	return scale > 0 ? (uint32_t)lroundf(scale * 120) : 0;
}

/* "The frame's scale" everywhere in this file (C5, review nit): the scale of the output the frame overlaps most, the
 * rule wlroots' scene uses for a buffer's primary output, computed for the whole frame. Not a scale recorded from the
 * scene's notifications: while hosted, the frame's surface is shown by four ring buffers, each with its own primary
 * output, so a maximized frame's right piece reaching a few pixels into the next output told the surface that output's
 * scale and the record flapped between the two (found in testing). With no overlap (minimized, hidden) the last scale
 * is kept, as the surface keeps its last preferred scale (B4); view->output's before any is known. */
static float
frame_scale(struct wex_scene *scene)
{
	struct wex_window *frame = scene->frame;
	struct view *view = frame->view;
	/* Test hook (wayland-group-drop-cases.sh FRAMESCALE, D6 follow-up 2 review R1): WEX_TEST_FRAME_SCALE=<120ths>
	 * makes every hosted frame's scale that value, as for a window parked across two outputs whose Wine scale is the
	 * other output's: the frame's scale and Wine's persistently differ. Unset: the largest overlap. */
	static int test_scale = -1;
	if (test_scale < 0) {
		const char *value = getenv("WEX_TEST_FRAME_SCALE");
		test_scale = value ? atoi(value) : 0;
		if (test_scale < 0) test_scale = 0;
	}
	if (test_scale > 0) return test_scale / 120.0f;
	/* WEX_TEST_FRAME_SCALE_LATE=<120ths> (FRAMESCALE_LATE, review S3): the same, but only once a layout transaction
	 * has completed (test_scale_late_on), so the group is laid out at the real scale and the frame's scale then changes
	 * with no layout from Wine, as a window dragged across outputs */
	static int test_late = -1;
	if (test_late < 0) {
		const char *value = getenv("WEX_TEST_FRAME_SCALE_LATE");
		test_late = value ? atoi(value) : 0;
		if (test_late < 0) test_late = 0;
	}
	if (test_late > 0 && test_scale_late_on) return test_late / 120.0f;
	if (!view) return frame->last_scale120 ? frame->last_scale120 / 120.0f : 1;
	struct server *server = view->server;
	struct output *output;
	long best = 0;
	float scale = 0;
	wl_list_for_each(output, &server->outputs, link) {
		if (!output_is_usable(output)) continue;
		struct wlr_box layout_box, overlap;
		wlr_output_layout_get_box(server->output_layout, output->wlr_output, &layout_box);
		if (!wlr_box_intersection(&overlap, &view->current, &layout_box)) continue;
		long area = (long)overlap.width * overlap.height;
		if (area > best) {
			best = area;
			scale = output->wlr_output->scale;
		}
	}
	if (scale > 0 && !view->minimized) frame->last_scale120 = scale120(scale);
	if (frame->last_scale120) return frame->last_scale120 / 120.0f;
	return view->output ? view->output->wlr_output->scale : 1;
}

/* The group is laid out for a scale (scene->scale, the layout's own, C5) while the frame is at one (laid_told120, its
 * frame_scale then): recorded together on every path. A change of the frame's scale since is what makes a layout stale
 * (S1) and a scale change in progress (the commit branches), not a mismatch between the two: Wine's scale comes from its
 * monitor data and can differ from the frame's for as long as a window stays across two outputs (review R1). */
static void
scene_lay_scale(struct wex_scene *scene, float scale)
{
	scene->scale = scale;
	scene->laid_told120 = scale120(frame_scale(scene));
	if (scene->change_armed) {
		scene->change_armed = false;
		if (scene->change_timer) wl_event_source_timer_update(scene->change_timer, 0);
		wlr_log(WLR_ERROR, "wex: a layout followed the frame's scale change (%u/120)", scene->laid_told120);
	}
}

/* the frame's scale changed since the group was laid out: a scale change in progress */
static bool
frame_scale_changed(struct wex_scene *scene)
{
	return scale120(frame_scale(scene)) != scene->laid_told120;
}

/* S3: no layout followed the frame's scale change in 4 s. A transaction or a refused layout records the scale itself;
 * otherwise the group keeps Wine's scale and takes the frame's current one, and the frame's commits apply again. */
static int
change_timer_fired(void *data)
{
	struct wex_scene *scene = data;
	scene->change_armed = false;
	if (scene->resize || scene->refused || !frame_scale_changed(scene)) return 0;
	wlr_log(WLR_ERROR, "wex: no layout followed the frame's scale change in 4 s (frame %u/120, laid out at %u/120 for "
		"%u/120); the frame's commits apply again", scale120(frame_scale(scene)), scene->laid_told120,
		scale120(scene->scale));
	scene_lay_scale(scene, scene->scale);
	apply_ring(scene);
	if (scene->frame->view && scene->frame->view->output)
		wlr_output_schedule_frame(scene->frame->view->output->wlr_output);
	return 0;
}

/* armed when a commit branch first finds the change with no transaction and no refused layout pending */
static void
change_arm(struct wex_scene *scene)
{
	if (scene->change_armed || scene->resize || scene->refused) return;
	if (!scene->change_timer)
		scene->change_timer = wl_event_loop_add_timer(wl_display_get_event_loop(
			scene->frame->manager->server->wl_display), change_timer_fired, scene);
	if (!scene->change_timer) return;
	scene->change_armed = true;
	wl_event_source_timer_update(scene->change_timer, 4000);
}

static void
buffer_destroyed(struct wl_listener *listener, void *data)
{
	struct buffer_watch *watch = wl_container_of(listener, watch, destroy);
	wl_list_remove(&watch->destroy.link);
	watch->buffer = NULL;
	if (watch->extra && watch->extra->notify) {
		wl_list_remove(&watch->extra->link);
		watch->extra->notify = NULL;
	}
	if (watch->owner && watch->owner->frame->scene == watch->owner) {
		wex_window_drop_scene(watch->owner->frame);
	}
}
static void
watch_buffer(struct buffer_watch *watch, struct wlr_scene_buffer *buffer)
{
	watch->buffer = buffer;
	watch->destroy.notify = buffer_destroyed;
	wl_signal_add(&buffer->node.events.destroy, &watch->destroy);
}
static void
parent_destroyed(struct wl_listener *listener, void *data)
{
	struct wex_scene *scene = wl_container_of(listener, scene, parent_destroy);
	wl_list_remove(&scene->parent_destroy.link);
	scene->restore_parent = NULL;
}

static bool
ring_accepts_input(struct wlr_scene_buffer *buffer, double *sx, double *sy)
{
	struct node_descriptor *desc = buffer->node.data;
	struct view *view = desc->data;
	struct wex_scene *scene = view->wex_window->scene;
	if (!scene) {
		return false;
	}
	for (unsigned i = 0; i < 4; ++i) {
		if (scene->ring[i].buffer == buffer) {
			*sx += scene->pieces[i].x;
			*sy += scene->pieces[i].y;
			return wlr_surface_point_accepts_input(view->surface, *sx, *sy);
		}
	}
	return false;
}

static void
crop_piece(struct wex_scene *scene, unsigned i, struct wlr_box box)
{
	struct wlr_scene_buffer *buffer = scene->ring[i].buffer;
	scene->pieces[i] = box;
	if (!buffer) {
		return;
	}
	wex_surface_piece_set_crop(buffer, box);
}

static void
apply_ring(struct wex_scene *scene)
{
	struct wlr_surface *surface = scene->frame->view->surface;
	if (!scene->root.buffer || !surface || !surface->current.width || !surface->current.height) {
		return;
	}
	struct wlr_box client = scene->client;
	int width = surface->current.width, height = surface->current.height;
	/* the frame's size that matches the client box, at scene->scale; with Wine's extent known that is the request's,
	 * and a frame that lags (larger or smaller than the box needs) must not record itself (D6 follow-up 1, N1) */
	if (!scene->extent_known) {
		scene->frame_width = width;
		scene->frame_height = height;
	}
	if (wex_surface_hide_root(scene->root.buffer, scene->frame->view->content_tree)) {
		/* disabling the frame's root, a scene surface, sent the frame wl_surface.leave for its outputs; the native's root
		 * is on them already and will not say so again */
		wex_surface_voter_assert(&scene->voter);
	}
	/* Each piece is clipped to the frame's buffer: a frame still smaller than the box (N3) would otherwise give a piece
	 * a source box reaching past the texture. */
	struct wlr_box frame_box = {0, 0, width, height};
	struct wlr_box pieces[4] = {
		{0, 0, width, client.y},
		{0, client.y, client.x, client.height},
		{client.x + client.width, client.y, width - client.x - client.width, client.height},
		{0, client.y + client.height, width, height - client.y - client.height},
	};
	for (unsigned i = 0; i < 4; ++i) {
		struct wlr_box clipped = {0};
		if (pieces[i].width <= 0 || pieces[i].height <= 0 ||
				!wlr_box_intersection(&clipped, &pieces[i], &frame_box))
			clipped = (struct wlr_box){0};
		crop_piece(scene, i, clipped);
	}
	struct wlr_box geometry = {0};
	wlr_xdg_surface_get_geometry(xdg_surface_from_view(scene->frame->view), &geometry);
	wlr_scene_node_set_position(&scene->ring_tree->node, -geometry.x, -geometry.y);
	wlr_scene_node_place_below(&scene->ring_tree->node, &scene->native->scene_tree->node);
	wlr_scene_node_place_below(&scene->native->scene_tree->node, &scene->frame->view->content_tree->node);
}

static bool keep_for_layout(struct wex_scene *scene);

/* The frame has answered the newest size of a drag, which was asked for after this layout's. */
static bool
frame_passed_by(struct wex_scene *scene)
{
	struct resize_transaction *resize = scene->resize;
	struct view *view = scene->frame->view;
	uint32_t drag = view->drag_configure_serial;
	if (!drag || (int32_t)(xdg_surface_from_view(view)->current.configure_serial - drag) < 0) return false;
	if (resize->frame_serial && (int32_t)(drag - resize->frame_serial) < 0) return false;
	return abs(view->surface->current.width - resize->frame_width) > resize->extent_tolerance ||
		abs(view->surface->current.height - resize->frame_height) > resize->extent_tolerance;
}

/* The layout is for a scale that the frame has left since the group was laid out (full screen on a monitor of another scale,
 * BINT-125; S1 lets a layout with a new state through), and the frame draws for the new one. Wine sends the layout for the new
 * scale when this one has ended. */
static bool
frame_rescaled(struct wex_scene *scene)
{
	struct resize_transaction *resize = scene->resize;
	struct wlr_surface *surface = scene->frame->view->surface;
	if (!resize->has_extent || resize->rollback || !frame_scale_changed(scene) ||
			scale120(frame_scale(scene)) == scale120(resize->scale)) return false;
	return abs(surface->current.width - resize->frame_width) > resize->extent_tolerance ||
		abs(surface->current.height - resize->frame_height) > resize->extent_tolerance;
}

static void
frame_committed(struct wl_listener *listener, void *data)
{
	struct wex_scene *scene = wl_container_of(listener, scene, commit);
	struct wlr_surface *surface = scene->frame->view->surface;
	if (scene->resize && surface->buffer) {
		if (scene->resize->automatic) {
			scene->resize->frame_seen = true;
			reconfigure_commit(scene);
			/* the frame will not come to this layout's size: end it now, as its time limit would (the box is kept,
			 * Wine's next layout has the newer size) */
			if (scene->resize && !scene->resize->passed_by) {
				if (frame_passed_by(scene)) scene->resize->passed_by = "a drag";
				else if (frame_rescaled(scene)) scene->resize->passed_by = "another scale";
				if (scene->resize->passed_by) wl_event_source_timer_update(scene->resize->timeout, 1);
			}
		}
		resize_hold(scene);
		if (scene->frame->view->output)
			wlr_output_schedule_frame(scene->frame->view->output->wlr_output);
		return;
	}
	/* N3: the group was kept at a layout's box and extent before the frame answered. A frame of another size (smaller
	 * or larger) is on its way: show what it has (the ring is clipped to it), shrink nothing, record nothing, drop
	 * nothing, until it reaches the extent or await_timer gives up. */
	if (scene->await_extent && surface->buffer) {
		if (!scene->await_stuck && frame_at_extent(scene)) {
			await_clear(scene, "the frame reached it");
		} else {
			apply_ring(scene);
			if (scene->frame->view->output) wlr_output_schedule_frame(scene->frame->view->output->wlr_output);
			return;
		}
	}
	if (surface->buffer && frame_scale_changed(scene)) {
		change_arm(scene);   /* S3: bounded when no layout follows */
		/* Test hook (wayland-group-drop-cases.sh STALE, D6 follow-up 2): WEX_TEST_STALE_LAYOUT=1 replays the group's
		 * last layout request (box, extent, scale) once per scale change, as a Wine that had not processed the change
		 * would send it (a test serial: Wine ignores its reply); S1 must refuse it. =2 also holds Wine's next request
		 * for 6 s, so S2 (4 s) runs the refused one. Unset: nothing. */
		static int test_stale = -1;
		static uint32_t test_serial = 0x7f000000u;
		if (test_stale < 0) {
			const char *value = getenv("WEX_TEST_STALE_LAYOUT");
			test_stale = value ? atoi(value) : 0;
			if (test_stale < 0) test_stale = 0;
		}
		if (test_stale > 0 && scene->last_valid && !scene->test_replayed && !scene->resize) {
			scene->test_replayed = true;
			struct wlr_box client = scene->last_client;
			struct wex_layout_extent extent = scene->last_extent;
			/* the last layout's box is the group's own, and a request for it runs nothing; a stale layout has another
			 * box (the old scale's), so the replay is 1 px narrower */
			/* narrower than the last layout and than the group's own box (the native's size may have made the box
			 * 1 px narrower already) */
			int narrower = client.width - 1 == scene->client.width ? 2 : 1;
			if (client.width > narrower) {
				client.width -= narrower;
				extent.width -= narrower;
			}
			wlr_log(WLR_ERROR, "wex: test hook: replaying the last layout 1 px narrower (client %d,%d %dx%d, scale %u/120) as %u%s",
				client.x, client.y, client.width, client.height, extent.scale120, test_serial,
				test_stale == 2 ? ", holding Wine's next one 6 s" : "");
			uint32_t serial = test_serial++;
			struct wex_window *frame = scene->frame;
			scene_reconfigure(frame, serial, &client, &extent, false);
			/* =2: Wine's next request is held only after this replay was refused (holding an unrelated one, a restore's,
			 * left the native at its maximized size for seconds and broke the case) */
			if (test_stale == 2 && frame->scene == scene && scene->refused && scene->refused_serial == serial)
				frame->test_hold = true;
			return;
		}
		/* An output scale change in progress: the frame's buffers at the new scale keep the old physical size until
		 * the shell converts the placement (wexshell's wex_scale_changed), smaller or larger than the client box in
		 * logical units. Keep the group and the ring as they are (and the frame size they match, the transaction's
		 * margins come from it); Wine's layout request for the new scale follows and runs the transaction. */
		wlr_log(WLR_DEBUG, "Hosted group kept across a scale change: frame %dx%d client %d,%d %dx%d",
			surface->current.width, surface->current.height, scene->client.x, scene->client.y,
			scene->client.width, scene->client.height);
		return;
	}
	if (!surface->buffer || scene->client.width > surface->current.width - scene->client.x
			|| scene->client.height > surface->current.height - scene->client.y) {
		/* BINT-123: a frame that left full screen, or that is made smaller with the mouse, commits its small buffer
		 * before Wine's layout request for it. Taking the native's size here cut the client box to the frame, and for a
		 * frame without borders that is the very box the request asks for: it changed nothing, the native was never
		 * asked to shrink, and the shell followed its size. */
		if (surface->buffer && keep_for_layout(scene)) {
			apply_ring(scene);
			if (scene->frame->view->output) wlr_output_schedule_frame(scene->frame->view->output->wlr_output);
			return;
		}
		if (!surface->buffer) wex_window_drop_scene(scene->frame);
		else if (!scene_take_native_size(scene, 0, "the frame is smaller than the client box"))
			wex_window_drop_scene_recover(scene->frame);
		return;
	}
	apply_ring(scene);
	if (scene->frame->view->output) {
		/* Borderless proxies still need frame callbacks when their root buffer
		 * is entirely cut out. Native presentation supplies those callbacks. */
		wlr_output_schedule_frame(scene->frame->view->output->wlr_output);
	}
}
static void
native_frame_done(struct wl_listener *listener, void *data)
{
	struct wex_scene *scene = wl_container_of(listener, scene, native_frame_done);
	if (scene->frame->view->surface) {
		wlr_surface_send_frame_done(scene->frame->view->surface, data);
	}
}

static struct wlr_surface *
focus_toplevel(struct wlr_surface *surface)
{
	while (surface) {
		surface = wlr_surface_get_root_surface(surface);
		struct wlr_xdg_surface *xdg = wlr_xdg_surface_try_from_wlr_surface(surface);
		if (!xdg || xdg->role != WLR_XDG_SURFACE_ROLE_POPUP) return surface;
		surface = xdg->popup->parent;
	}
	return NULL;
}

uint32_t
wex_scene_focus_target(struct wex_scene *scene)
{
	struct wlr_surface *surface = focus_toplevel(scene->native->server->seat.seat->keyboard_state.focused_surface);
	if (!surface) return WEX_WINDOW_V1_FOCUS_TARGET_NONE;
	if (surface == scene->native->surface) return WEX_WINDOW_V1_FOCUS_TARGET_NATIVE;
	if (surface == scene->frame->view->surface) return WEX_WINDOW_V1_FOCUS_TARGET_FRAME;
	return WEX_WINDOW_V1_FOCUS_TARGET_NONE;
}

static void
focus_changed(struct wl_listener *listener, void *data)
{
	struct wex_scene *scene = wl_container_of(listener, scene, focus_change);
	if (scene->resize && wex_scene_focus_target(scene) != WEX_WINDOW_V1_FOCUS_TARGET_FRAME)
		resize_rollback(scene);
	wex_window_send_foreign_focus(scene->frame);
}

static void
keep_clear(struct wex_scene *scene)
{
	scene->keep_since = 0;
	if (scene->keep_timer) wl_event_source_timer_update(scene->keep_timer, 0);
}

/* N3 (D6 follow-up 1): the wait for a frame that has not reached the extent Wine announced ends by the frame reaching
 * it, the next transaction, or the group's end (wex_scene_destroy removes the timer). */
static void
await_timer_disarm(struct wex_scene *scene)
{
	if (scene->await_timer && !scene->await_extent && !scene->await_native)
		wl_event_source_timer_update(scene->await_timer, 0);
}

static void
await_clear(struct wex_scene *scene, const char *why)
{
	if (scene->await_extent)
		wlr_log(WLR_ERROR, "wex: the wait for the frame's announced extent %dx%d ends: %s",
			scene->frame_width, scene->frame_height, why);
	scene->await_extent = scene->await_stuck = false;
	await_timer_disarm(scene);
}

/* The kept layout's native answered (or the bound gave up on it): its geometry goes to the shell, as the answer to the
 * layout when it is one. reported false: a new layout superseded the wait (its own transaction tags what follows). */
static void
await_native_end(struct wex_scene *scene, bool report, bool answered, const char *why)
{
	if (!scene->await_native) return;
	scene->await_native = false;
	await_timer_disarm(scene);
	wlr_log(WLR_ERROR, "wex: the kept layout's native %s (%dx%d for client %dx%d)", why,
		scene->native->current.width, scene->native->current.height, scene->client.width, scene->client.height);
	if (!report) return;
	if (answered) scene->native->wex_geometry_serial = scene->await_group_serial;
	wex_foreign_window_update(scene->native);
}

bool
wex_scene_withholds_native(struct wex_scene *scene)
{
	return scene && scene->await_native;
}

static bool scene_reconfigure(struct wex_window *frame, uint32_t serial, const struct wlr_box *client,
	const struct wex_layout_extent *extent, bool from_bound);

/* S2 (D6 follow-up 2): a refused layout is discarded by any transaction (B1: a layout and an interactive resize
 * alike, resize_begin), by a request for the box the group has, and with the scene */
static void
refused_clear(struct wex_scene *scene, const char *why)
{
	if (!scene->refused) return;
	scene->refused = false;
	if (scene->refused_timer) wl_event_source_timer_update(scene->refused_timer, 0);
	wlr_log(WLR_ERROR, "wex: refused layout %u discarded: %s", scene->refused_serial, why);
}

static int
refused_timer_fired(void *data)
{
	struct wex_scene *scene = data;
	if (!scene->refused || scene->resize) return 0;   /* a transaction runs: it discarded the layout as it began */
	scene->refused = false;
	struct wlr_box client = scene->refused_client;
	struct wex_layout_extent extent = scene->refused_extent;
	wlr_log(WLR_ERROR, "wex: no layout followed the refused layout %u in 4 s; running it (no second reply)",
		scene->refused_serial);
	scene_reconfigure(scene->frame, scene->refused_serial, &client, &extent, true);
	return 0;
}

static bool
frame_at_extent(struct wex_scene *scene)
{
	struct wlr_surface *surface = scene->frame->view->surface;
	return surface && surface->buffer &&
		abs(surface->current.width - scene->frame_width) <= scene->await_tolerance &&
		abs(surface->current.height - scene->frame_height) <= scene->await_tolerance;
}

static int
await_timer_fired(void *data)
{
	struct wex_scene *scene = data;
	if (scene->resize) return 0;   /* a transaction runs (it ended the waits as it began; review C1) */
	await_native_end(scene, true, false, "did not answer in 2 s; its geometry is reported");
	if (!scene->await_extent) return 0;
	/* A frame minimized during the wait commits nothing until it is restored (the driver runs no layouts while
	 * minimized): clipping now would ask the shell to follow a frame that is not running layouts (review C4). The
	 * wait ends without the clip; the restore's layout settles the frame. */
	if (scene->frame->view->minimized) {
		await_clear(scene, "the frame is minimized; no clip");
		return 0;
	}
	struct wlr_surface *surface = scene->frame->view->surface;
	wlr_log(WLR_ERROR, "wex: the frame did not reach the extent %dx%d its layout announced in 2 s (frame %dx%d, "
		"client %d,%d %dx%d); clipping the group to the frame", scene->frame_width, scene->frame_height,
		surface ? surface->current.width : 0, surface ? surface->current.height : 0,
		scene->client.x, scene->client.y, scene->client.width, scene->client.height);
	await_clear(scene, "its 2 s bound");
	if (!scene_take_native_size(scene, 0, "the frame did not reach its announced extent"))
		wex_window_drop_scene_recover(scene->frame);
	return 0;
}

/* native_serial: the layout's configure the native has not answered yet, 0 when it has */
static void
await_begin(struct wex_scene *scene, int tolerance, bool stuck, uint32_t native_serial, uint32_t group_serial)
{
	scene->await_tolerance = tolerance;
	scene->await_stuck = stuck;
	bool extent = stuck || !frame_at_extent(scene);
	if (!extent && !native_serial) return;
	if (!scene->await_timer)
		scene->await_timer = wl_event_loop_add_timer(wl_display_get_event_loop(
			scene->frame->manager->server->wl_display), await_timer_fired, scene);
	if (!scene->await_timer) return;   /* no bound possible: do not wait, the frame's next commit is checked as before */
	scene->await_extent = extent;
	scene->await_native = native_serial != 0;
	scene->await_native_serial = native_serial;
	scene->await_group_serial = group_serial;
	wl_event_source_timer_update(scene->await_timer, 2000);
}

/* BINT-3: the group is kept with the size the native client chose instead of being dropped (sway keeps a mismatching
 * answer and clips it; a drop hid the frame and could leave the native at another scale's place). The client box keeps
 * its top left and takes the native's size, clipped to the frame's area right of and below that point; the foreign
 * window's update tells the shell, whose frame follows the answer as it follows any (the next layout request then
 * matches). False when nothing of the native fits in the frame: the caller drops the group. */
static bool
scene_take_native_size(struct wex_scene *scene, float scale, const char *why)
{
	struct wlr_surface *surface = scene->frame->view->surface;
	int width = scene->native->current.width, height = scene->native->current.height;
	if (!surface || !surface->buffer || width <= 0 || height <= 0) return false;
	/* While the frame is on its way to the extent Wine announced (N3), the room is that extent's, not the lagging
	 * buffer's: clipping to it asked the shell to follow a frame that had not answered yet. */
	int frame_width = scene->await_extent ? scene->frame_width : surface->current.width;
	int frame_height = scene->await_extent ? scene->frame_height : surface->current.height;
	int room_width = frame_width - scene->client.x, room_height = frame_height - scene->client.y;
	if (room_width <= 0 || room_height <= 0) return false;
	/* The frame's margins around the client box stay what they were: the frame has not answered this layout (it may
	 * still have another scale's or state's size), and margins read from it (apply_ring) made the next transaction
	 * expect an impossible frame (1716x1036 for a maximized 1288x778, or a negative size) and time out or worse. */
	int right = scene->frame_width ? scene->frame_width - scene->client.x - scene->client.width : -1;
	int bottom = scene->frame_height ? scene->frame_height - scene->client.y - scene->client.height : -1;
	if (wex_view_fills_output(scene->frame->view) == VIEW_AXIS_BOTH && scene->laid_out_fills == VIEW_AXIS_BOTH) {
		/* A maximized frame's client box (one laid out for the maximized state; the safety cap's box is the old
		 * state's, so that one takes the native's size below) is the output's: the box stays and the native is asked
		 * for it, once per box;
		 * the frame never follows the native's own size (a maximized frame shrank to a terminal's restored size), and
		 * no foreign update tells the shell otherwise. A native that answers with a size of its own (rounding) stays
		 * inside the unchanged box. Asking again on every commit looped: labwc's xdg commit handler resets
		 * view->pending to view->current after an acknowledged commit, so pending never showed the request. */
		struct view *native = scene->native;
		/* The same answer to the same box again (every commit of a rounding native): nothing to redo. */
		if (scale <= 0 && wlr_box_equal(&scene->asked, &scene->client) &&
				width == scene->kept_width && height == scene->kept_height)
			return true;
		if (!wlr_box_equal(&scene->asked, &scene->client)) {
			scene->asked = scene->client;
			struct wlr_box geometry = {0};
			wlr_xdg_surface_get_geometry(xdg_surface_from_view(scene->frame->view), &geometry);
			view_move_resize(native, (struct wlr_box){
				scene->frame->view->pending.x + scene->client.x - geometry.x,
				scene->frame->view->pending.y + scene->client.y - geometry.y,
				scene->client.width, scene->client.height});
			wlr_log(WLR_ERROR, "wex: hosted group kept, native %dx%d asked for the maximized frame's client box %dx%d (%s)",
				width, height, scene->client.width, scene->client.height, why);
		}
		scene->laid_out_fills = wex_view_fills_output(scene->frame->view);
		keep_clear(scene);
		scene_lay_scale(scene, scale > 0 ? scale : frame_scale(scene));
		apply_ring(scene);
		if (right >= 0 && bottom >= 0) {
			scene->frame_width = scene->client.x + scene->client.width + right;
			scene->frame_height = scene->client.y + scene->client.height + bottom;
		}
		scene->kept_width = width;
		scene->kept_height = height;
		wex_scene_view_moved(scene->frame->view);
		return true;
	}
	scene->client.width = width < room_width ? width : room_width;
	scene->client.height = height < room_height ? height : room_height;
	wlr_log(WLR_ERROR, "wex: hosted group kept with the native's own size %dx%d, client %d,%d %dx%d (%s)",
		width, height, scene->client.x, scene->client.y, scene->client.width, scene->client.height, why);
	scene->laid_out_fills = wex_view_fills_output(scene->frame->view);
	keep_clear(scene);
	/* the scale the layout is for: a timed-out transaction's own (the output may have changed again meanwhile, and the
	 * next transaction scales the margins from it), else the frame's */
	scene_lay_scale(scene, scale > 0 ? scale : frame_scale(scene));
	apply_ring(scene);
	if (right >= 0 && bottom >= 0) {
		scene->frame_width = scene->client.x + scene->client.width + right;
		scene->frame_height = scene->client.y + scene->client.height + bottom;
	}
	wex_scene_view_moved(scene->frame->view);
	wex_foreign_window_update(scene->native);
	return true;
}

/* Wine's layout request is on its way: the frame was maximized, full screen or restored after the client box was laid out, or
 * the frame of a native that draws its own is smaller than the native, which always fills it. */
static bool
layout_due(struct wex_scene *scene)
{
	if (wex_view_fills_output(scene->frame->view) != scene->laid_out_fills) return true;
	struct wlr_surface *surface = scene->frame->view->surface;
	return !wex_scene_server_decorated(scene) && surface && surface->buffer &&
		(scene->client.width > surface->current.width - scene->client.x ||
		 scene->client.height > surface->current.height - scene->client.y);
}

static int
keep_timer_fired(void *data)
{
	struct wex_scene *scene = data;
	/* A transaction runs and records the state itself (the same gap as review C1); look again shortly, since a
	 * transaction that rolls back clears nothing */
	if (scene->resize) {
		if (scene->keep_since && scene->keep_timer) wl_event_source_timer_update(scene->keep_timer, 200);
		return 0;
	}
	if (scene->keep_since && layout_due(scene)) {
		wlr_log(WLR_ERROR, "wex: hosted group kept 2 s after the frame's fill state or size changed, no layout "
			"followed (safety cap)");
		keep_clear(scene);
		if (!scene_take_native_size(scene, 0, "no layout after a change of the frame"))
			wex_window_drop_scene_recover(scene->frame);
	}
	return 0;
}

/* True while the group waits for a layout request that is on its way (layout_due), at most two seconds from the first commit
 * that asks. */
static bool
keep_for_layout(struct wex_scene *scene)
{
	if (!layout_due(scene)) {
		keep_clear(scene);
		return false;
	}
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	uint64_t msec = (uint64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
	if (!scene->keep_since) {
		scene->keep_since = msec;
		if (!scene->keep_timer)
			scene->keep_timer = wl_event_loop_add_timer(wl_display_get_event_loop(
				scene->frame->manager->server->wl_display), keep_timer_fired, scene);
		if (scene->keep_timer) wl_event_source_timer_update(scene->keep_timer, 2000);
	}
	if (msec - scene->keep_since < 2000) return true;
	/* The state normally ends on its event: the layout transaction records the new state (laid_out_fills). A
	 * cap that fires means that event was missed: log it, so it shows up as a bug and not as normal operation. */
	wlr_log(WLR_ERROR, "wex: hosted group kept 2 s after the frame's fill state or size changed, no layout "
		"followed; dropping the group (safety cap)");
	keep_clear(scene);
	return false;
}

static void
native_committed(struct wl_listener *listener, void *data)
{
	struct wex_scene *scene = wl_container_of(listener, scene, native_commit);
	struct view *native = scene->native;
	/* A layout kept before its native answered (N2): commits before the answer still carry the previous layout's
	 * size and change nothing; the one that acknowledges the layout's configure is its answer, reported to the shell
	 * as such, and then handled below like any (a size of its own keeps the group with that size). */
	if (scene->await_native && !scene->resize && native->surface->buffer) {
		struct wlr_xdg_surface *xdg = wlr_xdg_surface_try_from_wlr_surface(native->surface);
		if (xdg && (int32_t)(xdg->current.configure_serial - scene->await_native_serial) < 0) return;
		await_native_end(scene, true, true, "answered the kept layout");
	}
	/* also a native that has drawn its own frame from the start: it is hosted like that (wex_scene_hostable), and the frame
	 * lays it out for full screen. One that takes its decoration over later is not at its answer; the group ends below. */
	if (scene->resize && native->surface->buffer &&
			view_get_ssd_mode(native) == LAB_SSD_MODE_NONE &&
			!(native->ssd_preference == LAB_SSD_PREF_CLIENT && scene->restore_decor != LAB_SSD_MODE_NONE)) {
		resize_native_committed(scene);
		resize_hold(scene);
		if (native->output) wlr_output_schedule_frame(native->output->wlr_output);
		return;
	}
	/* The frame was maximized or restored after the client box was laid out: the native client answers the state
	 * change (set_maximized on it, view_maximize) with a commit at a size of its own before Wine's layout request for
	 * the new state arrives, and the request is on its way (the frame's state and its rectangle go out together).
	 * Keep the group; the request runs the layout transaction (wex_scene_reconfigure), which records the new state.
	 * Dropping it here left a restored hosted frame at the maximized size (B208 b). A safety cap, not what correctness depends on: from
	 * the first such commit the group is kept for at most two seconds, the transaction's own timeout; a request that
	 * never comes (or a native that never answers the restore, KNOWN_BUGS B215) ends here as it did before, with the drop
	 * below, and logs. */
	if (keep_for_layout(scene)) return;
	/* An output scale change in progress: the native client commits at the new scale with a size of its own before
	 * Wine's layout request for that scale arrives (the shell converts the frame first). Keep the group; the request
	 * runs the layout transaction (wex_scene_reconfigure), which takes the size the client chooses. Dropping it here
	 * left the native at the other scale's logical place, and the re-adoption cannot move it. */
	if (native->surface->buffer && frame_scale_changed(scene) &&
			view_get_ssd_mode(native) == LAB_SSD_MODE_NONE &&
			!(native->ssd_preference == LAB_SSD_PREF_CLIENT && scene->restore_decor != LAB_SSD_MODE_NONE)) {
		wlr_log(WLR_DEBUG, "Hosted group kept across a scale change: native %dx%d client %dx%d",
			native->current.width, native->current.height, scene->client.width, scene->client.height);
		change_arm(scene);   /* S3: bounded when no layout follows */
		return;
	}
	if (!native->surface->buffer || native->current.width != scene->client.width ||
			native->current.height != scene->client.height ||
			view_get_ssd_mode(native) != LAB_SSD_MODE_NONE ||
			(native->ssd_preference == LAB_SSD_PREF_CLIENT &&
			 scene->restore_decor != LAB_SSD_MODE_NONE)) {
		/* only a size of its own is recovered: a lost buffer or a decoration of its own ends the group */
		bool own_size = native->surface->buffer && view_get_ssd_mode(native) == LAB_SSD_MODE_NONE &&
			!(native->ssd_preference == LAB_SSD_PREF_CLIENT && scene->restore_decor != LAB_SSD_MODE_NONE);
		if (!own_size) wex_window_drop_scene(scene->frame);
		else if (!scene_take_native_size(scene, 0, "a size of its own"))
			wex_window_drop_scene_recover(scene->frame);
	}
}

/* Both mapped with a buffer, a box that is not empty, and a native that draws its own decorations or has none only for
 * a box that is the whole frame (it is shown as the frame, nothing of Wine's frame around it). The adoptions (BINT-3,
 * BINT-5) configure the native to the box only when this holds: a native that could never be hosted at the box keeps
 * its own size instead of being resized to it and then left detached. The box inside the frame and the native's size
 * are left to wex_scene_create: the frame may still be on its way to the box, and the native is being asked for it. */
bool
wex_scene_hostable(struct wex_window *frame, struct view *native, const struct wlr_box *client)
{
	struct view *view = frame->view;
	if (!view || !native || !view->mapped || !native->mapped || !view->surface || !native->surface
			|| !view->surface->buffer || !native->surface->buffer
			|| client->x < 0 || client->y < 0 || client->width <= 0 || client->height <= 0)
		return false;
	if ((native->ssd_preference == LAB_SSD_PREF_CLIENT || view_get_ssd_mode(native) == LAB_SSD_MODE_NONE)
			&& (client->x || client->y || client->width != view->surface->current.width
				|| client->height != view->surface->current.height))
		return false;
	return true;
}

struct wex_scene *
wex_scene_create(struct wex_window *frame, struct view *native,
		const struct wlr_box *client, uint32_t configure_serial)
{
	struct view *view = frame->view;
	if (!wex_scene_hostable(frame, native, client)
			|| client->width > view->surface->current.width - client->x
			|| client->height > view->surface->current.height - client->y
			|| native->current.width != client->width || native->current.height != client->height) {
		wlr_log(WLR_DEBUG, "Hosted group not ready: frame mapped=%d buffer=%d size=%dx%d native mapped=%d buffer=%d size=%dx%d client=%d,%d %dx%d",
			view && view->mapped, view && view->surface && view->surface->buffer,
			view && view->surface ? view->surface->current.width : 0,
			view && view->surface ? view->surface->current.height : 0,
			native->mapped, native->surface && native->surface->buffer,
			native->current.width, native->current.height,
			client->x, client->y, client->width, client->height);
		return NULL;
	}
	struct wlr_scene_buffer *root = wex_surface_find_buffer(&view->content_tree->node, view->surface);
	struct wlr_scene_buffer *native_root = wex_surface_find_buffer(&native->content_tree->node, native->surface);
	if (!root || !native_root) {
		return NULL;
	}
	struct wex_scene *scene = znew(*scene);
	scene->frame = frame;
	scene->native = native;
	scene->client = *client;
	scene->laid_out_fills = wex_view_fills_output(scene->frame->view);
	keep_clear(scene);
	scene_lay_scale(scene, frame_scale(scene));
	scene->restore_decor = view_get_ssd_mode(native);
	watch_buffer(&scene->root, root);
	watch_buffer(&scene->native_root, native_root);
	scene->root.owner = scene;
	scene->native_root.owner = scene;
	scene->ring_tree = wlr_scene_tree_create(view->scene_tree);
	if (!scene->ring_tree) {
		wl_list_remove(&scene->root.destroy.link);
		wl_list_remove(&scene->native_root.destroy.link);
		free(scene);
		return NULL;
	}
	for (unsigned i = 0; i < 4; ++i) {
		struct wlr_scene_buffer *piece = wex_surface_piece_create(scene->ring_tree, view->surface);
		if (!piece) {
			wlr_scene_node_destroy(&scene->ring_tree->node);
			wl_list_remove(&scene->root.destroy.link);
			wl_list_remove(&scene->native_root.destroy.link);
			free(scene);
			return NULL;
		}
		watch_buffer(&scene->ring[i], piece);
		node_descriptor_create(&piece->node, LAB_NODE_DESC_VIEW, view);
		piece->point_accepts_input = ring_accepts_input;
	}
	scene->restore_parent = native->scene_tree->node.parent;
	scene->parent_destroy.notify = parent_destroyed;
	wl_signal_add(&scene->restore_parent->node.events.destroy, &scene->parent_destroy);
	scene->commit.notify = frame_committed;
	wl_signal_add(&view->surface->events.commit, &scene->commit);
	scene->native_frame_done.notify = native_frame_done;
	wl_signal_add(&native_root->events.frame_done, &scene->native_frame_done);
	scene->native_root.extra = &scene->native_frame_done;
	/* attached after the first apply_ring below: that disables the frame's root (and attaching asserts) */
	scene->focus_change.notify = focus_changed;
	wl_signal_add(&native->server->seat.seat->keyboard_state.events.focus_change, &scene->focus_change);
	scene->native_commit.notify = native_committed;
	wl_signal_add(&native->surface->events.commit, &scene->native_commit);
	/* Decoration observers must see the prepared replacement before SSD is
	 * hidden. Otherwise an intermediate NONE snapshot looks like a CSD change
	 * to a shell, even though the following snapshot reports SERVER again.
	 * All allocations/listeners are ready and no fallible operation remains. */
	/* BINT-24: a native that was full screen or maximized on its own before it was hosted (foot --fullscreen: its request
	 * came before any frame) hands the state over: the frame decides from here, and the shell is told as for a request
	 * made after the adoption. */
	uint32_t handover = (native->fullscreen ? 1 : 0) | (native->maximized != VIEW_AXIS_NONE ? 2 : 0) |
		(native->born_minimized ? 4 : 0);   /* BINT-34 */
	/* with no v20 observer (a shell that is restarting, a v19 one) nobody could be told: the native keeps its own state
	 * rather than losing it silently */
	if (handover && !wex_foreign_can_request_state(native)) {
		handover = 0;
		/* nobody to hand the minimize to (BINT-34): it is applied here, the native has no minimized state of its own */
		if (native->born_minimized) {
			view_minimize(native, true);
		}
	}
	/* A group that is made again: the native may have "maximized" from the frame, not from itself. It is no request then,
	 * and the frame may have changed since; the native is told below. */
	bool tell_state = view->fullscreen || view->maximized != VIEW_AXIS_NONE || native->maximized_by_frame;
	if (tell_state) {
		handover &= ~2u;
	}
	if (handover & 1) {
		view_set_fullscreen(native, false);
	}
	if (handover & 2) {
		view_maximize(native, VIEW_AXIS_NONE, false);
	}
	native->born_minimized = false;
	frame->scene = scene;
	native->wex_geometry_serial = configure_serial;
	view_set_ssd_mode(native, LAB_SSD_MODE_NONE);
	wlr_scene_node_reparent(&native->scene_tree->node, view->scene_tree);
	struct wlr_box geometry = {0};
	wlr_xdg_surface_get_geometry(xdg_surface_from_view(view), &geometry);
	wlr_scene_node_set_position(&native->scene_tree->node, client->x - geometry.x, client->y - geometry.y);
	wlr_scene_node_set_enabled(&view->scene_tree->node, true);
	apply_ring(scene);
	wex_surface_voter_attach(&scene->voter, frame->manager->server->scene, native_root, view->surface);
	/* the frame tells its state when it changes, and this one has changed before */
	if (tell_state) {
		view_tell_hosted_state(view, native, wex_scene_server_decorated(scene));
		/* restored while there was no group: the size asked last is still the maximized one, and a client that is behind
		 * would answer with it */
		struct wlr_xdg_surface *xdg = wlr_xdg_surface_try_from_wlr_surface(native->surface);
		if (xdg && xdg->toplevel && !view->fullscreen && view->maximized == VIEW_AXIS_NONE) {
			wlr_xdg_toplevel_set_size(xdg->toplevel, client->width, client->height);
		}
	}
	if (handover) {
		wex_foreign_request_state(native, handover, 1);
	}
	return scene;
}

void
wex_scene_destroy(struct wex_scene *scene)
{
	if (scene->resize) resize_finish(scene, WEX_WINDOW_V1_RESIZE_STAGE_FAILED);
	wex_window_release_pointer_capture(scene->frame);
	wl_list_remove(&scene->focus_change.link);
	wl_list_remove(&scene->native_commit.link);
	struct view *native = scene->native;
	native->wex_geometry_serial = 0;
	struct wlr_scene_tree *parent = scene->restore_parent;
	if (!parent) parent = native->server->workspaces.current->tree;
	/* While grouped the native view sits under the frame, at the frame's client origin; the view's own x and y keep the
	 * place it had before the group (another scale's logical coordinates after an output scale change). Leave the native
	 * window where the user sees it, so a re-adoption and the frame that follows the native client start from there. */
	int lx = native->current.x, ly = native->current.y;
	if (wlr_scene_node_coords(&native->scene_tree->node, &lx, &ly) && native->mapped) {
		int px = 0, py = 0;
		wlr_scene_node_coords(&parent->node, &px, &py);
		native->current.x = native->pending.x = lx;
		native->current.y = native->pending.y = ly;
		lx -= px;
		ly -= py;
	} else {
		lx = native->current.x;
		ly = native->current.y;
	}
	wlr_scene_node_reparent(&native->scene_tree->node, parent);
	wlr_scene_node_set_position(&native->scene_tree->node, lx, ly);
	if (scene->restore_parent) wl_list_remove(&scene->parent_destroy.link);
	wl_list_remove(&scene->commit.link);
	if (scene->native_frame_done.notify) wl_list_remove(&scene->native_frame_done.link);
	wex_surface_voter_detach(&scene->voter);
	if (scene->root.buffer) {
		wl_list_remove(&scene->root.destroy.link);
		if (scene->frame->view) wex_surface_show_root(scene->root.buffer, scene->frame->view->content_tree);
		else wlr_scene_node_set_enabled(&scene->root.buffer->node, true);
	}
	if (scene->native_root.buffer) wl_list_remove(&scene->native_root.destroy.link);
	wlr_scene_node_destroy(&scene->ring_tree->node);
	view_set_ssd_mode(native, native->ssd_preference == LAB_SSD_PREF_CLIENT ? LAB_SSD_MODE_NONE : scene->restore_decor);
	/* The proxy is obsolete until a new prepared group is committed. */
	if (scene->frame->view) wlr_scene_node_set_enabled(&scene->frame->view->scene_tree->node, false);
	if (scene->keep_timer) wl_event_source_remove(scene->keep_timer);
	if (scene->await_timer) wl_event_source_remove(scene->await_timer);
	if (scene->refused_timer) wl_event_source_remove(scene->refused_timer);
	if (scene->change_timer) wl_event_source_remove(scene->change_timer);
	free(scene);
}

struct view *
wex_scene_native(struct wex_scene *scene)
{
	return scene->native;
}
bool
wex_scene_matches(struct wex_scene *scene, const struct wlr_box *client)
{
	return wlr_box_equal(&scene->client, client);
}
bool
wex_scene_is_resizing(struct wex_scene *scene)
{
	return scene && scene->resize != NULL;
}
void
wex_scene_latest_client(struct wex_scene *scene, struct wlr_box *client, uint32_t *serial, bool *has_serial)
{
	if (scene->resize && scene->resize->automatic) {
		*client = scene->resize->client;
		*serial = scene->resize->group_serial;
		*has_serial = true;
	} else if (scene->await_native) {
		/* a layout kept before its native answered: the box is that layout's, and so is the serial (the native's
		 * still names the previous layout until it answers; review C3) */
		*client = scene->client;
		*serial = scene->await_group_serial;
		*has_serial = true;
	} else {
		*client = scene->client;
		*serial = scene->native->wex_geometry_serial;
		*has_serial = *serial != 0;
	}
}
void
wex_scene_before_apply_geometry(struct view *view,
		int old_width, int old_height, int new_width, int new_height)
{
	struct wex_scene *scene = view->wex_foreign_frame
		? view->wex_foreign_frame->scene : NULL;
	if (!scene) {
		view->wex_geometry_serial = 0;
		return;
	}
	if (scene->resize) {
		struct resize_transaction *resize = scene->resize;
		if (!resize->automatic) {
			view->wex_geometry_serial = 0;
			return;
		}
		struct wlr_xdg_surface *xdg = view->surface
			? wlr_xdg_surface_try_from_wlr_surface(view->surface) : NULL;
		if (xdg) {
			if (resize->acknowledged &&
					(int32_t)(xdg->current.configure_serial - resize->configure_serial) >= 0) {
				view->wex_geometry_serial = resize->group_serial;
			} else if (new_width != old_width || new_height != old_height) {
				view->wex_geometry_serial = 0;
			}
		} else {
			if (new_width == resize->requested.width &&
					new_height == resize->requested.height) {
				view->wex_geometry_serial = resize->group_serial;
			} else if (new_width != old_width || new_height != old_height) {
				view->wex_geometry_serial = 0;
			}
		}
		return;
	}
	if (new_width != old_width || new_height != old_height) {
		view->wex_geometry_serial = 0;
	}
}
bool
wex_scene_server_decorated(struct wex_scene *scene)
{
	return scene->restore_decor != LAB_SSD_MODE_NONE;
}
struct view *
wex_scene_group_root(struct view *view)
{
	if (view->wex_foreign_frame && view->wex_foreign_frame->scene)
		return view->wex_foreign_frame->view;
	return view;
}

bool
wex_scene_places_view(struct view *view)
{
	struct wex_scene *scene = view->wex_foreign_frame ? view->wex_foreign_frame->scene : NULL;
	return scene && scene->native == view && scene->frame->view &&
		view->scene_tree->node.parent == scene->frame->view->scene_tree;
}

void
wex_scene_view_moved(struct view *view)
{
	struct wex_scene *scene = view->wex_window ? view->wex_window->scene :
		view->wex_foreign_frame ? view->wex_foreign_frame->scene : NULL;
	if (!scene) return;
	if (scene->resize) {
		/* RESNAP review (a'): the frame moved during a layout (a restore's move arrives while its layout runs). The native's
		 * logical place moves with it: its place after the transaction, the frame's pending position plus the layout's
		 * client offset, so what it reports (its answer, untagged) is on screen where the frame puts it, and the shell can
		 * follow its size within the transaction. Assigned directly, as wex_scene_destroy does: view_move would move the
		 * held scene nodes. Interactive transactions keep theirs (the edges and the answer place them). */
		struct resize_transaction *resize = scene->resize;
		if (resize->automatic && view == scene->frame->view) {
			struct wlr_box geometry = {0};
			wlr_xdg_surface_get_geometry(xdg_surface_from_view(view), &geometry);
			int x = view->pending.x + resize->client.x - geometry.x;
			int y = view->pending.y + resize->client.y - geometry.y;
			if (resize->requested.x != x || resize->requested.y != y) {
				struct view *native = scene->native;
				resize->requested.x = resize->actual.x = x;
				resize->requested.y = resize->actual.y = y;
				native->current.x = native->pending.x = x;
				native->current.y = native->pending.y = y;
				/* after the answer, the place changed under it: one update (before it, the answer's commit sends it) */
				if (resize->ready) wex_foreign_window_update(native);
			}
		}
		resize_hold(scene);
		return;
	}
	/* Parent scene movement is immediate; configure supplies matching native
	 * logical geometry and keeps foreign-toplevel observations consistent. */
	struct view *frame = scene->frame->view;
	struct wlr_box geometry = {0};
	wlr_xdg_surface_get_geometry(xdg_surface_from_view(frame), &geometry);
	int x = frame->current.x + scene->client.x - geometry.x;
	int y = frame->current.y + scene->client.y - geometry.y;
	wlr_scene_node_set_position(&scene->native->scene_tree->node, scene->client.x - geometry.x, scene->client.y - geometry.y);
	if (view == frame && (scene->native->pending.x != x || scene->native->pending.y != y)) {
		view_move(scene->native, x, y);
	}
}

void
wex_scene_view_minimized(struct view *view, bool minimized)
{
	struct wex_scene *scene = view->wex_window ? view->wex_window->scene :
		view->wex_foreign_frame ? view->wex_foreign_frame->scene : NULL;
	if (!scene && !minimized && view->wex_window && view->wex_window->adopt_on_restore) {
		wex_window_frame_restored(view->wex_window);
		return;
	}
	if (!scene || scene->state_sync) return;
	if (minimized && scene->resize) resize_rollback(scene);
	scene->state_sync = true;
	view_minimize(view == scene->native ? scene->frame->view : scene->native, minimized);
	scene->state_sync = false;
	/* Test hook (wayland-group-drop-cases.sh MINDROP=1, BINT-6): WEX_TEST_DROP_MINIMIZED=1 drops the group the
	 * compositor's way as the frame is minimized; the adoption that follows must end within its 2 s bound and report the
	 * native's geometry, though the frame is minimized. Unset: nothing happens. */
	if (minimized && getenv("WEX_TEST_DROP_MINIMIZED")) {
		wlr_log(WLR_ERROR, "wex: test hook: dropping the hosted group as the frame is minimized");
		wex_window_drop_scene_recover(scene->frame);
	}
}

static void
resize_event(struct wex_window *frame, uint32_t serial, uint32_t stage,
		uint32_t configure_serial, const struct wlr_box *rect)
{
	struct wlr_box empty = {0};
	if (!rect) rect = &empty;
	wex_window_v1_send_foreign_resize(frame->resource, serial, stage,
		configure_serial, rect->x, rect->y, rect->width, rect->height);
}

static bool
snapshot_accepts_input(struct wlr_scene_buffer *buffer, double *sx, double *sy)
{
	/* The transaction requires frame capture. A snapshot must never deliver
	 * input to a different/current native surface behind its old pixels. */
	return false;
}

static bool
snapshot_create(struct resize_snapshot *snapshot, struct wlr_scene_buffer *live,
		struct wlr_surface *surface)
{
	if (!surface->buffer) return false;
	snapshot->buffer = wlr_buffer_lock(&surface->buffer->base);
	snapshot->node = wlr_scene_buffer_create(live->node.parent, snapshot->buffer);
	if (!snapshot->node) {
		wlr_buffer_unlock(snapshot->buffer);
		snapshot->buffer = NULL;
		return false;
	}
	wlr_scene_buffer_set_source_box(snapshot->node, &live->src_box);
	wlr_scene_buffer_set_dest_size(snapshot->node, live->dst_width, live->dst_height);
	wlr_scene_buffer_set_transform(snapshot->node, live->transform);
	wlr_scene_buffer_set_opacity(snapshot->node, live->opacity);
	wlr_scene_buffer_set_filter_mode(snapshot->node, live->filter_mode);
	wlr_scene_buffer_set_opaque_region(snapshot->node, &live->opaque_region);
	wlr_scene_node_set_position(&snapshot->node->node, live->node.x, live->node.y);
	wlr_scene_node_set_enabled(&snapshot->node->node, live->node.enabled);
	wlr_scene_node_place_above(&snapshot->node->node, &live->node);
	snapshot->node->point_accepts_input = snapshot_accepts_input;
	return true;
}

static void
snapshot_destroy(struct resize_snapshot *snapshot)
{
	if (snapshot->node) wlr_scene_node_destroy(&snapshot->node->node);
	if (snapshot->buffer) wlr_buffer_unlock(snapshot->buffer);
}

static void
resize_hold(struct wex_scene *scene)
{
	struct resize_transaction *resize = scene->resize;
	if (!resize) return;
	for (unsigned i = 0; i < 4; ++i)
		wlr_scene_node_set_enabled(&scene->ring[i].buffer->node, false);
	wex_surface_hide_root(scene->root.buffer, scene->frame->view->content_tree);
	wex_surface_hide_root(scene->native_root.buffer, scene->native->content_tree);
	wlr_scene_node_set_position(&scene->native->scene_tree->node, resize->native_x, resize->native_y);
	wlr_scene_node_set_position(&scene->frame->view->scene_tree->node,
		resize->frame_x, resize->frame_y);
	wlr_scene_node_set_position(&scene->frame->view->content_tree->node,
		resize->frame_content_x, resize->frame_content_y);
	/* The retained picture is inside the tree that wlr_scene_xdg_surface moves by the native's present window geometry. A
	 * native that has given up its shadow for this layout has another one than the picture. */
	struct wlr_box geometry = resize->native_geometry;
	struct wlr_xdg_surface *xdg = scene->native->surface ?
		wlr_xdg_surface_try_from_wlr_surface(scene->native->surface) : NULL;
	if (xdg) {
		wlr_xdg_surface_get_geometry(xdg, &geometry);
	}
	wlr_scene_node_set_position(&scene->native->content_tree->node,
		resize->native_content_x + geometry.x - resize->native_geometry.x,
		resize->native_content_y + geometry.y - resize->native_geometry.y);
}

static void
resize_frame_done(struct wl_listener *listener, void *data)
{
	struct resize_transaction *resize = wl_container_of(listener, resize, frame_done);
	struct wlr_scene_output *output = resize->native.node->primary_output;
	/* Disabling the live roots can send wl_surface.leave even though their
	 * retained buffers are still visible. Reassert that visible output before
	 * frame callbacks: clients such as foot suspend rendering after leave. */
	if (output) {
		wlr_surface_send_enter(resize->scene->native->surface, output->output);
		wlr_surface_send_enter(resize->scene->frame->view->surface, output->output);
	}
	wlr_surface_send_frame_done(resize->scene->native->surface, data);
	wlr_surface_send_frame_done(resize->scene->frame->view->surface, data);
}

static void
resize_finish(struct wex_scene *scene, uint32_t stage)
{
	struct resize_transaction *resize = scene->resize;
	scene->resize = NULL;
	if (resize->timeout) wl_event_source_remove(resize->timeout);
	wl_list_remove(&resize->ack.link);
	wl_list_remove(&resize->frame_done.link);
	for (unsigned i = 0; i < 4; ++i) snapshot_destroy(&resize->ring[i]);
	snapshot_destroy(&resize->native);
	if (scene->native_root.buffer)
		wex_surface_show_root(scene->native_root.buffer, scene->native->content_tree);
	struct view *views[] = {scene->frame->view, scene->native};
	for (unsigned i = 0; i < 2; ++i) {
		if (!views[i] || !views[i]->surface) continue;
		if (!wlr_xdg_surface_try_from_wlr_surface(views[i]->surface)) continue; /* The role may already be gone during native teardown. */
		/* wlr_scene_xdg_surface takes the window geometry's offset (a shadow the client draws) off inside this tree */
		wlr_scene_node_set_position(&views[i]->content_tree->node, 0, 0);
	}
	/* The frame's node was held at its place from before the transaction (resize_hold) while the frame itself may have
	 * moved meanwhile: a restore from maximized moves it as the layout request is made (the view's move arrives during
	 * the transaction and only held the nodes). Put it where the view is wanted, or the frame and the native client that
	 * is placed relative to it stay at the old place, also when the transaction ends by its timeout and the group is
	 * dropped (B208 b). That is the pending position (current follows the frame's next commit, which sets the node
	 * again), for a completed or failed transaction; a rollback (CANCELLED) only re-configures the native client and
	 * does not move the frame, so the frame is where it is: current. */
	if (scene->frame->view && scene->frame->view->scene_tree) {
		struct view *frame_view = scene->frame->view;
		bool cancelled = stage == WEX_WINDOW_V1_RESIZE_STAGE_CANCELLED;
		wlr_scene_node_set_position(&frame_view->scene_tree->node,
			cancelled ? frame_view->current.x : frame_view->pending.x,
			cancelled ? frame_view->current.y : frame_view->pending.y);
	}
	if (resize->automatic && resize->no_reply) {
		wlr_log(WLR_ERROR, "wex: the refused layout %u run by its bound ends (no second reply)", resize->group_serial);
	} else if (resize->automatic) {
		wex_window_v1_send_configured_foreign(scene->frame->resource, resize->group_serial,
			stage == WEX_WINDOW_V1_RESIZE_STAGE_COMPLETE ?
			WEX_WINDOW_V1_GROUP_STATUS_ACTIVE : WEX_WINDOW_V1_GROUP_STATUS_NOT_READY);
	} else {
		resize_event(scene->frame, resize->serial, stage, resize->configure_serial,
			&resize->actual);
	}
	free(resize);
}

/* How long a native has to draw after it acknowledged a layout with a commit that has no content. foot does that when the
 * size asked for makes no difference to it (less than a cell, or a rounding at a fractional scale); others may draw later. */
#define KEPT_SIZE_MSEC 150

static int
resize_timeout(void *data)
{
	struct wex_scene *scene = data;
	if (scene->resize->kept_size && !scene->resize->ready) {
		/* the native had time to draw and did not: it keeps its size, and that is its answer */
		scene->resize->kept_size = false;
		scene->resize->ready = true;
		scene->resize->actual = scene->native->current;
		wl_event_source_timer_update(scene->resize->timeout, 2000 - KEPT_SIZE_MSEC);
		reconfigure_commit(scene);
		return 0;
	}
	if (!scene->resize->automatic && !scene->resize->rollback) {
		resize_rollback(scene);
		return 0;
	}
	/* The transaction keeps its bound: a native that never answers cannot hold the layout. The layout goes on without
	 * its answer (the requested box for an automatic one, the original for a rollback) and the group is kept with the
	 * size the native has (BINT-3); dropping it hid the frame. */
	struct wlr_surface *frame_surface = scene->frame->view->surface;
	wlr_log(scene->resize->passed_by ? WLR_INFO : WLR_ERROR, "wex: layout transaction %s%s (native acknowledged %d, ready %d, %dx%d; frame seen %d, "
		"%dx%d for %dx%d; client %d,%d %dx%d); continuing without the missing answer",
		scene->resize->passed_by ? "passed by " : "timed out", scene->resize->passed_by ? scene->resize->passed_by : "",
		scene->resize->acknowledged, scene->resize->ready,
		scene->native->current.width, scene->native->current.height, scene->resize->frame_seen,
		frame_surface ? frame_surface->current.width : 0, frame_surface ? frame_surface->current.height : 0,
		scene->resize->frame_width, scene->resize->frame_height,
		scene->resize->client.x, scene->resize->client.y, scene->resize->client.width, scene->resize->client.height);
	bool automatic = scene->resize->automatic;
	bool frame_missing = frame_surface && (!scene->resize->frame_seen ||
		abs(frame_surface->current.width - scene->resize->frame_width) > scene->resize->extent_tolerance + 1 ||
		abs(frame_surface->current.height - scene->resize->frame_height) > scene->resize->extent_tolerance + 1);
	/* N2 (D6 follow-up 1): the frame did not answer, but Wine announced the extent it is committing for this layout, so
	 * the group has a consistent frame to keep: the requested box and that extent, not clipped to the lagging buffer.
	 * The frame is waited for (N3, bounded). */
	if (automatic && frame_missing && scene->resize->has_extent) {
		struct resize_transaction *resize = scene->resize;
		struct view *native = scene->native;
		bool maximized = wex_view_fills_output(scene->frame->view) == VIEW_AXIS_BOTH;
		int tolerance = resize->extent_tolerance;
		bool stuck = resize->test_stuck;
		bool answered = resize->ready;   /* read before resize_finish frees the transaction */
		struct wlr_box wine_client = resize->wine_client;
		/* an xdg native that has not answered is waited for by its configure serial; an XWayland one has none, and its
		 * geometry is reported as before */
		uint32_t native_serial = answered ? 0 : resize->configure_serial;
		uint32_t group_serial = resize->group_serial;
		scene->client = resize->client;
		scene->frame_width = resize->frame_width;
		scene->frame_height = resize->frame_height;
		scene->extent_known = true;
		float layout_scale = resize->scale;
		resize_finish(scene, WEX_WINDOW_V1_RESIZE_STAGE_COMPLETE);   /* ACTIVE: the group exists at Wine's box */
		scene_lay_scale(scene, layout_scale);
		scene->laid_out_fills = wex_view_fills_output(scene->frame->view);
		keep_clear(scene);
		if (maximized) scene->asked = scene->client;   /* the transaction asked the native for this box already */
		/* A native of its own size outside a maximized frame: the box takes it with the request's margins (the shell
		 * follows the native, never the lagging frame). A maximized box stays; a native inside it stays inside. */
		/* Only an answer counts as the native's own size: a native that has not committed after this layout's configure
		 * (the transaction's ready) still has the previous layout's size (a restore from maximized found 1278x741 for a
		 * 240x169 box and kept that); it was asked for the box and native_committed takes its answer. */
		bool own_size = !maximized && answered && native->surface && native->surface->buffer &&
			native->current.width > 0 && native->current.height > 0 &&
			(native->current.width != scene->client.width || native->current.height != scene->client.height);
		if (own_size) {
			int right = scene->frame_width - scene->client.x - scene->client.width;
			int bottom = scene->frame_height - scene->client.y - scene->client.height;
			scene->client.width = native->current.width;
			scene->client.height = native->current.height;
			scene->frame_width = scene->client.x + scene->client.width + right;
			scene->frame_height = scene->client.y + scene->client.height + bottom;
		}
		wlr_log(WLR_ERROR, "wex: layout kept before the frame answered: client %d,%d %dx%d in the announced frame %dx%d%s",
			scene->client.x, scene->client.y, scene->client.width, scene->client.height,
			scene->frame_width, scene->frame_height, own_size ? " (the native's own size)" : "");
		/* the native's geometry is withheld from here (wex_scene_withholds_native) until it answers: the move below
		 * puts its old size at the kept box's place */
		await_begin(scene, tolerance, stuck, native_serial, group_serial);
		apply_ring(scene);
		wex_scene_view_moved(scene->frame->view);
		/* The shell follows the native: told when the kept box is not the one Wine asked for (the native's own size, now
		 * or taken during the transaction), so the frame is resized around it and Wine's next layout matches. */
		if (own_size || !wlr_box_equal(&scene->client, &wine_client)) wex_foreign_window_update(native);
		return 0;
	}
	/* The frame did not answer (no commit at the size this layout implies) and its extent is not known (a request
	 * without one): the group has no consistent frame to keep, and a group kept with a frame of another size or state
	 * drifted until every later transaction timed out as well (forced drop at transaction 7 of
	 * wayland-group-drop-cases.sh, waylanddpi). Adopt it again instead (the previous commit): that waits for a frame, a
	 * box and a native that agree. Only a native that did not answer is kept. */
	if (frame_missing) {
		wex_window_drop_scene_recover(scene->frame);
		return 0;
	}
	if (automatic) {
		/* the requested layout, with the frame size it implies (the margins the next transaction scales) */
		scene->client = scene->resize->client;
		scene->frame_width = scene->resize->frame_width;
		scene->frame_height = scene->resize->frame_height;
		scene->extent_known = scene->resize->has_extent;
	}
	float layout_scale = automatic ? scene->resize->scale : 0;
	resize_finish(scene, automatic ? WEX_WINDOW_V1_RESIZE_STAGE_COMPLETE : WEX_WINDOW_V1_RESIZE_STAGE_FAILED);
	if (!scene_take_native_size(scene, layout_scale, "transaction timeout"))
		wex_window_drop_scene_recover(scene->frame);
	return 0;
}

static void
resize_configure(struct wex_scene *scene, uint32_t stage)
{
	struct resize_transaction *resize = scene->resize;
	resize->acknowledged = resize->ready = resize->kept_size = false;
	/* Keep the xdg serial independent of the controller serial. Calling set_size
	 * explicitly also sends a fresh configure for same-sized rollback requests.
	 * XWayland instead confirms its configured size with a surface commit. */
	struct wlr_xdg_surface *xdg = wlr_xdg_surface_try_from_wlr_surface(scene->native->surface);
	/* RESNAP review (b): a layout that asks the native for the size it already has, with no configure of ours outstanding
	 * (none sent and unacknowledged, none scheduled), has its answer already: the native has nothing new to commit, and
	 * waiting for a commit ended such a transaction in its timeout (the second and third layouts of a restore whose native
	 * snapped). No configure is sent; the transaction waits for the frame only. A native that still owes an answer to an
	 * earlier configure is not at its answer, so the condition is strict. Layouts only: an interactive resize or a
	 * rollback always configures. */
	if (resize->automatic && !resize->rollback && xdg && scene->native->surface->buffer &&
			wl_list_empty(&xdg->configure_list) && !xdg->configure_idle &&
			scene->native->current.width == resize->requested.width &&
			scene->native->current.height == resize->requested.height) {
		resize->configure_serial = xdg->current.configure_serial;
		view_move_resize(scene->native, resize->requested);
		resize->acknowledged = resize->ready = true;
		resize->actual = resize->requested;
		wlr_log(WLR_ERROR, "wex: layout %u asks the native for its own size %dx%d: answered at once, no configure",
			resize->group_serial, resize->requested.width, resize->requested.height);
		wl_event_source_timer_update(resize->timeout, 2000);
		resize_hold(scene);
		return;
	}
	resize->configure_serial = xdg ? wlr_xdg_toplevel_set_size(
		xdg->toplevel, resize->requested.width, resize->requested.height) : 0;
	view_move_resize(scene->native, resize->requested);
	if (!resize->automatic)
		resize_event(scene->frame, resize->serial, stage, resize->configure_serial,
			&resize->requested);
	wl_event_source_timer_update(resize->timeout, 2000);
	resize_hold(scene);
}

static void
resize_rollback(struct wex_scene *scene)
{
	struct resize_transaction *resize = scene->resize;
	if (!resize || resize->rollback || resize->automatic) return;
	resize->rollback = true;
	resize->requested = resize->original;
	resize->edges = 0;
	resize_configure(scene, WEX_WINDOW_V1_RESIZE_STAGE_ROLLING_BACK);
}

void
wex_scene_capture_lost(struct wex_scene *scene)
{
	resize_rollback(scene);
}

static void
resize_ack(struct wl_listener *listener, void *data)
{
	struct resize_transaction *resize = wl_container_of(listener, resize, ack);
	struct wlr_xdg_surface_configure *configure = data;
	/* A newer configure may carry the same size plus activation state. An
	 * acknowledgement of a superseded configure cannot satisfy the new request. */
	if (!resize->acknowledged && (int32_t)(configure->serial - resize->configure_serial) >= 0) {
		resize->acknowledged = true;
		if (!resize->automatic)
			resize_event(resize->scene->frame, resize->serial, WEX_WINDOW_V1_RESIZE_STAGE_ACKNOWLEDGED,
				resize->configure_serial, &resize->requested);
	}
}

static void
resize_native_committed(struct wex_scene *scene)
{
	struct resize_transaction *resize = scene->resize;
	struct wlr_xdg_surface *xdg = wlr_xdg_surface_try_from_wlr_surface(scene->native->surface);
	uint32_t content = WLR_SURFACE_STATE_BUFFER | WLR_SURFACE_STATE_SURFACE_DAMAGE |
		WLR_SURFACE_STATE_BUFFER_DAMAGE | WLR_SURFACE_STATE_VIEWPORT |
		WLR_SURFACE_STATE_SCALE | WLR_SURFACE_STATE_TRANSFORM;
	if (xdg) {
		if (!resize->acknowledged ||
				(int32_t)(xdg->current.configure_serial - resize->configure_serial) < 0) return;
	} else {
		/* XWayland has no xdg configure acknowledgement. For real xterm,
		 * readiness is its content commit at the requested, hint-constrained
		 * dimensions. Old-size damage cannot complete a new transaction. */
		if (scene->native->current.width != resize->requested.width ||
				scene->native->current.height != resize->requested.height) return;
	}
	/* Forward readiness still needs a content response. For rollback only,
	 * an acknowledged state commit can confirm the exact retained original
	 * buffer and dimensions: there is no new size or content to publish.
	 * A different buffer, geometry or unacknowledged configure cannot use
	 * this path. In particular, a bare ack request is never sufficient. */
	bool original_buffer = resize->rollback && scene->native->surface->buffer &&
		&scene->native->surface->buffer->base == resize->native.buffer &&
		scene->native->current.width == resize->original.width &&
		scene->native->current.height == resize->original.height;
	if (!(scene->native->surface->current.committed & content) && !original_buffer) {
		if (xdg && resize->automatic && !resize->ready && !resize->kept_size && scene->native->surface->buffer) {
			resize->kept_size = true;
			wl_event_source_timer_update(resize->timeout, KEPT_SIZE_MSEC);
		}
		return;
	}
	if (resize->kept_size) {
		/* it only acknowledged first and draws now: the frame has the rest of the time, not that of resize_timeout's
		 * question whether the native draws at all */
		resize->kept_size = false;
		wl_event_source_timer_update(resize->timeout, 2000 - KEPT_SIZE_MSEC);
	}
	struct wlr_box previous = resize->actual;
	resize->actual = scene->native->current;
	if (resize->edges & WLR_EDGE_LEFT)
		resize->actual.x = resize->requested.x + resize->requested.width - resize->actual.width;
	if (resize->edges & WLR_EDGE_TOP)
		resize->actual.y = resize->requested.y + resize->requested.height - resize->actual.height;
	if (resize->ready && wlr_box_equal(&previous, &resize->actual)) return;
	resize->ready = true;
	if (resize->automatic) {
		reconfigure_commit(scene);
		return;
	}
	resize_event(scene->frame, resize->serial, WEX_WINDOW_V1_RESIZE_STAGE_NATIVE_READY,
		resize->configure_serial, &resize->actual);
	if (scene->native->output) wlr_output_schedule_frame(scene->native->output->wlr_output);
}

static int
constrain_axis(int value, int min, int max, int base, int increment)
{
	min = min > 0 ? min : (base > 0 ? base : 1);
	max = max > 0 && max < 32768 ? max : 32768;
	if (max < min) max = min;
	if (value < min) value = min;
	if (value > max) value = max;
	if (increment > 1) {
		if (base <= 0) base = min;
		/* Hints are untrusted 32-bit integers. Use a non-negative grid index
		 * and wide arithmetic even when an application reports a huge base. */
		int64_t first_index = min > base ? ((int64_t)min - base + increment - 1) / increment : 0;
		int64_t last_index = max >= base ? ((int64_t)max - base) / increment : -1;
		int64_t first = base + first_index * increment;
		int64_t last = base + last_index * increment;
		if (first <= last) {
			int64_t index = value > base ? ((int64_t)value - base + increment / 2) / increment : 0;
			int64_t snapped = base + index * increment;
			if (snapped < first) snapped = first;
			if (snapped > last) snapped = last;
			value = snapped;
		}
	}
	return value;
}

static struct resize_transaction *
resize_begin(struct wex_scene *scene)
{
	struct resize_transaction *resize = znew(*resize);
	struct view *view = scene->frame->view;
	resize->scene = scene;
	resize->original = scene->native->current;
	resize->frame_width = view->surface->current.width;
	resize->frame_height = view->surface->current.height;
	resize->frame_x = view->scene_tree->node.x;
	resize->frame_y = view->scene_tree->node.y;
	resize->frame_content_x = view->content_tree->node.x;
	resize->frame_content_y = view->content_tree->node.y;
	resize->native_content_x = scene->native->content_tree->node.x;
	resize->native_content_y = scene->native->content_tree->node.y;
	resize->native_x = scene->native->scene_tree->node.x;
	resize->native_y = scene->native->scene_tree->node.y;
	bool snapshots = snapshot_create(&resize->native, scene->native_root.buffer, scene->native->surface);
	for (unsigned i = 0; i < 4 && snapshots; ++i)
		snapshots = snapshot_create(&resize->ring[i], scene->ring[i].buffer, view->surface);
	resize->timeout = wl_event_loop_add_timer(wl_display_get_event_loop(
		scene->frame->manager->server->wl_display), resize_timeout, scene);
	if (!snapshots || !resize->timeout) {
		for (unsigned i = 0; i < 4; ++i) snapshot_destroy(&resize->ring[i]);
		snapshot_destroy(&resize->native);
		if (resize->timeout) wl_event_source_remove(resize->timeout);
		free(resize);
		return NULL;
	}
	wl_list_init(&resize->ack.link);
	struct wlr_xdg_surface *xdg = wlr_xdg_surface_try_from_wlr_surface(scene->native->surface);
	if (xdg) {
		wlr_xdg_surface_get_geometry(xdg, &resize->native_geometry);
		resize->ack.notify = resize_ack;
		wl_signal_add(&xdg->events.ack_configure, &resize->ack);
	}
	resize->frame_done.notify = resize_frame_done;
	wl_signal_add(&resize->native.node->events.frame_done, &resize->frame_done);
	scene->resize = resize;
	/* Any transaction, a layout or an interactive resize (review C1), supersedes a wait for a kept layout's frame or
	 * native: the wait's bound must not rewrite the client box under it, and the transaction tags what follows. */
	await_clear(scene, "a new transaction");
	await_native_end(scene, false, false, "is part of a new transaction");
	refused_clear(scene, "a new transaction");   /* B1 */
	return resize;
}

static void
reconfigure_commit(struct wex_scene *scene)
{
	struct resize_transaction *resize = scene->resize;
	struct wlr_surface *surface = scene->frame->view->surface;
	struct wlr_box *client = &resize->client;
	if (!resize->ready || !resize->frame_seen || !surface->buffer) return;
	/* An xdg configure is a request: the native client answers with a size of its own choosing (a terminal snaps to its
	 * cell grid, many toolkits to increments) and xdg-shell has no increment hints to predict it. Its committed size is
	 * the answer. The client rectangle becomes that size and the frame is asked to follow it (at most twice), then both
	 * roots publish together. Insisting on the exact size ended every such layout change in the transaction's timeout.
	 * A larger answer than the request is accepted on purpose, within the 32768 sanity limit: a client that commits more
	 * (its own minimum size) pushes the frame beyond what Wine asked for, and the frame follows, as a Windows window honours
	 * WM_GETMINMAXINFO. The count of adjustments starts at 0 in every transaction (resize_begin allocates it zeroed). */
	/* A maximized frame never follows: its box is the output's and Wine's maximized frame does not change size. A native
	 * that answers it smaller (rounding to whole cells) stays inside the box; asking the frame to shrink to it ended every
	 * such transaction in its timeout (BINT-3, a native rounding to 7 px). */
	bool maximized = wex_view_fills_output(scene->frame->view) == VIEW_AXIS_BOTH;
	bool inside = scene->native->current.width > 0 && scene->native->current.height > 0 &&
		scene->native->current.width <= client->width && scene->native->current.height <= client->height;
	if ((scene->native->current.width != client->width || scene->native->current.height != client->height) &&
			!(maximized && inside)) {
		int width = scene->native->current.width, height = scene->native->current.height;
		if (resize->adjustments >= 2 || width <= 0 || height <= 0 || width > 32768 || height > 32768) return;
		client->width = resize->requested.width = width;
		client->height = resize->requested.height = height;
		resize->frame_width = client->x + client->width + resize->frame_right;
		resize->frame_height = client->y + client->height + resize->frame_bottom;
		resize->adjustments++;
		if (abs(surface->current.width - resize->frame_width) > resize->extent_tolerance ||
				abs(surface->current.height - resize->frame_height) > resize->extent_tolerance) {
			/* the frame has to change size: wait for its next commit at the new size */
			resize->frame_seen = false;
			resize->frame_serial = wlr_xdg_toplevel_set_size(xdg_surface_from_view(scene->frame->view)->toplevel,
				resize->frame_width, resize->frame_height);
			if (scene->frame->view->output) wlr_output_schedule_frame(scene->frame->view->output->wlr_output);
			return;
		}
	}
	if (abs(surface->current.width - resize->frame_width) > resize->extent_tolerance ||
			abs(surface->current.height - resize->frame_height) > resize->extent_tolerance ||
			client->width > surface->current.width - client->x ||
			client->height > surface->current.height - client->y ||
			((scene->native->current.width != client->width ||
			  scene->native->current.height != client->height) && !(maximized && inside))) return;
	scene->client = *client;
	if (maximized) scene->asked = *client;   /* the transaction asked the native for this box already */
	/* the request's extent, with the native-size adjustments that kept its margins (N1); apply_ring records nothing */
	scene->extent_known = resize->has_extent;
	if (resize->has_extent) {
		scene->frame_width = resize->frame_width;
		scene->frame_height = resize->frame_height;
	}
	scene->laid_out_fills = wex_view_fills_output(scene->frame->view);
	keep_clear(scene);
	scene_lay_scale(scene, resize->scale);   /* the layout's own scale (C5), with the frame's now (R1) */
	bool test_arm = false;
	/* WEX_TEST_FRAME_SCALE_LATE_AT=k: the switch comes after the k-th completed layout (default the first), so a run can
	 * put it where no layout follows within 4 s and the change's own bound must end it */
	static int test_late_at = -1, test_completed;
	if (test_late_at < 0) {
		const char *value = getenv("WEX_TEST_FRAME_SCALE_LATE_AT");
		test_late_at = value ? atoi(value) : 1;
		if (test_late_at < 1) test_late_at = 1;
	}
	if (!test_scale_late_on && getenv("WEX_TEST_FRAME_SCALE_LATE") && ++test_completed >= test_late_at) {
		test_scale_late_on = true;
		wlr_log(WLR_ERROR, "wex: test hook: the frame's scale is %s/120 from now on", getenv("WEX_TEST_FRAME_SCALE_LATE"));
		test_arm = true;   /* armed below, once the transaction has ended */
	}
	scene->test_replayed = false;   /* the stale-layout hook replays once per scale change */
	scene->native->wex_geometry_serial = resize->group_serial;
	resize_finish(scene, WEX_WINDOW_V1_RESIZE_STAGE_COMPLETE);
	if (test_arm) {
		/* test hook WEX_TEST_FRAME_SCALE_LATE: as the commit a dragged frame makes would, the change's bound starts */
		test_arm = false;
		change_arm(scene);
	}
	apply_ring(scene);
	wex_scene_view_moved(scene->frame->view);
	wex_foreign_window_update(scene->native);
	wex_window_send_foreign_focus(scene->frame);
}

/* from_bound: S2 runs a refused layout (no second refusal, no second reply) */
static bool
scene_reconfigure(struct wex_window *frame, uint32_t serial, const struct wlr_box *client,
		const struct wex_layout_extent *extent, bool from_bound)
{
	struct wex_scene *scene = frame->scene;
	if (!scene) return false;
	/* S1's pair (D6 follow-up 2, BINT-4; review R1): a layout for the scale the group was laid out at, while the frame's
	 * scale has changed since. A change, not a mismatch: a frame whose Wine scale persistently differs (a window across
	 * two outputs) costs at most one S2 run per crossing, after which the scales are recorded together again. */
	/* Never a layout for a maximized state change (a maximize or restore waiting for its layout): holding one for S2 let
	 * the maximized-state cap (2 s) take the native's size with the wrong state first (found with FRAMESCALE_LATE: the
	 * restore came back at the maximized size). BINT-4's stale layouts come with the state unchanged. */
	uint32_t laid = scale120(scene->scale);
	bool stale = extent && !from_bound && extent->scale120 == laid && frame_scale_changed(scene) &&
		scene->frame->view && wex_view_fills_output(scene->frame->view) == scene->laid_out_fills;
	if (wex_scene_matches(scene, client)) {
		/* a stale same-box layout says nothing new: a refused newer one stays for S2 (review S3) */
		if (!from_bound && !stale) refused_clear(scene, "a request for the box the group has");
		/* The same box again, sent because the frame's size changed (Wine sends a layout when its frame buffer's size
		 * changes too, and on a scale change that leaves the mapped rectangle as it was): the frame's extent around it
		 * and the scale it is for are Wine's (N1; review R2: a same-box layout for the new scale ends the scale change in
		 * progress). A stale one (S1's pair) records nothing; its reply stays ACTIVE. */
		if (extent && !scene->resize && !stale) {
			scene_lay_scale(scene, extent->scale120 / 120.0f);
			/* a rounding overhang of 1 (any scale but 1) is a margin of 0 */
			int right = client->x + client->width, bottom = client->y + client->height;
			scene->frame_width = extent->width > right ? extent->width : right;
			scene->frame_height = extent->height > bottom ? extent->height : bottom;
			scene->extent_known = true;
			if (scene->await_extent && !scene->await_stuck && frame_at_extent(scene))
				await_clear(scene, "the frame is at the extent of the same layout sent again");
		}
		return false;
	}
	/* Output scale changes alter frame-local margins and the maximized native
	 * size together. Use the existing retained-root transaction, without an
	 * interactive pointer grab or another protocol version. */
	if (scene->resize || client->x < 0 || client->y < 0 || client->width <= 0 || client->height <= 0 ||
			client->width > 32768 || client->height > 32768) return false;
	/* S1 (D6 follow-up 2, BINT-4): a layout for the scale the group was laid out at, while the frame's scale has changed
	 * since (stale, above), is for a scale the output has left (Wine made it before it processed the change). It is not
	 * run; Wine's layout for the new scale follows. S2 bounds it. */
	uint32_t told = scale120(frame_scale(scene));
	if (stale) {
		bool first = !scene->refused;
		scene->refused = true;
		scene->refused_serial = serial;
		scene->refused_client = *client;
		scene->refused_extent = *extent;
		if (first) {
			if (!scene->refused_timer)
				scene->refused_timer = wl_event_loop_add_timer(wl_display_get_event_loop(
					frame->manager->server->wl_display), refused_timer_fired, scene);
			/* from the first refusal, not restarted by later ones (a stream of them cannot hold it off) */
			/* 4 s: longer than Wine takes to catch up with a scale change (its scale comes from its monitor data, not
			 * the preferred scale, and its driver waits up to 2 s for the shell's conversion; about 3.4 s in the lab),
			 * so the bound is for a Wine that never does, not one that is on its way */
			if (scene->refused_timer) wl_event_source_timer_update(scene->refused_timer, 4000);
		}
		wlr_log(WLR_ERROR, "wex: layout %u for scale %u/120 refused: the frame was told %u/120 since the group was laid "
			"out (client %d,%d %dx%d)%s", serial, extent->scale120, told, client->x, client->y, client->width,
			client->height, first ? "" : ", replacing the refused one");
		wex_window_v1_send_configured_foreign(frame->resource, serial, WEX_WINDOW_V1_GROUP_STATUS_ACTIVE);
		return true;
	}
	struct resize_transaction *resize = resize_begin(scene);
	if (!resize) return false;
	resize->no_reply = from_bound;
	float scale = frame_scale(scene);   /* the frame's scale (review nit: the same one S1 reads) */
	double ratio = scene->scale / scale;
	/* The frame's margins at the scene's scale, from the last frame size that matched the client box: during an
	 * output scale change the frame's current buffer can be a transitional one (the old physical size at the new
	 * scale, before the shell converts the placement), and margins taken from it come out negative. */
	int frame_width = scene->frame_width ? scene->frame_width : resize->frame_width;
	int frame_height = scene->frame_height ? scene->frame_height : resize->frame_height;
	int right = frame_width - scene->client.x - scene->client.width;
	int bottom = frame_height - scene->client.y - scene->client.height;
	/* A frame margin is never negative: a frame size recorded while the frame lagged behind its client box (a kept
	 * group, BINT-3) must not make the frame's configure negative (wlr_xdg_toplevel_set_size asserts) */
	if (right < 0) right = 0;
	if (bottom < 0) bottom = 0;
	resize->automatic = true;
	/* the layout's own scale (C5): the request's, else the frame's */
	resize->scale = extent ? extent->scale120 / 120.0f : scale;
	resize->group_serial = serial;
	if (extent) {   /* for the test hook WEX_TEST_STALE_LAYOUT */
		scene->last_valid = true;
		scene->last_client = *client;
		scene->last_extent = *extent;
	}
	resize->client = *client;
	resize->wine_client = *client;
	resize->extent_tolerance = scale != scene->scale || scale != (int)scale ? 1 : 0;
	resize->frame_right = round(right * ratio);
	resize->frame_bottom = round(bottom * ratio);
	if (extent) {
		/* N1: the frame Wine commits with this layout, no ratio and no earlier frame (validated to hold the box, but for
		 * a rounding overhang of 1 at any scale but 1, which is a margin of 0) */
		resize->has_extent = true;
		resize->frame_right = extent->width - client->x - client->width;
		resize->frame_bottom = extent->height - client->y - client->height;
		if (resize->frame_right < 0) resize->frame_right = 0;
		if (resize->frame_bottom < 0) resize->frame_bottom = 0;
	}
	resize->frame_width = client->x + client->width + resize->frame_right;
	resize->frame_height = client->y + client->height + resize->frame_bottom;
	/* A maximized frame still needs an xdg configure in the new logical
	 * coordinate space. Otherwise Wine correctly refuses to commit a buffer
	 * smaller than the old maximized configure, so neither root can publish.
	 * Not while the pointer sizes the frame and a newer size is on its way: this layout belongs to an earlier step, and
	 * its size would take the newer one back. Wine's next request has the newer one. */
	if (!view_drag_size_pending(frame->view)) {
		resize->frame_serial = wlr_xdg_toplevel_set_size(xdg_surface_from_view(frame->view)->toplevel,
			resize->frame_width, resize->frame_height);
	}
	struct wlr_box geometry = {0};
	wlr_xdg_surface_get_geometry(xdg_surface_from_view(frame->view), &geometry);
	resize->requested = (struct wlr_box){
		frame->view->pending.x + client->x - geometry.x,
		frame->view->pending.y + client->y - geometry.y,
		client->width, client->height};
	resize_configure(scene, WEX_WINDOW_V1_RESIZE_STAGE_ACCEPTED);
	/* Test hook (WineExplorer scripts/wexbuild-root/wayland-group-drop-cases.sh, BINT-3): WEX_TEST_DROP_GROUP=N drops the
	 * group the compositor's way while the Nth layout transaction runs, as its timeout or a size mismatch would, so the
	 * recovery can be checked at every step of a case instead of by chance. Unset: nothing happens. */
	static int test_transactions, test_drop = -1;
	if (test_drop < 0) {
		const char *value = getenv("WEX_TEST_DROP_GROUP");
		test_drop = value ? atoi(value) : 0;
		if (test_drop < 0) test_drop = 0;   /* a negative value would read the variable again on every transaction */
	}
	if (test_drop > 0 && test_drop == ++test_transactions) {
		wlr_log(WLR_ERROR, "wex: test hook: dropping the hosted group at layout transaction %d", test_transactions);
		wex_window_drop_scene_recover(frame);
		return true;
	}
	/* Test hooks (wayland-group-drop-cases.sh FRAMELATE / FRAMESTUCK, D6 follow-up 1): the Nth layout transaction times
	 * out a few milliseconds after its configure, so the frame's real commit arrives after the timeout (N2, then N3);
	 * WEX_TEST_FRAME_STUCK=N also makes the wait ignore the frame, so its 2 s bound fires and clips. Ignoring the frame's
	 * commits instead would not make it late: wlroots applies them to the surface all the same. Unset: nothing. */
	static int late_transactions, test_late = -1, test_stuck = -1;
	if (test_late < 0) {
		const char *late = getenv("WEX_TEST_FRAME_LATE"), *stuck = getenv("WEX_TEST_FRAME_STUCK");
		test_late = late ? atoi(late) : 0;
		test_stuck = stuck ? atoi(stuck) : 0;
		if (test_late < 0) test_late = 0;
		if (test_stuck < 0) test_stuck = 0;
	}
	if (test_late > 0 || test_stuck > 0) {
		++late_transactions;
		if (late_transactions == test_late || late_transactions == test_stuck) {
			resize->test_stuck = late_transactions == test_stuck;
			wlr_log(WLR_ERROR, "wex: test hook: layout transaction %d times out before its frame answers%s",
				late_transactions, resize->test_stuck ? ", and the wait ignores the frame" : "");
			wl_event_source_timer_update(resize->timeout, 5);
			return true;
		}
	}
	/* A frame already at the size this layout implies (a maximized frame across a scale change back to the scale its
	 * buffer has) commits nothing new: waiting for its commit ended the transaction in its timeout, every time. */
	if (frame->view->surface && frame->view->surface->buffer &&
			abs(frame->view->surface->current.width - resize->frame_width) <= resize->extent_tolerance &&
			abs(frame->view->surface->current.height - resize->frame_height) <= resize->extent_tolerance)
		resize->frame_seen = true;
	/* RESNAP review (b): a native answered at once and a frame already at its size: nothing else will commit */
	if (resize->ready && resize->frame_seen) reconfigure_commit(scene);
	return true;
}

bool
wex_scene_reconfigure(struct wex_window *frame, uint32_t serial, const struct wlr_box *client,
		const struct wex_layout_extent *extent)
{
	return scene_reconfigure(frame, serial, client, extent, false);
}

void
wex_scene_resize(struct wex_window *frame, uint32_t serial, uint32_t edges,
		const struct wlr_box *desired)
{
	struct wex_scene *scene = frame->scene;
	if (!serial || (frame->resize_serial && (int32_t)(serial - frame->resize_serial) <= 0)) {
		resize_event(frame, serial, WEX_WINDOW_V1_RESIZE_STAGE_STALE, 0, NULL);
		return;
	}
	struct view_size_hints hints = scene ? view_get_size_hints(scene->native) : (struct view_size_hints){0};
	if (!scene ||
			hints.min_width > 32768 || hints.min_height > 32768 ||
			frame->manager->pointer_capture != frame || frame->capture_epoch != frame->focus_epoch ||
			wex_scene_focus_target(scene) != WEX_WINDOW_V1_FOCUS_TARGET_FRAME ||
			!edges || (edges & ~15u) || (edges & 3) == 3 || (edges & 12) == 12 ||
			desired->width <= 0 || desired->height <= 0 ||
			desired->width > 32768 || desired->height > 32768 ||
			desired->x < -1000000 || desired->x > 1000000 ||
			desired->y < -1000000 || desired->y > 1000000 ||
			(scene->resize && (scene->resize->rollback || scene->resize->automatic))) {
		resize_event(frame, serial, WEX_WINDOW_V1_RESIZE_STAGE_UNAVAILABLE, 0, NULL);
		return;
	}
	struct resize_transaction *resize = scene->resize;
	if (!resize) {
		resize = resize_begin(scene);
		if (!resize) {
			resize_event(frame, serial, WEX_WINDOW_V1_RESIZE_STAGE_UNAVAILABLE, 0, NULL);
			return;
		}
	} else {
		resize_event(frame, resize->serial, WEX_WINDOW_V1_RESIZE_STAGE_SUPERSEDED,
			resize->configure_serial, &resize->requested);
	}
	frame->resize_serial = resize->serial = serial;
	resize->edges = edges;
	resize->requested = *desired;
	/* Maximized clients such as foot fill the available pixels; their floating
	 * character-cell increments apply again when restoring the normal window. */
	bool maximized = wex_view_fills_output(frame->view) == VIEW_AXIS_BOTH;
	resize->requested.width = constrain_axis(desired->width, hints.min_width, hints.max_width,
		hints.base_width, maximized ? 1 : hints.width_inc);
	resize->requested.height = constrain_axis(desired->height, hints.min_height, hints.max_height,
		hints.base_height, maximized ? 1 : hints.height_inc);
	if (edges & WLR_EDGE_LEFT) resize->requested.x += desired->width - resize->requested.width;
	if (edges & WLR_EDGE_TOP) resize->requested.y += desired->height - resize->requested.height;
	resize_configure(scene, WEX_WINDOW_V1_RESIZE_STAGE_ACCEPTED);
}

void
wex_scene_cancel_resize(struct wex_window *frame, uint32_t serial)
{
	if (!frame->scene || !frame->scene->resize || frame->scene->resize->serial != serial)
		resize_event(frame, serial, WEX_WINDOW_V1_RESIZE_STAGE_STALE, 0, NULL);
	else resize_rollback(frame->scene);
}

void
wex_scene_commit_resize(struct wex_window *frame, uint32_t serial, const struct wlr_box *client)
{
	struct wex_scene *scene = frame->scene;
	struct resize_transaction *resize = scene ? scene->resize : NULL;
	if (!resize || resize->serial != serial) {
		resize_event(frame, serial, WEX_WINDOW_V1_RESIZE_STAGE_STALE, 0, NULL);
		return;
	}
	struct wlr_surface *surface = frame->view->surface;
	/* Pixel-aligned Win32 borders can span one more or fewer logical pixels
	 * after fractional scaling. The client hole must still match exactly and
	 * remain inside the newly committed frame. Integer-scale peers retain the
	 * strict extent check, including rejection of a one-pixel stale frame. */
	float scale = frame->view->output ? frame->view->output->wlr_output->scale : 1;
	int tolerance = scale > 1 && scale != (int)scale ? 1 : 0;
	if (!resize->ready || !surface->buffer || client->x != scene->client.x || client->y != scene->client.y ||
			client->width != scene->native->current.width || client->height != scene->native->current.height ||
			client->width != resize->actual.width || client->height != resize->actual.height ||
			abs(surface->current.width - (resize->frame_width - scene->client.width + client->width)) > tolerance ||
			abs(surface->current.height - (resize->frame_height - scene->client.height + client->height)) > tolerance ||
			client->width > surface->current.width - client->x ||
			client->height > surface->current.height - client->y ||
			(resize->rollback && (client->width != resize->original.width || client->height != resize->original.height))) {
		resize_event(frame, serial, WEX_WINDOW_V1_RESIZE_STAGE_UNAVAILABLE,
			resize->configure_serial, NULL);
		return;
	}
	struct wlr_box actual = resize->actual, geometry;
	uint32_t stage = resize->rollback ? WEX_WINDOW_V1_RESIZE_STAGE_CANCELLED : WEX_WINDOW_V1_RESIZE_STAGE_COMPLETE;
	scene->client = *client;
	scene->laid_out_fills = wex_view_fills_output(scene->frame->view);
	keep_clear(scene);
	scene->native->wex_geometry_serial = 0;
	/* Nothing is presented between these node updates: both surface commits
	 * were processed, then the old retained roots are released in this dispatch. */
	resize_finish(scene, stage);
	view_move(scene->native, actual.x, actual.y);
	wlr_xdg_surface_get_geometry(xdg_surface_from_view(frame->view), &geometry);
	view_move(frame->view, actual.x - client->x + geometry.x, actual.y - client->y + geometry.y);
	apply_ring(scene);
	wex_scene_view_moved(frame->view);
}
