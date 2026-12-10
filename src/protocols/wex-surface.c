/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Helpers shared by wex-window.c and wex-scene.c for the scene buffers of a client surface (COMPOSITOR_REVIEW K2).
 */
#include <pixman.h>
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
