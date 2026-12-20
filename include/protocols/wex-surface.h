/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef WEX_SURFACE_H
#define WEX_SURFACE_H

/* SceneFX's scene structures differ from wlroots' own: take the scene header the build uses, like every other file */
#include "wex-scene.h"
#include <wlr/util/box.h>

struct wlr_surface;

/* The scene buffer under NODE that displays SURFACE (depth first), or NULL. */
struct wlr_scene_buffer *wex_surface_find_buffer(struct wlr_scene_node *node,
	struct wlr_surface *surface);

/*
 * Make BUFFER show the part BOX (surface-local, logical pixels) of SURFACE: the source box, the destination size and
 * position, and the surface's opaque region clipped to the piece. A box with no area only disables the node.
 */
void wex_surface_crop_buffer(struct wlr_scene_buffer *buffer, struct wlr_surface *surface,
	struct wlr_box box);

/*
 * A scene buffer under PARENT that shows SURFACE's current buffer, kept up to date on every commit of the surface, but that
 * is NOT a scene surface: wlroots makes every scene surface send the surface its own preferred scale from the output its
 * node overlaps most, so several nodes of one wl_surface (the frame's ring pieces, parked or sized for another scale and
 * so overlapping a neighbouring output) outvoted the view's own output and the surface flipped between two scales
 * (BINT-27). A piece never speaks for the surface; the surface's main scene surface does. Crop it with
 * wex_surface_crop_buffer(). NULL when out of memory. It frees itself with its node or when the surface is destroyed.
 */
struct wlr_scene_buffer *wex_surface_piece_create(struct wlr_scene_tree *parent, struct wlr_surface *surface);

/* The surface a piece made by wex_surface_piece_create() shows (what wlr_scene_surface_try_from_buffer() gives for a scene
 * surface: the pointer, touch and alpha code finds a surface through it), or NULL for any other buffer. */
struct wlr_surface *wex_surface_piece_surface(struct wlr_scene_buffer *buffer);

#endif /* WEX_SURFACE_H */
