/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef LABWC_FRAME_WATCH_H
#define LABWC_FRAME_WATCH_H

#include <stdbool.h>

struct output;
struct view;

/*
 * WineExplorer, B423: a screen that stands still says why in the log, and is started again where that is possible.
 * See src/frame-watch.c.
 */
void frame_watch_output_init(struct output *output);
void frame_watch_output_finish(struct output *output);

/* the output has shown a picture; the screen has taken or refused the frame that was just made */
void frame_watch_output_committed(struct output *output);
void frame_watch_output_result(struct output *output, bool taken);

/* the window asks to be shown, or is mapped: some seconds later it has to be on a screen */
void frame_watch_view_start(struct view *view);
void frame_watch_view_stop(struct view *view);

#endif /* LABWC_FRAME_WATCH_H */
