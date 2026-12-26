/* SPDX-License-Identifier: GPL-2.0-or-later */

/*
 * BINT-123: a client that sends the place of an earlier step of a drag back after the drag (run-late-place.sh). It is sized by
 * its left edge, answers each size, and then asks for a place that it was told in the middle of the drag:
 *   50 ms after the last size   an answer that is late: the window stays
 *   400 ms after it             a wish: the window goes there
 *   50 ms after a drag of the title that follows later: a wish as well, the places are those of a resize long over
 * This goes through the answer to a client without a frame of its own. The refusal for one that draws its own frame is covered by
 * WineExplorer's scripts/wexbuild-root/wayland-own-frame.sh, KIND=scaled.
 * Where the window is, is seen by the pointer: its place in the surface, moved to a known point of the screen.
 *
 * usage: late-place-client [SOCKET]     exit status 0 when all is right
 */

#define _GNU_SOURCE
#include <linux/input-event-codes.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#pragma GCC diagnostic ignored "-Wunused-parameter"

#include "shm-common.h"
#include "xx-zones-v1-client-protocol.h"

#define SCREEN_W 1280
#define SCREEN_H 800
#define START_X 400
#define START_Y 300
#define START_W 200
#define HEIGHT 150

static struct wex_context ctx;
static struct wex_window_obj win;
static struct zwlr_virtual_pointer_v1 *vp;
static struct { int x, y; } told[64];
static int told_count, failures;

static void zone_size(void *data, struct xx_zone_v1 *zone, int32_t w, int32_t h) { }
static void zone_handle(void *data, struct xx_zone_v1 *zone, const char *handle) { }
static void zone_done(void *data, struct xx_zone_v1 *zone) { }
static void zone_item(void *data, struct xx_zone_v1 *zone, struct xx_zone_item_v1 *item) { }

static const struct xx_zone_v1_listener zone_listener = {
	.size = zone_size,
	.handle = zone_handle,
	.done = zone_done,
	.item_entered = zone_item,
	.item_left = zone_item,
	.item_blocked = zone_item,
};

static void
item_frame_extents(void *data, struct xx_zone_item_v1 *item, int32_t t, int32_t b, int32_t l, int32_t r)
{
}

static void
item_position(void *data, struct xx_zone_item_v1 *item, int32_t x, int32_t y)
{
	if (told_count < 64) {
		told[told_count].x = x;
		told[told_count++].y = y;
	}
}

static void
item_none(void *data, struct xx_zone_item_v1 *item)
{
}

static const struct xx_zone_item_v1_listener item_listener = {
	.frame_extents = item_frame_extents,
	.position = item_position,
	.position_failed = item_none,
	.closed = item_none,
};

static double
now_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000.0 + t.tv_nsec / 1e6;
}

/* Answers every size with a picture of that size, as long as it lasts. */
static void
run(int ms)
{
	double end = now_ms() + ms;

	for (;;) {
		wl_display_dispatch_pending(ctx.display);
		if (win.configured) {
			win.configured = false;
			if (win.configured_width && win.configured_width != win.width) {
				wex_buffer_destroy(&win.buffer);
				win.width = win.configured_width;
				if (!wex_buffer_create(&ctx, &win.buffer, win.width, HEIGHT, 0xFF3366CC)) {
					exit(2);
				}
			}
			wex_window_commit_buffer(&win);
		}
		wl_display_flush(ctx.display);
		double left = end - now_ms();
		if (left <= 0) {
			return;
		}
		if (wl_display_prepare_read(ctx.display) != 0) {
			continue;
		}
		struct pollfd pfd = { .fd = wl_display_get_fd(ctx.display), .events = POLLIN };
		if (poll(&pfd, 1, (int)left + 1) > 0) {
			wl_display_read_events(ctx.display);
		} else {
			wl_display_cancel_read(ctx.display);
		}
	}
}

static void
point(int x, int y)
{
	zwlr_virtual_pointer_v1_motion_absolute(vp, (uint32_t)now_ms(), x, y, SCREEN_W, SCREEN_H);
	zwlr_virtual_pointer_v1_frame(vp);
	run(60);   /* the compositor drops movements that come faster than the monitor's rate */
}

static void
button(bool down)
{
	zwlr_virtual_pointer_v1_button(vp, (uint32_t)now_ms(), BTN_LEFT,
		down ? WL_POINTER_BUTTON_STATE_PRESSED : WL_POINTER_BUTTON_STATE_RELEASED);
	zwlr_virtual_pointer_v1_frame(vp);
}

static int
window_x(int near)
{
	point(near, START_Y + 20);
	point(near + 1, START_Y + 21);
	return ctx.pointer_entered ? near + 1 - ctx.pointer_x : -1;
}

static void
check(const char *what, int got, int want)
{
	bool good = got >= 0 && want >= 0 && abs(got - want) <= 1;
	printf(" [%s] %s: at %d, expected %d\n", good ? "PASS" : "FAIL", what, got, want);
	fflush(stdout);
	failures += !good;
}

/* Sizes the window by its left edge, from x to x - 60 in three steps; returns the place it was told in the middle. */
static int
drag_left_edge(int x)
{
	point(x + 5, START_Y + 75);
	button(true);
	run(60);
	xdg_toplevel_resize(win.xdg_toplevel, ctx.seat, ctx.last_enter_serial, XDG_TOPLEVEL_RESIZE_EDGE_LEFT);
	run(60);
	told_count = 0;
	point(x - 15, START_Y + 75);
	int middle = told_count ? told[told_count - 1].x : -1;
	point(x - 35, START_Y + 75);
	point(x - 55, START_Y + 75);
	button(false);
	return middle;
}

int
main(int argc, char **argv)
{
	if (!wex_context_init(&ctx, argc > 1 ? argv[1] : NULL)) {
		return 2;
	}
	if (!ctx.zone_manager || !ctx.virtual_pointer_manager) {
		fprintf(stderr, "no zones or no virtual pointer: use the private socket\n");
		return 2;
	}
	vp = zwlr_virtual_pointer_manager_v1_create_virtual_pointer(ctx.virtual_pointer_manager, ctx.seat);
	struct xx_zone_v1 *zone = xx_zone_manager_v1_get_zone(ctx.zone_manager, NULL);
	xx_zone_v1_add_listener(zone, &zone_listener, NULL);
	if (!wex_window_init(&win, &ctx, "LatePlace", START_W, HEIGHT, 0xFF3366CC)) {
		return 2;
	}
	win.zone_item = xx_zone_manager_v1_get_zone_item(ctx.zone_manager, win.xdg_toplevel);
	xx_zone_item_v1_add_listener(win.zone_item, &item_listener, NULL);
	xx_zone_v1_add_item(zone, win.zone_item);
	xx_zone_item_v1_set_position(win.zone_item, START_X, START_Y);
	wl_surface_commit(win.surface);
	run(300);
	check("the window opens at its place", window_x(START_X + 100), START_X);

	int middle = drag_left_edge(START_X);
	run(50);
	check("the drag told the place of its first step", middle, START_X - 20);
	xx_zone_item_v1_set_position(win.zone_item, middle, START_Y);
	run(60);
	check("a place of the drag 50 ms after it moves nothing", window_x(START_X + 100), START_X - 60);
	xx_zone_item_v1_set_position(win.zone_item, middle, START_Y + 1);
	run(60);
	check("a place that was not told moves the window", window_x(START_X + 100), middle);
	xx_zone_item_v1_set_position(win.zone_item, START_X, START_Y);
	run(400);

	check("it goes back", window_x(START_X + 100), START_X);
	middle = drag_left_edge(START_X);
	run(400);
	xx_zone_item_v1_set_position(win.zone_item, middle, START_Y);
	run(60);
	check("the same place 400 ms after a drag is taken", window_x(START_X + 100), middle);
	run(400);

	point(START_X + 50, START_Y + 20);
	button(true);
	run(60);
	xdg_toplevel_move(win.xdg_toplevel, ctx.seat, ctx.last_enter_serial);
	run(60);
	point(START_X + 80, START_Y + 20);
	point(START_X + 100, START_Y + 20);
	button(false);
	run(50);
	xx_zone_item_v1_set_position(win.zone_item, middle, START_Y);
	run(60);
	check("and 50 ms after a drag of the title", window_x(START_X + 100), middle);

	printf(failures ? "FAIL late place (%d)\n" : "PASS late place\n", failures);
	return failures != 0;
}
