/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright 2026 WineExplorer contributors */

#define _GNU_SOURCE
#include <errno.h>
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

struct proto_check_state {
	struct wl_compositor *compositor;
	struct wex_window_manager_v1 *manager;
	uint32_t advertised_version;
	uint32_t bind_version;
};

static void
proto_check_global(void *data, struct wl_registry *registry,
		uint32_t name, const char *interface, uint32_t version)
{
	struct proto_check_state *st = data;
	if (strcmp(interface, wl_compositor_interface.name) == 0) {
		st->compositor = wl_registry_bind(registry, name,
			&wl_compositor_interface, version < 4 ? version : 4);
	} else if (strcmp(interface, wex_window_manager_v1_interface.name) == 0) {
		st->advertised_version = version;
		if (version >= st->bind_version) {
			st->manager = wl_registry_bind(registry, name,
				&wex_window_manager_v1_interface, st->bind_version);
		}
	}
}

static void
proto_check_global_remove(void *data, struct wl_registry *registry, uint32_t name)
{
	(void)data;
	(void)registry;
	(void)name;
}

static const struct wl_registry_listener proto_check_listener = {
	.global = proto_check_global,
	.global_remove = proto_check_global_remove,
};

/* (f) Verify v16-bound clients keep working with wex_render_surface_v1 v1. */
static int
test_v16_render_surface_compat(const char *socket_name)
{
	struct wl_display *display = wl_display_connect(socket_name);
	if (!display) {
		fprintf(stderr, "[surface-effects-client] failed to connect for v16 compat check\n");
		return 1;
	}
	struct wl_registry *registry = wl_display_get_registry(display);
	struct proto_check_state st = { .bind_version = 16 };
	wl_registry_add_listener(registry, &proto_check_listener, &st);
	wl_display_roundtrip(display);

	if (st.advertised_version < 17 || !st.manager || !st.compositor) {
		fprintf(stderr, "[surface-effects-client] expected manager version >= 17, got %u\n",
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
		fprintf(stderr, "[surface-effects-client] v16 compat failed: err=%d\n", err);
		return 1;
	}
	printf("[surface-effects-client] v16 manager / v1 render-surface compatibility OK\n");
	return 0;
}

/* (e) Calling get_surface_effects twice on one wl_surface must raise already_exists. */
static int
test_already_exists_error(const char *socket_name)
{
	struct wl_display *display = wl_display_connect(socket_name);
	if (!display) {
		fprintf(stderr, "[surface-effects-client] failed to connect for already_exists check\n");
		return 1;
	}
	struct wl_registry *registry = wl_display_get_registry(display);
	struct proto_check_state st = { .bind_version = 17 };
	wl_registry_add_listener(registry, &proto_check_listener, &st);
	wl_display_roundtrip(display);

	if (!st.manager || !st.compositor) {
		fprintf(stderr, "[surface-effects-client] missing manager v17 or compositor\n");
		if (st.manager) wex_window_manager_v1_destroy(st.manager);
		if (st.compositor) wl_compositor_destroy(st.compositor);
		wl_registry_destroy(registry);
		wl_display_disconnect(display);
		return 1;
	}

	struct wl_surface *surface = wl_compositor_create_surface(st.compositor);
	struct wex_surface_effects_v1 *fx1 =
		wex_window_manager_v1_get_surface_effects(st.manager, surface);
	struct wex_surface_effects_v1 *fx2 =
		wex_window_manager_v1_get_surface_effects(st.manager, surface);

	int rt = wl_display_roundtrip(display);
	int err = wl_display_get_error(display);
	const struct wl_interface *iface = NULL;
	uint32_t err_id = 0;
	uint32_t proto_code = 0;
	if (err == EPROTO) {
		proto_code = wl_display_get_protocol_error(display, &iface, &err_id);
	}

	wex_surface_effects_v1_destroy(fx2);
	wex_surface_effects_v1_destroy(fx1);
	wl_surface_destroy(surface);
	wex_window_manager_v1_destroy(st.manager);
	wl_compositor_destroy(st.compositor);
	wl_registry_destroy(registry);
	wl_display_disconnect(display);

	if (rt >= 0 || err != EPROTO ||
	    iface != &wex_window_manager_v1_interface ||
	    proto_code != WEX_WINDOW_MANAGER_V1_ERROR_ALREADY_EXISTS) {
		fprintf(stderr, "[surface-effects-client] expected already_exists error, got rt=%d err=%d iface=%s code=%u\n",
			rt, err, iface ? iface->name : "(null)", proto_code);
		return 1;
	}
	printf("[surface-effects-client] already_exists protocol error check OK\n");
	return 0;
}

/* Calling set_corner_radius after the wl_surface is destroyed must raise surface_destroyed. */
static int
test_surface_destroyed_error(const char *socket_name)
{
	struct wl_display *display = wl_display_connect(socket_name);
	if (!display) {
		fprintf(stderr, "[surface-effects-client] failed to connect for surface_destroyed check\n");
		return 1;
	}
	struct wl_registry *registry = wl_display_get_registry(display);
	struct proto_check_state st = { .bind_version = 17 };
	wl_registry_add_listener(registry, &proto_check_listener, &st);
	wl_display_roundtrip(display);

	if (!st.manager || !st.compositor) {
		fprintf(stderr, "[surface-effects-client] missing manager v17 or compositor\n");
		if (st.manager) wex_window_manager_v1_destroy(st.manager);
		if (st.compositor) wl_compositor_destroy(st.compositor);
		wl_registry_destroy(registry);
		wl_display_disconnect(display);
		return 1;
	}

	/* First confirm destroy after wl_surface_destroy succeeds cleanly. */
	struct wl_surface *s_ok = wl_compositor_create_surface(st.compositor);
	struct wex_surface_effects_v1 *fx_ok =
		wex_window_manager_v1_get_surface_effects(st.manager, s_ok);
	wl_surface_destroy(s_ok);
	wex_surface_effects_v1_destroy(fx_ok);
	if (wl_display_roundtrip(display) < 0) {
		fprintf(stderr, "[surface-effects-client] destroy after wl_surface_destroy unexpectedly failed\n");
		wex_window_manager_v1_destroy(st.manager);
		wl_compositor_destroy(st.compositor);
		wl_registry_destroy(registry);
		wl_display_disconnect(display);
		return 1;
	}

	/* Now confirm set_corner_radius after wl_surface_destroy raises surface_destroyed. */
	struct wl_surface *surface = wl_compositor_create_surface(st.compositor);
	struct wex_surface_effects_v1 *fx =
		wex_window_manager_v1_get_surface_effects(st.manager, surface);
	wl_surface_destroy(surface);
	wl_display_roundtrip(display);

	wex_surface_effects_v1_set_corner_radius(fx, 8, WEX_SURFACE_EFFECTS_V1_CORNER_ALL);
	int rt = wl_display_roundtrip(display);
	int err = wl_display_get_error(display);
	const struct wl_interface *iface = NULL;
	uint32_t err_id = 0;
	uint32_t proto_code = 0;
	if (err == EPROTO) {
		proto_code = wl_display_get_protocol_error(display, &iface, &err_id);
	}

	wex_surface_effects_v1_destroy(fx);
	wex_window_manager_v1_destroy(st.manager);
	wl_compositor_destroy(st.compositor);
	wl_registry_destroy(registry);
	wl_display_disconnect(display);

	if (rt >= 0 || err != EPROTO ||
	    iface != &wex_surface_effects_v1_interface ||
	    proto_code != WEX_SURFACE_EFFECTS_V1_ERROR_SURFACE_DESTROYED) {
		fprintf(stderr, "[surface-effects-client] expected surface_destroyed error, got rt=%d err=%d iface=%s code=%u\n",
			rt, err, iface ? iface->name : "(null)", proto_code);
		return 1;
	}
	printf("[surface-effects-client] surface_destroyed protocol error check OK\n");
	return 0;
}

/* set_filter with a mode outside the filter enum must raise invalid_filter. */
static int
test_invalid_filter_error(const char *socket_name)
{
	struct wl_display *display = wl_display_connect(socket_name);
	if (!display) {
		fprintf(stderr, "[surface-effects-client] failed to connect for invalid_filter check\n");
		return 1;
	}
	struct wl_registry *registry = wl_display_get_registry(display);
	struct proto_check_state st = { .bind_version = 17 };
	wl_registry_add_listener(registry, &proto_check_listener, &st);
	wl_display_roundtrip(display);

	if (!st.manager || !st.compositor) {
		fprintf(stderr, "[surface-effects-client] missing manager v17 or compositor\n");
		if (st.manager) wex_window_manager_v1_destroy(st.manager);
		if (st.compositor) wl_compositor_destroy(st.compositor);
		wl_registry_destroy(registry);
		wl_display_disconnect(display);
		return 1;
	}

	struct wl_surface *surface = wl_compositor_create_surface(st.compositor);
	struct wex_surface_effects_v1 *fx =
		wex_window_manager_v1_get_surface_effects(st.manager, surface);
	wex_surface_effects_v1_set_filter(fx, 2);
	int rt = wl_display_roundtrip(display);
	int err = wl_display_get_error(display);
	const struct wl_interface *iface = NULL;
	uint32_t err_id = 0;
	uint32_t proto_code = 0;
	if (err == EPROTO) {
		proto_code = wl_display_get_protocol_error(display, &iface, &err_id);
	}

	wex_surface_effects_v1_destroy(fx);
	wl_surface_destroy(surface);
	wex_window_manager_v1_destroy(st.manager);
	wl_compositor_destroy(st.compositor);
	wl_registry_destroy(registry);
	wl_display_disconnect(display);

	if (rt >= 0 || err != EPROTO ||
	    iface != &wex_surface_effects_v1_interface ||
	    proto_code != WEX_SURFACE_EFFECTS_V1_ERROR_INVALID_FILTER) {
		fprintf(stderr, "[surface-effects-client] expected invalid_filter error, got rt=%d err=%d iface=%s code=%u\n",
			rt, err, iface ? iface->name : "(null)", proto_code);
		return 1;
	}
	printf("[surface-effects-client] invalid_filter protocol error check OK\n");
	return 0;
}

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

	if (test_v16_render_surface_compat(socket_name) != 0) {
		return 1;
	}
	if (test_already_exists_error(socket_name) != 0) {
		return 1;
	}
	if (test_surface_destroyed_error(socket_name) != 0) {
		return 1;
	}
	if (test_invalid_filter_error(socket_name) != 0) {
		return 1;
	}

	struct wex_context ctx;
	if (!wex_context_init(&ctx, socket_name)) {
		fprintf(stderr, "[surface-effects-client] failed to init wex_context on '%s'\n", socket_name);
		return 1;
	}
	if (!ctx.wex_window_manager || ctx.wex_window_manager_version < 17) {
		fprintf(stderr, "[surface-effects-client] wex_window_manager v17+ required (got %u)\n",
			ctx.wex_window_manager_version);
		wex_context_finish(&ctx);
		return 1;
	}
	if (!ctx.subcompositor) {
		fprintf(stderr, "[surface-effects-client] wl_subcompositor is required\n");
		wex_context_finish(&ctx);
		return 1;
	}

	struct xx_zone_v1 *zone = NULL;
	if (ctx.zone_manager) {
		zone = xx_zone_manager_v1_get_zone(ctx.zone_manager, NULL);
		wl_display_roundtrip(ctx.display);
	}

	/* Parent window: 400x300 solid blue 0xFF0000FF at (200, 200) */
	struct wex_window_obj parent_win;
	if (!wex_window_init(&parent_win, &ctx, "EffectsParent", 400, 300, 0xFF0000FF)) {
		fprintf(stderr, "[surface-effects-client] failed to create parent window\n");
		if (zone) xx_zone_v1_destroy(zone);
		wex_context_finish(&ctx);
		return 1;
	}
	parent_win.wex_win = wex_window_manager_v1_get_window(ctx.wex_window_manager, parent_win.xdg_toplevel);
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

	/* Synchronized subsurface: 200x200 solid red 0xFFFF0000 at parent-local (100, 50)
	 * -> screen (300, 250)..(499, 449), centre (400, 350). */
	struct wex_buffer sub_buf = { 0 };
	if (!wex_buffer_create(&ctx, &sub_buf, 200, 200, 0xFFFF0000)) {
		fprintf(stderr, "[surface-effects-client] failed to create subsurface buffer\n");
		wex_window_finish(&parent_win);
		if (zone) xx_zone_v1_destroy(zone);
		wex_context_finish(&ctx);
		return 1;
	}

	struct wl_surface *sub_surface = wl_compositor_create_surface(ctx.compositor);
	struct wl_subsurface *sub =
		wl_subcompositor_get_subsurface(ctx.subcompositor, sub_surface, parent_win.surface);
	wl_subsurface_set_sync(sub);
	wl_subsurface_set_position(sub, 100, 50);

	struct wex_surface_effects_v1 *fx =
		wex_window_manager_v1_get_surface_effects(ctx.wex_window_manager, sub_surface);

	wl_surface_attach(sub_surface, sub_buf.wl_buffer, 0, 0);
	wl_surface_damage(sub_surface, 0, 0, 200, 200);
	wl_surface_commit(sub_surface);
	wl_surface_commit(parent_win.surface);
	wl_display_roundtrip(ctx.display);

	/* Step (a): set radius 16 on all corners + nearest filter + child commit ONLY.
	 * Because the subsurface is synchronized, cached state must NOT apply until parent commits. */
	printf("[surface-effects-client] Step (a): set_corner_radius(16, ALL) + child commit only (sync cached)...\n");
	wex_surface_effects_v1_set_corner_radius(fx, 16, WEX_SURFACE_EFFECTS_V1_CORNER_ALL);
	wex_surface_effects_v1_set_filter(fx, WEX_SURFACE_EFFECTS_V1_FILTER_NEAREST);
	wl_surface_commit(sub_surface);
	wl_display_roundtrip(ctx.display);
	barrier_signal_and_wait(barrier_dir, "b_fx_sync_cached", "b_fx_sync_cached_cont");

	/* Step (b): parent commit applies the synchronized child's cached state (radius 16, ALL). */
	printf("[surface-effects-client] Step (b): parent commit (radius 16, ALL)...\n");
	wl_surface_commit(parent_win.surface);
	wl_display_roundtrip(ctx.display);
	barrier_signal_and_wait(barrier_dir, "b_fx_committed", "b_fx_committed_cont");

	/* Step (c): partial corner mask (top-left | bottom-right) + child & parent commit. */
	printf("[surface-effects-client] Step (c): set_corner_radius(16, TL|BR) + child & parent commit...\n");
	wex_surface_effects_v1_set_corner_radius(fx, 16,
		WEX_SURFACE_EFFECTS_V1_CORNER_TOP_LEFT | WEX_SURFACE_EFFECTS_V1_CORNER_BOTTOM_RIGHT);
	wl_surface_commit(sub_surface);
	wl_surface_commit(parent_win.surface);
	wl_display_roundtrip(ctx.display);
	barrier_signal_and_wait(barrier_dir, "b_fx_partial", "b_fx_partial_cont");

	/* Step (d): radius 0 removes corner clipping; switch back to linear filter + child & parent commit. */
	printf("[surface-effects-client] Step (d): set_corner_radius(0, ALL) + linear filter + commit...\n");
	wex_surface_effects_v1_set_corner_radius(fx, 0, WEX_SURFACE_EFFECTS_V1_CORNER_ALL);
	wex_surface_effects_v1_set_filter(fx, WEX_SURFACE_EFFECTS_V1_FILTER_LINEAR);
	wl_surface_commit(sub_surface);
	wl_surface_commit(parent_win.surface);
	wl_display_roundtrip(ctx.display);
	barrier_signal_and_wait(barrier_dir, "b_fx_cleared", "b_fx_cleared_cont");

	/* Step (r): radius 16 + commit, then unmap the subsurface by destroying its wl_subsurface
	 * and remap it with a new one. The compositor creates a new scene buffer for the
	 * surface; the unchanged effects state (no request after the remap) must still apply. */
	printf("[surface-effects-client] Step (r): radius 16, then remap with a new wl_subsurface...\n");
	wex_surface_effects_v1_set_corner_radius(fx, 16, WEX_SURFACE_EFFECTS_V1_CORNER_ALL);
	wl_surface_commit(sub_surface);
	wl_surface_commit(parent_win.surface);
	wl_display_roundtrip(ctx.display);

	wl_subsurface_destroy(sub);
	wl_surface_commit(parent_win.surface);
	wl_display_roundtrip(ctx.display);

	sub = wl_subcompositor_get_subsurface(ctx.subcompositor, sub_surface, parent_win.surface);
	wl_subsurface_set_sync(sub);
	wl_subsurface_set_position(sub, 100, 50);
	wl_surface_attach(sub_surface, sub_buf.wl_buffer, 0, 0);
	wl_surface_damage(sub_surface, 0, 0, 200, 200);
	wl_surface_commit(sub_surface);
	wl_surface_commit(parent_win.surface);
	wl_display_roundtrip(ctx.display);
	barrier_signal_and_wait(barrier_dir, "b_fx_remapped", "b_fx_remapped_cont");

	/* Step (d2): destroy effects object (radius 16 still set) -> next commit reverts to none. */
	printf("[surface-effects-client] Step (d2): destroy effects object -> next commit reverts to none...\n");

	wex_surface_effects_v1_destroy(fx);
	fx = NULL;
	wl_surface_commit(sub_surface);
	wl_surface_commit(parent_win.surface);
	wl_display_roundtrip(ctx.display);
	barrier_signal_and_wait(barrier_dir, "b_fx_destroyed", "b_fx_destroyed_cont");

	int err = wl_display_get_error(ctx.display);

	wl_subsurface_destroy(sub);
	wl_surface_destroy(sub_surface);
	wex_buffer_destroy(&sub_buf);
	wex_window_finish(&parent_win);
	if (zone) {
		xx_zone_v1_destroy(zone);
	}
	wex_context_finish(&ctx);

	if (err != 0) {
		fprintf(stderr, "[surface-effects-client] display error %d\n", err);
		return 1;
	}
	printf("[surface-effects-client] SUCCESS\n");
	return 0;
}
