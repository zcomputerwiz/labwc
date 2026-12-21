/* SPDX-License-Identifier: GPL-2.0-or-later */

/*
 * BINT-35 follow-up: one window in a zone, placed with set_position on request. The compositor's outputs go away and come back
 * while it runs (WEX_LAB_OUTPUT_HOTPLUG, SIGUSR2); a zone left with no output must get one again when an output appears, so
 * set_position works again instead of failing with position_failed.
 *
 * usage: zone-orphan-client DIR [SOCKET]
 * Every time the file DIR/setpos exists it is removed and read as "X Y", and set_position(X, Y) is asked. The answers are
 * printed, one per line: "zone-orphan: position X Y" or "zone-orphan: position_failed". The client leaves when DIR/quit exists.
 */

#define _GNU_SOURCE
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#pragma GCC diagnostic ignored "-Wunused-parameter"

#include "shm-common.h"
#include "xx-zones-v1-client-protocol.h"

static void
zone_size(void *data, struct xx_zone_v1 *zone, int32_t w, int32_t h)
{
	printf("zone-orphan: zone size %dx%d\n", w, h);
	fflush(stdout);
}

static void
zone_handle(void *data, struct xx_zone_v1 *zone, const char *handle)
{
}

static void
zone_done(void *data, struct xx_zone_v1 *zone)
{
}

static void
zone_item_entered(void *data, struct xx_zone_v1 *zone, struct xx_zone_item_v1 *item)
{
}

static void
zone_item_left(void *data, struct xx_zone_v1 *zone, struct xx_zone_item_v1 *item)
{
}

static void
zone_item_blocked(void *data, struct xx_zone_v1 *zone, struct xx_zone_item_v1 *item)
{
}

static const struct xx_zone_v1_listener zone_listener = {
	.size = zone_size,
	.handle = zone_handle,
	.done = zone_done,
	.item_entered = zone_item_entered,
	.item_left = zone_item_left,
	.item_blocked = zone_item_blocked,
};

static void
item_frame_extents(void *data, struct xx_zone_item_v1 *item, int32_t t, int32_t b, int32_t l, int32_t r)
{
}

static void
item_position(void *data, struct xx_zone_item_v1 *item, int32_t x, int32_t y)
{
	printf("zone-orphan: position %d %d\n", x, y);
	fflush(stdout);
}

static void
item_position_failed(void *data, struct xx_zone_item_v1 *item)
{
	printf("zone-orphan: position_failed\n");
	fflush(stdout);
}

static void
item_closed(void *data, struct xx_zone_item_v1 *item)
{
}

static const struct xx_zone_item_v1_listener item_listener = {
	.frame_extents = item_frame_extents,
	.position = item_position,
	.position_failed = item_position_failed,
	.closed = item_closed,
};

int
main(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: %s DIR [SOCKET]\n", argv[0]);
		return 2;
	}
	wex_install_signal_handlers();

	struct wex_context ctx;
	if (!wex_context_init(&ctx, argc > 2 ? argv[2] : NULL)) {
		return 1;
	}
	if (!ctx.zone_manager) {
		fprintf(stderr, "xx_zone_manager_v1 not available\n");
		return 1;
	}

	struct xx_zone_v1 *zone = xx_zone_manager_v1_get_zone(ctx.zone_manager, NULL);
	xx_zone_v1_add_listener(zone, &zone_listener, NULL);
	wl_display_roundtrip(ctx.display);

	struct wex_window_obj win;
	memset(&win, 0, sizeof(win));
	if (!wex_window_init(&win, &ctx, "ZoneOrphan", 200, 150, 0xFF3366CC)) {
		fprintf(stderr, "cannot create the window\n");
		return 1;
	}
	win.zone_item = xx_zone_manager_v1_get_zone_item(ctx.zone_manager, win.xdg_toplevel);
	xx_zone_item_v1_add_listener(win.zone_item, &item_listener, NULL);
	xx_zone_v1_add_item(zone, win.zone_item);
	wl_surface_commit(win.surface);
	wl_display_roundtrip(ctx.display);
	wex_window_commit_buffer(&win);
	wl_display_roundtrip(ctx.display);
	printf("zone-orphan: ready\n");
	fflush(stdout);

	char setpos[512], quit[512];
	snprintf(setpos, sizeof(setpos), "%s/setpos", argv[1]);
	snprintf(quit, sizeof(quit), "%s/quit", argv[1]);
	while (wex_running && access(quit, F_OK) != 0) {
		FILE *f = fopen(setpos, "r");
		if (f) {
			int x = 0, y = 0;
			if (fscanf(f, "%d %d", &x, &y) == 2) {
				xx_zone_item_v1_set_position(win.zone_item, x, y);
				wl_surface_commit(win.surface);
			}
			fclose(f);
			unlink(setpos);
		}
		struct pollfd pfd = { .fd = wl_display_get_fd(ctx.display), .events = POLLIN };
		wl_display_flush(ctx.display);
		if (wl_display_prepare_read(ctx.display) != 0) {
			wl_display_dispatch_pending(ctx.display);
			continue;
		}
		if (poll(&pfd, 1, 200) > 0) {
			wl_display_read_events(ctx.display);
		} else {
			wl_display_cancel_read(ctx.display);
		}
		wl_display_dispatch_pending(ctx.display);
	}
	wex_window_finish(&win);
	xx_zone_v1_destroy(zone);
	wex_context_finish(&ctx);
	return 0;
}
