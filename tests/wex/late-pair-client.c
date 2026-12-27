// SPDX-License-Identifier: GPL-2.0-only
/*
 * late-pair-client.c: X11 windows that are painted once and then stand still, for run-late-pair.sh: a usual one
 * (red, 200x150) and, past the window manager, as menus are, one at 400,300 (green, 120x90) and one that is shown, taken
 * back and shown again at once at 100,400 (blue, 60x50). Between them windows that go again at once or 20 ms later, as a
 * tooltip may (yellow): none of them may stay. Two change sides while they are shown: one that the window manager had (orange,
 * 70x40), one that it gets (cyan, 150x60).
 *
 * late-pair-client COLOR X Y [usual]: one window of 100x80 (run-frame-watch.sh), past the window manager without "usual".
 */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <xcb/xcb.h>

static xcb_window_t
show(xcb_connection_t *conn, xcb_screen_t *screen, uint32_t color, int x, int y, int width, int height, uint32_t past_wm)
{
	uint32_t values[] = { color, past_wm, XCB_EVENT_MASK_STRUCTURE_NOTIFY };
	xcb_window_t window = xcb_generate_id(conn);
	xcb_create_window(conn, XCB_COPY_FROM_PARENT, window, screen->root, x, y, width, height, 0,
		XCB_WINDOW_CLASS_INPUT_OUTPUT, screen->root_visual, XCB_CW_BACK_PIXEL | XCB_CW_OVERRIDE_REDIRECT
		| XCB_CW_EVENT_MASK, values);
	xcb_change_property(conn, XCB_PROP_MODE_REPLACE, window, XCB_ATOM_WM_NAME, XCB_ATOM_STRING, 8, 9, "late pair");
	xcb_map_window(conn, window);
	xcb_flush(conn);
	/* a window manager maps a usual window later: taken back before that, it would be shown after it has gone */
	xcb_generic_event_t *event;
	bool mapped = false;
	while (!mapped && (event = xcb_wait_for_event(conn))) {
		mapped = (event->response_type & 0x7f) == XCB_MAP_NOTIFY && ((xcb_map_notify_event_t *)event)->window == window;
		free(event);
	}
	return window;
}

/* the compositor hears of it with the next change of place */
static void
change_side(xcb_connection_t *conn, xcb_window_t window, uint32_t past_wm, uint32_t y)
{
	xcb_change_window_attributes(conn, window, XCB_CW_OVERRIDE_REDIRECT, &past_wm);
	uint32_t place[] = { 900, y };
	xcb_configure_window(conn, window, XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y, place);
	xcb_flush(conn);
}

int
main(int argc, char **argv)
{
	xcb_connection_t *conn = xcb_connect(NULL, NULL);
	if (xcb_connection_has_error(conn)) {
		fprintf(stderr, "no X display\n");
		return 1;
	}
	xcb_screen_t *screen = xcb_setup_roots_iterator(xcb_get_setup(conn)).data;
	if (argc > 3) {
		show(conn, screen, strtoul(argv[1], NULL, 16), atoi(argv[2]), atoi(argv[3]), 100, 80, argc == 4);
		pause();
	}
	show(conn, screen, 0xff0000, 40, 40, 200, 150, 0);
	sleep(1);
	show(conn, screen, 0x00ff00, 400, 300, 120, 90, 1);
	for (int i = 0; i < 20; i++) {
		xcb_window_t tip = show(conn, screen, 0xffff00, 600, 100, 80, 30, i % 4 != 3);
		if (i % 2) {
			usleep(20000);
		}
		xcb_unmap_window(conn, tip);
		xcb_flush(conn);
	}
	xcb_window_t again = show(conn, screen, 0x0000ff, 100, 400, 60, 50, 1);
	xcb_unmap_window(conn, again);
	xcb_map_window(conn, again);
	xcb_flush(conn);
	xcb_window_t leaves = show(conn, screen, 0xff8000, 300, 100, 70, 40, 0);
	xcb_window_t comes = show(conn, screen, 0x00ffff, 300, 200, 150, 60, 1);
	sleep(1);
	change_side(conn, leaves, 1, 400);
	change_side(conn, comes, 0, 500);
	sleep(1);	/* the window manager puts it in the middle, as a new one; there it would cover the red one */
	change_side(conn, comes, 0, 500);
	pause();
	return 0;
}
