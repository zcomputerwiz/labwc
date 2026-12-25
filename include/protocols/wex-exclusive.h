/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (C) 2026 WineExplorer contributors */
#ifndef LABWC_PROTOCOLS_WEX_EXCLUSIVE_H
#define LABWC_PROTOCOLS_WEX_EXCLUSIVE_H

#include <stdbool.h>
#include <stdint.h>

struct server;
struct view;
struct output;
struct wl_client;
struct wl_resource;
struct wlr_input_device;
struct wlr_output;
struct wlr_scene_tree;
struct wlr_surface;

/*
 * The administrator's consent prompt (wex_exclusive_v1): while a client of the
 * system group holds the screen, everything else lies under a dimmed cover and
 * gets no input. All these functions may be called when nothing is held.
 */
void wex_exclusive_init(struct server *server);
void wex_exclusive_finish(struct server *server);

/* get_exclusive of wex_window_manager_v1 */
void wex_exclusive_request(struct server *server, struct wl_client *client,
	uint32_t version, uint32_t id);

bool wex_exclusive_held(struct server *server);
/* may this surface have input now? Always when nothing is held */
bool wex_exclusive_allows(struct server *server, struct wlr_surface *surface);
bool wex_exclusive_allows_view(struct view *view);
/* is this view one of a client that holds the screen? */
bool wex_exclusive_is_holder_view(struct view *view);
/* a virtual pointer's events do not count while the screen is held */
bool wex_exclusive_refuses_device(struct server *server, struct wlr_input_device *device);

/* the tree for a holder's windows (popups: above them), NULL for everybody else's */
struct wlr_scene_tree *wex_exclusive_tree(struct view *view, bool popup);
/* puts a holder's window above the cover, whatever layer it was given */
void wex_exclusive_place_view(struct view *view);
/* the cover above everything but the session lock again, after another tree was raised */
void wex_exclusive_raise(struct server *server);
void wex_exclusive_layout_changed(struct server *server);
/* gives the keyboard to the newest holder's window, after an unlock */
void wex_exclusive_refocus(struct server *server);
void wex_exclusive_view_destroyed(struct view *view);
/* right before a commit of the output: pictures of the screen that were asked for fail */
void wex_exclusive_refuse_captures(struct wlr_output *wlr_output);

#endif /* LABWC_PROTOCOLS_WEX_EXCLUSIVE_H */
