/* SPDX-License-Identifier: GPL-2.0-only */
/* The icons of windows (BGFX-28): an ordinary program sets them with xdg-toplevel-icon-v1, the shell asks for them. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include "shm-common.h"
#include "wex-window-v1-client-protocol.h"
#include "wlr-foreign-toplevel-management-unstable-v1-client-protocol.h"
#include "xdg-toplevel-icon-v1-client-protocol.h"

#define UNUSED __attribute__((unused))

static struct xdg_toplevel_icon_manager_v1 *icons;
static struct wex_window_manager_v1 *manager;
static struct wex_foreign_window_v1 *foreign;
static char token[33];
static int sizes, sizes_done, changes, failed;

static void check(bool ok, const char *what)
{
	printf("%s %s\n", ok ? "ok" : "FAILED", what);
	if (!ok) failed = 1;
}

static void icon_size(void *data UNUSED, struct xdg_toplevel_icon_manager_v1 *obj UNUSED, int32_t size UNUSED) { sizes++; }
static void icon_done(void *data UNUSED, struct xdg_toplevel_icon_manager_v1 *obj UNUSED) { sizes_done++; }
static const struct xdg_toplevel_icon_manager_v1_listener icons_listener = { icon_size, icon_done };

/* ---- the shell ---- */

static void got_token(void *data UNUSED, struct wex_foreign_window_v1 *obj UNUSED, const char *value)
{
	snprintf(token, sizeof(token), "%s", value);
}
static void ints(void *data UNUSED, struct wex_foreign_window_v1 *obj UNUSED, int32_t x UNUSED, int32_t y UNUSED,
	int32_t w UNUSED, int32_t h UNUSED) {}
static void one(void *data UNUSED, struct wex_foreign_window_v1 *obj UNUSED, uint32_t value UNUSED) {}
static void hints(void *data UNUSED, struct wex_foreign_window_v1 *obj UNUSED, int32_t a UNUSED, int32_t b UNUSED,
	int32_t c UNUSED, int32_t d UNUSED, int32_t e UNUSED, int32_t f UNUSED) {}
static void none(void *data UNUSED, struct wex_foreign_window_v1 *obj UNUSED) {}
static void text(void *data UNUSED, struct wex_foreign_window_v1 *obj UNUSED, const char *value UNUSED) {}
static void pair(void *data UNUSED, struct wex_foreign_window_v1 *obj UNUSED, int32_t x UNUSED, int32_t y UNUSED) {}
static void upair(void *data UNUSED, struct wex_foreign_window_v1 *obj UNUSED, uint32_t x UNUSED, uint32_t y UNUSED) {}
static void icon_changed(void *data UNUSED, struct wex_foreign_window_v1 *obj UNUSED) { changes++; }
static const struct wex_foreign_window_v1_listener foreign_listener = {
	.token = got_token, .geometry = ints, .decoration = one, .size_hints = hints, .done = none, .closed = none,
	.controller_handle = text, .maximum_size = pair, .geometry_source = upair, .state_request = upair,
	.fullscreen_output = pair, .icon_changed = icon_changed,
};

static void toplevel(void *data UNUSED, struct zwlr_foreign_toplevel_manager_v1 *obj UNUSED,
	struct zwlr_foreign_toplevel_handle_v1 *handle)
{
	if (foreign || !manager) return;
	foreign = wex_window_manager_v1_get_foreign(manager, handle);
	wex_foreign_window_v1_add_listener(foreign, &foreign_listener, NULL);
}
static void finished(void *data UNUSED, struct zwlr_foreign_toplevel_manager_v1 *obj UNUSED) {}
static const struct zwlr_foreign_toplevel_manager_v1_listener inventory_listener = { toplevel, finished };

struct answer { char name[256]; uint32_t size, pixel; bool sealed; int done; };
static void answer_name(void *data, struct wex_window_icon_v1 *obj UNUSED, const char *name)
{
	snprintf(((struct answer *)data)->name, 256, "%s", name);
}
static void answer_image(void *data, struct wex_window_icon_v1 *obj UNUSED, int32_t fd, uint32_t size)
{
	struct answer *answer = data;
	struct stat st;
	answer->size = size;
	if (!fstat(fd, &st) && st.st_size == (off_t)size * size * 4) {
		uint32_t *pixels = mmap(NULL, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
		if (pixels != MAP_FAILED) {
			answer->pixel = pixels[size * size - 1];
			munmap(pixels, st.st_size);
		}
	}
	answer->sealed = ftruncate(fd, 1) < 0 && write(fd, "x", 1) < 0;
	close(fd);
}
static void answer_done(void *data, struct wex_window_icon_v1 *obj) { ((struct answer *)data)->done++; wex_window_icon_v1_destroy(obj); }
static const struct wex_window_icon_v1_listener answer_listener = { answer_name, answer_image, answer_done };

static struct answer ask(struct wex_context *shell, const char *window, uint32_t size)
{
	struct answer answer = { 0 };
	wex_window_icon_v1_add_listener(wex_window_manager_v1_get_window_icon(manager, window, size), &answer_listener, &answer);
	wl_display_roundtrip(shell->display);
	return answer;
}

/* ---- connections ---- */

static void global(void *data, struct wl_registry *registry, uint32_t name, const char *interface, uint32_t version)
{
	(void)data;
	if (!strcmp(interface, "xdg_toplevel_icon_manager_v1") && !icons) {
		icons = wl_registry_bind(registry, name, &xdg_toplevel_icon_manager_v1_interface, 1);
		xdg_toplevel_icon_manager_v1_add_listener(icons, &icons_listener, NULL);
	} else if (!strcmp(interface, "wex_window_manager_v1") && version >= 27) {
		manager = wl_registry_bind(registry, name, &wex_window_manager_v1_interface, 27);
	} else if (!strcmp(interface, "zwlr_foreign_toplevel_manager_v1") && manager) {
		zwlr_foreign_toplevel_manager_v1_add_listener(wl_registry_bind(registry, name,
			&zwlr_foreign_toplevel_manager_v1_interface, 3), &inventory_listener, NULL);
	}
}
static void removed(void *data UNUSED, struct wl_registry *registry UNUSED, uint32_t name UNUSED) {}
static const struct wl_registry_listener registry_listener = { global, removed };

static void look(struct wex_context *ctx)
{
	/* twice: the inventory can be announced before the shell's manager */
	for (int i = 0; i < 2; i++) wl_registry_add_listener(wl_display_get_registry(ctx->display), &registry_listener, NULL);
	wl_display_roundtrip(ctx->display);
	wl_display_roundtrip(ctx->display);
}

static bool protocol_error(struct wex_context *ctx, uint32_t code)
{
	const struct wl_interface *interface;
	uint32_t id;
	wl_display_roundtrip(ctx->display);
	return wl_display_get_error(ctx->display) && wl_display_get_protocol_error(ctx->display, &interface, &id) == code;
}

int main(void)
{
	struct wex_context program, shell, bad;
	struct wex_window_obj win, win2;
	struct wex_buffer small, large, oblong;
	struct xdg_toplevel_icon_v1 *icon;
	struct answer answer;

	if (!wex_context_init(&program, "wayland-0") || !wex_context_init(&shell, "wex-shell-0")) return 1;
	look(&program);
	struct xdg_toplevel_icon_manager_v1 *program_icons = icons;
	if (!program_icons) { printf("FAILED no xdg_toplevel_icon_manager_v1\n"); return 1; }
	check(sizes >= 1 && sizes_done == 1, "the preferred sizes and done");
	if (!wex_window_init(&win, &program, "Icon probe", 200, 150, 0xff336699)) return 1;
	wl_surface_commit(win.surface);
	wl_display_roundtrip(program.display);
	wex_window_commit_buffer(&win);
	wl_display_roundtrip(program.display);
	look(&shell);
	if (!manager) { printf("FAILED no manager of version 27\n"); return 1; }
	wl_display_roundtrip(shell.display);
	check(strlen(token) == 32, "the shell sees the window");

	answer = ask(&shell, token, 16);
	check(answer.done == 1 && !answer.size && !answer.name[0], "a window without an icon has only done");

	wex_buffer_create(&program, &small, 16, 16, 0xff00ff00);
	wex_buffer_create(&program, &large, 32, 32, 0x80800000);
	icon = xdg_toplevel_icon_manager_v1_create_icon(program_icons);
	xdg_toplevel_icon_v1_set_name(icon, "probe-icon");
	xdg_toplevel_icon_v1_add_buffer(icon, large.wl_buffer, 1);
	xdg_toplevel_icon_v1_add_buffer(icon, small.wl_buffer, 1);
	xdg_toplevel_icon_manager_v1_set_icon(program_icons, win.xdg_toplevel, icon);
	/* Wine destroys the buffers first; the icon object can go too */
	wex_buffer_destroy(&small);
	wex_buffer_destroy(&large);
	xdg_toplevel_icon_v1_destroy(icon);
	check(wl_display_roundtrip(program.display) >= 0, "buffers destroyed before the icon are no error");
	wl_display_roundtrip(shell.display);
	check(changes == 1, "the shell is told of the icon");
	answer = ask(&shell, token, 16);
	check(answer.size == 16 && answer.pixel == 0xff00ff00 && !strcmp(answer.name, "probe-icon") && answer.sealed && answer.done == 1,
		"asked for 16: the picture of 16, its name, a file that nobody can change");
	answer = ask(&shell, token, 20);
	check(answer.size == 32 && answer.pixel == 0x80800000, "asked for 20: the picture of 32");
	answer = ask(&shell, token, 64);
	check(answer.size == 32, "asked for 64: the largest there is");
	answer = ask(&shell, "0123456789abcdef0123456789abcdef", 16);
	check(answer.done == 1 && !answer.size, "an unknown window has only done");

	xdg_toplevel_icon_manager_v1_set_icon(program_icons, win.xdg_toplevel, NULL);
	wl_display_roundtrip(program.display);
	answer = ask(&shell, token, 16);
	check(changes == 2 && answer.done == 1 && !answer.size && !answer.name[0], "the icon taken away");

	/* what the protocol calls an error */
	icons = NULL;
	if (!wex_context_init(&bad, "wayland-0")) return 1;
	look(&bad);
	wex_buffer_create(&bad, &oblong, 16, 24, 0xffffffff);
	xdg_toplevel_icon_v1_add_buffer(xdg_toplevel_icon_manager_v1_create_icon(icons), oblong.wl_buffer, 1);
	check(protocol_error(&bad, XDG_TOPLEVEL_ICON_V1_ERROR_INVALID_BUFFER), "a picture that is not square");
	icons = NULL;
	if (!wex_context_init(&bad, "wayland-0")) return 1;
	look(&bad);
	if (!wex_window_init(&win2, &bad, "Icon probe 2", 50, 50, 0xff000000)) return 1;
	icon = xdg_toplevel_icon_manager_v1_create_icon(icons);
	xdg_toplevel_icon_v1_set_name(icon, "one");
	xdg_toplevel_icon_manager_v1_set_icon(icons, win2.xdg_toplevel, icon);
	xdg_toplevel_icon_v1_set_name(icon, "two");
	check(protocol_error(&bad, XDG_TOPLEVEL_ICON_V1_ERROR_IMMUTABLE), "an icon changed after it was set");

	answer = ask(&shell, token, 16);
	check(answer.done == 1, "the compositor is still there");
	return failed;
}
