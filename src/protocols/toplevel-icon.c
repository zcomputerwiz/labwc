/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (C) 2026 WineExplorer contributors */

/*
 * xdg-toplevel-icon-v1: a program names an icon for one of its windows, or sends the pixels. wlroots has it from 0.19 on.
 * The compositor shows no icons itself, it keeps them for the shell, whose taskbar and Alt+Tab ask for them with
 * get_window_icon of wex_window_manager_v1. An icon counts from set_icon on, not from the next commit of the surface: a
 * window can change its icon without drawing anything.
 */

#define _GNU_SOURCE
#include <assert.h>
#include <drm_fourcc.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/log.h>
#include "common/macros.h"
#include "common/mem.h"
#include "labwc.h"
#include "protocols/toplevel-icon.h"
#include "protocols/wex-window.h"
#include "view.h"
#include "wex-window-v1-protocol.h"
#include "xdg-toplevel-icon-v1-protocol.h"

#define MANAGER_VERSION 1
#define MAX_IMAGES 16
#define MAX_SIZE 512       /* larger pictures are left out, no icon is shown that large */
#define MAX_NAME 255

struct icon_image {
	int size;
	uint32_t *pixels;  /* ARGB, premultiplied, size * size */
};

/* the protocol object and every window it was set on have a reference */
struct lab_toplevel_icon {
	int refs;
	bool immutable;
	char *name;
	int nr_images;
	struct icon_image images[MAX_IMAGES];
};

static void
icon_unref(struct lab_toplevel_icon *icon)
{
	if (!icon || --icon->refs) {
		return;
	}
	for (int i = 0; i < icon->nr_images; i++) {
		free(icon->images[i].pixels);
	}
	free(icon->name);
	free(icon);
}

static void
handle_destroy(struct wl_client *client, struct wl_resource *resource)
{
	wl_resource_destroy(resource);
}

static bool
icon_can_change(struct lab_toplevel_icon *icon, struct wl_resource *resource)
{
	if (icon->immutable) {
		wl_resource_post_error(resource, XDG_TOPLEVEL_ICON_V1_ERROR_IMMUTABLE,
			"the icon has been set on a toplevel");
	}
	return !icon->immutable;
}

static void
handle_icon_set_name(struct wl_client *client, struct wl_resource *resource, const char *name)
{
	struct lab_toplevel_icon *icon = wl_resource_get_user_data(resource);
	if (!icon_can_change(icon, resource)) {
		return;
	}
	zfree(icon->name);
	if (*name && strlen(name) <= MAX_NAME) {
		icon->name = xstrdup(name);
	}
}

/* The pixels are copied now: Wine destroys the buffers of an icon before the icon itself, which the protocol calls an error
 * (no_buffer), and with a copy there is no need to end the program for it. */
static void
add_image(struct lab_toplevel_icon *icon, struct wlr_buffer *buffer)
{
	void *data;
	uint32_t format;
	size_t stride;
	int size = buffer->width;   /* square */

	if (size < 1 || size > MAX_SIZE) {
		return;
	}
	if (!wlr_buffer_begin_data_ptr_access(buffer, WLR_BUFFER_DATA_PTR_ACCESS_READ, &data, &format, &stride)) {
		return;
	}
	if (format == DRM_FORMAT_ARGB8888 || format == DRM_FORMAT_XRGB8888) {
		uint32_t *pixels = xzalloc((size_t)size * size * 4);
		for (int y = 0; y < size; y++) {
			memcpy(pixels + y * size, (char *)data + y * stride, size * 4);
		}
		if (format == DRM_FORMAT_XRGB8888) {
			for (int i = 0; i < size * size; i++) {
				pixels[i] |= 0xff000000;
			}
		}
		/* one picture of each size in pixels, the last one counts */
		int i = 0;
		while (i < icon->nr_images && icon->images[i].size != size) {
			i++;
		}
		if (i < icon->nr_images) {
			free(icon->images[i].pixels);
			icon->images[i].pixels = pixels;
		} else if (i < MAX_IMAGES) {
			icon->images[icon->nr_images++] = (struct icon_image){ size, pixels };
		} else {
			free(pixels);
		}
	}
	wlr_buffer_end_data_ptr_access(buffer);
}

static void
handle_icon_add_buffer(struct wl_client *client, struct wl_resource *resource,
		struct wl_resource *buffer_resource, int32_t scale)
{
	struct lab_toplevel_icon *icon = wl_resource_get_user_data(resource);
	if (!icon_can_change(icon, resource)) {
		return;
	}
	struct wlr_buffer *buffer = wlr_buffer_try_from_resource(buffer_resource);
	struct wlr_shm_attributes shm;
	if (!buffer || !wlr_buffer_get_shm(buffer, &shm) || buffer->width != buffer->height) {
		wl_resource_post_error(resource, XDG_TOPLEVEL_ICON_V1_ERROR_INVALID_BUFFER,
			"an icon needs a square wl_shm buffer");
	} else {
		add_image(icon, buffer);
	}
	if (buffer) {
		wlr_buffer_unlock(buffer);
	}
}

static const struct xdg_toplevel_icon_v1_interface icon_impl = {
	.destroy = handle_destroy,
	.set_name = handle_icon_set_name,
	.add_buffer = handle_icon_add_buffer,
};

static void
handle_icon_resource_destroy(struct wl_resource *resource)
{
	icon_unref(wl_resource_get_user_data(resource));
}

static void
handle_manager_create_icon(struct wl_client *client, struct wl_resource *resource, uint32_t id)
{
	struct wl_resource *icon_resource = wl_resource_create(client,
		&xdg_toplevel_icon_v1_interface, wl_resource_get_version(resource), id);
	if (!icon_resource) {
		wl_client_post_no_memory(client);
		return;
	}
	struct lab_toplevel_icon *icon = znew(*icon);
	icon->refs = 1;
	wl_resource_set_implementation(icon_resource, &icon_impl, icon, handle_icon_resource_destroy);
}

static void
handle_manager_set_icon(struct wl_client *client, struct wl_resource *resource,
		struct wl_resource *toplevel_resource, struct wl_resource *icon_resource)
{
	struct lab_toplevel_icon *icon = icon_resource ? wl_resource_get_user_data(icon_resource) : NULL;
	struct wlr_xdg_toplevel *toplevel = wlr_xdg_toplevel_from_resource(toplevel_resource);
	struct view *view = toplevel ? view_from_wlr_surface(toplevel->base->surface) : NULL;

	if (icon) {
		icon->immutable = true;
		if (!icon->name && !icon->nr_images) {
			icon = NULL;   /* an empty icon resets the window's */
		}
	}
	if (!view || view->toplevel_icon == icon) {
		return;
	}
	if (icon) {
		icon->refs++;
	}
	icon_unref(view->toplevel_icon);
	view->toplevel_icon = icon;
	wex_window_icon_changed(view);
}

static const struct xdg_toplevel_icon_manager_v1_interface manager_impl = {
	.destroy = handle_destroy,
	.create_icon = handle_manager_create_icon,
	.set_icon = handle_manager_set_icon,
};

static void
handle_manager_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
	/* the taskbar's, Alt+Tab's, and both at 150 % */
	static const int sizes[] = { 16, 24, 32, 48 };
	struct wl_resource *resource = wl_resource_create(client,
		&xdg_toplevel_icon_manager_v1_interface, version, id);
	if (!resource) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(resource, &manager_impl, data, NULL);
	for (size_t i = 0; i < ARRAY_SIZE(sizes); i++) {
		xdg_toplevel_icon_manager_v1_send_icon_size(resource, sizes[i]);
	}
	xdg_toplevel_icon_manager_v1_send_done(resource);
}

void
lab_toplevel_icon_init(struct server *server)
{
	/* goes with the display */
	if (!wl_global_create(server->wl_display, &xdg_toplevel_icon_manager_v1_interface,
			MANAGER_VERSION, server, handle_manager_bind)) {
		wlr_log(WLR_ERROR, "failed to create xdg_toplevel_icon_manager_v1 global");
	}
}

void
lab_toplevel_icon_view_destroyed(struct view *view)
{
	icon_unref(view->toplevel_icon);
	view->toplevel_icon = NULL;
}

/* a file with the pixels that nobody can change any more, -1 on failure */
static int
image_fd(const struct icon_image *image)
{
	size_t size = (size_t)image->size * image->size * 4, done = 0;
	int fd = memfd_create("wex-icon", MFD_CLOEXEC | MFD_ALLOW_SEALING);
	if (fd < 0) {
		return -1;
	}
	while (done < size) {
		ssize_t n = write(fd, (const char *)image->pixels + done, size - done);
		if (n <= 0) {
			close(fd);
			return -1;
		}
		done += n;
	}
	fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE | F_SEAL_SEAL);
	return fd;
}

void
lab_toplevel_icon_send(const struct view *view, struct wl_resource *resource, uint32_t size)
{
	const struct lab_toplevel_icon *icon = view ? view->toplevel_icon : NULL;
	const struct icon_image *best = NULL;

	if (!icon) {
		return;
	}
	if (icon->name) {
		wex_window_icon_v1_send_name(resource, icon->name);
	}
	/* the smallest one that is large enough, else the largest */
	for (int i = 0; i < icon->nr_images; i++) {
		const struct icon_image *image = &icon->images[i];
		if (!best || ((uint32_t)best->size < size ? image->size > best->size
				: (uint32_t)image->size >= size && image->size < best->size)) {
			best = image;
		}
	}
	if (best) {
		int fd = image_fd(best);
		if (fd >= 0) {
			wex_window_icon_v1_send_image(resource, fd, best->size);
			close(fd);
		}
	}
}
