/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef WEX_SHADOW_H
#define WEX_SHADOW_H

#include <stdbool.h>
#include <stdint.h>

struct wlr_scene_tree;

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

/* Adds the shadow around a frame of this size, whose upper left corner is the origin of parent. Nothing is drawn within
 * the frame but its outermost pixel, where its translucent border is. scale: of the output; the shadow has the same size in
 * pixels on all of them. */
void wex_shadow_create(struct wlr_scene_tree *parent, enum wex_shadow_kind kind, int width, int height, double scale);

/* Adds the border of such a frame: its round corners, and its sides too unless the window draws them. argb: not
 * premultiplied. */
void wex_border_create(struct wlr_scene_tree *parent, uint32_t argb, int width, int height, int radius, bool sides);

void wex_shadow_finish(void);

#endif /* WEX_SHADOW_H */
