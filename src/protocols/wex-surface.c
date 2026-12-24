/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Helpers shared by wex-window.c and wex-scene.c for the scene buffers of a client surface (COMPOSITOR_REVIEW K2).
 */
#include <math.h>
#include <pixman.h>
#include <stdlib.h>
#include <wlr/types/wlr_fractional_scale_v1.h>
#include <wlr/types/wlr_output.h>
#include <wlr/util/log.h>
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
	bool has_crop, invisible;
	double scale;             /* wex_surface_piece_set_grid() */
	int grid_x, grid_y;
	struct wl_listener commit;
	struct wl_listener surface_destroy;
	struct wl_listener node_destroy;
};

int
wex_surface_pixels(double scale, int origin, int at)
{
	return round((origin + at) * scale) - round(origin * scale);
}

bool
wex_surface_fits_scale(struct wlr_surface *surface, double scale, struct wlr_fbox *source)
{
	const struct wlr_surface_state *state = &surface->current;

	if (scale <= 0 || state->transform != WL_OUTPUT_TRANSFORM_NORMAL) {
		return false;
	}
	wlr_surface_get_buffer_source_box(surface, source);
	return fabs(source->width - state->width * scale) <= 1 && fabs(source->height - state->height * scale) <= 1;
}

/* the place of logical coordinate AT of a surface in its buffer of SIZE pixels, when the surface is at ORIGIN of its output */
static double
grid_place(double scale, int origin, int at, int length, double size)
{
	return at >= length ? size : fmin(wex_surface_pixels(scale, origin, at), size);
}

/* the buffer's pixels that belong to BOX, if the buffer has one for each pixel of the output */
static bool
piece_pixels(struct wex_surface_piece *piece, struct wlr_box box, struct wlr_fbox *pixels)
{
	const struct wlr_surface_state *state = &piece->surface->current;
	struct wlr_fbox source;

	if (piece->scale == round(piece->scale) || !wex_surface_fits_scale(piece->surface, piece->scale, &source)) {
		return false;
	}
	double x1 = grid_place(piece->scale, piece->grid_x, box.x, state->width, source.width);
	double y1 = grid_place(piece->scale, piece->grid_y, box.y, state->height, source.height);
	double x2 = grid_place(piece->scale, piece->grid_x, box.x + box.width, state->width, source.width);
	double y2 = grid_place(piece->scale, piece->grid_y, box.y + box.height, state->height, source.height);
	*pixels = (struct wlr_fbox){ source.x + x1, source.y + y1, x2 - x1, y2 - y1 };
	return x2 > x1 && y2 > y1;
}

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
	struct wlr_fbox pixels;
	if (clipped.width > 0 && clipped.height > 0 && piece_pixels(piece, clipped, &pixels)) {
		wlr_scene_buffer_set_source_box(piece->buffer, &pixels);
	}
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
	/* As a scene surface did: the node goes with its surface (whoever keeps the piece hears its node's destroy signal;
	 * piece_node_destroyed frees the piece). Nothing may keep a piece of a surface that is gone: a mirror that outlived it
	 * held a dangling surface pointer and matched a new surface at the same address. */
	wlr_scene_node_destroy(&piece->buffer->node);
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

static void
voter_forget(struct wex_surface_voter *voter)
{
	wl_list_remove(&voter->output_enter.link);
	wl_list_remove(&voter->output_leave.link);
	wl_list_remove(&voter->outputs_update.link);
	wl_list_remove(&voter->source_destroy.link);
	wl_list_remove(&voter->target_destroy.link);
	voter->source = NULL;
	voter->target = NULL;
}

void
wex_surface_voter_detach(struct wex_surface_voter *voter)
{
	if (voter->source) {
		voter_forget(voter);
	}
}

static void
voter_sync(struct wex_surface_voter *voter)
{
	if (!voter->source || !voter->source->primary_output) {
		return;
	}
	double scale = voter->source->primary_output->output->scale;
	wlr_log(WLR_DEBUG, "wex-surface: voter scale %.2f", scale);
	wlr_fractional_scale_v1_notify_scale(voter->target, scale);
	wlr_surface_set_preferred_buffer_scale(voter->target, ceil(scale));
}

void
wex_surface_voter_assert(struct wex_surface_voter *voter)
{
	if (!voter->source) {
		return;
	}
	struct wlr_scene_output *output;
	wl_list_for_each(output, &voter->scene->outputs, link) {
		if (voter->source->active_outputs & (1ull << output->index)) {
			wlr_surface_send_enter(voter->target, output->output);
		} else {
			/* a stale enter (the voter changed, or the old pieces were left behind at a move): a leave for an output
			 * the surface is not on is a no-op in wlroots */
			wlr_surface_send_leave(voter->target, output->output);
		}
	}
	voter_sync(voter);
}

static void
voter_output_entered(struct wl_listener *listener, void *data)
{
	struct wex_surface_voter *voter = wl_container_of(listener, voter, output_enter);
	struct wlr_scene_output *output = data;
	wlr_surface_send_enter(voter->target, output->output);
}

static void
voter_output_left(struct wl_listener *listener, void *data)
{
	struct wex_surface_voter *voter = wl_container_of(listener, voter, output_leave);
	struct wlr_scene_output *output = data;
	wlr_surface_send_leave(voter->target, output->output);
}

static void
voter_outputs_updated(struct wl_listener *listener, void *data)
{
	struct wex_surface_voter *voter = wl_container_of(listener, voter, outputs_update);
	voter_sync(voter);
}

static void
voter_source_destroyed(struct wl_listener *listener, void *data)
{
	struct wex_surface_voter *voter = wl_container_of(listener, voter, source_destroy);
	voter_forget(voter);
}

static void
voter_target_destroyed(struct wl_listener *listener, void *data)
{
	struct wex_surface_voter *voter = wl_container_of(listener, voter, target_destroy);
	voter_forget(voter);
}

void
wex_surface_voter_attach(struct wex_surface_voter *voter, struct wlr_scene *scene,
	struct wlr_scene_buffer *source, struct wlr_surface *target)
{
	if (voter->source == source && voter->target == target) {
		return;
	}
	wex_surface_voter_detach(voter);
	voter->scene = scene;
	voter->source = source;
	voter->target = target;
	voter->output_enter.notify = voter_output_entered;
	wl_signal_add(&source->events.output_enter, &voter->output_enter);
	voter->output_leave.notify = voter_output_left;
	wl_signal_add(&source->events.output_leave, &voter->output_leave);
	voter->outputs_update.notify = voter_outputs_updated;
	wl_signal_add(&source->events.outputs_update, &voter->outputs_update);
	voter->source_destroy.notify = voter_source_destroyed;
	wl_signal_add(&source->node.events.destroy, &voter->source_destroy);
	voter->target_destroy.notify = voter_target_destroyed;
	wl_signal_add(&target->events.destroy, &voter->target_destroy);
	wex_surface_voter_assert(voter);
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

void
wex_surface_piece_set_grid(struct wlr_scene_buffer *buffer, double scale, int x, int y)
{
	struct wlr_addon *addon = wlr_addon_find(&buffer->node.addons, &piece_addon_impl, &piece_addon_impl);
	if (!addon) {
		return;
	}
	struct wex_surface_piece *piece = wl_container_of(addon, piece, addon);
	if (piece->scale == scale && piece->grid_x == x && piece->grid_y == y) {
		return;
	}
	bool used = piece->scale != round(piece->scale) || scale != round(scale);
	piece->scale = scale;
	piece->grid_x = x;
	piece->grid_y = y;
	if (used) {
		piece_apply_crop(piece);
	}
}

void
wex_surface_piece_set_invisible(struct wlr_scene_buffer *buffer)
{
	struct wlr_addon *addon = wlr_addon_find(&buffer->node.addons, &piece_addon_impl, &piece_addon_impl);
	if (addon) {
		struct wex_surface_piece *piece = wl_container_of(addon, piece, addon);
		piece->invisible = true;
		wlr_scene_buffer_set_opacity(buffer, 0.0f);
	}
}

bool
wex_surface_piece_is_invisible(struct wlr_scene_buffer *buffer)
{
	struct wlr_addon *addon = wlr_addon_find(&buffer->node.addons, &piece_addon_impl, &piece_addon_impl);
	if (!addon) {
		return false;
	}
	struct wex_surface_piece *piece = wl_container_of(addon, piece, addon);
	return piece->invisible;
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
