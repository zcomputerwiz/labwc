// SPDX-License-Identifier: GPL-2.0-only
/*
 * consent-client: the screen and the input for the administrator's consent prompt alone (wex_exclusive_v1)
 *
 * Copyright (C) 2026 WineExplorer contributors
 *
 * --who: which client may hold the screen. The process connects with other effective groups, and the configuration that names
 * the system group is what a machine would have, at the path this build of the compositor reads.
 *
 * --input: the compositor under test is a client of another one (--outer), so the keys and buttons that this program gives the
 * outer one with virtual devices come from real devices for the inner one. This process is the shell, a program, an input
 * method and two prompts, each with a connection of its own.
 *
 * --layers: a headless compositor with WEXCOMP_TEST_PROTOCOLS=1: a layer surface and a session lock against the prompt.
 *
 * Run by run-consent.sh, as root.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <grp.h>
#include <linux/input-event-codes.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon.h>

#include "ext-session-lock-v1-client-protocol.h"
#include "input-method-unstable-v2-client-protocol.h"
#include "shm-common.h"
#include "text-input-unstable-v3-client-protocol.h"
#include "wex-window-v1-client-protocol.h"
#include "wlr-layer-shell-unstable-v1-client-protocol.h"
#include "wlr-screencopy-unstable-v1-client-protocol.h"
#include "xdg-activation-v1-client-protocol.h"

#ifndef CONF_DIR
#define CONF_DIR "/run/wex-consent-test"
#endif
#define CONF CONF_DIR "/sysrun.conf"

#define MOD_ALT 8u

/* a connection, with what shm-common.c doesn't bind */
struct client {
	const char *name;
	struct wex_context ctx;
	struct wex_window_manager_v1 *manager;
	struct wl_data_device_manager *data_manager;
	struct zwlr_screencopy_manager_v1 *screencopy;
	struct zwp_input_method_manager_v2 *method_manager;
	struct zwp_text_input_manager_v3 *text_manager;
	struct xdg_activation_v1 *activation;
	struct zwlr_layer_shell_v1 *layer_shell;
	struct ext_session_lock_manager_v1 *lock_manager;
	char shell_keys[512];   /* "+Tab -Tab " */
};

static struct client shell = { .name = "shell" }, program = { .name = "program" }, method = { .name = "input method" },
	prompt = { .name = "prompt" }, prompt2 = { .name = "second prompt" };
static struct wex_context outer;
static struct client *const clients[] = { &shell, &program, &method, &prompt, &prompt2 };
static const char *shell_socket = "wex-shell-0", *socket_name = "wayland-0";
static gid_t system_gid;
static int failures, checks;

static void
check(bool ok, const char *what)
{
	printf("%s %s\n", ok ? "ok" : "FAILED", what);
	failures += !ok;
	checks++;
}

/* ---- connections ---- */

static void
handle_environment(void *data, struct wex_window_manager_v1 *obj, const char *wayland_display, const char *xwayland_display)
{
}

static void
handle_frame(void *data, struct wex_window_manager_v1 *obj, uint32_t frame_lo, uint32_t sec_hi, uint32_t sec_lo, uint32_t nsec)
{
}

static void
handle_shell_key(void *data, struct wex_window_manager_v1 *obj, uint32_t keysym, uint32_t modifiers, uint32_t state)
{
	struct client *client = data;
	char name[64];
	xkb_keysym_get_name(keysym, name, sizeof(name));
	size_t used = strlen(client->shell_keys);
	snprintf(client->shell_keys + used, sizeof(client->shell_keys) - used, "%c%s ",
		state == WL_KEYBOARD_KEY_STATE_PRESSED ? '+' : '-', name);
}

static const struct wex_window_manager_v1_listener manager_listener = {
	.native_environment = handle_environment,
	.frame = handle_frame,
	.shell_key = handle_shell_key,
};

static void
handle_global(void *data, struct wl_registry *registry, uint32_t name, const char *interface, uint32_t version)
{
	struct client *client = data;
	if (!strcmp(interface, wex_window_manager_v1_interface.name) && version >= 23) {
		client->manager = wl_registry_bind(registry, name, &wex_window_manager_v1_interface, 23);
		wex_window_manager_v1_add_listener(client->manager, &manager_listener, client);
	} else if (!strcmp(interface, zwlr_screencopy_manager_v1_interface.name)) {
		client->screencopy = wl_registry_bind(registry, name, &zwlr_screencopy_manager_v1_interface, 2);
	} else if (!strcmp(interface, zwp_input_method_manager_v2_interface.name)) {
		client->method_manager = wl_registry_bind(registry, name, &zwp_input_method_manager_v2_interface, 1);
	} else if (!strcmp(interface, zwp_text_input_manager_v3_interface.name)) {
		client->text_manager = wl_registry_bind(registry, name, &zwp_text_input_manager_v3_interface, 1);
	} else if (!strcmp(interface, xdg_activation_v1_interface.name)) {
		client->activation = wl_registry_bind(registry, name, &xdg_activation_v1_interface, 1);
	} else if (!strcmp(interface, zwlr_layer_shell_v1_interface.name)) {
		client->layer_shell = wl_registry_bind(registry, name, &zwlr_layer_shell_v1_interface, 1);
	} else if (!strcmp(interface, ext_session_lock_manager_v1_interface.name)) {
		client->lock_manager = wl_registry_bind(registry, name, &ext_session_lock_manager_v1_interface, 1);
	} else if (!strcmp(interface, wl_data_device_manager_interface.name)) {
		client->data_manager = wl_registry_bind(registry, name, &wl_data_device_manager_interface, 3);
	}
}

static void
handle_global_remove(void *data, struct wl_registry *registry, uint32_t name)
{
}

static const struct wl_registry_listener registry_listener = {
	.global = handle_global,
	.global_remove = handle_global_remove,
};

/* the kernel notes the effective group in connect(), as it does for a program that a setgid launcher has started */
static bool
connect_as(struct client *client, const char *socket, gid_t gid)
{
	if (setegid(gid)) {
		perror("setegid");
		return false;
	}
	bool ok = wex_context_init(&client->ctx, socket);
	if (setegid(getgid())) {
		perror("setegid");
		return false;
	}
	if (!ok) {
		return false;
	}
	wl_registry_add_listener(wl_display_get_registry(client->ctx.display), &registry_listener, client);
	return wl_display_roundtrip(client->ctx.display) >= 0;
}

static void
disconnect(struct client *client)
{
	const char *name = client->name;
	/* as a program that dies: nothing is destroyed one by one */
	wl_display_disconnect(client->ctx.display);
	*client = (struct client){ .name = name };
}

/* what everybody has sent is handled, and its events are here */
static void
sync_all(void)
{
	for (int i = 0; i < 4; i++) {
		if (outer.display) {
			wl_display_roundtrip(outer.display);
			usleep(8000);   /* the inner compositor reads its own connection */
		}
		for (size_t c = 0; c < sizeof(clients) / sizeof(clients[0]); c++) {
			if (clients[c]->ctx.display) {
				wl_display_roundtrip(clients[c]->ctx.display);
			}
		}
	}
}

/* ---- the hold ---- */

struct hold {
	struct wex_exclusive_v1 *object;
	int granted, refused;
};

static void
handle_granted(void *data, struct wex_exclusive_v1 *object)
{
	((struct hold *)data)->granted++;
}

static void
handle_refused(void *data, struct wex_exclusive_v1 *object)
{
	((struct hold *)data)->refused++;
}

static const struct wex_exclusive_v1_listener hold_listener = {
	.granted = handle_granted,
	.refused = handle_refused,
};

static void
ask(struct client *client, struct hold *hold)
{
	*hold = (struct hold){0};
	hold->object = wex_window_manager_v1_get_exclusive(client->manager);
	wex_exclusive_v1_add_listener(hold->object, &hold_listener, hold);
	sync_all();
}

static void
let_go(struct hold *hold)
{
	wex_exclusive_v1_destroy(hold->object);
	hold->object = NULL;
	sync_all();
}

/* ---- windows ---- */

static bool
show(struct wex_window_obj *window, struct client *client, int width, int height, uint32_t color)
{
	if (!wex_window_init(window, &client->ctx, client->name, width, height, color)) {
		return false;
	}
	wl_surface_commit(window->surface);
	sync_all();
	wex_window_commit_buffer(window);
	sync_all();
	return true;
}

static bool
has_keyboard(struct client *client, struct wex_window_obj *window)
{
	return client->ctx.keyboard_focus_surface == window->surface;
}

/* ---- input, given to the outer compositor ---- */

static struct zwp_virtual_keyboard_v1 *keyboard;
static struct zwlr_virtual_pointer_v1 *pointer;

static struct zwp_virtual_keyboard_v1 *
make_keyboard(struct wex_context *ctx)
{
	struct xkb_context *context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
	struct xkb_rule_names names = { 0 };
	struct xkb_keymap *keymap = xkb_keymap_new_from_names(context, &names, XKB_KEYMAP_COMPILE_NO_FLAGS);
	char *text = keymap ? xkb_keymap_get_as_string(keymap, XKB_KEYMAP_FORMAT_TEXT_V1) : NULL;
	if (!text || !ctx->virtual_keyboard_manager) {
		return NULL;
	}
	size_t size = strlen(text) + 1;
	int fd = memfd_create("consent-keymap", 0);
	if (fd < 0 || write(fd, text, size) != (ssize_t)size) {
		return NULL;
	}
	struct zwp_virtual_keyboard_v1 *result =
		zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(ctx->virtual_keyboard_manager, ctx->seat);
	zwp_virtual_keyboard_v1_keymap(result, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd, size);
	close(fd);
	free(text);
	xkb_keymap_unref(keymap);
	xkb_context_unref(context);
	sync_all();
	return result;
}

static void
key_on(struct zwp_virtual_keyboard_v1 *device, uint32_t code, bool down, uint32_t modifiers_after)
{
	static uint32_t time;
	zwp_virtual_keyboard_v1_key(device, ++time, code, down ? WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED);
	zwp_virtual_keyboard_v1_modifiers(device, modifiers_after, 0, 0, 0);
	sync_all();
}

static void
key(uint32_t code, bool down, uint32_t modifiers_after)
{
	key_on(keyboard, code, down, modifiers_after);
}

static void
type(uint32_t code)
{
	key(code, true, 0);
	key(code, false, 0);
}

static void
move_on(struct zwlr_virtual_pointer_v1 *device, int x, int y)
{
	zwlr_virtual_pointer_v1_motion_absolute(device, 0, x, y, 1280, 800);
	zwlr_virtual_pointer_v1_frame(device);
	sync_all();
}

static void
button_on(struct zwlr_virtual_pointer_v1 *device, bool down)
{
	zwlr_virtual_pointer_v1_button(device, 0, BTN_LEFT, down ? WL_POINTER_BUTTON_STATE_PRESSED : WL_POINTER_BUTTON_STATE_RELEASED);
	zwlr_virtual_pointer_v1_frame(device);
	sync_all();
}

static void
click(int x, int y)
{
	move_on(pointer, x, y);
	button_on(pointer, true);
	button_on(pointer, false);
}

/* ---- pictures ---- */

struct picture {
	struct wex_context *ctx;
	struct zwlr_screencopy_frame_v1 *frame;
	struct wex_buffer buffer;
	bool with_damage, ready, failed, described;
	uint32_t format, width, height, stride;
};

static void
picture_buffer(void *data, struct zwlr_screencopy_frame_v1 *frame, uint32_t format, uint32_t width, uint32_t height, uint32_t stride)
{
	struct picture *picture = data;
	picture->described = true;
	picture->format = format;
	picture->width = width;
	picture->height = height;
	picture->stride = stride;
}

static void
picture_flags(void *data, struct zwlr_screencopy_frame_v1 *frame, uint32_t flags)
{
}

static void
picture_ready(void *data, struct zwlr_screencopy_frame_v1 *frame, uint32_t hi, uint32_t lo, uint32_t nsec)
{
	((struct picture *)data)->ready = true;
}

static void
picture_failed(void *data, struct zwlr_screencopy_frame_v1 *frame)
{
	((struct picture *)data)->failed = true;
}

static void
picture_damage(void *data, struct zwlr_screencopy_frame_v1 *frame, uint32_t x, uint32_t y, uint32_t width, uint32_t height)
{
}

static const struct zwlr_screencopy_frame_v1_listener picture_listener = {
	.buffer = picture_buffer,
	.flags = picture_flags,
	.ready = picture_ready,
	.failed = picture_failed,
	.damage = picture_damage,
};

/* asks for a picture; with_damage: it comes with the next change of the screen */
static bool
picture_ask(struct picture *picture, struct zwlr_screencopy_manager_v1 *manager, struct wex_context *ctx, bool with_damage)
{
	*picture = (struct picture){ .ctx = ctx };
	picture->frame = zwlr_screencopy_manager_v1_capture_output(manager, 0, ctx->output);
	zwlr_screencopy_frame_v1_add_listener(picture->frame, &picture_listener, picture);
	wl_display_roundtrip(ctx->display);
	if (!picture->described) {
		return false;
	}
	size_t size = (size_t)picture->stride * picture->height;
	int fd = memfd_create("consent-picture", MFD_CLOEXEC);
	if (fd < 0 || ftruncate(fd, size)) {
		return false;
	}
	picture->buffer.data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	picture->buffer.size = size;
	struct wl_shm_pool *pool = wl_shm_create_pool(ctx->shm, fd, size);
	picture->buffer.wl_buffer = wl_shm_pool_create_buffer(pool, 0, picture->width, picture->height, picture->stride,
		picture->format);
	wl_shm_pool_destroy(pool);
	close(fd);
	if (with_damage) {
		zwlr_screencopy_frame_v1_copy_with_damage(picture->frame, picture->buffer.wl_buffer);
	} else {
		zwlr_screencopy_frame_v1_copy(picture->frame, picture->buffer.wl_buffer);
	}
	wl_display_roundtrip(ctx->display);
	return true;
}

static void
picture_wait(struct picture *picture)
{
	for (int i = 0; i < 40 && !picture->ready && !picture->failed; i++) {
		sync_all();
		usleep(10000);
	}
}

static void
picture_finish(struct picture *picture)
{
	zwlr_screencopy_frame_v1_destroy(picture->frame);
	if (picture->buffer.wl_buffer) {
		wl_buffer_destroy(picture->buffer.wl_buffer);
		munmap(picture->buffer.data, picture->buffer.size);
	}
}

static struct zwlr_screencopy_manager_v1 *outer_screencopy;

static void
outer_global(void *data, struct wl_registry *registry, uint32_t name, const char *interface, uint32_t version)
{
	if (!strcmp(interface, zwlr_screencopy_manager_v1_interface.name)) {
		outer_screencopy = wl_registry_bind(registry, name, &zwlr_screencopy_manager_v1_interface, 2);
	}
}

static const struct wl_registry_listener outer_listener = {
	.global = outer_global,
	.global_remove = handle_global_remove,
};

/* the box of one colour on the outer screen, that is what the user sees; false: it is nowhere */
static bool
find(uint32_t color, int box[4])
{
	struct picture picture;
	usleep(100000);
	if (!picture_ask(&picture, outer_screencopy, &outer, false)) {
		return false;
	}
	picture_wait(&picture);
	box[0] = box[1] = 1 << 20;
	box[2] = box[3] = -1;
	int near = 3;
	for (uint32_t y = 0; picture.ready && y < picture.height; y++) {
		const uint8_t *row = (const uint8_t *)picture.buffer.data + y * picture.stride;
		for (uint32_t x = 0; x < picture.width; x++) {
			if (abs(row[4 * x] - (int)(color & 0xff)) > near || abs(row[4 * x + 1] - (int)(color >> 8 & 0xff)) > near
					|| abs(row[4 * x + 2] - (int)(color >> 16 & 0xff)) > near) {
				continue;
			}
			box[0] = (int)x < box[0] ? (int)x : box[0];
			box[1] = (int)y < box[1] ? (int)y : box[1];
			box[2] = (int)x > box[2] ? (int)x : box[2];
			box[3] = (int)y > box[3] ? (int)y : box[3];
		}
	}
	picture_finish(&picture);
	return box[2] >= 0;
}

/* ---- the shell in other programs' windows ---- */

static void
window_handle(void *data, struct wex_window_v1 *window, const char *handle)
{
	snprintf(data, 33, "%s", handle);
}

static const struct wex_window_v1_listener window_listener = { .handle = window_handle };

static void
get_handle(struct wex_window_obj *window, struct client *client, char handle[33])
{
	handle[0] = 0;
	window->wex_win = wex_window_manager_v1_get_window(client->manager, window->xdg_toplevel);
	wex_window_v1_add_listener(window->wex_win, &window_listener, handle);
	sync_all();
}

struct thumbnail_record {
	char dest[32], src[32];
	uint32_t flags, opacity;
	int32_t dest_rect[4], source_rect[4];
};

static void
set_thumbnail(const char *dest, const char *source)
{
	struct thumbnail_record record = { .flags = WEX_WINDOW_MANAGER_V1_THUMBNAIL_FLAGS_VISIBLE, .opacity = 255,
		.dest_rect = { 10, 10, 60, 35 } };
	memcpy(record.dest, dest, 32);
	memcpy(record.src, source, 32);
	struct wl_array records = { .size = sizeof(record), .alloc = sizeof(record), .data = &record };
	wex_window_manager_v1_set_thumbnails(shell.manager, &records);
	sync_all();
}

/* ---- the input method and the text field ---- */

static int method_active, method_keys, text_entered, prompt_text_entered;

static void method_activate(void *data, struct zwp_input_method_v2 *obj) { method_active = 1; }
static void method_deactivate(void *data, struct zwp_input_method_v2 *obj) { method_active = 0; }
static void method_surrounding(void *data, struct zwp_input_method_v2 *obj, const char *text, uint32_t cursor, uint32_t anchor) {}
static void method_cause(void *data, struct zwp_input_method_v2 *obj, uint32_t cause) {}
static void method_content(void *data, struct zwp_input_method_v2 *obj, uint32_t hint, uint32_t purpose) {}
static void method_done(void *data, struct zwp_input_method_v2 *obj) {}
static void method_unavailable(void *data, struct zwp_input_method_v2 *obj) { printf("the input method is unavailable\n"); }

static const struct zwp_input_method_v2_listener method_listener = {
	.activate = method_activate,
	.deactivate = method_deactivate,
	.surrounding_text = method_surrounding,
	.text_change_cause = method_cause,
	.content_type = method_content,
	.done = method_done,
	.unavailable = method_unavailable,
};

static void
grab_keymap(void *data, struct zwp_input_method_keyboard_grab_v2 *obj, uint32_t format, int32_t fd, uint32_t size)
{
	close(fd);
}

static int grab_down;

static void
grab_key(void *data, struct zwp_input_method_keyboard_grab_v2 *obj, uint32_t serial, uint32_t time, uint32_t code, uint32_t state)
{
	method_keys++;
	grab_down += state == WL_KEYBOARD_KEY_STATE_PRESSED ? 1 : -1;
}

static void
grab_modifiers(void *data, struct zwp_input_method_keyboard_grab_v2 *obj, uint32_t serial, uint32_t depressed, uint32_t latched,
		uint32_t locked, uint32_t group)
{
}

static void
grab_repeat(void *data, struct zwp_input_method_keyboard_grab_v2 *obj, int32_t rate, int32_t delay)
{
}

static const struct zwp_input_method_keyboard_grab_v2_listener grab_listener = {
	.keymap = grab_keymap,
	.key = grab_key,
	.modifiers = grab_modifiers,
	.repeat_info = grab_repeat,
};

static void
text_enter(void *data, struct zwp_text_input_v3 *text, struct wl_surface *surface)
{
	*(int *)data = 1;
	zwp_text_input_v3_enable(text);
	zwp_text_input_v3_commit(text);
}

static void
text_leave(void *data, struct zwp_text_input_v3 *text, struct wl_surface *surface)
{
	*(int *)data = 0;
	zwp_text_input_v3_disable(text);
	zwp_text_input_v3_commit(text);
}

static void text_preedit(void *data, struct zwp_text_input_v3 *text, const char *string, int32_t begin, int32_t end) {}
static void text_commit(void *data, struct zwp_text_input_v3 *text, const char *string) {}
static void text_delete(void *data, struct zwp_text_input_v3 *text, uint32_t before, uint32_t after) {}
static void text_done(void *data, struct zwp_text_input_v3 *text, uint32_t serial) {}

static const struct zwp_text_input_v3_listener text_listener = {
	.enter = text_enter,
	.leave = text_leave,
	.preedit_string = text_preedit,
	.commit_string = text_commit,
	.delete_surrounding_text = text_delete,
	.done = text_done,
};

/* ---- --who ---- */

static void
write_conf(const char *text, mode_t file_mode, mode_t directory_mode)
{
	unlink(CONF);
	rmdir(CONF_DIR);
	if (mkdir(CONF_DIR, 0755) || chmod(CONF_DIR, directory_mode)) {
		perror(CONF_DIR);
		exit(1);
	}
	if (!text) {
		return;
	}
	FILE *file = fopen(CONF, "w");
	if (!file || fputs(text, file) < 0 || fclose(file) || chmod(CONF, file_mode)) {
		perror(CONF);
		exit(1);
	}
}

static void
expect_answer(const char *what, const char *socket, gid_t gid, bool wanted)
{
	struct hold hold;
	char text[256];
	if (!connect_as(&prompt, socket, gid) || !prompt.manager) {
		snprintf(text, sizeof(text), "%s: no manager", what);
		check(false, text);
		return;
	}
	ask(&prompt, &hold);
	snprintf(text, sizeof(text), "%s: %s", what, hold.granted ? "granted" : hold.refused ? "refused" : "no answer");
	check(hold.granted == wanted && hold.refused == !wanted, text);
	disconnect(&prompt);
	sync_all();
}

static void
who(const char *group)
{
	char good[128], line[256];
	snprintf(good, sizeof(good), "group=%s\n", group);
	gid_t other = system_gid + 1;

	write_conf(good, 0644, 0755);
	expect_answer("the system group", shell_socket, system_gid, true);
	expect_answer("no group of its own", shell_socket, getgid(), false);
	expect_answer("another group", shell_socket, other, false);
	snprintf(line, sizeof(line), "group=%s\n", getgrgid(getgid())->gr_name);
	write_conf(line, 0644, 0755);
	expect_answer("the file names the compositor's own group", shell_socket, getgid(), false);
	expect_answer("the same, asked with the system group", shell_socket, system_gid, false);
	write_conf("group=wex-no-such-group\n", 0644, 0755);
	expect_answer("the file names a group that isn't there", shell_socket, system_gid, false);
	write_conf("user=root\n", 0644, 0755);
	expect_answer("the file names no group", shell_socket, system_gid, false);
	write_conf(NULL, 0, 0755);
	expect_answer("no file", shell_socket, system_gid, false);
	write_conf(good, 0666, 0755);
	expect_answer("everybody may write the file", shell_socket, system_gid, false);
	write_conf(good, 0644, 0777);
	expect_answer("everybody may write its directory", shell_socket, system_gid, false);
	write_conf(good, 0644, 0755);
	if (chown(CONF, 65534, 65534)) {
		perror("chown");
	}
	expect_answer("the file is another user's", shell_socket, system_gid, false);
	write_conf(good, 0644, 0755);
	expect_answer("the good file again", shell_socket, system_gid, true);

	/* the ordinary socket has no manager at all, whoever connects */
	struct client native = { .name = "native" };
	check(connect_as(&native, socket_name, system_gid) && !native.manager, "the system group on the ordinary socket: no manager");
	disconnect(&native);
}

/* ---- --input ---- */

/* one letter goes to this client and to nobody else; NULL: to nobody */
static void
expect_letter(const char *what, struct client *to)
{
	unsigned before[sizeof(clients) / sizeof(clients[0])];
	int method_before = method_keys;
	char text[256];
	size_t used = snprintf(text, sizeof(text), "%s: a letter goes to", what);
	bool ok = true;

	for (size_t c = 0; c < sizeof(clients) / sizeof(clients[0]); c++) {
		before[c] = clients[c]->ctx.key_event_count;
	}
	shell.shell_keys[0] = 0;
	type(KEY_B);
	for (size_t c = 0; c < sizeof(clients) / sizeof(clients[0]); c++) {
		unsigned got = clients[c]->ctx.key_event_count - before[c];
		ok &= got == (clients[c] == to ? 2 : 0);
		if (got) {
			used += snprintf(text + used, sizeof(text) - used, " %s(%u)", clients[c]->name, got);
		}
	}
	if (method_keys != method_before) {
		used += snprintf(text + used, sizeof(text) - used, " the input method's grab(%d)", method_keys - method_before);
		ok = false;
	}
	ok &= !shell.shell_keys[0];
	if (shell.shell_keys[0]) {
		used += snprintf(text + used, sizeof(text) - used, " the shell's keys (%s)", shell.shell_keys);
	}
	check(ok, text);
}

static struct wl_surface *popup_surface;
static uint32_t popup_serial;

static void
popup_configure(void *data, struct xdg_surface *surface, uint32_t serial)
{
	popup_serial = serial;
	xdg_surface_ack_configure(surface, serial);
}

static const struct xdg_surface_listener popup_surface_listener = { .configure = popup_configure };

static void popup_box(void *data, struct xdg_popup *popup, int32_t x, int32_t y, int32_t width, int32_t height) {}
static int popup_dones;
static void popup_done(void *data, struct xdg_popup *popup) { popup_dones++; }
static void popup_repositioned(void *data, struct xdg_popup *popup, uint32_t token) {}

static const struct xdg_popup_listener popup_listener = {
	.configure = popup_box,
	.popup_done = popup_done,
	.repositioned = popup_repositioned,
};

static struct wex_buffer popup_buffer;
static struct xdg_surface *popup_xdg;
static struct xdg_popup *popup;

/* a menu of the program, with the keyboard and the pointer for itself */
static void
open_popup(struct wex_window_obj *parent)
{
	struct wex_context *ctx = parent->ctx;
	struct xdg_positioner *positioner = xdg_wm_base_create_positioner(ctx->wm_base);
	xdg_positioner_set_size(positioner, 60, 40);
	xdg_positioner_set_anchor_rect(positioner, 10, 10, 1, 1);
	popup_surface = wl_compositor_create_surface(ctx->compositor);
	popup_xdg = xdg_wm_base_get_xdg_surface(ctx->wm_base, popup_surface);
	xdg_surface_add_listener(popup_xdg, &popup_surface_listener, NULL);
	popup = xdg_surface_get_popup(popup_xdg, parent->xdg_surface, positioner);
	xdg_popup_add_listener(popup, &popup_listener, NULL);
	xdg_popup_grab(popup, ctx->seat, ctx->last_enter_serial);
	wl_surface_commit(popup_surface);
	sync_all();
	if (!popup_buffer.wl_buffer) {
		wex_buffer_create(ctx, &popup_buffer, 60, 40, 0xffa0a000);
	}
	wl_surface_attach(popup_surface, popup_buffer.wl_buffer, 0, 0);
	wl_surface_damage(popup_surface, 0, 0, 60, 40);
	wl_surface_commit(popup_surface);
	sync_all();
}

static void
close_popup(void)
{
	xdg_popup_destroy(popup);
	xdg_surface_destroy(popup_xdg);
	wl_surface_destroy(popup_surface);
	sync_all();
}

static char token_text[256];
static void token_done(void *data, struct xdg_activation_token_v1 *token, const char *text)
{
	snprintf(token_text, sizeof(token_text), "%s", text);
}
static const struct xdg_activation_token_v1_listener token_listener = { .done = token_done };

static void
activate(struct client *client, struct wex_window_obj *window)
{
	struct xdg_activation_token_v1 *token = xdg_activation_v1_get_activation_token(client->activation);
	xdg_activation_token_v1_add_listener(token, &token_listener, NULL);
	xdg_activation_token_v1_set_serial(token, client->ctx.last_enter_serial, client->ctx.seat);
	xdg_activation_token_v1_commit(token);
	sync_all();
	xdg_activation_v1_activate(client->activation, token_text, window->surface);
	xdg_activation_token_v1_destroy(token);
	sync_all();
}

static bool drag_ended;
static void source_target(void *data, struct wl_data_source *source, const char *type) {}
static void source_send(void *data, struct wl_data_source *source, const char *type, int32_t fd) { close(fd); }
static void source_cancelled(void *data, struct wl_data_source *source) { drag_ended = true; }
static void source_dropped(void *data, struct wl_data_source *source) {}
static void source_finished(void *data, struct wl_data_source *source) {}
static void source_action(void *data, struct wl_data_source *source, uint32_t action) {}

static const struct wl_data_source_listener source_listener = {
	.target = source_target,
	.send = source_send,
	.cancelled = source_cancelled,
	.dnd_drop_performed = source_dropped,
	.dnd_finished = source_finished,
	.action = source_action,
};

static bool
binding_ran(void)
{
	bool ran = false;
	for (int i = 0; i < 20 && !ran; i++) {
		ran = !access(CONF_DIR "/binding", F_OK);
		usleep(20000);
	}
	unlink(CONF_DIR "/binding");
	return ran;
}

static int
input(const char *outer_socket)
{
	struct wex_window_obj window, prompt_window, second_window, late;
	struct hold hold, second;
	struct picture picture;
	int box[4], cover[4], at[4];
	const uint32_t blue = 0x406080, dimmed = 0x203040, red = 0xc02020, green = 0x20a020;
	const uint32_t shell_keys[] = { XKB_KEY_Tab, MOD_ALT, XKB_KEY_Super_L, 0xffffffff, XKB_KEY_b, 0xffffffff };

	if (!wex_context_init(&outer, outer_socket) || !outer.virtual_pointer_manager) {
		return 1;
	}
	wl_registry_add_listener(wl_display_get_registry(outer.display), &outer_listener, NULL);
	wl_display_roundtrip(outer.display);
	pointer = zwlr_virtual_pointer_manager_v1_create_virtual_pointer(outer.virtual_pointer_manager, outer.seat);
	keyboard = make_keyboard(&outer);
	if (!keyboard || !outer_screencopy || !connect_as(&shell, shell_socket, getgid())
			|| !connect_as(&program, socket_name, getgid()) || !connect_as(&method, socket_name, getgid())
			|| !shell.manager || !program.screencopy || !program.text_manager || !program.activation
			|| !method.method_manager) {
		printf("FAILED a protocol is missing\n");
		return 1;
	}

	/* the program, with a text field */
	if (!show(&window, &program, 600, 400, 0xff000000 | blue) || !find(blue, box)) {
		printf("FAILED the program's window is not on the screen\n");
		return 1;
	}
	printf("the program's window: %d,%d to %d,%d\n", box[0], box[1], box[2], box[3]);
	int px = box[0] + 30, py = box[1] + 30;   /* a place in it that no prompt covers */
	click(px, py);
	expect_letter("before", &program);
	type(KEY_F9);
	check(binding_ran(), "before: a key binding runs");
	struct zwp_input_method_v2 *input_method =
		zwp_input_method_manager_v2_get_input_method(method.method_manager, method.ctx.seat);
	zwp_input_method_v2_add_listener(input_method, &method_listener, NULL);
	struct zwp_text_input_v3 *text = zwp_text_input_manager_v3_get_text_input(program.text_manager, program.ctx.seat);
	zwp_text_input_v3_add_listener(text, &text_listener, &text_entered);
	sync_all();
	check(text_entered && method_active, "before: the program has text input");

	/* a button and a key are down, and a picture waits for the next change, when the prompt comes */
	picture_ask(&picture, program.screencopy, &program.ctx, true);
	sync_all();
	picture_wait(&picture);   /* the first one with damage comes at once */
	picture_finish(&picture);
	picture_ask(&picture, program.screencopy, &program.ctx, true);
	button_on(pointer, true);
	key(KEY_A, true, 0);
	check(program.ctx.last_button_state == 1 && program.ctx.last_key == KEY_A && program.ctx.last_key_state == 1,
		"before: the program has the button and the key down");
	bool waited = !picture.ready;
	if (!connect_as(&prompt, shell_socket, system_gid) || !prompt.manager) {
		printf("FAILED the prompt can't connect\n");
		return 1;
	}
	struct zwp_text_input_v3 *prompt_text = prompt.text_manager
		? zwp_text_input_manager_v3_get_text_input(prompt.text_manager, prompt.ctx.seat) : NULL;
	if (prompt_text) {
		zwp_text_input_v3_add_listener(prompt_text, &text_listener, &prompt_text_entered);
	}
	unsigned prompt_buttons = prompt.ctx.button_event_count;
	ask(&prompt, &hold);
	check(hold.granted == 1 && !hold.refused, "the prompt is granted the screen");
	picture_wait(&picture);
	check(waited && picture.failed && !picture.ready, "a picture that was asked for before is refused");
	picture_finish(&picture);
	check(!program.ctx.keyboard_focus_surface && !program.ctx.pointer_focus_surface && program.ctx.last_button_state == 0,
		"the program has neither keyboard nor pointer, and its button came up");
	check(!text_entered && !method_active, "it has no text input, the input method is not active");
	check(find(dimmed, cover) && !memcmp(box, cover, sizeof(box)) && !find(blue, at), "its window has half of each colour");
	expect_letter("no window yet", NULL);
	if (!show(&prompt_window, &prompt, 200, 100, 0xff000000 | red)) {
		return 1;
	}
	check(has_keyboard(&prompt, &prompt_window), "the prompt's window has the keyboard");
	check(!prompt.ctx.enter_key_count, "with no key down");
	check(find(red, at) && at[2] - at[0] == 199 && at[3] - at[1] == 99, "it lies above the cover, with its own colours");
	int rx = (at[0] + at[2]) / 2, ry = (at[1] + at[3]) / 2;
	unsigned program_buttons = program.ctx.button_event_count, keys = prompt.ctx.key_event_count;
	key(KEY_A, false, 0);
	button_on(pointer, false);
	check(prompt.ctx.key_event_count == keys && prompt.ctx.button_event_count == (int)prompt_buttons
		&& program.ctx.button_event_count == (int)program_buttons, "nobody gets the release of what was down before");
	expect_letter("held", &prompt);

	/* bindings and the shell's keys */
	unlink(CONF_DIR "/binding");
	keys = prompt.ctx.key_event_count;
	type(KEY_F9);
	check(!binding_ran() && prompt.ctx.key_event_count == keys + 2, "a bound key is the prompt's");
	struct wl_array records;
	wl_array_init(&records);
	memcpy(wl_array_add(&records, sizeof(shell_keys)), shell_keys, sizeof(shell_keys));
	wex_window_manager_v1_set_shell_keys(shell.manager, &records);
	sync_all();
	shell.shell_keys[0] = 0;
	keys = prompt.ctx.key_event_count;
	key(KEY_LEFTALT, true, MOD_ALT);
	key(KEY_TAB, true, MOD_ALT);
	wex_window_manager_v1_hold_keyboard(shell.manager);
	sync_all();
	key(KEY_TAB, false, MOD_ALT);
	key(KEY_LEFTALT, false, 0);
	wex_window_manager_v1_release_keyboard(shell.manager);
	check(!shell.shell_keys[0] && prompt.ctx.key_event_count == keys + 4, "Alt+Tab is the prompt's, not the shell's");
	expect_letter("a letter the shell asked for", &prompt);

	/* the pointer */
	program_buttons = program.ctx.button_event_count;
	click(px, py);
	check(!program.ctx.pointer_focus_surface && program.ctx.button_event_count == (int)program_buttons
		&& has_keyboard(&prompt, &prompt_window), "a click beside the prompt reaches nobody");
	click(rx, ry);
	check(prompt.ctx.pointer_focus_surface == prompt_window.surface
		&& prompt.ctx.button_event_count == (int)prompt_buttons + 2, "a click on the prompt is the prompt's");

	/* what a program can try */
	struct zwp_virtual_keyboard_v1 *own_keyboard = make_keyboard(&program.ctx);
	struct zwlr_virtual_pointer_v1 *own_pointer =
		zwlr_virtual_pointer_manager_v1_create_virtual_pointer(program.ctx.virtual_pointer_manager, program.ctx.seat);
	keys = prompt.ctx.key_event_count;
	prompt_buttons = prompt.ctx.button_event_count;
	key_on(own_keyboard, KEY_ENTER, true, 0);
	key_on(own_keyboard, KEY_ENTER, false, 0);
	move_on(own_pointer, rx, ry);
	button_on(own_pointer, true);
	button_on(own_pointer, false);
	check(prompt.ctx.key_event_count == keys && prompt.ctx.button_event_count == (int)prompt_buttons,
		"keys and clicks of a program don't reach the prompt");
	expect_letter("after a program's keys", &prompt);
	activate(&program, &window);
	check(has_keyboard(&prompt, &prompt_window), "xdg-activation changes nothing");
	show(&late, &program, 640, 440, 0xffb060b0);
	bool bright = find(0xb060b0, at);
	check(has_keyboard(&prompt, &prompt_window) && !bright && find(0x583058, at) && find(red, at),
		"a new window comes below the cover");
	wex_window_finish(&late);
	sync_all();
	open_popup(&window);
	usleep(20000);
	sync_all();
	check(!find(0xa0a000, at), "a menu of a program is not above the cover");
	expect_letter("a program's menu wants the keyboard", &prompt);
	prompt_buttons = prompt.ctx.button_event_count;
	click(rx, ry);
	check(prompt.ctx.button_event_count == (int)prompt_buttons + 2, "and a click is the prompt's");
	close_popup();
	struct wl_data_source *source = wl_data_device_manager_create_data_source(program.data_manager);
	struct wl_data_device *device = wl_data_device_manager_get_data_device(program.data_manager, program.ctx.seat);
	wl_data_source_offer(source, "text/plain");
	wl_data_device_start_drag(device, source, window.surface, NULL, program.ctx.last_enter_serial);
	sync_all();
	prompt_buttons = prompt.ctx.button_event_count;
	click(rx, ry);
	check(prompt.ctx.button_event_count == (int)prompt_buttons + 2, "a program's drag doesn't take the pointer");

	/* an input method: with a grab it gets every key of a text field */
	struct zwp_input_method_keyboard_grab_v2 *grab = zwp_input_method_v2_grab_keyboard(input_method);
	zwp_input_method_keyboard_grab_v2_add_listener(grab, &grab_listener, NULL);
	sync_all();
	printf("the input method is active: %d, the prompt has text input: %d\n", method_active, prompt_text_entered);
	check(!method_active && !prompt_text_entered, "the prompt has no text input, the input method is not active");
	expect_letter("an input method has a grab", &prompt);

	/* pictures */
	picture_ask(&picture, program.screencopy, &program.ctx, false);
	picture_wait(&picture);
	check(picture.failed && !picture.ready, "a picture of the screen is refused");
	picture_finish(&picture);

	/* a second prompt */
	if (!connect_as(&prompt2, shell_socket, system_gid)) {
		return 1;
	}
	ask(&prompt2, &second);
	show(&second_window, &prompt2, 100, 60, 0xff000000 | green);
	check(second.granted && has_keyboard(&prompt2, &second_window) && find(green, at) && find(red, at),
		"a second prompt: both are to be seen, the newer one has the keyboard");
	int corner_x = at[0] + 10, corner_y = at[1] + 10;
	click(corner_x, corner_y);
	expect_letter("a click on the first prompt", &prompt);
	let_go(&hold);
	expect_letter("the first one lets go", &prompt2);
	check(!find(red, at) || !find(blue, cover), "and is covered itself");

	/* While it is a window like any other, the shell draws into it, and shows a thumbnail of it in a window of its own. The
	 * second prompt still has the screen, so all of it has half of its colours. */
	const uint32_t teal = 0x208080, dimmed_teal = 0x104040, dimmed_red = 0x601010, magenta = 0xa000a0, dimmed_magenta = 0x500050;
	struct wex_window_obj shell_window;
	struct wex_buffer content_buffer;
	char prompt_handle[33], shell_handle[33];
	show(&shell_window, &shell, 400, 300, 0xff000000 | teal);
	get_handle(&shell_window, &shell, shell_handle);
	get_handle(&prompt_window, &prompt, prompt_handle);
	struct wl_surface *content = wl_compositor_create_surface(shell.ctx.compositor);
	struct wex_render_surface_v1 *render = wex_window_manager_v1_get_render_surface(shell.manager, content);
	wex_buffer_create(&shell.ctx, &content_buffer, 20, 20, 0xff000000 | magenta);
	wl_surface_attach(content, content_buffer.wl_buffer, 0, 0);
	wex_render_surface_v1_set_parent(render, prompt_handle, 4, 4, 20, 20);
	wl_surface_commit(content);
	set_thumbnail(shell_handle, prompt_handle);
	bool drawn = find(dimmed_magenta, at), mirrored = find(dimmed_teal, cover) && find(dimmed_red, at)
		&& at[0] == cover[0] + 10 && at[1] == cover[1] + 10;
	printf("drawn into the window: %d, a thumbnail of it: %d\n", drawn, mirrored);

	ask(&prompt, &hold);
	check(hold.granted && has_keyboard(&prompt, &prompt_window), "it asks again, with the window it has");
	check(drawn && find(red, at) && !find(magenta, at) && !find(dimmed_magenta, at), "what others drew into it before is gone");
	check(mirrored && find(dimmed_teal, at) && !find(dimmed_red, at), "a thumbnail from before is gone");
	wex_render_surface_v1_set_parent(render, prompt_handle, 4, 4, 20, 20);
	wl_surface_commit(content);
	set_thumbnail(shell_handle, prompt_handle);
	check(!find(magenta, at) && !find(dimmed_red, at), "and both are refused now");
	xdg_toplevel_set_minimized(shell_window.xdg_toplevel);
	sync_all();
	bool gone = !find(dimmed_teal, at);
	wex_window_v1_activate(shell_window.wex_win);
	sync_all();
	check(gone && !find(dimmed_teal, at) && has_keyboard(&prompt, &prompt_window), "a covered window can't be activated, it stays minimized");
	wex_render_surface_v1_destroy(render);
	wl_surface_destroy(content);
	wex_buffer_destroy(&content_buffer);
	wex_window_finish(&shell_window);
	sync_all();
	disconnect(&prompt2);
	sync_all();
	expect_letter("the second one died", &prompt);
	check(!program.ctx.keyboard_focus_surface && find(dimmed, at), "the cover is still there");

	/* the end */
	key(KEY_ENTER, true, 0);
	keys = program.ctx.key_event_count;
	unsigned method_before = method_keys;
	disconnect(&prompt);
	sync_all();
	check(has_keyboard(&program, &window), "the prompt died: the window that had the keyboard has it again");
	key(KEY_ENTER, false, 0);
	check(program.ctx.key_event_count == keys && method_keys == (int)method_before, "it doesn't get the prompt's key");
	check(find(blue, at) && !memcmp(box, at, sizeof(box)) && !find(dimmed, at), "the cover is gone");
	check(text_entered && method_active, "text input and input method are back");
	method_before = method_keys;
	type(KEY_C);
	check(method_keys == (int)method_before + 2, "the input method gets the keys again");
	zwp_input_method_keyboard_grab_v2_release(grab);
	sync_all();
	type(KEY_F9);
	check(binding_ran(), "a key binding runs again");
	picture_ask(&picture, program.screencopy, &program.ctx, false);
	picture_wait(&picture);
	check(picture.ready, "a picture of the screen again");
	picture_finish(&picture);
	program_buttons = program.ctx.button_event_count;
	click(px, py);
	check(program.ctx.button_event_count == (int)program_buttons + 2, "a click is the program's again");

	/* the prompt comes while the shell has the keys: they come up there */
	shell.shell_keys[0] = 0;
	key(KEY_LEFTALT, true, MOD_ALT);
	key(KEY_TAB, true, MOD_ALT);
	wex_window_manager_v1_hold_keyboard(shell.manager);
	sync_all();
	if (!connect_as(&prompt, shell_socket, system_gid)) {
		return 1;
	}
	ask(&prompt, &hold);
	show(&prompt_window, &prompt, 200, 100, 0xff000000 | red);
	printf("the shell got \"%s\"\n", shell.shell_keys);
	check(!strcmp(shell.shell_keys, "+Tab -Tab -Alt_L "), "the prompt in the middle of Alt+Tab: it ends for the shell");
	shell.shell_keys[0] = 0;
	key(KEY_TAB, false, MOD_ALT);
	key(KEY_LEFTALT, false, 0);
	check(!shell.shell_keys[0], "the shell gets nothing more");
	expect_letter("after it", &prompt);

	/* and while a program has a menu open */
	disconnect(&prompt);
	sync_all();
	const uint32_t none = 0;
	wl_array_release(&records);
	wl_array_init(&records);
	wex_window_manager_v1_set_shell_keys(shell.manager, &records);
	(void)none;
	click(px, py);
	popup_dones = 0;
	open_popup(&window);
	check(!popup_dones, "a menu is open");
	if (!connect_as(&prompt, shell_socket, system_gid)) {
		return 1;
	}
	ask(&prompt, &hold);
	show(&prompt_window, &prompt, 200, 100, 0xff000000 | red);
	check(popup_dones == 1, "the prompt closes it");
	expect_letter("after it", &prompt);
	close_popup();
	disconnect(&prompt);
	sync_all();

	/* and while something is dragged from a program: the pointer has left the window although it is over it */
	move_on(pointer, px, py);
	button_on(pointer, true);
	source = wl_data_device_manager_create_data_source(program.data_manager);
	wl_data_source_add_listener(source, &source_listener, NULL);
	wl_data_source_offer(source, "text/plain");
	wl_data_device_start_drag(device, source, window.surface, NULL, program.ctx.last_button_serial);
	sync_all();
	move_on(pointer, px + 5, py);
	check(!program.ctx.pointer_focus_surface && !drag_ended, "a drag goes on");
	if (!connect_as(&prompt, shell_socket, system_gid)) {
		return 1;
	}
	ask(&prompt, &hold);
	show(&prompt_window, &prompt, 200, 100, 0xff000000 | red);
	button_on(pointer, false);
	check(drag_ended, "the prompt ends it");
	prompt_buttons = prompt.ctx.button_event_count;
	click(rx, ry);
	check(prompt.ctx.button_event_count == (int)prompt_buttons + 2, "a click is the prompt's");
	disconnect(&prompt);
	sync_all();

	/* and while a window of the shell's socket is moved or resized: such a program keeps the keyboard meanwhile */
	struct wex_window_obj dragged;
	show(&dragged, &shell, 500, 300, 0xff808000);
	for (int resize = 0; resize < 2; resize++) {
		move_on(pointer, rx, ry);
		button_on(pointer, true);
		if (resize) {
			xdg_toplevel_resize(dragged.xdg_toplevel, shell.ctx.seat, shell.ctx.last_button_serial,
				XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM_RIGHT);
		} else {
			xdg_toplevel_move(dragged.xdg_toplevel, shell.ctx.seat, shell.ctx.last_button_serial);
		}
		sync_all();
		move_on(pointer, rx + 5, ry + 5);
		check(!shell.ctx.pointer_focus_surface && has_keyboard(&shell, &dragged),
			resize ? "a window is resized" : "a window is moved");
		if (!connect_as(&prompt, shell_socket, system_gid)) {
			return 1;
		}
		ask(&prompt, &hold);
		check(!shell.ctx.keyboard_focus_surface, "the prompt takes the keyboard from it");
		expect_letter("before the prompt's window", NULL);
		show(&prompt_window, &prompt, 200, 100, 0xff000000 | red);
		expect_letter("the button is still down", &prompt);
		button_on(pointer, false);
		expect_letter("the button is up", &prompt);
		prompt_buttons = prompt.ctx.button_event_count;
		click(rx, ry);
		check(prompt.ctx.button_event_count == (int)prompt_buttons + 2, "a click is the prompt's");
		disconnect(&prompt);
		sync_all();
		expect_letter("the window has the keyboard again", &shell);
	}
	wex_window_finish(&dragged);
	sync_all();
	click(px, py);
	expect_letter("at the end", &program);
	return 0;
}

/* ---- --layers ---- */

static struct wex_buffer layer_buffer;
static struct wl_surface *layer_surface;
static bool layer_configured;

static void
layer_configure(void *data, struct zwlr_layer_surface_v1 *layer, uint32_t serial, uint32_t width, uint32_t height)
{
	zwlr_layer_surface_v1_ack_configure(layer, serial);
	layer_configured = true;
}

static void
layer_closed(void *data, struct zwlr_layer_surface_v1 *layer)
{
}

static const struct zwlr_layer_surface_v1_listener layer_listener = {
	.configure = layer_configure,
	.closed = layer_closed,
};

static bool locked, lock_configured;
static struct wex_buffer lock_buffer;
static struct wl_surface *lock_surface;

static void handle_locked(void *data, struct ext_session_lock_v1 *lock) { locked = true; }
static void handle_finished(void *data, struct ext_session_lock_v1 *lock) {}
static const struct ext_session_lock_v1_listener lock_listener = { .locked = handle_locked, .finished = handle_finished };

static void
lock_configure(void *data, struct ext_session_lock_surface_v1 *surface, uint32_t serial, uint32_t width, uint32_t height)
{
	ext_session_lock_surface_v1_ack_configure(surface, serial);
	wex_buffer_create(data, &lock_buffer, width, height, 0xff101010);
	wl_surface_attach(lock_surface, lock_buffer.wl_buffer, 0, 0);
	wl_surface_commit(lock_surface);
	lock_configured = true;
}

static const struct ext_session_lock_surface_v1_listener lock_surface_listener = { .configure = lock_configure };

static int
layers(void)
{
	struct wex_window_obj window, prompt_window;
	struct hold hold;

	if (!connect_as(&shell, shell_socket, getgid()) || !connect_as(&program, socket_name, getgid())
			|| !connect_as(&prompt, shell_socket, system_gid) || !shell.layer_shell || !shell.lock_manager) {
		printf("FAILED a protocol is missing\n");
		return 1;
	}
	show(&window, &program, 600, 400, 0xff406080);
	show(&prompt_window, &prompt, 200, 100, 0xffc02020);
	ask(&prompt, &hold);
	check(hold.granted && has_keyboard(&prompt, &prompt_window), "a window from before the hold has the keyboard");

	layer_surface = wl_compositor_create_surface(shell.ctx.compositor);
	struct zwlr_layer_surface_v1 *layer = zwlr_layer_shell_v1_get_layer_surface(shell.layer_shell, layer_surface, NULL,
		ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "consent");
	zwlr_layer_surface_v1_add_listener(layer, &layer_listener, NULL);
	zwlr_layer_surface_v1_set_size(layer, 300, 200);
	zwlr_layer_surface_v1_set_keyboard_interactivity(layer, 1);
	wl_surface_commit(layer_surface);
	sync_all();
	wex_buffer_create(&shell.ctx, &layer_buffer, 300, 200, 0xff208080);
	wl_surface_attach(layer_surface, layer_buffer.wl_buffer, 0, 0);
	wl_surface_commit(layer_surface);
	sync_all();
	check(layer_configured && has_keyboard(&prompt, &prompt_window) && !shell.ctx.keyboard_focus_surface,
		"a layer surface that wants the keyboard doesn't get it");

	struct ext_session_lock_v1 *lock = ext_session_lock_manager_v1_lock(shell.lock_manager);
	ext_session_lock_v1_add_listener(lock, &lock_listener, NULL);
	sync_all();
	check(locked && !prompt.ctx.keyboard_focus_surface, "locked, and the lock screen isn't there yet: the prompt has no keyboard");
	lock_surface = wl_compositor_create_surface(shell.ctx.compositor);
	struct ext_session_lock_surface_v1 *surface = ext_session_lock_v1_get_lock_surface(lock, lock_surface, shell.ctx.output);
	ext_session_lock_surface_v1_add_listener(surface, &lock_surface_listener, &shell.ctx);
	sync_all();
	check(locked && lock_configured && shell.ctx.keyboard_focus_surface == lock_surface && !prompt.ctx.keyboard_focus_surface,
		"the lock screen comes above the prompt and has the keyboard");
	let_go(&hold);
	check(shell.ctx.keyboard_focus_surface == lock_surface, "the prompt lets go: the lock screen keeps it");
	ask(&prompt, &hold);
	check(hold.granted && shell.ctx.keyboard_focus_surface == lock_surface, "a prompt while it is locked: the lock screen keeps it");
	ext_session_lock_v1_unlock_and_destroy(lock);
	sync_all();
	check(has_keyboard(&prompt, &prompt_window), "after the unlock the prompt has the keyboard");
	zwlr_layer_surface_v1_destroy(layer);
	wl_surface_destroy(layer_surface);
	sync_all();
	check(has_keyboard(&prompt, &prompt_window), "the layer surface goes: the prompt keeps it");
	disconnect(&prompt);
	sync_all();
	check(has_keyboard(&program, &window), "the prompt died: the program has the keyboard");
	return 0;
}

int
main(int argc, char **argv)
{
	static const struct option options[] = {
		{ "socket", required_argument, NULL, 's' },
		{ "normal-socket", required_argument, NULL, 'n' },
		{ "group", required_argument, NULL, 'g' },
		{ "who", no_argument, NULL, 'w' },
		{ "input", required_argument, NULL, 'i' },
		{ "layers", no_argument, NULL, 'l' },
		{ 0 },
	};
	const char *group = "games", *outer_socket = NULL;
	int mode = 0;
	for (int c; (c = getopt_long(argc, argv, "", options, NULL)) != -1;) {
		switch (c) {
		case 's': shell_socket = optarg; break;
		case 'n': socket_name = optarg; break;
		case 'g': group = optarg; break;
		case 'w': case 'l': mode = c; break;
		case 'i': mode = c; outer_socket = optarg; break;
		default: return 2;
		}
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
	struct group *found = getgrnam(group);
	if (!mode || getuid() || !found) {
		fprintf(stderr, "needs --who, --input OUTER_SOCKET or --layers, root, and the group %s\n", group);
		return 2;
	}
	system_gid = found->gr_gid;

	int rc = 0;
	if (mode == 'w') {
		who(group);
	} else {
		char good[128];
		snprintf(good, sizeof(good), "group=%s\n", group);
		write_conf(good, 0644, 0755);
		rc = mode == 'i' ? input(outer_socket) : layers();
	}
	printf("%s %d of %d\n", failures || rc ? "CONSENT_FAILED" : "CONSENT_PASSED", failures || rc ? failures : checks, checks);
	return failures || rc ? 1 : 0;
}
