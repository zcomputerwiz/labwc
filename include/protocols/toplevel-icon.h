/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (C) 2026 WineExplorer contributors */
#ifndef LABWC_PROTOCOLS_TOPLEVEL_ICON_H
#define LABWC_PROTOCOLS_TOPLEVEL_ICON_H

#include <stdint.h>

struct server;
struct view;
struct wl_resource;

/* xdg-toplevel-icon-v1: the icons that programs give their windows */
void lab_toplevel_icon_init(struct server *server);
void lab_toplevel_icon_view_destroyed(struct view *view);

/* the events of a wex_window_icon_v1 for the icon of view (NULL: none), size in pixels */
void lab_toplevel_icon_send(const struct view *view, struct wl_resource *resource, uint32_t size);

#endif /* LABWC_PROTOCOLS_TOPLEVEL_ICON_H */
