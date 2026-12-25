/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Helpers shared by wex-window.c and wex-scene.c for the scene buffers of a client surface (COMPOSITOR_REVIEW K2).
 */
#include <assert.h>
#include <math.h>
#include <pixman.h>
#include <stdlib.h>
#include <wlr/types/wlr_buffer.h>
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
	/* a client that rounds the window's two edges can be off by a logical pixel */
	double slack = fmax(scale, 1);
	return fabs(source->width - state->width * scale) <= slack && fabs(source->height - state->height * scale) <= slack;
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

/* the part of the surface's buffer that is shown in BOX, by the sizes of both */
static struct wlr_fbox
box_source(struct wlr_surface *surface, struct wlr_box box)
{
	const struct wlr_surface_state *state = &surface->current;
	int width = state->buffer_width;
	int height = state->buffer_height;
	struct wlr_fbox source;

	wlr_surface_get_buffer_source_box(surface, &source);
	wlr_fbox_transform(&source, &source, state->transform, width, height);
	wlr_output_transform_coords(state->transform, &width, &height);
	source = (struct wlr_fbox){
		.x = source.x + box.x * source.width / state->width,
		.y = source.y + box.y * source.height / state->height,
		.width = box.width * source.width / state->width,
		.height = box.height * source.height / state->height,
	};
	wlr_fbox_transform(&source, &source, wlr_output_transform_invert(state->transform), width, height);
	return source;
}

/* The place of the piece and the part of the buffer it shows: its crop, clipped to the surface's current size, or the whole
 * surface. Each value is set once and to its last value: every change of one damages the whole node. */
static void
piece_place(struct wex_surface_piece *piece)
{
	struct wlr_surface *surface = piece->surface;
	struct wlr_box whole = { 0, 0, surface->current.width, surface->current.height }, box = whole;
	struct wlr_fbox source;
	pixman_region32_t opaque;

	if (piece->has_crop) {
		bool empty = !wlr_box_intersection(&box, &piece->crop, &whole);
		wlr_scene_node_set_enabled(&piece->buffer->node, !empty);
		if (empty) {
			return;
		}
		wlr_scene_node_set_position(&piece->buffer->node, box.x, box.y);
	}
	wlr_scene_buffer_set_dest_size(piece->buffer, box.width, box.height);
	if (piece->invisible || wlr_box_empty(&box)) {
		return;
	}
	if (!piece->has_crop || !piece_pixels(piece, box, &source)) {
		source = box_source(surface, box);
	}
	wlr_scene_buffer_set_transform(piece->buffer, surface->current.transform);
	wlr_scene_buffer_set_source_box(piece->buffer, &source);
	pixman_region32_init(&opaque);
	pixman_region32_copy(&opaque, &surface->opaque_region);
	pixman_region32_translate(&opaque, -box.x, -box.y);
	pixman_region32_intersect_rect(&opaque, &opaque, 0, 0, box.width, box.height);
	wlr_scene_buffer_set_opaque_region(piece->buffer, &opaque);
	pixman_region32_fini(&opaque);
}

/* the client's buffer that the piece holds, or NULL */
static struct wlr_client_buffer *
piece_client_buffer(struct wex_surface_piece *piece)
{
	return piece->buffer->buffer ? wlr_client_buffer_get(piece->buffer->buffer) : NULL;
}

/* A client's buffer in shared memory is a texture that wlroots updates in place with the damage of the next commit, if
 * nobody else holds it. The holds of wlroots' own scene surfaces do not count (n_ignore_locks), and neither do these: the
 * piece takes the next buffer in the same commit. */
static void
piece_set_buffer(struct wex_surface_piece *piece, struct wlr_client_buffer *next, const pixman_region32_t *damage)
{
	struct wlr_client_buffer *last = piece_client_buffer(piece);

	if (last) {
		assert(last->n_ignore_locks > 0);
		last->n_ignore_locks--;
	}
	if (next) {
		next->n_ignore_locks++;
	}
	wlr_scene_buffer_set_buffer_with_damage(piece->buffer, next ? &next->base : NULL, damage);
}

/* what a scene surface does on its surface's commit. A piece does not wait for a drm-syncobj acquire point as a scene
 * surface does; Wine's frames are shm, which has none. */
static void
piece_sync(struct wex_surface_piece *piece)
{
	struct wlr_surface *surface = piece->surface;
	if (!surface) {
		return;
	}
	if (surface->buffer) {
		piece_place(piece);
	}
	if (piece->invisible) {
		/* only its size counts; without a buffer it is not drawn */
		return;
	}
	piece_set_buffer(piece, surface->buffer, surface->buffer ? &surface->buffer_damage : NULL);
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
	struct wlr_client_buffer *buffer = piece_client_buffer(piece);
	if (buffer) {
		assert(buffer->n_ignore_locks > 0);
		buffer->n_ignore_locks--;   /* wlroots lets go of it after this */
	}
	wlr_addon_finish(&piece->addon);
	wl_list_remove(&piece->commit.link);
	wl_list_remove(&piece->surface_destroy.link);
	wl_list_remove(&piece->node_destroy.link);
	free(piece);
}

static void
node_set_enabled(struct wlr_scene_node *node, bool enabled)
{
	if (node && node->enabled != enabled) {
		wlr_scene_node_set_enabled(node, enabled);
	}
}

/* the tree that holds a scene surface and its subsurfaces, or NULL if that is the content tree */
static struct wlr_scene_node *
root_tree(struct wlr_scene_buffer *root, struct wlr_scene_tree *content)
{
	return root->node.parent == content ? NULL : &root->node.parent->node;
}

void
wex_surface_show_root(struct wlr_scene_buffer *root, struct wlr_scene_tree *content)
{
	node_set_enabled(&root->node, true);
	node_set_enabled(root_tree(root, content), true);
}

bool
wex_surface_hide_root(struct wlr_scene_buffer *root, struct wlr_scene_tree *content)
{
	struct wlr_scene_node *tree = root_tree(root, content);
	bool shown = root->node.enabled && (!tree || tree->enabled);

	if (tree && wl_list_length(&root->node.parent->children) == 1) {
		node_set_enabled(tree, false);
	} else {
		node_set_enabled(&root->node, false);
		node_set_enabled(tree, true);
	}
	return shown;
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
	if (piece->surface) {
		piece_place(piece);
	}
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
	if (used && piece->surface) {
		piece_place(piece);
	}
}

void
wex_surface_piece_set_invisible(struct wlr_scene_buffer *buffer)
{
	struct wlr_addon *addon = wlr_addon_find(&buffer->node.addons, &piece_addon_impl, &piece_addon_impl);
	if (addon) {
		struct wex_surface_piece *piece = wl_container_of(addon, piece, addon);
		piece->invisible = true;
		piece_set_buffer(piece, NULL, NULL);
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
