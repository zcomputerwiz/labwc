// SPDX-License-Identifier: GPL-2.0-only
/*
 * lock-drag-client: the session is locked while a window of the private socket is dragged
 *
 * Copyright (C) 2026 WineExplorer contributors
 *
 * Such a window keeps the keyboard during a move or a resize (BINT-104). Nothing that is typed after the lock may reach it,
 * and the lock screen gets every key, also while the button is still down.
 *
 * Needs a headless compositor with WEXCOMP_TEST_PROTOCOLS=1. Usage: lock-drag-client [--socket NAME]
 */

#define _GNU_SOURCE
#include <linux/input-event-codes.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon.h>

#include "ext-session-lock-v1-client-protocol.h"
#include "shm-common.h"

static struct wex_context program, locker;
static struct ext_session_lock_manager_v1 *lock_manager;
static struct zwlr_virtual_pointer_v1 *pointer;
static struct zwp_virtual_keyboard_v1 *keyboard;
static int failures;

static void
check(bool ok, const char *mode, const char *what)
{
	printf("%s %s: %s\n", ok ? "ok" : "FAILED", mode, what);
	failures += !ok;
}

static void
sync_all(void)
{
	for (int i = 0; i < 3; i++) {
		wl_display_roundtrip(program.display);
		wl_display_roundtrip(locker.display);
	}
}

static void
handle_global(void *data, struct wl_registry *registry, uint32_t name, const char *interface, uint32_t version)
{
	if (!strcmp(interface, ext_session_lock_manager_v1_interface.name)) {
		lock_manager = wl_registry_bind(registry, name, &ext_session_lock_manager_v1_interface, 1);
	}
}

static void handle_global_remove(void *data, struct wl_registry *registry, uint32_t name) {}

static const struct wl_registry_listener registry_listener = {
	.global = handle_global,
	.global_remove = handle_global_remove,
};

static struct wex_buffer lock_buffer;
static struct wl_surface *lock_surface;

static void
lock_configure(void *data, struct ext_session_lock_surface_v1 *surface, uint32_t serial, uint32_t width, uint32_t height)
{
	ext_session_lock_surface_v1_ack_configure(surface, serial);
	wex_buffer_create(&locker, &lock_buffer, width, height, 0xff101010);
	wl_surface_attach(lock_surface, lock_buffer.wl_buffer, 0, 0);
	wl_surface_commit(lock_surface);
}

static const struct ext_session_lock_surface_v1_listener lock_surface_listener = { .configure = lock_configure };

static bool
make_devices(void)
{
	struct xkb_context *context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
	struct xkb_rule_names names = { 0 };
	struct xkb_keymap *keymap = xkb_keymap_new_from_names(context, &names, XKB_KEYMAP_COMPILE_NO_FLAGS);
	char *text = keymap ? xkb_keymap_get_as_string(keymap, XKB_KEYMAP_FORMAT_TEXT_V1) : NULL;
	if (!text || !locker.virtual_keyboard_manager || !locker.virtual_pointer_manager) {
		return false;
	}
	size_t size = strlen(text) + 1;
	int fd = memfd_create("lock-drag-keymap", 0);
	if (fd < 0 || write(fd, text, size) != (ssize_t)size) {
		return false;
	}
	keyboard = zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(locker.virtual_keyboard_manager, locker.seat);
	zwp_virtual_keyboard_v1_keymap(keyboard, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd, size);
	close(fd);
	pointer = zwlr_virtual_pointer_manager_v1_create_virtual_pointer(locker.virtual_pointer_manager, locker.seat);
	sync_all();
	return true;
}

static void
move(int x, int y)
{
	zwlr_virtual_pointer_v1_motion_absolute(pointer, 0, x, y, 1280, 720);
	zwlr_virtual_pointer_v1_frame(pointer);
	sync_all();
}

static void
button(bool down)
{
	zwlr_virtual_pointer_v1_button(pointer, 0, BTN_LEFT, down ? WL_POINTER_BUTTON_STATE_PRESSED : WL_POINTER_BUTTON_STATE_RELEASED);
	zwlr_virtual_pointer_v1_frame(pointer);
	sync_all();
}

static void
type(void)
{
	zwp_virtual_keyboard_v1_key(keyboard, 0, KEY_B, WL_KEYBOARD_KEY_STATE_PRESSED);
	zwp_virtual_keyboard_v1_key(keyboard, 0, KEY_B, WL_KEYBOARD_KEY_STATE_RELEASED);
	sync_all();
}

/* a drag of the window; resize: its bottom right corner. false: it has not begun */
static bool
begin_drag(struct wex_window_obj *window, bool resize)
{
	move(640, 360);
	button(true);
	if (program.pointer_focus_surface != window->surface) {
		return false;
	}
	if (resize) {
		xdg_toplevel_resize(window->xdg_toplevel, program.seat, program.last_button_serial, XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM_RIGHT);
	} else {
		xdg_toplevel_move(window->xdg_toplevel, program.seat, program.last_button_serial);
	}
	sync_all();
	move(650, 370);
	/* the compositor takes the pointer for the drag, and the window keeps the keyboard */
	return !program.pointer_focus_surface && program.keyboard_focus_surface == window->surface;
}

static void
run(struct wex_window_obj *window, bool resize, bool with_surface)
{
	char mode[64];
	snprintf(mode, sizeof(mode), "%s, lock screen %s", resize ? "resize" : "move", with_surface ? "shown" : "never shown");

	check(begin_drag(window, resize), mode, "a drag goes on");
	unsigned keys = program.key_event_count;
	struct ext_session_lock_v1 *lock = ext_session_lock_manager_v1_lock(lock_manager);
	struct ext_session_lock_surface_v1 *surface = NULL;
	if (with_surface) {
		lock_surface = wl_compositor_create_surface(locker.compositor);
		surface = ext_session_lock_v1_get_lock_surface(lock, lock_surface, locker.output);
		ext_session_lock_surface_v1_add_listener(surface, &lock_surface_listener, NULL);
	}
	sync_all();
	check(!program.keyboard_focus_surface, mode, "the lock takes the keyboard from the window");
	unsigned lock_keys = locker.key_event_count;
	type();
	if (with_surface) {
		check(locker.key_event_count == lock_keys + 2, mode, "the lock screen gets the first key, the button is still down");
	}
	button(false);
	type();
	if (with_surface) {
		check(locker.key_event_count == lock_keys + 4, mode, "and the next one, the button is up");
	}
	check(program.key_event_count == keys && !program.keyboard_focus_surface, mode, "the window gets nothing");

	if (surface) {
		ext_session_lock_surface_v1_destroy(surface);
		wl_surface_destroy(lock_surface);
	}
	ext_session_lock_v1_unlock_and_destroy(lock);
	sync_all();
	type();
	check(program.keyboard_focus_surface == window->surface && program.key_event_count == keys + 2, mode,
		"after the unlock the window has the keyboard again");
}

int
main(int argc, char **argv)
{
	const char *socket = argc == 3 && !strcmp(argv[1], "--socket") ? argv[2] : "wex-shell-0";
	struct wex_window_obj window;

	setvbuf(stdout, NULL, _IOLBF, 0);
	if (!wex_context_init(&program, socket) || !wex_context_init(&locker, socket)) {
		return 1;
	}
	wl_registry_add_listener(wl_display_get_registry(locker.display), &registry_listener, NULL);
	sync_all();
	if (!lock_manager || !make_devices() || !wex_window_init(&window, &program, "dragged", 600, 400, 0xff406080)) {
		printf("FAILED a protocol is missing\n");
		return 1;
	}
	wl_surface_commit(window.surface);
	sync_all();
	wex_window_commit_buffer(&window);
	sync_all();
	for (int i = 0; i < 4; i++) {
		run(&window, i & 1, i & 2);
	}
	printf("%s\n", failures ? "LOCK_DRAG_FAILED" : "LOCK_DRAG_PASSED");
	return failures != 0;
}
