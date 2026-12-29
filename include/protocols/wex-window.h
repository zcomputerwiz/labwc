/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef LABWC_PROTOCOLS_WEX_WINDOW_H
#define LABWC_PROTOCOLS_WEX_WINDOW_H

#include <time.h>
#include <stdbool.h>
#include <stdint.h>
#include <wayland-server-core.h>
#include "wex-window-v1-protocol.h"
#include "protocols/wex-surface.h"
#include <wlr/util/box.h>

struct server;
struct view;
struct wex_foreign_window;
struct wex_scene;
struct wlr_box;
struct wlr_scene_node;
struct wlr_scene_tree;
struct wex_corner_piece;
struct wlr_surface;

struct wex_window_manager {
	struct wl_global *global;
	struct server *server;
	struct wl_list windows;    /* struct wex_window.link */
	struct wl_list foreign_windows; /* supplemental observers */
	struct wl_list render_surfaces; /* producer-owned cross-process render roles */
	struct wl_list surface_effects; /* struct wex_surface_effects.link */
	struct wl_listener display_destroy;
	struct wex_window *pointer_capture;
	struct wl_list thumbnails;        /* struct wex_thumbnail_entry.link */
	struct wl_resource *thumbnail_resource; /* owner of the thumbnail list */
	struct wl_list manager_resources; /* struct wex_manager_bound.link */
	uint64_t frame_counter;
	bool moved;   /* a wex_window.moved is set */
	bool peek_active;
	char peek_target[33];
	char peek_keep[64][33];
	size_t peek_keep_count;
	struct wl_resource *peek_resource;
	struct wl_client *peek_client;

	/* Shell keys (v15): combinations taken from native clients for the shell */
	struct wl_resource *shell_keys_resource; /* owner of the list, until its connection ends */
	pid_t shell_keys_refused_pid;            /* the last caller refused, so that it is logged once */
	int shell_keys_refusals;                 /* lines logged since the owner took the list */
	uint32_t shell_keys[32][2];              /* keysym, modifiers */
	size_t shell_keys_count;
	bool shell_keys_sending;                 /* keys go to the shell */
	bool shell_keys_held;                    /* hold_keyboard */
	bool shell_keys_start_down;
	bool shell_keys_late;                    /* the sending ended with modifiers down: hold_keyboard may be on its way */
	uint32_t shell_keys_start;               /* the keycode that started the sending */
	uint32_t shell_keys_start_sym;           /* and its keysym */
};

struct wex_effects_key {
	uint32_t backdrop;
	uint32_t flags;
	uint32_t tint;
	uint32_t blend;
	int32_t left;
	int32_t top;
	int32_t right;
	int32_t bottom;
	uint32_t corner_radius;
	int32_t width;
	int32_t height;
	int32_t geom_x;
	int32_t geom_y;
	uint32_t frame_flags;
	uint32_t frame_color;
	struct wlr_box frame;
	int32_t frame_off[4];
	float phase_x, phase_y;    /* how the pieces' ends are rounded to pixels depends on the place */
	bool active;
	int32_t mica_x;
	int32_t mica_y;
	int32_t mica_width;
	int32_t mica_height;
	uint32_t corner_slice_count;
	int32_t buffer_scale;
	float output_scale;
	bool has_buffer;
	bool mapped;
	bool scenefx_active;
	bool has_mica_blur;
};

/* set_topmost: one output a shell-layer window is not topmost on. Keyed by the wlr_output with a destroy listener, so an
 * output that goes away leaves the set (and a new one at the same address does not inherit it). */
struct wex_notopmost {
	struct wl_list link;       /* wex_window.not_topmost */
	struct wex_window *win;
	struct wlr_output *output;
	struct wl_listener destroy;
};

struct wex_window {
	struct wl_list link;       /* wex_window_manager.windows */
	struct wex_window_manager *manager;
	struct view *view;
	struct wl_resource *resource;
	struct wex_foreign_window *foreign;
	struct wex_scene *scene;
	char handle[33];
	uint32_t layer;
	struct wl_list not_topmost;   /* struct wex_notopmost: the outputs a shell window is not topmost on (v21) */
	uint32_t exclusive_edge;
	uint32_t exclusive_size;
	uint32_t focus_epoch;
	uint32_t capture_epoch;
	uint32_t resize_serial;
	uint32_t corner_radius;
	struct wlr_scene_tree *corner_tree;
	struct wl_listener surface_commit;
	struct wex_corner_piece *corner_pieces;
	size_t num_corner_pieces;
	struct wex_surface_voter corner_voter;   /* the largest corner piece speaks for the surface (BINT-27) */

	/* DWM effects (v13) */
	uint32_t effects_backdrop;
	uint32_t effects_flags;
	uint32_t effects_tint;
	/* set_material (v16): 0 or 0x80000000 | lum_y | lum_opacity << 8 | tint_alpha << 16 */
	uint32_t effects_blend;
	int32_t effects_left;
	int32_t effects_top;
	int32_t effects_right;
	int32_t effects_bottom;
	struct wlr_scene_tree *shadow_tree;
	struct wlr_scene_tree *backdrop_tree;
	/* set_frame (v22): the visible frame within the window; flags 0: the whole window */
	uint32_t frame_flags, frame_color;
	double frame_insets[4];    /* left, top, right, bottom */
	struct wlr_scene_tree *border_tree;
	bool corner_frame;   /* the corner pieces are those of a visible frame (effects_frame) */
	struct wex_effects_key effects_key;
	bool effects_valid;
	bool moved;   /* since the last wex_window_update_effects(), at a scale where that matters */

	/* Live thumbnails (v14) */
	struct wlr_scene_tree *thumbnail_tree;

	/* A group the compositor dropped on its own (a transaction's timeout, a size mismatch) is adopted again (BINT-3):
	 * the native client is configured to the frame's newest client box and placed there, and each of its commits
	 * retries the group with that box until it holds. Cleared by a new group and by Wine's own uncommit. */
	bool adopt_pending, adopt_has_serial;
	uint32_t adopt_serial, adopt_configure_serial;   /* the group's serial; the native's xdg configure to wait for */
	struct wlr_box adopt_rect;
	struct wl_event_source *adopt_timer;   /* the bound for a native that never answers the configure (2 s) */
	int64_t adopt_begin_ms;   /* when the pending adoption began (monotonic): the hard cap (10 s) counts from it */
	/* the bound ended an adoption while the frame was minimized (a minimized native need not answer): the group is
	 * adopted again when the frame is restored, since Wine sends nothing new for a restore to the same box */
	bool adopt_on_restore;
	bool extent_warned;   /* an invalid configure_foreign_frame extent was logged for this window */
	uint32_t last_scale120;   /* the frame's last scale (its largest overlap, wex-scene.c frame_scale), 120ths; 0: none */
	/* test hook WEX_TEST_STALE_LAYOUT=2: the next configure_foreign_frame is held for 3 s, then processed */
	bool test_hold;
	struct wl_event_source *test_hold_timer;
	struct {
		bool queued;
		uint32_t serial, scale;
		int32_t x, y, width, height, frame_width, frame_height;
	} test_held;
};

void wex_window_update_effects(struct wex_window *win);
/* server->active_view changed: the shadow of an active window is stronger. Both may be NULL. */
void wex_window_active_changed(struct view *old_view, struct view *new_view);
/* the view has another place: its pieces are fitted to the output's pixels again before the next frame */
void wex_window_view_moved(struct view *view);
/* before an output is drawn; MANAGER may be NULL */
void wex_window_manager_before_frame(struct wex_window_manager *manager);
void wex_window_drop_thumbnails(struct wex_window *win);
void wex_window_drop_foreign_content(struct wex_window *win);
/* when: the display time of a present event, NULL for the time of the commit */
void wex_window_manager_on_output_commit(struct wex_window_manager *manager, const struct timespec *when);
void wex_window_manager_on_view_map(struct view *view);
void wex_window_manager_apply_surface_effects_tree(struct wex_window_manager *manager,
	struct wlr_scene_node *node);
void wex_window_manager_refresh_thumbnails(struct wex_window_manager *manager);

void wex_window_manager_init(struct server *server);
void wex_window_manager_finish(struct server *server);
void wex_window_on_view_destroy(struct wex_window *win);

/*
 * What the view's wex window says about it. A view without a wex window
 * (not attached yet, or the window object is gone) reads the defaults: the
 * normal layer, no exclusive zone and no corner radius.
 */
struct output;
struct wlr_box;
bool wex_view_is_shell_layer(const struct view *view); /* desktop or shell layer */
struct output *wex_lab_notopmost_output(struct server *server);   /* tests only: an output a shell window is not topmost on */
void wex_view_output_changed(struct view *view);       /* a shell window follows its output's not-topmost state (v21) */
uint32_t wex_view_exclusive_edge(const struct view *view);
int wex_view_corner_radius(const struct view *view); /* 0..32, foreign frame as fallback */
/* Takes the exclusive zones of the shell windows on the output off usable_area. */
void wex_window_manager_apply_exclusive(struct output *output, struct wlr_box *usable_area);
void wex_foreign_window_update(struct view *view);
/* what a frame covers of its output: the view axis it is maximized on, both when it is full screen (BINT-23) */
int wex_view_fills_output(struct view *view);
bool wex_client_is_privileged(const struct wl_client *client, struct server *server);
/* Shell keys (v15). keyboard.c, for each key while the seat is not locked: true when the key went to the shell, so
 * the focused client must not get it. keysym: without modifiers (level 1); modifiers: WLR_MODIFIER_* held. */
bool wex_window_manager_shell_key(struct wex_window_manager *manager, struct wlr_surface *focused,
	uint32_t keycode, uint32_t keysym, uint32_t modifiers, bool pressed);
bool wex_window_manager_has_shell_keys(struct wex_window_manager *manager);
/* the consent prompt takes the input: ends the shell's keys and a pointer capture */
void wex_window_manager_stop_input(struct wex_window_manager *manager);
/* the view's place in the scene is its layer's again */
void wex_window_restore_layer(struct view *view);
/* keyboard.c hooks, same order as before. handle_key: true when the shell took the key (the key state is updated).
 * redirect_key: true when focus went to the associated Wine frame and the key goes on through the normal path. */
bool wex_window_manager_handle_key(struct server *server, uint32_t keycode, uint32_t keysym,
	uint32_t modifiers, bool pressed, bool locked);
bool wex_window_manager_redirect_key(struct server *server, uint32_t keycode, uint32_t modifiers, bool locked);
/* The rules for hosting native in frame at the client box, apart from those wex_scene_create adds when it is created
 * (the box inside the frame's current surface, the native's size equal to the box). */
bool wex_scene_hostable(struct wex_window *frame, struct view *native, const struct wlr_box *client);
struct wex_scene *wex_scene_create(struct wex_window *frame, struct view *native,
	const struct wlr_box *client, uint32_t configure_serial);
void wex_scene_destroy(struct wex_scene *scene);
void wex_scene_view_moved(struct view *view);
/* the view is a hosted native: its node lies in the frame's, at the client box, and wex_scene_view_moved puts it there */
bool wex_scene_places_view(struct view *view);
struct view *wex_scene_group_root(struct view *view);
struct view *wex_scene_native(struct wex_scene *scene);
bool wex_foreign_request_state(struct view *native, uint32_t states, uint32_t value);
/* set_fullscreen and unset_fullscreen of a hosted native; output: the one the client named, or NULL */
bool wex_foreign_request_fullscreen(struct view *native, bool fullscreen, struct wlr_output *output);
bool wex_foreign_can_request_state(struct view *native);
bool wex_foreign_observer_can_request_state(struct server *server);   /* a bound observer at v20 or later (BINT-34) */
bool wex_scene_matches(struct wex_scene *scene, const struct wlr_box *client);
bool wex_scene_is_resizing(struct wex_scene *scene);
void wex_scene_before_apply_geometry(struct view *view,
	int old_width, int old_height, int new_width, int new_height);
/* The frame's logical size for a layout and the scale it is for (configure_foreign_frame, D6 follow-up 1) */
struct wex_layout_extent {
	int width, height;
	uint32_t scale120;   /* the scale the layout is for, in 120ths (never 0 here) */
};
/* extent: NULL for configure_foreign (the frame's margins are inferred, as before version 19) */
bool wex_scene_reconfigure(struct wex_window *frame, uint32_t serial, const struct wlr_box *client,
	const struct wex_layout_extent *extent);
void wex_window_drop_scene(struct wex_window *frame);
/* a drop the compositor decides (not Wine's uncommit, not the native's unmap): the group is adopted again */
void wex_window_drop_scene_recover(struct wex_window *frame);
void wex_window_frame_restored(struct wex_window *frame);
/* the newest client box of the group: the running layout transaction's, else the laid-out one; its group serial */
void wex_scene_latest_client(struct wex_scene *scene, struct wlr_box *client, uint32_t *serial, bool *has_serial);
void wex_scene_view_minimized(struct view *view, bool minimized);
/* a layout was kept before its native answered (D6 follow-up 1, N2): the native's geometry is withheld until it does */
bool wex_scene_withholds_native(struct wex_scene *scene);
bool wex_scene_server_decorated(struct wex_scene *scene);
uint32_t wex_scene_focus_target(struct wex_scene *scene);
void wex_window_send_foreign_focus(struct wex_window *frame);
void wex_window_release_pointer_capture(struct wex_window *frame);
void wex_scene_resize(struct wex_window *frame, uint32_t serial, uint32_t edges,
	const struct wlr_box *desired);
void wex_scene_commit_resize(struct wex_window *frame, uint32_t serial,
	const struct wlr_box *client);
void wex_scene_cancel_resize(struct wex_window *frame, uint32_t serial);
void wex_scene_capture_lost(struct wex_scene *scene);

/* the program set or removed the icon of its window */
void wex_window_icon_changed(struct view *view);

#endif /* LABWC_PROTOCOLS_WEX_WINDOW_H */
