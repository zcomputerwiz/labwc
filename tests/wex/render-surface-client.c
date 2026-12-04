/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright 2026 WineExplorer contributors */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>

#include "shm-common.h"
#include "xx-zones-v1-client-protocol.h"
#include "wex-window-v1-client-protocol.h"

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
	fprintf(stderr, "barrier timeout waiting for %s\n", wait_file);
}

struct v1_compat_state {
	struct wl_compositor *compositor;
	struct wex_window_manager_v1 *manager;
	uint32_t advertised_version;
};

static void
v1_compat_global(void *data, struct wl_registry *registry,
		uint32_t name, const char *interface, uint32_t version)
{
	struct v1_compat_state *st = data;
	if (strcmp(interface, wl_compositor_interface.name) == 0) {
		st->compositor = wl_registry_bind(registry, name,
			&wl_compositor_interface, version < 4 ? version : 4);
	} else if (strcmp(interface, wex_window_manager_v1_interface.name) == 0) {
		st->advertised_version = version;
		if (version >= 16) {
			st->manager = wl_registry_bind(registry, name,
				&wex_window_manager_v1_interface, 16);
		}
	}
}

static void
v1_compat_global_remove(void *data, struct wl_registry *registry, uint32_t name)
{
	(void)data;
	(void)registry;
	(void)name;
}

static const struct wl_registry_listener v1_compat_listener = {
	.global = v1_compat_global,
	.global_remove = v1_compat_global_remove,
};

static int
test_v1_client_compat(const char *socket_name)
{
	struct wl_display *display = wl_display_connect(socket_name);
	if (!display) {
		fprintf(stderr, "[render-surface-client] failed to connect for v1 compat check\n");
		return 1;
	}
	struct wl_registry *registry = wl_display_get_registry(display);
	struct v1_compat_state st = { 0 };
	wl_registry_add_listener(registry, &v1_compat_listener, &st);
	wl_display_roundtrip(display);

	if (st.advertised_version < 17 || !st.manager || !st.compositor) {
		fprintf(stderr, "[render-surface-client] expected manager version >= 17, got %u\n",
			st.advertised_version);
		if (st.manager) wex_window_manager_v1_destroy(st.manager);
		if (st.compositor) wl_compositor_destroy(st.compositor);
		wl_registry_destroy(registry);
		wl_display_disconnect(display);
		return 1;
	}

	struct wl_surface *surface = wl_compositor_create_surface(st.compositor);
	struct wex_render_surface_v1 *rs =
		wex_window_manager_v1_get_render_surface(st.manager, surface);
	wex_render_surface_v1_set_parent(rs, "", 0, 0, 100, 100);
	wl_surface_commit(surface);
	wl_display_roundtrip(display);

	int err = wl_display_get_error(display);
	wex_render_surface_v1_destroy(rs);
	wl_surface_destroy(surface);
	wex_window_manager_v1_destroy(st.manager);
	wl_compositor_destroy(st.compositor);
	wl_registry_destroy(registry);
	wl_display_disconnect(display);

	if (err != 0) {
		fprintf(stderr, "[render-surface-client] v1 compat client got display error %d\n", err);
		return 1;
	}
	printf("[render-surface-client] v16 manager / v1 render-surface compatibility OK\n");
	return 0;
}

static void
handle_capture_cb(void *data, struct wex_window_v1 *window, const char *handle)
{
	(void)window;
	char *buf = data;
	if (buf) {
		snprintf(buf, 33, "%s", handle);
	}
}

static const struct wex_window_v1_listener capture_listener = {
	.handle = handle_capture_cb,
};

int
main(int argc, char **argv)
{
	const char *socket_name = "wex-shell-0";
	const char *barrier_dir = NULL;

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--socket") == 0 && i + 1 < argc) {
			socket_name = argv[++i];
		} else if (strcmp(argv[i], "--barrier-dir") == 0 && i + 1 < argc) {
			barrier_dir = argv[++i];
		}
	}

	if (test_v1_client_compat(socket_name) != 0) {
		return 1;
	}

	struct wex_context ctx;
	if (!wex_context_init(&ctx, socket_name)) {
		fprintf(stderr, "[render-surface-client] failed to init wex_context on '%s'\n", socket_name);
		return 1;
	}
	if (!ctx.wex_window_manager || ctx.wex_window_manager_version < 17) {
		fprintf(stderr, "[render-surface-client] wex_window_manager v17+ required (got %u)\n",
			ctx.wex_window_manager_version);
		wex_context_finish(&ctx);
		return 1;
	}

	struct xx_zone_v1 *zone = NULL;
	if (ctx.zone_manager) {
		zone = xx_zone_manager_v1_get_zone(ctx.zone_manager, NULL);
		wl_display_roundtrip(ctx.display);
	}

	/* Parent window: 400x300 solid blue 0xFF0000FF at (200, 200) */
	char parent_handle[33] = { 0 };
	struct wex_window_obj parent_win;
	if (!wex_window_init(&parent_win, &ctx, "RenderParent", 400, 300, 0xFF0000FF)) {
		fprintf(stderr, "[render-surface-client] failed to create parent window\n");
		if (zone) xx_zone_v1_destroy(zone);
		wex_context_finish(&ctx);
		return 1;
	}
	parent_win.wex_win = wex_window_manager_v1_get_window(ctx.wex_window_manager, parent_win.xdg_toplevel);
	wex_window_v1_add_listener(parent_win.wex_win, &capture_listener, parent_handle);
	wex_window_v1_set_layer(parent_win.wex_win, WEX_WINDOW_V1_LAYER_NORMAL);
	if (zone) {
		parent_win.zone_item = xx_zone_manager_v1_get_zone_item(ctx.zone_manager, parent_win.xdg_toplevel);
		xx_zone_v1_add_item(zone, parent_win.zone_item);
		xx_zone_item_v1_set_position(parent_win.zone_item, 200, 200);
	}
	wl_surface_commit(parent_win.surface);
	wl_display_roundtrip(ctx.display);

	wex_window_commit_buffer(&parent_win);
	wl_display_roundtrip(ctx.display);

	if (strlen(parent_handle) != 32) {
		fprintf(stderr, "[render-surface-client] invalid parent handle: '%s'\n", parent_handle);
		wex_window_finish(&parent_win);
		if (zone) xx_zone_v1_destroy(zone);
		wex_context_finish(&ctx);
		return 1;
	}

	/* Render surface: 200x200 solid red 0xFFFF0000 at parent-local (100, 50)
	 * -> screen (300, 250)..(499, 449), centre (400, 350). */
	struct wex_buffer rs_buf = { 0 };
	if (!wex_buffer_create(&ctx, &rs_buf, 200, 200, 0xFFFF0000)) {
		fprintf(stderr, "[render-surface-client] failed to create render surface buffer\n");
		wex_window_finish(&parent_win);
		if (zone) xx_zone_v1_destroy(zone);
		wex_context_finish(&ctx);
		return 1;
	}

	struct wl_surface *rs_surface = wl_compositor_create_surface(ctx.compositor);
	struct wex_render_surface_v1 *rs =
		wex_window_manager_v1_get_render_surface(ctx.wex_window_manager, rs_surface);
	wex_render_surface_v1_set_parent(rs, parent_handle, 100, 50, 200, 200);
	wl_surface_attach(rs_surface, rs_buf.wl_buffer, 0, 0);
	wl_surface_damage(rs_surface, 0, 0, 200, 200);
	wl_surface_commit(rs_surface);
	wl_display_roundtrip(ctx.display);

	/* Step 1: set radius 16 on all corners and nearest filter WITHOUT committing.
	 * Double-buffered state must not take effect until wl_surface.commit. */
	printf("[render-surface-client] Step 1: set_corner_radius(16, ALL) without commit...\n");
	wex_render_surface_v1_set_corner_radius(rs, 16, WEX_RENDER_SURFACE_V1_CORNER_ALL);
	wex_render_surface_v1_set_filter(rs, WEX_RENDER_SURFACE_V1_FILTER_NEAREST);
	wl_display_roundtrip(ctx.display);
	barrier_signal_and_wait(barrier_dir, "b_rs_uncommitted", "b_rs_uncommitted_cont");

	/* Step 2: commit the render surface; radius 16 on all corners must take effect. */
	printf("[render-surface-client] Step 2: commit render surface (radius 16, ALL)...\n");
	wl_surface_commit(rs_surface);
	wl_display_roundtrip(ctx.display);
	barrier_signal_and_wait(barrier_dir, "b_rs_committed", "b_rs_committed_cont");

	/* Step 3: partial corner mask (top-left | bottom-right) + commit. */
	printf("[render-surface-client] Step 3: set_corner_radius(16, TL|BR) + commit...\n");
	wex_render_surface_v1_set_corner_radius(rs, 16,
		WEX_RENDER_SURFACE_V1_CORNER_TOP_LEFT | WEX_RENDER_SURFACE_V1_CORNER_BOTTOM_RIGHT);
	wl_surface_commit(rs_surface);
	wl_display_roundtrip(ctx.display);
	barrier_signal_and_wait(barrier_dir, "b_rs_partial", "b_rs_partial_cont");

	/* Step 4: radius 0 removes corner clipping; switch back to linear filter + commit. */
	printf("[render-surface-client] Step 4: set_corner_radius(0, ALL) + linear filter + commit...\n");
	wex_render_surface_v1_set_corner_radius(rs, 0, WEX_RENDER_SURFACE_V1_CORNER_ALL);
	wex_render_surface_v1_set_filter(rs, WEX_RENDER_SURFACE_V1_FILTER_LINEAR);
	wl_surface_commit(rs_surface);
	wl_display_roundtrip(ctx.display);
	barrier_signal_and_wait(barrier_dir, "b_rs_cleared", "b_rs_cleared_cont");

	int err = wl_display_get_error(ctx.display);

	wex_render_surface_v1_destroy(rs);
	wl_surface_destroy(rs_surface);
	wex_buffer_destroy(&rs_buf);
	wex_window_finish(&parent_win);
	if (zone) {
		xx_zone_v1_destroy(zone);
	}
	wex_context_finish(&ctx);

	if (err != 0) {
		fprintf(stderr, "[render-surface-client] display error %d\n", err);
		return 1;
	}
	printf("[render-surface-client] SUCCESS\n");
	return 0;
}
