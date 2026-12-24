/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef WEX_SHADOW_H
#define WEX_SHADOW_H

#include <stdbool.h>
#include <stdint.h>

struct wlr_scene_tree;

/* A frame that ends between two logical pixels, as it can with a scale: a box around it in logical pixels, and how far within
 * the box it begins. All zero but the size and the scale for one that fills its box. */
struct wex_frame_place {
	int width, height;           /* of the box, which begins at the origin of the scene tree */
	double scale;                /* of the output */
	int origin_x, origin_y;      /* of the box, in the output's logical pixels */
	int off[4];                  /* output pixels from the box's left, top, right and bottom edge to the frame's */
};

enum wex_shadow_kind {
	WEX_SHADOW_ROUND,            /* Windows 11, round corners */
	WEX_SHADOW_ROUND_INACTIVE,
	WEX_SHADOW_DARK,             /* a window with a dark title */
	WEX_SHADOW_DARK_INACTIVE,
	WEX_SHADOW_SMALL,            /* small round corners, active or not */
	WEX_SHADOW_SQUARE,           /* Windows 10 */
	WEX_SHADOW_SQUARE_INACTIVE,
	WEX_SHADOW_AERO,             /* not measured: Windows 10's around round corners */
	WEX_SHADOW_AERO_INACTIVE,
	WEX_SHADOW_CLASS,            /* menus, tooltips and lists (CS_DROPSHADOW), Windows 10: right and below only */
	WEX_SHADOW_KINDS
};

/* Adds the shadow around a frame. Nothing is drawn within the frame but its outermost pixel, where its translucent border is.
 * The shadow has the same size in pixels on all outputs. */
void wex_shadow_create(struct wlr_scene_tree *parent, enum wex_shadow_kind kind, const struct wex_frame_place *place);

/* The content within a frame, when its corners are cut in steps of logical pixels: count boxes in the box of the frame. Where
 * they leave a gap to the border's corner, that has the colour argb. */
struct wex_border_content {
	const struct wlr_box *boxes;
	size_t count;
	uint32_t argb;
};

/* Adds the border of such a frame, one pixel wide: its round corners of radius output pixels, each in a square of corner
 * logical pixels, and its sides too unless the window draws them. argb: not premultiplied. content can be NULL. */
void wex_border_create(struct wlr_scene_tree *parent, uint32_t argb, const struct wex_frame_place *place, double radius,
	int corner, bool sides, const struct wex_border_content *content);

void wex_shadow_finish(void);

#endif /* WEX_SHADOW_H */
