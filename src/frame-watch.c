// SPDX-License-Identifier: GPL-2.0-only
/*
 * frame-watch.c: a screen that stands still, and a window that does not appear (WineExplorer, B423)
 *
 * The frames of an output are a chain: the screen's signal that the last one is shown asks for the next. Three things break it,
 * and then the picture stands still for good while everything else goes on:
 *  - the screen refuses a frame. The next is only tried when something changes again;
 *  - the signal does not come. frame_pending then holds every later frame back;
 *  - the session is taken for inactive although its terminal is the one in front. No frame is made.
 * An output that wants a frame (needs_frame) and gets none is looked at after two seconds, and again half a second later, so that a
 * signal that is only waiting behind the timer is not taken for a lost one. The first two are cured. The third is told.
 *
 * All messages are errors: the log of an installed system holds nothing below. So they are few (a fault that comes again and again
 * has one line a minute, with the number of those left out), and they name no titles, which hold names of documents and people.
 */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wlr/backend/drm.h>
#include <wlr/backend/headless.h>
#include <wlr/backend/session.h>
#include <wlr/types/wlr_output.h>
#include <wlr/util/log.h>
#include "wex-scene.h"
#include "common/macros.h"
#include "config.h"
#include "frame-watch.h"
#include "labwc.h"
#include "view.h"
#if HAVE_XWAYLAND
#include <wlr/xwayland.h>
#include "xwayland.h"
#endif

#define LOOK_MS 2000
#define SECOND_LOOK_MS 500
#define AWAY_MS 5000
#define LONGEST_MS 60000
#define VIEW_MS 5000
#define TELL_MS 60000
#define VIEW_LINES 10	/* windows a minute: at the start of a session several may be missing */

static int64_t
now_ms(void)
{
	struct timespec now = { 0 };
	clock_gettime(CLOCK_MONOTONIC, &now);
	return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

/* whether this fault may have a line now: MOST a minute */
static bool
may_tell(struct wex_told *told, uint32_t most)
{
	int64_t now = now_ms();
	if (!told->lines || now - told->since_ms >= TELL_MS) {
		told->since_ms = now;
		told->lines = 0;
	}
	if (told->lines >= most) {
		told->left_out++;
		return false;
	}
	told->lines++;
	return true;
}

/* how many were left out since the last line */
static uint32_t
left_out(struct wex_told *told)
{
	uint32_t count = told->left_out;
	told->left_out = 0;
	return count;
}

static bool
session_away(struct server *server)
{
	return server->session && !server->session->active;
}

/* whether the terminal in front is this session's (false when that cannot be told) */
static bool
terminal_is_ours(void)
{
	const char *ours = getenv("XDG_VTNR");
	char front[32] = "";
	FILE *file = ours && *ours ? fopen("/sys/class/tty/tty0/active", "re") : NULL;
	if (!file) {
		return false;
	}
	if (!fgets(front, sizeof(front), file)) {
		front[0] = '\0';
	}
	fclose(file);
	front[strcspn(front, "\n")] = '\0';
	return !strncmp(front, "tty", 3) && !strcmp(front + 3, ours);
}

static void
look_in(struct output *output, int ms)
{
	output->watch.waiting = true;
	wl_event_source_timer_update(output->watch.timer, ms);
}

/* a look at an output that wants a frame, from the start */
static void
look_anew(struct output *output, int ms)
{
	output->watch.looks = 0;
	output->watch.seen = output->watch.shown;
	look_in(output, ms);
}

static int
handle_look(void *data)
{
	struct output *output = data;
	struct wlr_output *wlr_output = output->wlr_output;

	output->watch.waiting = false;
	if (!wlr_output->needs_frame || !output_is_usable(output) || !output->scene_output) {
		return 0;
	}
	if (session_away(output->server)) {
		if (!output->watch.told_away && terminal_is_ours()) {
			output->watch.told_away = true;
			wlr_log(WLR_ERROR, "%s: no frame is made: the session counts as inactive, but its terminal is in front",
				wlr_output->name);
		}
		look_anew(output, AWAY_MS);
		return 0;
	}
	output->watch.told_away = false;

	if (output->watch.retry) {
		output->watch.retry = false;
		wlr_output_schedule_frame(wlr_output);
		look_anew(output, LOOK_MS);
		return 0;
	}
	if (output->watch.shown != output->watch.seen) {
		output->watch.restarts = 0;
		look_anew(output, LOOK_MS);
		return 0;
	}
	if (!output->watch.looks++) {
		look_in(output, SECOND_LOOK_MS);
		return 0;
	}
	/*
	 * Nested in another display the signal rightly stays away while the window there is hidden, so only for real
	 * screens and for the tests' ones. allow_reconfiguration: this commit waits for a flip that is still under way
	 * and takes its place, where an ordinary one would be refused. If the flip was only very late (a graphics card
	 * that hung, a virtual machine that was paused), a real screen may flicker once: a fair price after 2.5 s
	 * without a picture.
	 */
	if (wlr_output_is_drm(wlr_output) || wlr_output_is_headless(wlr_output)) {
		if (may_tell(&output->watch.restarted, 1)) {
			wlr_log(WLR_ERROR, "%s: a frame is wanted and none has come for %d ms (%s, %lld ms after the last one); starting again"
				" (%u times more since the last such line)",
				wlr_output->name, LOOK_MS + SECOND_LOOK_MS,
				wlr_output->frame_pending ? "the signal of the last one is missing" : "nothing is under way",
				output->watch.last_ms ? (long long)(now_ms() - output->watch.last_ms) : -1LL,
				left_out(&output->watch.restarted));
		}
		wlr_output->frame_pending = false;
		output->pending.allow_reconfiguration = true;
		wlr_output_schedule_frame(wlr_output);
	}
	int wait = LOOK_MS << MIN(output->watch.restarts, 5);
	output->watch.restarts++;
	look_anew(output, MIN(wait, LONGEST_MS));
	return 0;
}

static void
handle_needs_frame(struct wl_listener *listener, void *data)
{
	struct output *output = wl_container_of(listener, output, watch.needs_frame);
	/* one timer every two seconds at most, however many frames there are */
	if (!output->watch.waiting) {
		look_anew(output, LOOK_MS);
	}
}

void
frame_watch_output_init(struct output *output)
{
	output->watch.timer = wl_event_loop_add_timer(output->server->wl_event_loop, handle_look, output);
	output->watch.needs_frame.notify = handle_needs_frame;
	wl_signal_add(&output->wlr_output->events.needs_frame, &output->watch.needs_frame);
	if (output->wlr_output->needs_frame) {
		handle_needs_frame(&output->watch.needs_frame, NULL);
	}
}

void
frame_watch_output_finish(struct output *output)
{
	wl_list_remove(&output->watch.needs_frame.link);
	wl_event_source_remove(output->watch.timer);
	output->watch.timer = NULL;
}

void
frame_watch_output_committed(struct output *output)
{
	output->watch.shown++;
	output->watch.last_ms = now_ms();
}

void
frame_watch_output_result(struct output *output, bool taken)
{
	if (taken) {
		if (output->watch.refused && output->watch.told_refused) {
			wlr_log(WLR_ERROR, "%s: a frame is taken again, after %u refused ones in %lld ms", output->wlr_output->name,
				output->watch.refused, (long long)(now_ms() - output->watch.refused_ms));
		}
		output->watch.refused = 0;
		return;
	}
	if (session_away(output->server)) {
		return;
	}
	if (!output->watch.refused++) {
		output->watch.refused_ms = now_ms();
		output->watch.told_refused = may_tell(&output->watch.refusals, 1);
		if (output->watch.told_refused) {
			wlr_log(WLR_ERROR, "%s: the screen refused a frame; trying again (%u times more since the last such line)",
				output->wlr_output->name, left_out(&output->watch.refusals));
		}
	}
	/* 16 ms, then twice as long each time, up to a second */
	output->watch.retry = true;
	look_in(output, MIN(16 << MIN(output->watch.refused - 1, 6), 1000));
}

struct on_screen {
	struct wlr_scene_output *output;
};

static void
find_output(struct wlr_scene_buffer *buffer, int sx, int sy, void *data)
{
	struct on_screen *found = data;
	if (!found->output) {
		found->output = buffer->primary_output;
	}
}

/* why the window is not on a screen, or NULL when it is, or need not be */
static const char *
view_missing(struct view *view)
{
	if (!view->mapped) {
#if HAVE_XWAYLAND
		if (view->type == LAB_XWAYLAND_VIEW) {
			struct wlr_xwayland_surface *xsurface = xwayland_surface_from_view(view);
			if (xsurface->withdrawn) {
				return NULL;
			}
			if (!xsurface->surface) {
				return "it has asked to be shown and has no surface";
			}
			return wlr_surface_has_buffer(xsurface->surface) ? "it has a picture and is not mapped"
				: "it has a surface without a picture";
		}
#endif
		return NULL;
	}
	if (view->minimized || view->shaded) {
		return NULL;
	}
	/*
	 * Explorer and its programs hide windows, cover them and put them outside the screens, all on purpose. "Hidden" is no
	 * fault either when the window is on another workspace or the screen is locked.
	 */
	bool own = !view_is_wex(view);
	int x, y;
	if (!wlr_scene_node_coords(&view->scene_tree->node, &x, &y)) {
		return own ? "it is hidden" : NULL;
	}
	if (own && !wlr_output_layout_intersects(view->server->output_layout, NULL, &view->current)) {
		return "it is outside every screen";
	}
	struct on_screen found = { 0 };
	wlr_scene_node_for_each_buffer(&view->scene_tree->node, find_output, &found);
	if (!found.output) {
		return NULL;	/* covered */
	}
	struct output *output = found.output->output->data;
	return output && output->watch.last_ms < view->watch_since_ms ? "its screen has shown nothing since" : NULL;
}

static int
handle_view_look(void *data)
{
	struct view *view = data;
	static struct wex_told told;
	const char *missing = session_away(view->server) ? NULL : view_missing(view);
	if (missing && may_tell(&told, VIEW_LINES)) {
		uint32_t id = 0;
#if HAVE_XWAYLAND
		if (view->type == LAB_XWAYLAND_VIEW) {
			id = xwayland_surface_from_view(view)->window_id;
		}
#endif
		wlr_log(WLR_ERROR, "a window is not shown %d s after its start: %s (program \"%s\", X11 window 0x%x, %dx%d at %d,%d on %s;"
			" %u more left out)", VIEW_MS / 1000, missing, view_get_string_prop(view, "app_id"), id,
			view->current.width, view->current.height, view->current.x, view->current.y,
			view->output ? view->output->wlr_output->name : "no screen", left_out(&told));
	}
	return 0;
}

void
frame_watch_view_start(struct view *view)
{
	if (!view->watch_timer) {
		view->watch_timer = wl_event_loop_add_timer(view->server->wl_event_loop, handle_view_look, view);
	}
	view->watch_since_ms = now_ms();
	wl_event_source_timer_update(view->watch_timer, VIEW_MS);
}

void
frame_watch_view_stop(struct view *view)
{
	if (view->watch_timer) {
		wl_event_source_remove(view->watch_timer);
		view->watch_timer = NULL;
	}
}
