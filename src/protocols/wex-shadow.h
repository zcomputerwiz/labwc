/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef WEX_SHADOW_H
#define WEX_SHADOW_H

struct wlr_scene_tree;

enum wex_shadow_kind {
	WEX_SHADOW_ROUND,            /* Windows 11, round corners */
	WEX_SHADOW_ROUND_INACTIVE,
	WEX_SHADOW_DARK,             /* a window with a dark title */
	WEX_SHADOW_DARK_INACTIVE,
	WEX_SHADOW_SMALL,            /* small round corners, active or not */
	WEX_SHADOW_KINDS
};

/* Adds the shadow around a frame of this size, whose upper left corner is the origin of parent. Nothing is drawn within
 * the frame but its outermost pixel, where its translucent border is. */
void wex_shadow_create(struct wlr_scene_tree *parent, enum wex_shadow_kind kind, int width, int height);

void wex_shadow_finish(void);

#endif /* WEX_SHADOW_H */
