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

#endif /* WEX_SURFACE_H */
