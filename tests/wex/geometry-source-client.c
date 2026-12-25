/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright 2026 WineExplorer contributors */

#define _GNU_SOURCE
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "shm-common.h"
#include "wex-window-v1-client-protocol.h"
#include "xx-zones-v1-client-protocol.h"
#include "wlr-foreign-toplevel-management-unstable-v1-client-protocol.h"

static void
barrier_signal_and_wait(const char *dir, const char *signal_file, const char *wait_file)
{
	if (!dir) {
		return;
	}
	char s_path[512], w_path[512];
	snprintf(s_path, sizeof(s_path), "%s/%s", dir, signal_file);
	snprintf(w_path, sizeof(w_path), "%s/%s", dir, wait_file);

	FILE *f = fopen(s_path, "w");
	if (f) {
		fputs("1\n", f);
		fclose(f);
	}

	for (int i = 0; i < 200; i++) {
		if (access(w_path, F_OK) == 0) {
			return;
		}
		usleep(20000);
	}
	fprintf(stderr, "[geometry-source-client] barrier timeout waiting for %s\n", wait_file);
	exit(1);
}

struct observer;

struct foreign_item {
	struct observer *owner;
	struct zwlr_foreign_toplevel_handle_v1 *handle;
	struct wex_foreign_window_v1 *foreign;
	char title[128];
	char token[33];
	char controller[33];

	int x, y, width, height;
	unsigned done;
	unsigned geom_events;
	unsigned geom_source_events;
	unsigned unexpected_source_events;
	bool source_before_geom;

	uint32_t last_source_serial;
	uint32_t last_source_scale;
	uint32_t geom_serial;
	uint32_t geom_scale;
	int geom_width;
	int geom_height;
	bool closed;
};

struct observer {
	struct wex_context ctx;
	struct wl_registry *registry;
	struct wex_window_manager_v1 *manager;
	struct zwlr_foreign_toplevel_manager_v1 *inventory;
	uint32_t protocol_version;
	uint32_t advertised_version;
	struct foreign_item items[64];
	unsigned count;
};

struct frame_status {
	uint32_t association;
	uint32_t group;
	uint32_t configured_serial;
	uint32_t configured_status;
	unsigned configured_replies;
};

static void
mgr_native_env(void *data, struct wex_window_manager_v1 *obj,
		const char *wayland_display, const char *xwayland_display)
{
	(void)data; (void)obj; (void)wayland_display; (void)xwayland_display;
}

static void
mgr_frame(void *data, struct wex_window_manager_v1 *obj,
		uint32_t frame, uint32_t sec_hi, uint32_t sec_lo, uint32_t nsec)
{
	(void)data; (void)obj; (void)frame; (void)sec_hi; (void)sec_lo; (void)nsec;
}

static void
mgr_shell_key(void *data, struct wex_window_manager_v1 *obj,
		uint32_t keysym, uint32_t modifiers, uint32_t state)
{
	(void)data; (void)obj; (void)keysym; (void)modifiers; (void)state;
}

static const struct wex_window_manager_v1_listener mgr_listener = {
	.native_environment = mgr_native_env,
	.frame = mgr_frame,
	.shell_key = mgr_shell_key,
};

static void
fw_token(void *data, struct wex_foreign_window_v1 *obj, const char *value)
{
	(void)obj;
	struct foreign_item *item = data;
	snprintf(item->token, sizeof(item->token), "%s", value);
}

static void
fw_controller(void *data, struct wex_foreign_window_v1 *obj, const char *value)
{
	(void)obj;
	struct foreign_item *item = data;
	snprintf(item->controller, sizeof(item->controller), "%s", value);
}

static void
fw_geometry_source(void *data, struct wex_foreign_window_v1 *obj,
		uint32_t serial, uint32_t scale)
{
	(void)obj;
	struct foreign_item *item = data;
	item->geom_source_events++;
	item->last_source_serial = serial;
	item->last_source_scale = scale;
	item->source_before_geom = true;
	if (item->owner->protocol_version < 18) {
		item->unexpected_source_events++;
	}
}

static void
fw_geometry(void *data, struct wex_foreign_window_v1 *obj,
		int32_t x, int32_t y, int32_t width, int32_t height)
{
	(void)obj;
	struct foreign_item *item = data;
	if (item->owner->protocol_version >= 18) {
		if (!item->source_before_geom) {
			fprintf(stderr, "[geometry-source-client] ERROR: geometry event without preceding geometry_source\n");
			exit(1);
		}
		item->geom_serial = item->last_source_serial;
		item->geom_scale = item->last_source_scale;
	}
	item->source_before_geom = false;
	item->geom_events++;
	item->x = x;
	item->y = y;
	item->width = width;
	item->height = height;
	item->geom_width = width;
	item->geom_height = height;
}

static void
fw_decoration(void *data, struct wex_foreign_window_v1 *obj, uint32_t mode)
{
	(void)data; (void)obj; (void)mode;
}

static void
fw_size_hints(void *data, struct wex_foreign_window_v1 *obj,
		int32_t min_w, int32_t min_h, int32_t w_inc, int32_t h_inc,
		int32_t base_w, int32_t base_h)
{
	(void)data; (void)obj; (void)min_w; (void)min_h;
	(void)w_inc; (void)h_inc; (void)base_w; (void)base_h;
}

static void
fw_maximum_size(void *data, struct wex_foreign_window_v1 *obj, int32_t w, int32_t h)
{
	(void)data; (void)obj; (void)w; (void)h;
}

static void
fw_done(void *data, struct wex_foreign_window_v1 *obj)
{
	(void)obj;
	struct foreign_item *item = data;
	if (item->owner->protocol_version >= 18) {
		if (item->geom_source_events != item->geom_events || item->source_before_geom) {
			fprintf(stderr, "[geometry-source-client] ERROR: geometry_source/geometry mismatch on done (%u vs %u)\n",
				item->geom_source_events, item->geom_events);
			exit(1);
		}
	}
	item->done++;
}

static void
fw_closed(void *data, struct wex_foreign_window_v1 *obj)
{
	(void)obj;
	((struct foreign_item *)data)->closed = true;
}

static const struct wex_foreign_window_v1_listener fw_listener = {
	.token = fw_token,
	.geometry = fw_geometry,
	.decoration = fw_decoration,
	.size_hints = fw_size_hints,
	.done = fw_done,
	.closed = fw_closed,
	.controller_handle = fw_controller,
	.maximum_size = fw_maximum_size,
	.geometry_source = fw_geometry_source,
};

static void
ft_title(void *data, struct zwlr_foreign_toplevel_handle_v1 *obj, const char *value)
{
	(void)obj;
	struct foreign_item *item = data;
	snprintf(item->title, sizeof(item->title), "%s", value);
}

static void ft_app_id(void *d, struct zwlr_foreign_toplevel_handle_v1 *o, const char *v)
{ (void)d; (void)o; (void)v; }
static void ft_output(void *d, struct zwlr_foreign_toplevel_handle_v1 *o, struct wl_output *v)
{ (void)d; (void)o; (void)v; }
static void ft_state(void *d, struct zwlr_foreign_toplevel_handle_v1 *o, struct wl_array *v)
{ (void)d; (void)o; (void)v; }
static void ft_done(void *d, struct zwlr_foreign_toplevel_handle_v1 *o)
{ (void)d; (void)o; }
static void ft_closed(void *d, struct zwlr_foreign_toplevel_handle_v1 *o)
{ (void)o; ((struct foreign_item *)d)->closed = true; }
static void ft_parent(void *d, struct zwlr_foreign_toplevel_handle_v1 *o,
		struct zwlr_foreign_toplevel_handle_v1 *p)
{ (void)d; (void)o; (void)p; }

static const struct zwlr_foreign_toplevel_handle_v1_listener ft_listener = {
	.title = ft_title,
	.app_id = ft_app_id,
	.output_enter = ft_output,
	.output_leave = ft_output,
	.state = ft_state,
	.done = ft_done,
	.closed = ft_closed,
	.parent = ft_parent,
};

static void
inv_toplevel(void *data, struct zwlr_foreign_toplevel_manager_v1 *obj,
		struct zwlr_foreign_toplevel_handle_v1 *handle)
{
	(void)obj;
	struct observer *obs = data;
	assert(obs->count < sizeof(obs->items) / sizeof(obs->items[0]) && obs->manager);
	struct foreign_item *item = &obs->items[obs->count++];
	memset(item, 0, sizeof(*item));
	item->owner = obs;
	item->handle = handle;
	zwlr_foreign_toplevel_handle_v1_add_listener(handle, &ft_listener, item);
	item->foreign = wex_window_manager_v1_get_foreign(obs->manager, handle);
	wex_foreign_window_v1_add_listener(item->foreign, &fw_listener, item);
}

static void inv_finished(void *d, struct zwlr_foreign_toplevel_manager_v1 *o) { (void)d; (void)o; }

static const struct zwlr_foreign_toplevel_manager_v1_listener inv_listener = {
	.toplevel = inv_toplevel,
	.finished = inv_finished,
};

static void
obs_global(void *data, struct wl_registry *registry, uint32_t name,
		const char *interface, uint32_t version)
{
	struct observer *obs = data;
	if (!strcmp(interface, wex_window_manager_v1_interface.name)) {
		obs->advertised_version = version;
		if (version >= obs->protocol_version) {
			obs->manager = wl_registry_bind(registry, name,
				&wex_window_manager_v1_interface, obs->protocol_version);
			wex_window_manager_v1_add_listener(obs->manager, &mgr_listener, obs);
		}
	} else if (!strcmp(interface, zwlr_foreign_toplevel_manager_v1_interface.name)) {
		obs->inventory = wl_registry_bind(registry, name,
			&zwlr_foreign_toplevel_manager_v1_interface, version < 3 ? version : 3);
		zwlr_foreign_toplevel_manager_v1_add_listener(obs->inventory, &inv_listener, obs);
	}
}

static void obs_global_remove(void *d, struct wl_registry *r, uint32_t n) { (void)d; (void)r; (void)n; }

static const struct wl_registry_listener obs_registry_listener = {
	.global = obs_global,
	.global_remove = obs_global_remove,
};

static void
win_handle(void *d, struct wex_window_v1 *o, const char *h) { (void)d; (void)o; (void)h; }
static void
win_association(void *d, struct wex_window_v1 *o, uint32_t status)
{ (void)o; ((struct frame_status *)d)->association = status; }
static void
win_group(void *d, struct wex_window_v1 *o, uint32_t status)
{ (void)o; ((struct frame_status *)d)->group = status; }
static void
win_focus(void *d, struct wex_window_v1 *o, uint32_t epoch, uint32_t target)
{ (void)d; (void)o; (void)epoch; (void)target; }
static void
win_configured(void *d, struct wex_window_v1 *o, uint32_t serial, uint32_t status)
{
	(void)o;
	struct frame_status *st = d;
	st->configured_serial = serial;
	st->configured_status = status;
	st->configured_replies++;
}
static void
win_capture(void *d, struct wex_window_v1 *o, uint32_t epoch, uint32_t cap)
{ (void)d; (void)o; (void)epoch; (void)cap; }
static void
win_resize(void *d, struct wex_window_v1 *o, uint32_t s, uint32_t st, uint32_t cs,
		int32_t x, int32_t y, int32_t w, int32_t h)
{ (void)d; (void)o; (void)s; (void)st; (void)cs; (void)x; (void)y; (void)w; (void)h; }

static const struct wex_window_v1_listener frame_listener = {
	.handle = win_handle,
	.foreign_association = win_association,
	.foreign_group = win_group,
	.foreign_focus = win_focus,
	.configured_foreign = win_configured,
	.foreign_pointer_capture = win_capture,
	.foreign_resize = win_resize,
};

static void
observer_init(struct observer *obs, const char *socket_name, uint32_t version)
{
	memset(obs, 0, sizeof(*obs));
	obs->protocol_version = version;
	if (!wex_context_init(&obs->ctx, socket_name)) {
		fprintf(stderr, "[geometry-source-client] failed to connect observer v%u on '%s'\n",
			version, socket_name);
		exit(1);
	}
	obs->registry = wl_display_get_registry(obs->ctx.display);
	wl_registry_add_listener(obs->registry, &obs_registry_listener, obs);
	for (int i = 0; i < 3; i++) {
		assert(wl_display_roundtrip(obs->ctx.display) >= 0);
	}
	if (!obs->manager || !obs->inventory) {
		fprintf(stderr, "[geometry-source-client] observer v%u missing manager (advertised=%u) or inventory\n",
			version, obs->advertised_version);
		exit(1);
	}
}

static void
observer_finish(struct observer *obs)
{
	for (unsigned i = 0; i < obs->count; i++) {
		if (obs->items[i].foreign) {
			wex_foreign_window_v1_destroy(obs->items[i].foreign);
		}
		if (obs->items[i].handle) {
			zwlr_foreign_toplevel_handle_v1_destroy(obs->items[i].handle);
		}
	}
	if (obs->inventory) zwlr_foreign_toplevel_manager_v1_destroy(obs->inventory);
	if (obs->manager) wex_window_manager_v1_destroy(obs->manager);
	if (obs->registry) wl_registry_destroy(obs->registry);
	wex_context_finish(&obs->ctx);
}

static struct foreign_item *
observer_find(struct observer *obs, const char *title)
{
	for (unsigned i = 0; i < obs->count; i++) {
		if (!strcmp(obs->items[i].title, title)) {
			return &obs->items[i];
		}
	}
	fprintf(stderr, "[geometry-source-client] toplevel '%s' not found in observer v%u\n",
		title, obs->protocol_version);
	exit(1);
}

static void
pump_all(struct wex_context *native, struct wex_context *bridge,
		struct observer *obs18, struct observer *obs17)
{
	for (int i = 0; i < 4; i++) {
		assert(wl_display_roundtrip(native->display) >= 0);
		assert(wl_display_roundtrip(bridge->display) >= 0);
		assert(wl_display_roundtrip(obs18->ctx.display) >= 0);
		assert(wl_display_roundtrip(obs17->ctx.display) >= 0);
	}
}

static void
resize_window_buffer(struct wex_window_obj *win, int width, int height, uint32_t color)
{
	wex_buffer_destroy(&win->buffer);
	assert(wex_buffer_create(win->ctx, &win->buffer, width, height, color));
	win->width = width;
	win->height = height;
	xdg_surface_set_window_geometry(win->xdg_surface, 0, 0, width, height);
	wex_window_commit_buffer(win);
}

int
main(int argc, char **argv)
{
	const char *socket_name = "wex-shell-0";
	const char *normal_socket = "wayland-0";
	const char *barrier_dir = NULL;

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--socket") == 0 && i + 1 < argc) {
			socket_name = argv[++i];
		} else if (strcmp(argv[i], "--normal-socket") == 0 && i + 1 < argc) {
			normal_socket = argv[++i];
		} else if (strcmp(argv[i], "--barrier-dir") == 0 && i + 1 < argc) {
			barrier_dir = argv[++i];
		}
	}

	struct wex_context native, bridge;
	struct observer obs18, obs17;
	assert(wex_context_init(&native, normal_socket));
	assert(wex_context_init(&bridge, socket_name));
	observer_init(&obs18, socket_name, 18);
	observer_init(&obs17, socket_name, 17);

	if (obs18.advertised_version < 18) {
		fprintf(stderr, "[geometry-source-client] expected manager v18+, got %u\n",
			obs18.advertised_version);
		return 1;
	}
	printf("[geometry-source-client] bound v18 and v17 observers (advertised v%u)\n",
		obs18.advertised_version);

	/* Map a native SSD client window (240x180). */
	struct wex_window_obj target;
	assert(wex_window_init(&target, &native, "D6a Native", 240, 180, 0xff338855));
	if (target.deco) {
		zxdg_toplevel_decoration_v1_set_mode(target.deco,
			ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
	}
	wl_surface_commit(target.surface);
	assert(wl_display_roundtrip(native.display) >= 0);
	wex_window_commit_buffer(&target);
	pump_all(&native, &bridge, &obs18, &obs17);

	struct foreign_item *item18 = observer_find(&obs18, "D6a Native");
	struct foreign_item *item17 = observer_find(&obs17, "D6a Native");

	/* Initial unhosted snapshot: serial=0, scale=120. */
	if (item18->done == 0 || item18->geom_source_events == 0 ||
			item18->geom_serial != 0 || item18->geom_scale != 120 ||
			item18->geom_width != 240 || item18->geom_height != 180) {
		fprintf(stderr, "[geometry-source-client] FAIL initial snapshot: done=%u src=%u serial=%u scale=%u size=%dx%d\n",
			item18->done, item18->geom_source_events, item18->geom_serial,
			item18->geom_scale, item18->geom_width, item18->geom_height);
		return 1;
	}
	if (item17->done == 0 || item17->geom_source_events != 0) {
		fprintf(stderr, "[geometry-source-client] FAIL v17 initial: done=%u src=%u\n",
			item17->done, item17->geom_source_events);
		return 1;
	}
	printf("[geometry-source-client] PASS initial unhosted snapshot (serial=0, scale=120)\n");

	/* Map privileged frame (300x240, client hole 20,40 240x180 -> right=40, bottom=20). */
	struct wex_window_obj frame;
	struct frame_status status = { 0 };
	assert(wex_window_init(&frame, &bridge, "D6a Frame", 300, 240, 0xffff0000));
	frame.wex_win = wex_window_manager_v1_get_window(bridge.wex_window_manager, frame.xdg_toplevel);
	wex_window_v1_add_listener(frame.wex_win, &frame_listener, &status);
	struct xx_zone_v1 *zone = xx_zone_manager_v1_get_zone(bridge.zone_manager, NULL);
	frame.zone_item = xx_zone_manager_v1_get_zone_item(bridge.zone_manager, frame.xdg_toplevel);
	xx_zone_v1_add_item(zone, frame.zone_item);
	xx_zone_item_v1_set_position(frame.zone_item, 100, 100);
	wl_surface_commit(frame.surface);
	assert(wl_display_roundtrip(bridge.display) >= 0);
	wex_window_commit_buffer(&frame);
	pump_all(&native, &bridge, &obs18, &obs17);

	/* Associate frame with native window. */
	wex_window_v1_associate_foreign(frame.wex_win, item18->token, item18->controller);
	pump_all(&native, &bridge, &obs18, &obs17);
	assert(status.association == WEX_WINDOW_V1_ASSOCIATION_STATUS_PREPARED);

	/* (a1) Initial configure_foreign(serial=41, 20, 40, 240, 180) reports serial=41, scale=120. */
	unsigned src_before = item18->geom_source_events;
	wex_window_v1_configure_foreign(frame.wex_win, 41, 20, 40, 240, 180);
	pump_all(&native, &bridge, &obs18, &obs17);
	if (status.configured_serial != 41 || status.configured_status != WEX_WINDOW_V1_GROUP_STATUS_ACTIVE ||
			item18->geom_source_events <= src_before ||
			item18->geom_serial != 41 || item18->geom_scale != 120) {
		fprintf(stderr, "[geometry-source-client] FAIL (a1) initial configure_foreign: cfg=%u/%u src=%u->%u serial=%u scale=%u\n",
			status.configured_serial, status.configured_status, src_before,
			item18->geom_source_events, item18->geom_serial, item18->geom_scale);
		return 1;
	}
	printf("[geometry-source-client] PASS (a1) initial configure_foreign serial=41 scale=120\n");

	/* (a2) Active-group resize configure_foreign(serial=42, 20, 40, 300, 220) reports serial=42, scale=120. */
	target.defer_configure = true;
	frame.defer_configure = true;
	src_before = item18->geom_source_events;
	wex_window_v1_configure_foreign(frame.wex_win, 42, 20, 40, 300, 220);
	pump_all(&native, &bridge, &obs18, &obs17);
	xdg_surface_ack_configure(target.xdg_surface, target.configure_serial);
	resize_window_buffer(&target, 300, 220, 0xff338855);
	xdg_surface_ack_configure(frame.xdg_surface, frame.configure_serial);
	resize_window_buffer(&frame, frame.configured_width, frame.configured_height, 0xffff0000);
	pump_all(&native, &bridge, &obs18, &obs17);
	if (status.configured_serial != 42 || status.configured_status != WEX_WINDOW_V1_GROUP_STATUS_ACTIVE ||
			item18->geom_source_events <= src_before ||
			item18->geom_serial != 42 || item18->geom_scale != 120 ||
			item18->geom_width != 300 || item18->geom_height != 220) {
		fprintf(stderr, "[geometry-source-client] FAIL (a2) resize configure_foreign: cfg=%u/%u serial=%u scale=%u size=%dx%d\n",
			status.configured_serial, status.configured_status,
			item18->geom_serial, item18->geom_scale, item18->geom_width, item18->geom_height);
		return 1;
	}
	printf("[geometry-source-client] PASS (a2) resize configure_foreign serial=42 scale=120 size=300x220\n");

	/* (a3) Size-snapping answer to configure_foreign(serial=43, 20, 40, 260, 200):
	 * native acknowledges configure and commits 256x196 -> still carries serial=43. */
	src_before = item18->geom_source_events;
	wex_window_v1_configure_foreign(frame.wex_win, 43, 20, 40, 260, 200);
	pump_all(&native, &bridge, &obs18, &obs17);
	xdg_surface_ack_configure(target.xdg_surface, target.configure_serial);
	resize_window_buffer(&target, 256, 196, 0xff338855);
	xdg_surface_ack_configure(frame.xdg_surface, frame.configure_serial);
	resize_window_buffer(&frame, frame.configured_width, frame.configured_height, 0xffff0000);
	pump_all(&native, &bridge, &obs18, &obs17);
	/* reconfigure_commit adjusts frame size to match snapped 256x196 -> ack & commit adjusted frame. */
	if (status.configured_serial != 43) {
		xdg_surface_ack_configure(frame.xdg_surface, frame.configure_serial);
		resize_window_buffer(&frame, frame.configured_width, frame.configured_height, 0xffff0000);
		pump_all(&native, &bridge, &obs18, &obs17);
	}
	if (status.configured_serial != 43 || status.configured_status != WEX_WINDOW_V1_GROUP_STATUS_ACTIVE ||
			item18->geom_source_events <= src_before ||
			item18->geom_serial != 43 || item18->geom_scale != 120 ||
			item18->geom_width != 256 || item18->geom_height != 196) {
		fprintf(stderr, "[geometry-source-client] FAIL (a3) snapped configure_foreign: cfg=%u/%u serial=%u scale=%u size=%dx%d\n",
			status.configured_serial, status.configured_status,
			item18->geom_serial, item18->geom_scale, item18->geom_width, item18->geom_height);
		return 1;
	}
	printf("[geometry-source-client] PASS (a3) snapped configure_foreign serial=43 scale=120 size=256x196\n");

	/* (a4) The native acknowledges with a commit that has no content and never draws: it keeps its 256x196, and that is
	 * its answer, long before the layout's 2 s are over (BINT-101). */
	wex_window_v1_configure_foreign(frame.wex_win, 44, 20, 40, 257, 197);
	pump_all(&native, &bridge, &obs18, &obs17);
	xdg_surface_ack_configure(target.xdg_surface, target.configure_serial);
	wl_surface_commit(target.surface);
	xdg_surface_ack_configure(frame.xdg_surface, frame.configure_serial);
	resize_window_buffer(&frame, frame.configured_width, frame.configured_height, 0xffff0000);
	pump_all(&native, &bridge, &obs18, &obs17);
	usleep(400000);
	pump_all(&native, &bridge, &obs18, &obs17);
	if (status.configured_serial != 44) {   /* the frame follows the size that was kept */
		xdg_surface_ack_configure(frame.xdg_surface, frame.configure_serial);
		resize_window_buffer(&frame, frame.configured_width, frame.configured_height, 0xffff0000);
		pump_all(&native, &bridge, &obs18, &obs17);
	}
	if (status.configured_serial != 44 || status.configured_status != WEX_WINDOW_V1_GROUP_STATUS_ACTIVE ||
			item18->geom_serial != 44 || item18->geom_width != 256 || item18->geom_height != 196) {
		fprintf(stderr, "[geometry-source-client] FAIL (a4) a native that keeps its size: cfg=%u/%u serial=%u size=%dx%d\n",
			status.configured_serial, status.configured_status,
			item18->geom_serial, item18->geom_width, item18->geom_height);
		return 1;
	}
	printf("[geometry-source-client] PASS (a4) a native that keeps its size has answered\n");

	/* (a5) The native acknowledges with an empty commit and draws 50 ms later; the frame answers 500 ms after that. The
	 * frame has the layout's time for it: no answer from the compositor before, and one group all the time. */
	unsigned replies = status.configured_replies;
	wex_window_v1_configure_foreign(frame.wex_win, 45, 20, 40, 280, 210);
	pump_all(&native, &bridge, &obs18, &obs17);
	xdg_surface_ack_configure(target.xdg_surface, target.configure_serial);
	wl_surface_commit(target.surface);
	assert(wl_display_roundtrip(native.display) >= 0);
	usleep(50000);
	resize_window_buffer(&target, 280, 210, 0xff338855);
	pump_all(&native, &bridge, &obs18, &obs17);
	usleep(500000);
	pump_all(&native, &bridge, &obs18, &obs17);
	if (status.configured_replies != replies || status.group != WEX_WINDOW_V1_GROUP_STATUS_ACTIVE) {
		fprintf(stderr, "[geometry-source-client] FAIL (a5) the layout ended before the frame answered: cfg=%u/%u group=%u\n",
			status.configured_serial, status.configured_status, status.group);
		return 1;
	}
	xdg_surface_ack_configure(frame.xdg_surface, frame.configure_serial);
	resize_window_buffer(&frame, frame.configured_width, frame.configured_height, 0xffff0000);
	pump_all(&native, &bridge, &obs18, &obs17);
	if (status.configured_serial != 45 || status.configured_status != WEX_WINDOW_V1_GROUP_STATUS_ACTIVE ||
			item18->geom_serial != 45 || item18->geom_width != 280 || item18->geom_height != 210) {
		fprintf(stderr, "[geometry-source-client] FAIL (a5) a native that draws later: cfg=%u/%u serial=%u size=%dx%d\n",
			status.configured_serial, status.configured_status,
			item18->geom_serial, item18->geom_width, item18->geom_height);
		return 1;
	}
	printf("[geometry-source-client] PASS (a5) a native that draws after its acknowledgement leaves the frame its time\n");

	/* (b) Client-side resize without configure_foreign reports serial=0. The group is kept with the native's own size
	 * (BINT-3, wexcomp 436f85f2), not dropped. */
	src_before = item18->geom_source_events;
	resize_window_buffer(&target, 220, 170, 0xff338855);
	pump_all(&native, &bridge, &obs18, &obs17);
	if (item18->geom_source_events <= src_before ||
			item18->geom_serial != 0 || item18->geom_scale != 120 ||
			item18->geom_width != 220 || item18->geom_height != 170 ||
			status.group != WEX_WINDOW_V1_GROUP_STATUS_ACTIVE) {
		fprintf(stderr, "[geometry-source-client] FAIL (b) client-side resize: serial=%u scale=%u size=%dx%d group=%u\n",
			item18->geom_serial, item18->geom_scale,
			item18->geom_width, item18->geom_height, status.group);
		return 1;
	}
	printf("[geometry-source-client] PASS (b) client-side resize serial=0 scale=120 size=220x170\n");

	/* Frame follows the native's 220x170 and configure_foreign(serial=50) confirms it before the output scale changes. */
	frame.defer_configure = false;
	target.defer_configure = false;
	resize_window_buffer(&frame, 280, 230, 0xffff0000);
	pump_all(&native, &bridge, &obs18, &obs17);
	wex_window_v1_configure_foreign(frame.wex_win, 50, 20, 40, 220, 170);
	pump_all(&native, &bridge, &obs18, &obs17);
	assert(status.configured_serial == 50 && status.configured_status == WEX_WINDOW_V1_GROUP_STATUS_ACTIVE);
	assert(item18->geom_serial == 50 && item18->geom_scale == 120);

	/* (c) Output scale change: 1.0 (120) -> 1.5 (180). */
	if (barrier_dir) {
		barrier_signal_and_wait(barrier_dir, "b_gs_scale_150", "b_gs_scale_150_cont");
	} else {
		char cmd[256];
		snprintf(cmd, sizeof(cmd),
			"WAYLAND_DISPLAY=%s wlr-randr --output HEADLESS-1 --scale 1.5", socket_name);
		assert(system(cmd) == 0);
	}
	pump_all(&native, &bridge, &obs18, &obs17);

	/* Refresh immediately after scale change reports scale=180. */
	src_before = item18->geom_source_events;
	wex_foreign_window_v1_refresh(item18->foreign);
	pump_all(&native, &bridge, &obs18, &obs17);
	if (item18->geom_source_events <= src_before || item18->geom_scale != 180) {
		fprintf(stderr, "[geometry-source-client] FAIL (c1) refresh after 1.5x scale: serial=%u scale=%u\n",
			item18->geom_serial, item18->geom_scale);
		return 1;
	}
	printf("[geometry-source-client] PASS (c1) scale changed 120 -> 180 on refresh\n");

	/* configure_foreign(serial=51) at 1.5x scale reports serial=51, scale=180. */
	target.defer_configure = true;
	frame.defer_configure = true;
	src_before = item18->geom_source_events;
	wex_window_v1_configure_foreign(frame.wex_win, 51, 14, 27, 200, 150);
	pump_all(&native, &bridge, &obs18, &obs17);
	xdg_surface_ack_configure(target.xdg_surface, target.configure_serial);
	resize_window_buffer(&target, 200, 150, 0xff338855);
	xdg_surface_ack_configure(frame.xdg_surface, frame.configure_serial);
	resize_window_buffer(&frame, frame.configured_width, frame.configured_height, 0xffff0000);
	pump_all(&native, &bridge, &obs18, &obs17);
	if (status.configured_serial != 51 || status.configured_status != WEX_WINDOW_V1_GROUP_STATUS_ACTIVE ||
			item18->geom_source_events <= src_before ||
			item18->geom_serial != 51 || item18->geom_scale != 180 ||
			item18->geom_width != 200 || item18->geom_height != 150) {
		fprintf(stderr, "[geometry-source-client] FAIL (c2) configure_foreign at 1.5x: cfg=%u/%u serial=%u scale=%u size=%dx%d\n",
			status.configured_serial, status.configured_status,
			item18->geom_serial, item18->geom_scale, item18->geom_width, item18->geom_height);
		return 1;
	}
	printf("[geometry-source-client] PASS (c2) configure_foreign at 1.5x serial=51 scale=180 size=200x150\n");

	/* Client-side resize at 1.5x scale reports serial=0, scale=180. */
	src_before = item18->geom_source_events;
	resize_window_buffer(&target, 190, 140, 0xff338855);
	pump_all(&native, &bridge, &obs18, &obs17);
	if (item18->geom_source_events <= src_before ||
			item18->geom_serial != 0 || item18->geom_scale != 180 ||
			item18->geom_width != 190 || item18->geom_height != 140) {
		fprintf(stderr, "[geometry-source-client] FAIL (c3) client-side resize at 1.5x: serial=%u scale=%u size=%dx%d\n",
			item18->geom_serial, item18->geom_scale, item18->geom_width, item18->geom_height);
		return 1;
	}
	printf("[geometry-source-client] PASS (c3) client-side resize at 1.5x serial=0 scale=180\n");

	/* Restore output scale back to 1.0 (120). */
	if (barrier_dir) {
		barrier_signal_and_wait(barrier_dir, "b_gs_scale_100", "b_gs_scale_100_cont");
	} else {
		char cmd[256];
		snprintf(cmd, sizeof(cmd),
			"WAYLAND_DISPLAY=%s wlr-randr --output HEADLESS-1 --scale 1", socket_name);
		assert(system(cmd) == 0);
	}
	pump_all(&native, &bridge, &obs18, &obs17);
	wex_foreign_window_v1_refresh(item18->foreign);
	pump_all(&native, &bridge, &obs18, &obs17);
	if (item18->geom_scale != 120) {
		fprintf(stderr, "[geometry-source-client] FAIL scale restore: scale=%u\n", item18->geom_scale);
		return 1;
	}
	printf("[geometry-source-client] PASS (c4) scale restored 180 -> 120\n");

	/* (d) Verify v17-bound observer received geometry/done normally and NEVER geometry_source. */
	if (item17->geom_events < 4 || item17->done < 4 ||
			item17->geom_source_events != 0 || item17->unexpected_source_events != 0 ||
			wl_display_get_error(obs17.ctx.display) != 0) {
		fprintf(stderr, "[geometry-source-client] FAIL (d) v17 compat: geom=%u done=%u src=%u unexpected=%u err=%d\n",
			item17->geom_events, item17->done, item17->geom_source_events,
			item17->unexpected_source_events, wl_display_get_error(obs17.ctx.display));
		return 1;
	}
	printf("[geometry-source-client] PASS (d) v17 observer got %u geometry events and 0 geometry_source events\n",
		item17->geom_events);

	wex_window_finish(&frame);
	xx_zone_v1_destroy(zone);
	wex_window_finish(&target);
	observer_finish(&obs17);
	observer_finish(&obs18);
	wex_context_finish(&bridge);
	wex_context_finish(&native);

	printf("[geometry-source-client] SUCCESS\n");
	return 0;
}
