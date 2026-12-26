// SPDX-License-Identifier: GPL-2.0-only
/*
 * wex-exclusive.c: the screen and the input for the administrator's consent
 * prompt alone
 *
 * Copyright (C) 2026 WineExplorer contributors
 *
 * On X11 Wine's driver covers the screen and grabs keyboard and pointer for the
 * prompt. A Wayland client cannot, so the prompt asks for it here.
 *
 * Who may: the kernel says with which group the client connected
 * (SO_PEERCRED), and only the setgid launcher of the system role gives the
 * group that the protected sysrun.conf names. Nothing that the client says
 * about itself counts.
 */
#define _GNU_SOURCE
#include <assert.h>
#include <grp.h>
#include <string.h>
#include <sys/types.h>
#include <unistd.h>
#include <wlr/render/swapchain.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_export_dmabuf_v1.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_screencopy_v1.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_session_lock_v1.h>
#include <wlr/util/log.h>
#include "common/mem.h"
#include "common/wex_sysrun_conf.h"
#include "input/cursor.h"
#include "input/ime.h"
#include "input/keyboard.h"
#include "input/tablet-tool.h"
#include "input/touch.h"
#include "labwc.h"
#include "menu/menu.h"
#include "node.h"
#include "osd.h"
#include "protocols/wex-exclusive.h"
#include "protocols/wex-window.h"
#include "view.h"
#include "wex-window-v1-protocol.h"
#include "workspaces.h"

/* A build for tests may name another file; the rule itself is the same. */
#ifndef WEX_SYSRUN_CONF
#define WEX_SYSRUN_CONF "/etc/wineexplorer/sysrun.conf"
#endif

struct wex_exclusive_holder {
	struct wex_exclusive *exclusive;
	struct wl_client *client;
	struct wl_resource *resource;
	struct wl_list link; /* wex_exclusive.holders, the newest first */
};

struct wex_exclusive {
	struct server *server;
	struct wl_list holders;

	struct wlr_scene_tree *tree;    /* everything below */
	struct wlr_scene_rect *cover;   /* the dimming; it also takes the pointer from what it covers */
	struct wlr_scene_tree *views;
	struct wlr_scene_tree *popups;

	/* the window that had the keyboard before, NULL when it is gone */
	struct view *previous;

	struct wl_event_source *repair;
	struct wl_listener keyboard_focus;
	struct wl_listener pointer_focus;
	struct wl_listener pointer_grab;
	struct wl_listener keyboard_grab;
	struct wl_listener touch_grab;
};

/* ---- who may hold the screen ---- */

static bool
system_group(gid_t *gid)
{
	struct wex_sysrun_conf conf;
	char name[64];

	if (!wex_sysrun_conf_load(WEX_SYSRUN_CONF, &conf)
			|| wex_sysrun_conf_get(&conf, "group", name, sizeof(name))
				!= WEX_SYSRUN_CONF_VALUE) {
		return false;
	}
	struct group *group = getgrnam(name);
	if (!group) {
		return false;
	}
	*gid = group->gr_gid;
	return true;
}

static const char *
refusal(struct server *server, struct wl_client *client)
{
	pid_t pid;
	uid_t uid;
	gid_t gid, system_gid;

	/* the cheap questions first: any program of the user can ask, as often as it likes */
	if (!wex_client_is_privileged(client, server)) {
		return "not on the shell's socket";
	}
	wl_client_get_credentials(client, &pid, &uid, &gid);
	if (uid != getuid()) {
		return "another user";
	}
	if (gid == getgid() || gid == getegid()) {
		return "not in the system role";
	}
	if (!system_group(&system_gid)) {
		return "no valid sysrun.conf or no such group";
	}
	if (gid != system_gid || system_gid == getgid() || system_gid == getegid()) {
		return "not the system group";
	}
	return NULL;
}

/* ---- questions ---- */

bool
wex_exclusive_held(struct server *server)
{
	return server->wex_exclusive && !wl_list_empty(&server->wex_exclusive->holders);
}

static bool
client_holds(struct wex_exclusive *exclusive, struct wl_client *client)
{
	struct wex_exclusive_holder *holder;
	wl_list_for_each(holder, &exclusive->holders, link) {
		if (holder->client == client) {
			return true;
		}
	}
	return false;
}

bool
wex_exclusive_allows(struct server *server, struct wlr_surface *surface)
{
	if (!wex_exclusive_held(server)) {
		return true;
	}
	if (!surface) {
		return false;
	}
	/* a session lock lies above the prompt */
	if (server->session_lock_manager && server->session_lock_manager->locked) {
		return wlr_session_lock_surface_v1_try_from_wlr_surface(
			wlr_surface_get_root_surface(surface));
	}
	return client_holds(server->wex_exclusive, wl_resource_get_client(surface->resource));
}

bool
wex_exclusive_allows_view(struct view *view)
{
	return wex_exclusive_allows(view->server, view->surface);
}

bool
wex_exclusive_is_holder_view(struct view *view)
{
	return wex_exclusive_held(view->server) && view->surface && client_holds(
		view->server->wex_exclusive, wl_resource_get_client(view->surface->resource));
}

bool
wex_exclusive_refuses_device(struct server *server, struct wlr_input_device *device)
{
	struct input *input = device->type == WLR_INPUT_DEVICE_POINTER ? device->data : NULL;
	return input && input->is_virtual_pointer && wex_exclusive_held(server);
}

/* ---- the scene ---- */

struct wlr_scene_tree *
wex_exclusive_tree(struct view *view, bool popup)
{
	if (!wex_exclusive_is_holder_view(view)) {
		return NULL;
	}
	return popup ? view->server->wex_exclusive->popups : view->server->wex_exclusive->views;
}

void
wex_exclusive_place_view(struct view *view)
{
	struct wlr_scene_tree *tree = wex_exclusive_tree(view, false);
	if (tree && view->scene_tree && view->scene_tree->node.parent != tree) {
		wlr_scene_node_reparent(&view->scene_tree->node, tree);
	}
}

void
wex_exclusive_raise(struct server *server)
{
	if (!wex_exclusive_held(server)) {
		return;
	}
	wlr_scene_node_raise_to_top(&server->wex_exclusive->tree->node);
	struct output *output;
	wl_list_for_each(output, &server->outputs, link) {
		if (output->session_lock_tree) {
			wlr_scene_node_raise_to_top(&output->session_lock_tree->node);
		}
	}
}

void
wex_exclusive_layout_changed(struct server *server)
{
	if (!wex_exclusive_held(server)) {
		return;
	}
	struct wex_exclusive *exclusive = server->wex_exclusive;
	struct wlr_box box;
	wlr_output_layout_get_box(server->output_layout, NULL, &box);
	/* a pixel more on each side: at a fractional scale the layout's edge is not a pixel's */
	wlr_scene_node_set_position(&exclusive->cover->node, box.x - 1, box.y - 1);
	wlr_scene_rect_set_size(exclusive->cover, box.width + 2, box.height + 2);
	wex_exclusive_raise(server);
}

void
wex_exclusive_view_destroyed(struct view *view)
{
	struct wex_exclusive *exclusive = view->server->wex_exclusive;
	if (exclusive && exclusive->previous == view) {
		exclusive->previous = NULL;
	}
}

/* ---- pictures of the screen ---- */

/*
 * A client may have asked for a picture long before and wait for damage, so
 * the refusal belongs to the moment in which the picture is taken: the commit
 * of the output. wlroots has no call for it; a frame does fail on its own when
 * its output goes, and that listener is public.
 */
void
wex_exclusive_refuse_captures(struct wlr_output *wlr_output)
{
	struct output *output = wlr_output->data;
	if (!output || !wex_exclusive_held(output->server)) {
		return;
	}
	struct server *server = output->server;

	struct wlr_screencopy_frame_v1 *frame, *next_frame;
	wl_list_for_each_safe(frame, next_frame, &server->screencopy_manager->frames, link) {
		if (frame->output == wlr_output && frame->buffer) {
			/* sends zwlr_screencopy_frame_v1.failed */
			frame->output_destroy.notify(&frame->output_destroy, wlr_output);
		}
	}
	struct wlr_export_dmabuf_frame_v1 *dmabuf, *next_dmabuf;
	wl_list_for_each_safe(dmabuf, next_dmabuf, &server->export_dmabuf_manager->frames, link) {
		if (dmabuf->output == wlr_output) {
			/* zwlr_export_dmabuf_frame_v1.cancel, the fourth event: temporary */
			wl_resource_post_event(dmabuf->resource, 3, 0);
			dmabuf->output_destroy.notify(&dmabuf->output_destroy, wlr_output);
		}
	}
}

/*
 * A client that got a buffer of the screen from zwlr_export_dmabuf_manager_v1
 * keeps it, and the same buffers are drawn on again and again. New ones for
 * the prompt, and new ones after it.
 */
static void
renew_buffers(struct server *server)
{
	struct output *output;
	wl_list_for_each(output, &server->outputs, link) {
		if (output->wlr_output->swapchain) {
			wlr_swapchain_destroy(output->wlr_output->swapchain);
			output->wlr_output->swapchain = NULL;
		}
		wlr_output_schedule_frame(output->wlr_output);
	}
}

/* ---- the input ---- */

static void
end_grabs(struct seat *seat)
{
	wlr_seat_pointer_end_grab(seat->seat);
	wlr_seat_keyboard_end_grab(seat->seat);
	wlr_seat_touch_end_grab(seat->seat);
}

/* takes the input from everybody, with everything that goes on */
static void
take_input(struct server *server)
{
	struct seat *seat = &server->seat;

	switch (server->input_mode) {
	case LAB_INPUT_STATE_MOVE:
	case LAB_INPUT_STATE_RESIZE:
		/* the dragged window's program may have the keyboard; it goes below */
		interactive_stop(server);
		break;
	case LAB_INPUT_STATE_MENU:
		menu_close_root(server);
		break;
	case LAB_INPUT_STATE_WINDOW_SWITCHER:
		osd_finish(server);
		break;
	case LAB_INPUT_STATE_PASSTHROUGH:
		break;
	}
	if (seat->workspace_osd_shown_by_modifier) {
		workspaces_osd_hide(seat);
	}
	if (seat->seat->drag && seat->seat->drag->source) {
		/* this ends the drag, and tells the program so: ending its grab alone does not */
		wlr_data_source_destroy(seat->seat->drag->source);
	}
	end_grabs(seat);   /* open popups, and a drag without a source */
	if (seat->current_constraint) {
		constrain_cursor(server, NULL);
	}
	wex_window_manager_stop_input(server->wex_window_manager);

	/* What is down now was meant for somebody else: it comes up there, and what really comes up later is nobody's. */
	cursor_drop_buttons(seat);
	touch_drop_points(seat);
	keyboard_drop_keys(seat);
	input_method_relay_drop_keys(seat->input_method_relay);

	/* not the keyboard of a program, with a layout of its own */
	wlr_seat_set_keyboard(seat->seat, &seat->keyboard_group->keyboard);
	wlr_seat_keyboard_clear_focus(seat->seat);
	input_method_relay_set_focus(seat->input_method_relay, NULL);
	wlr_seat_pointer_clear_focus(seat->seat);
	tablet_tool_drop_focus(seat);

	/* a locked session stays with its lock, or nobody could unlock it */
	struct session_lock_manager *lock = server->session_lock_manager;
	if (lock && lock->locked && lock->focused) {
		seat_focus_lock_surface(seat, lock->focused);
	}
}

static bool
focus_newest(struct wex_exclusive *exclusive)
{
	struct wex_exclusive_holder *holder;
	wl_list_for_each(holder, &exclusive->holders, link) {
		struct view *view;
		wl_list_for_each(view, &exclusive->server->views, link) {
			if (view->mapped && !view->minimized && view->surface
					&& wl_resource_get_client(view->surface->resource) == holder->client) {
				desktop_focus_view_forced(view, /*raise*/ true);
				return true;
			}
		}
	}
	return false;
}

void
wex_exclusive_refocus(struct server *server)
{
	if (wex_exclusive_held(server)) {
		focus_newest(server->wex_exclusive);
	}
}

static int
handle_repair(void *data)
{
	struct wex_exclusive *exclusive = data;
	struct server *server = exclusive->server;
	if (wex_exclusive_held(server)) {
		end_grabs(&server->seat);
		if (!server->seat.seat->keyboard_state.focused_surface) {
			focus_newest(exclusive);
		}
		cursor_update_focus(server);
	}
	return 0;
}

/* soon, not now: this is called in the middle of what wlroots does */
static void
repair_soon(struct wex_exclusive *exclusive)
{
	if (wex_exclusive_held(exclusive->server)) {
		wl_event_source_timer_update(exclusive->repair, 1);
	}
}

/*
 * The guard. Whoever gives a surface the focus asks wex_exclusive_allows()
 * first; a way that was forgotten, or that is new, ends here.
 */
static void
handle_keyboard_focus(struct wl_listener *listener, void *data)
{
	struct wex_exclusive *exclusive = wl_container_of(listener, exclusive, keyboard_focus);
	struct wlr_seat_keyboard_focus_change_event *event = data;
	if (event->new_surface && !wex_exclusive_allows(exclusive->server, event->new_surface)) {
		wlr_log(WLR_ERROR, "wex: a covered window was given the keyboard; taken away");
		wlr_seat_keyboard_clear_focus(event->seat);
		repair_soon(exclusive);
	}
}

static void
handle_pointer_focus(struct wl_listener *listener, void *data)
{
	struct wex_exclusive *exclusive = wl_container_of(listener, exclusive, pointer_focus);
	struct wlr_seat_pointer_focus_change_event *event = data;
	if (event->new_surface && !wex_exclusive_allows(exclusive->server, event->new_surface)) {
		wlr_log(WLR_ERROR, "wex: a covered window was given the pointer; taken away");
		wlr_seat_pointer_clear_focus(event->seat);
		repair_soon(exclusive);
	}
}

/*
 * wlroots lets any client grab with a popup at any time, and a grab keeps the
 * input from the prompt. Nobody has one meanwhile: Wine's windows use none.
 */
static void
handle_pointer_grab(struct wl_listener *listener, void *data)
{
	struct wex_exclusive *exclusive = wl_container_of(listener, exclusive, pointer_grab);
	repair_soon(exclusive);
}

static void
handle_keyboard_grab(struct wl_listener *listener, void *data)
{
	struct wex_exclusive *exclusive = wl_container_of(listener, exclusive, keyboard_grab);
	repair_soon(exclusive);
}

static void
handle_touch_grab(struct wl_listener *listener, void *data)
{
	struct wex_exclusive *exclusive = wl_container_of(listener, exclusive, touch_grab);
	repair_soon(exclusive);
}

/* ---- holding ---- */

static void
place_views_of(struct wex_exclusive *exclusive, struct wl_client *client)
{
	/* from the bottom to the top, so that they keep their order */
	struct view *view;
	wl_list_for_each_reverse(view, &exclusive->server->views, link) {
		if (view->surface && wl_resource_get_client(view->surface->resource) == client) {
			wex_exclusive_place_view(view);
			if (view->wex_window) {
				/* no picture of it in the taskbar's previews */
				wex_window_drop_thumbnails(view->wex_window);
				wex_window_drop_foreign_content(view->wex_window);
			}
		}
	}
}

static void
begin(struct wex_exclusive *exclusive)
{
	struct server *server = exclusive->server;
	struct wlr_surface *focused = server->seat.seat->keyboard_state.focused_surface;
	exclusive->previous = focused ? view_from_wlr_surface(focused) : server->active_view;
	/* the holder is not in the list yet: ending what goes on may still give the focus to its old owner */
	take_input(server);
	wlr_scene_node_set_enabled(&exclusive->tree->node, true);
}

static void
end(struct wex_exclusive *exclusive)
{
	struct server *server = exclusive->server;
	wlr_scene_node_set_enabled(&exclusive->tree->node, false);
	take_input(server);

	struct view *previous = exclusive->previous;
	exclusive->previous = NULL;
	if (server->seat.focused_layer) {
		seat_set_focus_layer(&server->seat, server->seat.focused_layer);
	} else if (previous && previous->mapped && !previous->minimized) {
		desktop_focus_view_forced(previous, /*raise*/ false);
	} else {
		desktop_focus_topmost_view(server);
	}
	cursor_update_focus(server);
	renew_buffers(server);
	wlr_log(WLR_INFO, "wex: nobody holds the screen any more");
}

static void
handle_resource_destroy(struct wl_resource *resource)
{
	struct wex_exclusive_holder *holder = wl_resource_get_user_data(resource);
	if (!holder) {
		return;
	}
	struct wex_exclusive *exclusive = holder->exclusive;
	struct server *server = exclusive->server;

	wl_list_remove(&holder->link);
	if (!client_holds(exclusive, holder->client)) {
		/* its windows, if they are still there, go where they were */
		struct view *view, *next;
		wl_list_for_each_reverse_safe(view, next, &server->views, link) {
			if (view->scene_tree && view->scene_tree->node.parent == exclusive->views) {
				if (!view->surface || wl_resource_get_client(view->surface->resource)
						== holder->client) {
					wex_window_restore_layer(view);
				}
			}
		}
	}
	free(holder);

	if (wl_list_empty(&exclusive->holders)) {
		end(exclusive);
	} else {
		take_input(server);
		focus_newest(exclusive);
		cursor_update_focus(server);
	}
}

static void
handle_destroy(struct wl_client *client, struct wl_resource *resource)
{
	wl_resource_destroy(resource);
}

static const struct wex_exclusive_v1_interface exclusive_impl = {
	.destroy = handle_destroy,
};

void
wex_exclusive_request(struct server *server, struct wl_client *client, uint32_t version, uint32_t id)
{
	struct wex_exclusive *exclusive = server->wex_exclusive;
	struct wl_resource *resource = wl_resource_create(client, &wex_exclusive_v1_interface, version, id);
	if (!resource) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(resource, &exclusive_impl, NULL, handle_resource_destroy);

	const char *why = exclusive ? refusal(server, client) : "no memory";
	if (why) {
		wlr_log(WLR_INFO, "wex: a client may not hold the screen: %s", why);
		wex_exclusive_v1_send_refused(resource);
		return;
	}

	if (wl_list_empty(&exclusive->holders)) {
		begin(exclusive);
	}
	struct wex_exclusive_holder *holder = znew(*holder);
	holder->exclusive = exclusive;
	holder->client = client;
	holder->resource = resource;
	wl_list_insert(&exclusive->holders, &holder->link);
	wl_resource_set_user_data(resource, holder);

	wex_exclusive_layout_changed(server);
	place_views_of(exclusive, client);
	renew_buffers(server);
	focus_newest(exclusive);   /* Wine asks before its first window, another may have one */
	cursor_update_focus(server);
	pid_t pid;
	wl_client_get_credentials(client, &pid, NULL, NULL);
	wlr_log(WLR_INFO, "wex: process %d holds the screen", (int)pid);
	wex_exclusive_v1_send_granted(resource);
}

void
wex_exclusive_init(struct server *server)
{
	struct wex_exclusive *exclusive = znew(*exclusive);
	exclusive->server = server;
	wl_list_init(&exclusive->holders);

	exclusive->tree = wlr_scene_tree_create(&server->scene->tree);
	node_descriptor_create(&exclusive->tree->node, LAB_NODE_DESC_TREE, NULL);
	/* half of each colour, as Wine's X11 driver dims its picture of the screen */
	exclusive->cover = wlr_scene_rect_create(exclusive->tree, 0, 0, (float[4]){0, 0, 0, 0.5f});
	exclusive->views = wlr_scene_tree_create(exclusive->tree);
	exclusive->popups = wlr_scene_tree_create(exclusive->tree);
	node_descriptor_create(&exclusive->cover->node, LAB_NODE_DESC_NODE, NULL);
	node_descriptor_create(&exclusive->views->node, LAB_NODE_DESC_TREE, NULL);
	node_descriptor_create(&exclusive->popups->node, LAB_NODE_DESC_TREE, NULL);
	wlr_scene_node_set_enabled(&exclusive->tree->node, false);

	exclusive->repair = wl_event_loop_add_timer(server->wl_event_loop, handle_repair, exclusive);

	struct wlr_seat *seat = server->seat.seat;
	exclusive->keyboard_focus.notify = handle_keyboard_focus;
	wl_signal_add(&seat->keyboard_state.events.focus_change, &exclusive->keyboard_focus);
	exclusive->pointer_focus.notify = handle_pointer_focus;
	wl_signal_add(&seat->pointer_state.events.focus_change, &exclusive->pointer_focus);
	exclusive->pointer_grab.notify = handle_pointer_grab;
	wl_signal_add(&seat->events.pointer_grab_begin, &exclusive->pointer_grab);
	exclusive->keyboard_grab.notify = handle_keyboard_grab;
	wl_signal_add(&seat->events.keyboard_grab_begin, &exclusive->keyboard_grab);
	exclusive->touch_grab.notify = handle_touch_grab;
	wl_signal_add(&seat->events.touch_grab_begin, &exclusive->touch_grab);
	server->wex_exclusive = exclusive;
}

void
wex_exclusive_finish(struct server *server)
{
	struct wex_exclusive *exclusive = server->wex_exclusive;
	if (!exclusive) {
		return;
	}
	/* the clients are gone already, and their holds with them */
	server->wex_exclusive = NULL;
	wl_event_source_remove(exclusive->repair);
	wl_list_remove(&exclusive->keyboard_focus.link);
	wl_list_remove(&exclusive->pointer_focus.link);
	wl_list_remove(&exclusive->pointer_grab.link);
	wl_list_remove(&exclusive->keyboard_grab.link);
	wl_list_remove(&exclusive->touch_grab.link);
	free(exclusive);
}
