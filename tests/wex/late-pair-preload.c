// SPDX-License-Identifier: GPL-2.0-only
/*
 * late-pair-preload.c: loaded into the compositor (LD_PRELOAD) by run-late-pair.sh. It holds back the message that names
 * the surface of an X11 window (WL_SURFACE_SERIAL) until everything that Xwayland has sent over Wayland is handled: the
 * surface then has its first picture before it is known whose it is. Otherwise that takes a compositor that is busy at the
 * right moment, as one that has just started is (B423).
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wayland-server-core.h>
#include <xcb/xcb.h>

static struct wl_display *display;

struct wl_display *
wl_display_create(void)
{
	struct wl_display *(*real)(void) = (struct wl_display *(*)(void))dlsym(RTLD_NEXT, "wl_display_create");
	return display = real();
}

static xcb_atom_t
serial_atom(xcb_connection_t *conn)
{
	static const char name[] = "WL_SURFACE_SERIAL";
	static xcb_connection_t *of;
	static xcb_atom_t atom;
	if (of != conn) {
		xcb_intern_atom_reply_t *reply = xcb_intern_atom_reply(conn,
			xcb_intern_atom(conn, 0, strlen(name), name), NULL);
		atom = reply ? reply->atom : XCB_ATOM_NONE;
		of = conn;
		free(reply);
	}
	return atom;
}

xcb_generic_event_t *
xcb_poll_for_event(xcb_connection_t *conn)
{
	static xcb_generic_event_t *(*real)(xcb_connection_t *);
	static bool inside;
	if (!real) {
		real = (xcb_generic_event_t *(*)(xcb_connection_t *))dlsym(RTLD_NEXT, "xcb_poll_for_event");
	}
	if (inside) {
		return NULL;
	}
	xcb_generic_event_t *event = real(conn);
	if (event && display && (event->response_type & 0x7f) == XCB_CLIENT_MESSAGE
			&& ((xcb_client_message_event_t *)event)->type == serial_atom(conn)) {
		inside = true;
		for (int i = 0; i < 20; i++) {
			wl_display_flush_clients(display);
			wl_event_loop_dispatch(wl_display_get_event_loop(display), 10);
		}
		inside = false;
		fprintf(stderr, "late-pair: held back the surface of window %u\n",
			((xcb_client_message_event_t *)event)->window);
	}
	return event;
}
