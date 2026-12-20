/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Helpers shared by wex-window.c and wex-scene.c for the scene buffers of a client surface (COMPOSITOR_REVIEW K2).
 */
#include <pixman.h>
#include <stdlib.h>
#include <wlr/util/addon.h>
#include <wlr/util/box.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/util/transform.h>
#include "protocols/wex-surface.h"

struct wlr_scene_buffer *
wex_surface_find_buffer(struct wlr_scene_node *node, struct wlr_surface *surface)
{
	if (node->type == WLR_SCENE_NODE_BUFFER) {
		struct wlr_scene_buffer *buffer = wlr_scene_buffer_from_node(node);
		struct wlr_scene_surface *scene_surface = wlr_scene_surface_try_from_buffer(buffer);
		return scene_surface && scene_surface->surface == surface ? buffer : NULL;
	}
	if (node->type != WLR_SCENE_NODE_TREE) {
		return NULL;
	}
	struct wlr_scene_node *child;
	wl_list_for_each(child, &wlr_scene_tree_from_node(node)->children, link) {
		struct wlr_scene_buffer *found = wex_surface_find_buffer(child, surface);
		if (found) {
			return found;
		}
	}
	return NULL;
}

struct wex_surface_piece {
	struct wlr_addon addon;
	struct wlr_scene_buffer *buffer;
	struct wlr_surface *surface;
	struct wlr_box crop;
	bool has_crop;
	struct wl_listener commit;
	struct wl_listener surface_destroy;
	struct wl_listener node_destroy;
};

/* the piece's crop, clipped to the surface's current size (nothing when it has none or no area) */
static void
piece_apply_crop(struct wex_surface_piece *piece)
{
	struct wlr_surface *surface = piece->surface;
	if (!piece->has_crop || !surface) {
		return;
	}
	struct wlr_box surface_box = {0, 0, surface->current.width, surface->current.height};
	struct wlr_box clipped = {0};
	if (piece->crop.width <= 0 || piece->crop.height <= 0 ||
			!wlr_box_intersection(&clipped, &piece->crop, &surface_box)) {
		clipped = (struct wlr_box){0};
	}
	wex_surface_crop_buffer(piece->buffer, surface, clipped);
}

static void
piece_sync(struct wex_surface_piece *piece)
{
	struct wlr_surface *surface = piece->surface;
	if (!surface || !surface->buffer) {
		wlr_scene_buffer_set_buffer(piece->buffer, NULL);
		return;
	}
	/* what a scene surface does on its surface's commit: the whole surface again (a crop left from the last buffer could
	 * reach past a new, smaller texture, which wlroots asserts on), then this piece's own crop clipped to the new size.
	 * Notes on the buffer itself: a plain lock on the client buffer is not the scene surface's own, which wlroots discounts,
	 * so wlroots may not reuse the texture of an shm buffer in place with its damage (a full upload per commit; Wine
	 * frames are small). A piece also does not wait for a drm-syncobj acquire point as a scene surface does; Wine's frames
	 * are shm, which has none. */
	struct wlr_fbox source;
	wlr_surface_get_buffer_source_box(surface, &source);
	wlr_scene_buffer_set_source_box(piece->buffer, &source);
	wlr_scene_buffer_set_dest_size(piece->buffer, surface->current.width, surface->current.height);
	wlr_scene_buffer_set_opaque_region(piece->buffer, &surface->opaque_region);
	wlr_scene_buffer_set_transform(piece->buffer, surface->current.transform);
	wlr_scene_buffer_set_buffer_with_damage(piece->buffer, &surface->buffer->base, &surface->buffer_damage);
	piece_apply_crop(piece);
}

static void
piece_commit(struct wl_listener *listener, void *data)
{
	struct wex_surface_piece *piece = wl_container_of(listener, piece, commit);
	piece_sync(piece);
}

static void
piece_surface_destroyed(struct wl_listener *listener, void *data)
{
	struct wex_surface_piece *piece = wl_container_of(listener, piece, surface_destroy);
	wl_list_remove(&piece->commit.link);
	wl_list_remove(&piece->surface_destroy.link);
	wl_list_init(&piece->commit.link);
	wl_list_init(&piece->surface_destroy.link);
	piece->surface = NULL;
	wlr_scene_buffer_set_buffer(piece->buffer, NULL);
}

static void
piece_addon_destroy(struct wlr_addon *addon)
{
	/* nothing to do: the node's destroy signal fires first (piece_node_destroyed finishes the addon itself and frees the
	 * piece) and wlr_addon_set_finish, which calls this for an addon still on the node, comes after it */
	(void)addon;
}

static const struct wlr_addon_interface piece_addon_impl = {
	.name = "wex_surface_piece",
	.destroy = piece_addon_destroy,
};

static void
piece_node_destroyed(struct wl_listener *listener, void *data)
{
	struct wex_surface_piece *piece = wl_container_of(listener, piece, node_destroy);
	wlr_addon_finish(&piece->addon);
	wl_list_remove(&piece->commit.link);
	wl_list_remove(&piece->surface_destroy.link);
	wl_list_remove(&piece->node_destroy.link);
	free(piece);
}

struct wlr_surface *
wex_surface_from_buffer(struct wlr_scene_buffer *buffer)
{
	struct wlr_scene_surface *scene_surface = wlr_scene_surface_try_from_buffer(buffer);
	return scene_surface ? scene_surface->surface : wex_surface_piece_surface(buffer);
}

void
wex_surface_piece_set_crop(struct wlr_scene_buffer *buffer, struct wlr_box box)
{
	struct wlr_addon *addon = wlr_addon_find(&buffer->node.addons, &piece_addon_impl, &piece_addon_impl);
	if (!addon) {
		return;
	}
	struct wex_surface_piece *piece = wl_container_of(addon, piece, addon);
	piece->crop = box;
	piece->has_crop = true;
	piece_apply_crop(piece);
}

struct wlr_surface *
wex_surface_piece_surface(struct wlr_scene_buffer *buffer)
{
	struct wlr_addon *addon = wlr_addon_find(&buffer->node.addons, &piece_addon_impl, &piece_addon_impl);
	if (!addon) {
		return NULL;
	}
	struct wex_surface_piece *piece = wl_container_of(addon, piece, addon);
	return piece->surface;
}

struct wlr_scene_buffer *
wex_surface_piece_create(struct wlr_scene_tree *parent, struct wlr_surface *surface)
{
	struct wex_surface_piece *piece = calloc(1, sizeof(*piece));
	if (!piece) {
		return NULL;
	}
	piece->buffer = wlr_scene_buffer_create(parent, NULL);
	if (!piece->buffer) {
		free(piece);
		return NULL;
	}
	piece->surface = surface;
	wlr_addon_init(&piece->addon, &piece->buffer->node.addons, &piece_addon_impl, &piece_addon_impl);
	piece->commit.notify = piece_commit;
	wl_signal_add(&surface->events.commit, &piece->commit);
	piece->surface_destroy.notify = piece_surface_destroyed;
	wl_signal_add(&surface->events.destroy, &piece->surface_destroy);
	piece->node_destroy.notify = piece_node_destroyed;
	wl_signal_add(&piece->buffer->node.events.destroy, &piece->node_destroy);
	piece_sync(piece);
	return piece->buffer;
}

void
wex_surface_crop_buffer(struct wlr_scene_buffer *buffer, struct wlr_surface *surface, struct wlr_box box)
{
	if (!buffer) {
		return;
	}
	wlr_scene_node_set_enabled(&buffer->node, box.width > 0 && box.height > 0);
	if (box.width <= 0 || box.height <= 0) {
		return;
	}
	struct wlr_fbox source;
	wlr_surface_get_buffer_source_box(surface, &source);
	int width = surface->current.buffer_width;
	int height = surface->current.buffer_height;
	wlr_fbox_transform(&source, &source, surface->current.transform, width, height);
	wlr_output_transform_coords(surface->current.transform, &width, &height);
	double source_width = source.width, source_height = source.height;
	source.x += (double)box.x * source_width / surface->current.width;
	source.y += (double)box.y * source_height / surface->current.height;
	source.width = (double)box.width * source_width / surface->current.width;
	source.height = (double)box.height * source_height / surface->current.height;
	wlr_fbox_transform(&source, &source, wlr_output_transform_invert(surface->current.transform), width, height);
	wlr_scene_buffer_set_source_box(buffer, &source);
	wlr_scene_buffer_set_dest_size(buffer, box.width, box.height);
	wlr_scene_node_set_position(&buffer->node, box.x, box.y);
	/* The scene surface's own commit already updates transform, alpha and buffer.
	 * Clip the surface-coordinate opaque region to this particular piece. */
	pixman_region32_t opaque;
	pixman_region32_init(&opaque);
	pixman_region32_copy(&opaque, &surface->opaque_region);
	pixman_region32_translate(&opaque, -box.x, -box.y);
	pixman_region32_intersect_rect(&opaque, &opaque, 0, 0, box.width, box.height);
	wlr_scene_buffer_set_opaque_region(buffer, &opaque);
	pixman_region32_fini(&opaque);
}
