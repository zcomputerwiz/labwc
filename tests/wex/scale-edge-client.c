/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * BINT-27: the preferred (fractional) scale a window with a corner radius gets at the edge of an output, with two outputs of
 * different scale (run-scale-edge.sh: HEADLESS-1 100% at 0,0, HEADLESS-2 150% at 1280,0, side by side). The window has
 * corner pieces, so its own scene surface is disabled; every scene surface of one wl_surface used to vote on its scale
 * (an alternating preferred scale at the edge) and, with plain pieces and no voter, a disabled surface kept its last scale for good.
 * Steps: at the right edge of the first output (its zone, x 980: the window covers 980..1280, half of it is on the second output
 * too), moved to the second output's zone, and back. Each step waits STEP_MS and prints "STEP name: events N last S".
 * Expectations (it exits 1 when one fails):
 *   edge: at most 2 scale events (no alternation), last 120 or 180
 *   second output: last 180 and at most 2 events
 *   first output again: last 120 and at most 2 events
 */
#define _GNU_SOURCE
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wayland-client.h>
#include "shm-common.h"
#include "wex-window-v1-client-protocol.h"
#include "xx-zones-v1-client-protocol.h"
#include "fractional-scale-v1-client-protocol.h"

#define STEP_MS 1500

static unsigned g_events;
static uint32_t g_last;

static void
preferred_scale(void *data, struct wp_fractional_scale_v1 *fs, uint32_t scale)
{
	(void)data; (void)fs;
	g_events++;
	g_last = scale;
	printf("[scale-edge] preferred scale %u\n", scale);
}

static const struct wp_fractional_scale_v1_listener fs_listener = {
	.preferred_scale = preferred_scale,
};

static int g_x = -99999, g_failed_moves;

struct out { struct wl_output *wl; char name[32]; };
static struct out g_out[4];
static unsigned g_nout;

static void out_geometry(void *d, struct wl_output *o, int32_t x, int32_t y, int32_t pw, int32_t ph, int32_t sp,
		const char *mk, const char *md, int32_t t) { (void)d; (void)o; (void)x; (void)y; (void)pw; (void)ph; (void)sp; (void)mk; (void)md; (void)t; }
static void out_mode(void *d, struct wl_output *o, uint32_t f, int32_t w, int32_t h, int32_t r) { (void)d; (void)o; (void)f; (void)w; (void)h; (void)r; }
static void out_done(void *d, struct wl_output *o) { (void)d; (void)o; }
static void out_scale(void *d, struct wl_output *o, int32_t f) { (void)d; (void)o; (void)f; }
static void out_name(void *d, struct wl_output *o, const char *name) { struct out *u = d; (void)o; snprintf(u->name, sizeof(u->name), "%s", name); }
static void out_description(void *d, struct wl_output *o, const char *x) { (void)d; (void)o; (void)x; }
static const struct wl_output_listener out_listener = {
	.geometry = out_geometry, .mode = out_mode, .done = out_done, .scale = out_scale, .name = out_name,
	.description = out_description,
};

static void
reg_global(void *d, struct wl_registry *reg, uint32_t name, const char *iface, uint32_t version)
{
	(void)d;
	if (!strcmp(iface, wl_output_interface.name) && g_nout < 4) {
		struct out *u = &g_out[g_nout++];
		u->wl = wl_registry_bind(reg, name, &wl_output_interface, version < 4 ? version : 4);
		wl_output_add_listener(u->wl, &out_listener, u);
	}
}
static void reg_remove(void *d, struct wl_registry *reg, uint32_t name) { (void)d; (void)reg; (void)name; }
static const struct wl_registry_listener reg_listener = { .global = reg_global, .global_remove = reg_remove };

static struct wl_output *
output_named(const char *name)
{
	for (unsigned i = 0; i < g_nout; i++) {
		if (!strcmp(g_out[i].name, name)) {
			return g_out[i].wl;
		}
	}
	return NULL;
}

static void
item_frame_extents(void *d, struct xx_zone_item_v1 *i, int32_t t, int32_t b, int32_t l, int32_t rr)
{
	(void)d; (void)i; (void)t; (void)b; (void)l; (void)rr;
}

static void
item_position(void *d, struct xx_zone_item_v1 *i, int32_t x, int32_t y)
{
	(void)d; (void)i;
	g_x = x;
	printf("[scale-edge] window at %d,%d\n", x, y);
}

static void
item_position_failed(void *d, struct xx_zone_item_v1 *i)
{
	(void)d; (void)i;
	g_failed_moves++;
	printf("[scale-edge] position_failed\n");
}

static void
item_closed(void *d, struct xx_zone_item_v1 *i)
{
	(void)d; (void)i;
}

static const struct xx_zone_item_v1_listener item_listener = {
	.frame_extents = item_frame_extents,
	.position = item_position,
	.position_failed = item_position_failed,
	.closed = item_closed,
};

static void
dispatch_for(struct wl_display *display, int ms)
{
	struct timespec t0;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	for (;;) {
		struct timespec t1;
		clock_gettime(CLOCK_MONOTONIC, &t1);
		long elapsed = (t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000;
		if (elapsed >= ms) {
			break;
		}
		while (wl_display_prepare_read(display) != 0) {
			wl_display_dispatch_pending(display);
		}
		wl_display_flush(display);
		struct pollfd pfd = { .fd = wl_display_get_fd(display), .events = POLLIN };
		if (poll(&pfd, 1, 50) > 0) {
			wl_display_read_events(display);
		} else {
			wl_display_cancel_read(display);
		}
		wl_display_dispatch_pending(display);
	}
}

static int failed;

static void
expect(bool ok, const char *what)
{
	printf("[scale-edge] %s %s\n", ok ? "PASS" : "FAIL", what);
	if (!ok) {
		failed = 1;
	}
}

int
main(int argc, char **argv)
{
	const char *socket_name = "wex-shell-0";
	for (int i = 1; i + 1 < argc; i++) {
		if (strcmp(argv[i], "--socket") == 0) {
			socket_name = argv[++i];
		}
	}
	struct wex_context ctx;
	if (!wex_context_init(&ctx, socket_name)) {
		fprintf(stderr, "failed to init wex_context on '%s'\n", socket_name);
		return 1;
	}
	if (!ctx.wex_window_manager || !ctx.zone_manager || !ctx.fractional_scale_manager) {
		fprintf(stderr, "wex_window_manager, zones or fractional scale not available\n");
		return 1;
	}
	struct wl_registry *reg = wl_display_get_registry(ctx.display);
	wl_registry_add_listener(reg, &reg_listener, NULL);
	wl_display_roundtrip(ctx.display);
	wl_display_roundtrip(ctx.display);
	struct wl_output *out1 = output_named("HEADLESS-1"), *out2 = output_named("HEADLESS-2");
	if (!out1 || !out2) {
		fprintf(stderr, "outputs HEADLESS-1 and HEADLESS-2 not found\n");
		return 1;
	}
	struct xx_zone_v1 *zone = xx_zone_manager_v1_get_zone(ctx.zone_manager, out1);
	struct xx_zone_v1 *zone2 = xx_zone_manager_v1_get_zone(ctx.zone_manager, out2);
	wl_display_roundtrip(ctx.display);

	struct wex_window_obj win;
	if (!wex_window_init(&win, &ctx, "EdgeWindow", 300, 200, 0xFF3366CC)) {
		fprintf(stderr, "failed to create the window\n");
		return 1;
	}
	win.wex_win = wex_window_manager_v1_get_window(ctx.wex_window_manager, win.xdg_toplevel);
	wex_window_v1_set_corner_radius(win.wex_win, 16);
	struct wp_fractional_scale_v1 *fs =
		wp_fractional_scale_manager_v1_get_fractional_scale(ctx.fractional_scale_manager, win.surface);
	wp_fractional_scale_v1_add_listener(fs, &fs_listener, NULL);
	win.zone_item = xx_zone_manager_v1_get_zone_item(ctx.zone_manager, win.xdg_toplevel);
	xx_zone_item_v1_add_listener(win.zone_item, &item_listener, NULL);
	xx_zone_v1_add_item(zone, win.zone_item);
	xx_zone_item_v1_set_position(win.zone_item, 1130, 100);   /* half on the first output, half on the second (adjacent) */
	wl_surface_commit(win.surface);
	wl_display_roundtrip(ctx.display);
	wex_window_commit_buffer(&win);

	dispatch_for(ctx.display, STEP_MS);
	printf("[scale-edge] STEP edge: events %u last %u\n", g_events, g_last);
	expect(g_events <= 2, "at the edge: at most 2 scale events (no alternation)");
	expect(g_last == 120 || g_last == 180, "at the edge: a scale of one of the outputs");
	expect(win.output_count >= 1, "at the edge: the surface is on an output (wl_surface.enter, no leave without one)");

	g_events = 0;
	xx_zone_v1_add_item(zone2, win.zone_item);
	xx_zone_item_v1_set_position(win.zone_item, 100, 100);
	wl_surface_commit(win.surface);
	dispatch_for(ctx.display, STEP_MS);
	printf("[scale-edge] STEP second: events %u last %u\n", g_events, g_last);
	expect(g_failed_moves == 0, "the zone moves were accepted");
	expect(g_last == 180, "on the 150% output: its scale (180)");
	expect(g_events <= 2, "on the 150% output: at most 2 scale events");
	expect(win.output_count >= 1, "on the 150% output: the surface is on an output");

	g_events = 0;
	xx_zone_v1_add_item(zone, win.zone_item);
	xx_zone_item_v1_set_position(win.zone_item, 1130, 100);
	wl_surface_commit(win.surface);
	dispatch_for(ctx.display, STEP_MS);
	printf("[scale-edge] STEP first: events %u last %u\n", g_events, g_last);
	expect(g_last == 120, "back on the 100% output: its scale (120)");
	expect(g_events <= 2, "back on the 100% output: at most 2 scale events");
	expect(win.output_count >= 1, "back on the 100% output: the surface is on an output");

	/* a move inside the zone that changes no output: no scale event, still on its output */
	g_events = 0;
	xx_zone_item_v1_set_position(win.zone_item, 300, 150);
	wl_surface_commit(win.surface);
	dispatch_for(ctx.display, STEP_MS);
	printf("[scale-edge] STEP within: events %u last %u\n", g_events, g_last);
	expect(g_events == 0 && g_last == 120, "moved within the 100% output: no scale event, still 120");
	expect(win.output_count >= 1, "moved within the 100% output: the surface is on an output");

	wp_fractional_scale_v1_destroy(fs);
	wex_window_finish(&win);
	wex_context_finish(&ctx);
	printf("[scale-edge] %s\n", failed ? "FAILED" : "SUCCESS");
	return failed;
}
