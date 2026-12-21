/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef LABWC_DEBUG_H
#define LABWC_DEBUG_H

struct server;

void debug_dump_scene(struct server *server);
void debug_dump_scene_full(struct server *server);   /* enabled, boxes, opaque regions: stderr, on SIGUSR1 */

#endif /* LABWC_DEBUG_H */
