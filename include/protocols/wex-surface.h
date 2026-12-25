/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef WEX_SURFACE_H
#define WEX_SURFACE_H

/* SceneFX's scene structures differ from wlroots' own: take the scene header the build uses, like every other file */
#include "wex-scene.h"
#include <wlr/util/box.h>
#include <wayland-server-core.h>

struct wlr_surface;

/* The scene buffer under NODE that displays SURFACE (depth first), or NULL. */
struct wlr_scene_buffer *wex_surface_find_buffer(struct wlr_scene_node *node,
	struct wlr_surface *surface);

/*
 * A scene buffer under PARENT that shows SURFACE's current buffer, kept up to date on every commit of the surface, but that
 * is NOT a scene surface: wlroots makes every scene surface send the surface its own preferred scale from the output its
 * node overlaps most, so several nodes of one wl_surface (the frame's ring pieces, parked or sized for another scale and
 * so overlapping a neighbouring output) outvoted the view's own output and the surface flipped between two scales
 * (BINT-27). A piece never speaks for the surface; the surface's main scene surface does. Crop it with
 * wex_surface_piece_set_crop(). NULL when out of memory. It frees itself with its node or when the surface is destroyed.
 */
struct wlr_scene_buffer *wex_surface_piece_create(struct wlr_scene_tree *parent, struct wlr_surface *surface);

/* The surface a piece made by wex_surface_piece_create() shows, or NULL for any other buffer. */
struct wlr_surface *wex_surface_piece_surface(struct wlr_scene_buffer *buffer);

/* The surface BUFFER shows: a scene surface's, or a piece's (what the pointer, touch, alpha and surface-effects code finds a
 * surface through, where it used to call wlr_scene_surface_try_from_buffer()). NULL for any other buffer. */
struct wlr_surface *wex_surface_from_buffer(struct wlr_scene_buffer *buffer);

/*
 * Hide and show ROOT, the scene surface of a window whose place something else takes (its pieces, a hosted group). CONTENT is
 * the window's content tree. At each commit of the surface wlroots enables ROOT's node again; while it is on, it damages all
 * of the window and speaks for the surface on outputs and scale. So the tree that holds it is disabled instead, unless there
 * is something else in it (subsurfaces), or it is CONTENT (Xwayland), which belongs to view_set_shade().
 * wex_surface_hide_root() returns whether ROOT was shown.
 */
bool wex_surface_hide_root(struct wlr_scene_buffer *root, struct wlr_scene_tree *content);
void wex_surface_show_root(struct wlr_scene_buffer *root, struct wlr_scene_tree *content);

/*
 * The part BOX (surface-local, logical pixels) of the surface that a piece shows. The piece keeps it: every commit of the
 * surface applies it again, clipped to the surface's new size (a box with no area disables the node), so it never depends on
 * when the caller's own commit handler runs, and a commit nobody cropped after (a path that returns early) leaves no
 * stale crop. Without one a piece shows the whole surface.
 */
void wex_surface_piece_set_crop(struct wlr_scene_buffer *buffer, struct wlr_box box);

/*
 * Where the surface is on its output, for a fractional SCALE: X, Y are the surface's origin in the output's logical pixels.
 * wlroots rounds the ends of a piece to whole pixels of the output; with this the piece shows just the pixels of the buffer
 * that belong there, instead of all of its box stretched to fit, which blurs it. SCALE 0: not known. Set it again after a move.
 */
void wex_surface_piece_set_grid(struct wlr_scene_buffer *buffer, double scale, int x, int y);

/* the output pixels between the logical coordinates ORIGIN and ORIGIN + AT of an output, as wlroots rounds them */
int wex_surface_pixels(double scale, int origin, int at);

/* whether the surface's buffer has one pixel for each of an output with this scale, and its size then */
bool wex_surface_fits_scale(struct wlr_surface *surface, double scale, struct wlr_fbox *source);

/* A piece that only takes input and says which outputs the surface is on: it has a size but no buffer, so it is not drawn. */
void wex_surface_piece_set_invisible(struct wlr_scene_buffer *buffer);
bool wex_surface_piece_is_invisible(struct wlr_scene_buffer *buffer);

/*
 * A voter makes one scene buffer SOURCE speak for a surface TARGET on outputs and scale, as a scene surface does for its own
 * surface (wlroots tells a scene surface the outputs it is on and, from the output it overlaps most, its preferred scale).
 * For a surface whose own scene surface is disabled (a hosted frame's, a window with corner pieces): wlroots treats a disabled
 * node as on no output and a scene surface only ever sends the scale of an output it overlaps, so nothing would speak for the
 * surface after a move to another output, except by the accident of the node being enabled for a moment (BINT-27).
 * The voter forwards SOURCE's output_enter and output_leave as wl_surface.enter and leave, and on outputs_update the preferred
 * scale (fractional, and the integer one: its ceiling) of SOURCE's primary output. SOURCE is a plain buffer that is on the
 * outputs the surface is (the native's root of a hosted frame, the largest corner piece of a window), never a second scene
 * surface of TARGET. It lets go of both ends when either is destroyed.
 */
struct wex_surface_voter {
	struct wlr_scene *scene;
	struct wlr_scene_buffer *source;
	struct wlr_surface *target;
	struct wl_listener output_enter, output_leave, outputs_update, source_destroy, target_destroy;
};

/* Attach VOTER to SOURCE and TARGET (letting go of what it had), then assert. SCENE is the scene SOURCE is in. */
void wex_surface_voter_attach(struct wex_surface_voter *voter, struct wlr_scene *scene,
	struct wlr_scene_buffer *source, struct wlr_surface *target);

/* TARGET is on the outputs SOURCE is on and has the scale of its primary output now: for the moment the surface's own
 * scene surface stops voting (it was disabled: wlroots sent it leave for its outputs) and nothing else says so. */
void wex_surface_voter_assert(struct wex_surface_voter *voter);

/* Let go of both ends (nothing when not attached). */
void wex_surface_voter_detach(struct wex_surface_voter *voter);

#endif /* WEX_SURFACE_H */
