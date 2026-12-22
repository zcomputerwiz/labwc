// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * --hidden CONTROL: the session lock and the layer shell are not offered on either socket, and binding them by their number
 * is refused (BINT-54). CONTROL is the private socket of the same compositor with WEXCOMP_TEST_PROTOCOLS=1.
 *
 * Otherwise the shell's key combinations (wex_window_manager_v1 set_shell_keys, hold_keyboard). This client is the shell (private
 * socket), the program with the keyboard (ordinary socket) and the keyboard itself, so it decides in which order the
 * shell's hold_keyboard and the user's keys reach the compositor.
 *
 * Keys go out as a physical keyboard's do: the modifiers change after the key event that causes it, so a modifier's own
 * release still carries it.
 */

#define _GNU_SOURCE
#include <getopt.h>
#include <stdarg.h>
#include <linux/input-event-codes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon.h>

#include "ext-session-lock-v1-client-protocol.h"
#include "shm-common.h"
#include "wex-window-v1-client-protocol.h"

#define MOD_SHIFT 1u
#define MOD_CTRL 4u
#define MOD_ALT 8u
#define MOD_LOGO 64u

static struct wex_context shell, program;
static struct zwp_virtual_keyboard_v1 *keyboard;
static struct wex_window_manager_v1 *manager;
static struct wex_context second;   /* another program on the private socket, which wants the keys too */
static struct wex_window_manager_v1 *second_manager;
static struct ext_session_lock_manager_v1 *lock_manager;
static bool session_locked;
static char log_text[1024];   /* what the shell was sent: "+Tab -Tab -Alt_L " */
static char second_text[1024];   /* the same for the second program */
static int failures;

static void
handle_native_environment(void *data, struct wex_window_manager_v1 *obj, const char *wayland_display,
		const char *xwayland_display)
{
}

static void
handle_frame(void *data, struct wex_window_manager_v1 *obj, uint32_t frame_lo, uint32_t sec_hi, uint32_t sec_lo,
		uint32_t nsec)
{
}

static void
handle_shell_key(void *data, struct wex_window_manager_v1 *obj, uint32_t keysym, uint32_t modifiers, uint32_t state)
{
	char name[64], *text = data;
	xkb_keysym_get_name(keysym, name, sizeof(name));
	size_t used = strlen(text);
	snprintf(text + used, sizeof(log_text) - used, "%c%s ",
		state == WL_KEYBOARD_KEY_STATE_PRESSED ? '+' : '-', name);
}

static const struct wex_window_manager_v1_listener manager_listener = {
	.native_environment = handle_native_environment,
	.frame = handle_frame,
	.shell_key = handle_shell_key,
};

static void
handle_locked(void *data, struct ext_session_lock_v1 *lock)
{
	session_locked = true;
}

static void
handle_finished(void *data, struct ext_session_lock_v1 *lock)
{
}

static const struct ext_session_lock_v1_listener lock_listener = {
	.locked = handle_locked,
	.finished = handle_finished,
};

static void
global(void *data, struct wl_registry *registry, uint32_t name, const char *interface, uint32_t version)
{
	if (!strcmp(interface, wex_window_manager_v1_interface.name) && version >= 15) {
		manager = wl_registry_bind(registry, name, &wex_window_manager_v1_interface, 15);
		wex_window_manager_v1_add_listener(manager, &manager_listener, log_text);
	} else if (!strcmp(interface, ext_session_lock_manager_v1_interface.name)) {
		lock_manager = wl_registry_bind(registry, name, &ext_session_lock_manager_v1_interface, 1);
	}
}

static void
second_global(void *data, struct wl_registry *registry, uint32_t name, const char *interface, uint32_t version)
{
	if (!strcmp(interface, wex_window_manager_v1_interface.name) && version >= 15) {
		second_manager = wl_registry_bind(registry, name, &wex_window_manager_v1_interface, 15);
		wex_window_manager_v1_add_listener(second_manager, &manager_listener, second_text);
	}
}

static void
global_remove(void *data, struct wl_registry *registry, uint32_t name)
{
}

static const struct wl_registry_listener registry_listener = {
	.global = global,
	.global_remove = global_remove,
};

static const struct wl_registry_listener second_listener = {
	.global = second_global,
	.global_remove = global_remove,
};

/* everything the connections have sent is handled, and its events are here */
static void
sync_all(void)
{
	for (int i = 0; i < 3; i++) {
		wl_display_roundtrip(program.display);
		if (shell.display) {
			wl_display_roundtrip(shell.display);
		}
		if (second.display) {
			wl_display_roundtrip(second.display);
		}
	}
}

static void
key(uint32_t code, bool down, uint32_t modifiers_after)
{
	static uint32_t time;
	zwp_virtual_keyboard_v1_key(keyboard, ++time, code,
		down ? WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED);
	zwp_virtual_keyboard_v1_modifiers(keyboard, modifiers_after, 0, 0, 0);
	sync_all();
}

static void
hold(void)
{
	wex_window_manager_v1_hold_keyboard(manager);
	sync_all();
}

static void
release(void)
{
	wex_window_manager_v1_release_keyboard(manager);
	sync_all();
}

static void
expect(const char *what, const char *expected)
{
	bool ok = !strcmp(log_text, expected);
	printf("%s %s: the shell got \"%s\"", ok ? "ok" : "FAILED", what, log_text);
	printf(ok ? "\n" : ", expected \"%s\"\n", expected);
	failures += !ok;
	log_text[0] = 0;
}

/* a letter reaches the program (its window must have the keyboard) and not the shell */
static void
expect_letter(const char *what, uint32_t modifiers)
{
	unsigned before = program.key_event_count;
	key(KEY_B, true, modifiers);
	key(KEY_B, false, modifiers);
	bool ok = program.key_event_count == before + 2 && program.last_key == KEY_B && !log_text[0];
	printf("%s %s: the program got %u key events, the shell \"%s\"\n", ok ? "ok" : "FAILED", what,
		program.key_event_count - before, log_text);
	failures += !ok;
	log_text[0] = 0;
}

static void
alt_tab_in_time(const char *what)
{
	key(KEY_LEFTALT, true, MOD_ALT);
	key(KEY_TAB, true, MOD_ALT);
	hold();
	key(KEY_TAB, false, MOD_ALT);
	key(KEY_LEFTALT, false, 0);
	release();
	expect(what, "+Tab -Tab -Alt_L ");
}

static bool
keyboard_init(void)
{
	struct xkb_context *context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
	struct xkb_rule_names names = { 0 };
	struct xkb_keymap *keymap = xkb_keymap_new_from_names(context, &names, XKB_KEYMAP_COMPILE_NO_FLAGS);
	char *text = keymap ? xkb_keymap_get_as_string(keymap, XKB_KEYMAP_FORMAT_TEXT_V1) : NULL;
	if (!text) {
		return false;
	}
	size_t size = strlen(text) + 1;
	int fd = memfd_create("shell-keys-keymap", 0);
	if (fd < 0 || write(fd, text, size) != (ssize_t)size) {
		return false;
	}
	keyboard = zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(program.virtual_keyboard_manager, program.seat);
	zwp_virtual_keyboard_v1_keymap(keyboard, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd, size);
	close(fd);
	free(text);
	xkb_keymap_unref(keymap);
	xkb_context_unref(context);
	sync_all();
	return true;
}

static void
set_keys(struct wex_window_manager_v1 *caller, const uint32_t *records, size_t size)
{
	struct wl_array keys;
	wl_array_init(&keys);
	memcpy(wl_array_add(&keys, size), records, size);
	wex_window_manager_v1_set_shell_keys(caller, &keys);
	wl_array_release(&keys);
	sync_all();
}

static void
expect_second(const char *what, const char *expected)
{
	bool ok = !strcmp(second_text, expected);
	printf("%s %s: the second program got \"%s\"\n", ok ? "ok" : "FAILED", what, second_text);
	failures += !ok;
	second_text[0] = 0;
}

/* --hidden */

#define MAX_GLOBALS 256
static const char *const closed[] = { "ext_session_lock_manager_v1", "zwlr_layer_shell_v1" };
static char wayland_error[1024];

/* a socket's globals by number: the interface, or empty for a number that isn't offered */
struct offer {
	char interface[MAX_GLOBALS][64];
};

static void
offered_global(void *data, struct wl_registry *registry, uint32_t name, const char *interface, uint32_t version)
{
	struct offer *offer = data;
	if (name < MAX_GLOBALS) {
		snprintf(offer->interface[name], sizeof(offer->interface[name]), "%s", interface);
	}
}

static const struct wl_registry_listener offered_listener = {
	.global = offered_global,
	.global_remove = global_remove,
};

static void
save_error(const char *format, va_list args)
{
	vsnprintf(wayland_error, sizeof(wayland_error), format, args);
	wayland_error[strcspn(wayland_error, "\n")] = 0;
}

static struct wl_display *
connect_to(const char *socket)
{
	struct wl_display *display = wl_display_connect(socket);
	if (!display) {
		printf("FAILED no connection to %s\n", socket);
		exit(1);
	}
	return display;
}

static void
get_offer(const char *socket, struct offer *offer)
{
	struct wl_display *display = connect_to(socket);
	memset(offer, 0, sizeof(*offer));
	wl_registry_add_listener(wl_display_get_registry(display), &offered_listener, offer);
	wl_display_roundtrip(display);
	wl_display_disconnect(display);
}

/* binds global "number" as "interface" on a connection of its own; false if the compositor ended the connection */
static bool
bind_number(const char *socket, uint32_t number, const char *interface)
{
	struct wl_display *display = connect_to(socket);
	struct wl_registry *registry = wl_display_get_registry(display);
	struct wl_interface wanted = { .name = interface, .version = 1 };
	wayland_error[0] = 0;
	wl_registry_bind(registry, number, &wanted, 1);
	bool ok = wl_display_roundtrip(display) >= 0;
	wl_display_disconnect(display);
	return ok;
}

/*
 * The compositor doesn't tell the number of a hidden global. The control is the same compositor with the protocols open:
 * the numbers are given in the order of creation, so they are the same, which the neighbours confirm.
 */
static void
check_hidden(const char *socket, const char *control_socket)
{
	static struct offer offer, control;
	get_offer(socket, &offer);
	get_offer(control_socket, &control);
	for (size_t c = 0; c < 2; c++) {
		uint32_t number = 0;
		for (uint32_t i = 1; i < MAX_GLOBALS; i++) {
			if (!strcmp(offer.interface[i], closed[c])) {
				printf("FAILED %s: %s is offered\n", socket, closed[c]);
				failures++;
			}
			if (!strcmp(control.interface[i], closed[c])) {
				number = i;
			}
		}
		if (!number || !bind_number(control_socket, number, closed[c])) {
			printf("FAILED %s: %s can't be bound there, nothing tested\n", control_socket, closed[c]);
			failures++;
			continue;
		}
		uint32_t before = number - 1, after = number + 1;
		while (before && !offer.interface[before][0]) {
			before--;
		}
		while (after < MAX_GLOBALS - 1 && !offer.interface[after][0]) {
			after++;
		}
		if (!before || strcmp(offer.interface[before], control.interface[before]) || !offer.interface[after][0] ||
				strcmp(offer.interface[after], control.interface[after])) {
			printf("FAILED %s: the numbers differ from %s's, nothing tested\n", socket, control_socket);
			failures++;
			continue;
		}
		bool bound = bind_number(socket, number, closed[c]);
		printf("%s %s: binding %s by its number %u (between %s and %s): %s\n", bound ? "FAILED" : "ok", socket, closed[c],
			number, offer.interface[before], offer.interface[after], bound ? "accepted" : wayland_error);
		failures += bound;
	}
}

int
main(int argc, char **argv)
{
	const char *shell_socket = "wex-shell-0", *socket = "wayland-0";
	static const struct option options[] = {
		{ "socket", required_argument, NULL, 's' },
		{ "normal-socket", required_argument, NULL, 'n' },
		{ "hidden", required_argument, NULL, 'h' },
		{ 0 },
	};
	const char *control = NULL;
	for (int c; (c = getopt_long(argc, argv, "", options, NULL)) != -1;) {
		switch (c) {
		case 's': shell_socket = optarg; break;
		case 'n': socket = optarg; break;
		case 'h': control = optarg; break;
		default: return 2;
		}
	}
	setvbuf(stdout, NULL, _IOLBF, 0);

	if (control) {
		wl_log_set_handler_client(save_error);
		check_hidden(shell_socket, control);
		check_hidden(socket, control);
		printf(failures ? "HIDDEN_FAILED %d\n" : "HIDDEN_PASSED\n", failures);
		return failures ? 1 : 0;
	}

	if (!wex_context_init(&shell, shell_socket) || !wex_context_init(&program, socket)) {
		return 1;
	}
	struct wl_registry *registry = wl_display_get_registry(shell.display);
	wl_registry_add_listener(registry, &registry_listener, NULL);
	wl_display_roundtrip(shell.display);
	if (!manager || !lock_manager || !program.virtual_keyboard_manager || !keyboard_init()) {
		fprintf(stderr, "a protocol is missing, or no keymap\n");
		return 1;
	}

	/* the combinations of WineExplorer's shellkeys.c */
	const uint32_t records[] = {
		XKB_KEY_Super_L, 0xffffffff, XKB_KEY_Super_R, 0xffffffff, XKB_KEY_Escape, MOD_CTRL,
		XKB_KEY_Tab, MOD_ALT, XKB_KEY_Tab, MOD_ALT | MOD_SHIFT, XKB_KEY_F4, MOD_ALT,
	};
	set_keys(manager, records, sizeof(records));

	/* nobody has the keyboard: the program in front died */
	alt_tab_in_time("no focus, Alt+Tab");
	key(KEY_LEFTMETA, true, MOD_LOGO);
	key(KEY_LEFTMETA, false, 0);
	expect("no focus, Windows key", "+Super_L -Super_L ");
	key(KEY_B, true, 0);
	key(KEY_B, false, 0);
	expect("no focus, a letter", "");

	/* a locked session: nothing reaches the shell */
	struct ext_session_lock_v1 *lock = ext_session_lock_manager_v1_lock(lock_manager);
	ext_session_lock_v1_add_listener(lock, &lock_listener, NULL);
	sync_all();
	if (!session_locked) {
		printf("FAILED the session did not lock\n");
		return 1;
	}
	key(KEY_LEFTALT, true, MOD_ALT);
	key(KEY_TAB, true, MOD_ALT);
	key(KEY_TAB, false, MOD_ALT);
	key(KEY_LEFTALT, false, 0);
	key(KEY_LEFTMETA, true, MOD_LOGO);
	key(KEY_LEFTMETA, false, 0);
	expect("locked, Alt+Tab and the Windows key", "");
	ext_session_lock_v1_unlock_and_destroy(lock);
	sync_all();

	/* a program on the ordinary socket has the keyboard */
	struct wex_window_obj window;
	if (!wex_window_init(&window, &program, "shell-keys program", 300, 200, 0xff406080)) {
		return 1;
	}
	wl_surface_commit(window.surface);
	sync_all();
	wex_window_commit_buffer(&window);
	sync_all();
	/* click it, wherever it was placed, if it didn't get the keyboard by itself */
	struct zwlr_virtual_pointer_v1 *pointer = zwlr_virtual_pointer_manager_v1_create_virtual_pointer(
		program.virtual_pointer_manager, program.seat);
	for (int i = 0; i < 12 * 8 && program.keyboard_focus_surface != window.surface; i++) {
		zwlr_virtual_pointer_v1_motion_absolute(pointer, 0, 50 + i % 12 * 100, 50 + i / 12 * 100, 1280, 800);
		zwlr_virtual_pointer_v1_frame(pointer);
		sync_all();
		if (program.pointer_focus_surface != window.surface) {
			continue;
		}
		zwlr_virtual_pointer_v1_button(pointer, 0, BTN_LEFT, WL_POINTER_BUTTON_STATE_PRESSED);
		zwlr_virtual_pointer_v1_frame(pointer);
		zwlr_virtual_pointer_v1_button(pointer, 0, BTN_LEFT, WL_POINTER_BUTTON_STATE_RELEASED);
		zwlr_virtual_pointer_v1_frame(pointer);
		sync_all();
	}
	if (program.keyboard_focus_surface != window.surface) {
		printf("FAILED the program's window has no keyboard (pointer %s)\n",
			program.pointer_focus_surface == window.surface ? "on it" : "never on it");
		return 1;
	}
	expect_letter("a letter before", 0);
	alt_tab_in_time("Alt+Tab, hold in time");
	expect_letter("a letter after it", 0);

	key(KEY_LEFTALT, true, MOD_ALT);
	key(KEY_TAB, true, MOD_ALT);
	key(KEY_TAB, false, MOD_ALT);
	hold();
	key(KEY_RIGHT, true, MOD_ALT);
	key(KEY_RIGHT, false, MOD_ALT);
	key(KEY_LEFTALT, false, 0);
	release();
	expect("Tab up before the hold", "+Tab -Tab +Right -Right -Alt_L ");
	expect_letter("a letter after it", 0);

	key(KEY_LEFTALT, true, MOD_ALT);
	key(KEY_TAB, true, MOD_ALT);
	key(KEY_TAB, false, MOD_ALT);
	key(KEY_LEFTALT, false, 0);
	expect("Alt up before the hold", "+Tab -Tab -Alt_L ");
	hold();
	expect_letter("a letter between the late hold and its release", 0);
	release();
	alt_tab_in_time("Alt+Tab again");

	key(KEY_LEFTALT, true, MOD_ALT);
	key(KEY_LEFTSHIFT, true, MOD_ALT | MOD_SHIFT);
	key(KEY_TAB, true, MOD_ALT | MOD_SHIFT);
	key(KEY_TAB, false, MOD_ALT | MOD_SHIFT);
	key(KEY_LEFTSHIFT, false, MOD_ALT);
	hold();
	key(KEY_TAB, true, MOD_ALT);
	key(KEY_TAB, false, MOD_ALT);
	key(KEY_LEFTALT, false, 0);
	release();
	expect("Alt+Shift+Tab, Shift up before the hold", "+Tab -Tab -Shift_L +Tab -Tab -Alt_L ");
	expect_letter("a letter after it", 0);

	key(KEY_LEFTMETA, true, MOD_LOGO);
	key(KEY_LEFTMETA, false, 0);
	expect("Windows key", "+Super_L -Super_L ");
	key(KEY_LEFTSHIFT, true, MOD_SHIFT);
	expect_letter("Shift and a letter after it", MOD_SHIFT);
	key(KEY_LEFTSHIFT, false, 0);
	expect("Shift up", "");

	/* another program on the private socket asks for the keys, too (BINT-54) */
	const uint32_t tab_only[] = { XKB_KEY_Tab, MOD_ALT };
	if (!wex_context_init(&second, shell_socket)) {
		return 1;
	}
	wl_registry_add_listener(wl_display_get_registry(second.display), &second_listener, NULL);
	wl_display_roundtrip(second.display);
	if (!second_manager) {
		printf("FAILED the second program has no manager\n");
		return 1;
	}
	set_keys(second_manager, tab_only, sizeof(tab_only));
	set_keys(second_manager, tab_only, 0);
	alt_tab_in_time("a second program asked: Alt+Tab");
	key(KEY_LEFTMETA, true, MOD_LOGO);
	key(KEY_LEFTMETA, false, 0);
	expect("a second program asked: Windows key", "+Super_L -Super_L ");
	key(KEY_LEFTALT, true, MOD_ALT);
	key(KEY_TAB, true, MOD_ALT);
	wex_window_manager_v1_hold_keyboard(second_manager);
	sync_all();
	key(KEY_TAB, false, MOD_ALT);
	key(KEY_LEFTALT, false, 0);
	expect("the second program's hold", "+Tab -Tab -Alt_L ");
	expect_letter("a letter after it", 0);
	expect_second("while the shell has the keys", "");
	/* the owner may change its own list */
	set_keys(manager, tab_only, sizeof(tab_only));
	key(KEY_LEFTMETA, true, MOD_LOGO);
	key(KEY_LEFTMETA, false, 0);
	expect("the shell gave up the Windows key", "");
	/* the shell ends: the list is free, and the next caller gets it, as a restarted shell does */
	wex_context_finish(&shell);
	memset(&shell, 0, sizeof(shell));
	sync_all();
	key(KEY_LEFTALT, true, MOD_ALT);
	key(KEY_TAB, true, MOD_ALT);
	key(KEY_TAB, false, MOD_ALT);
	key(KEY_LEFTALT, false, 0);
	expect_second("the shell is gone, nobody asked since", "");
	set_keys(second_manager, records, sizeof(records));
	key(KEY_LEFTMETA, true, MOD_LOGO);
	key(KEY_LEFTMETA, false, 0);
	expect_second("the next caller", "+Super_L -Super_L ");

	wex_window_finish(&window);
	zwp_virtual_keyboard_v1_destroy(keyboard);
	zwlr_virtual_pointer_v1_destroy(pointer);
	wex_context_finish(&program);
	wex_context_finish(&second);
	printf(failures ? "SHELL_KEYS_FAILED %d\n" : "SHELL_KEYS_PASSED\n", failures);
	return failures ? 1 : 0;
}
