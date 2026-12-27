// SPDX-License-Identifier: GPL-2.0-only
/*
 * frame-fault-preload.c: loaded into the compositor (LD_PRELOAD) by run-frame-watch.sh; faults of a screen, asked for by
 * files in $XDG_RUNTIME_DIR:
 *   refuse    every frame is refused while the file is there
 *   flicker   every second frame is refused while the file is there
 *   lost      the next frame is taken, but the signal that it is shown never comes (once; removes the file)
 *   unmapped  the next surface with a picture is not mapped (once; removes the file)
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <wlr/interfaces/wlr_output.h>
#include <wlr/types/wlr_compositor.h>

static bool
asked(const char *name, bool once)
{
	char path[256];
	snprintf(path, sizeof(path), "%s/%s", getenv("XDG_RUNTIME_DIR"), name);
	return once ? !unlink(path) : !access(path, F_OK);
}

static bool
taken_without_signal(struct wlr_output *output, const struct wlr_output_state *state)
{
	(void)output;
	(void)state;
	return true;
}

bool
wlr_output_commit_state(struct wlr_output *output, const struct wlr_output_state *state)
{
	bool (*real)(struct wlr_output *, const struct wlr_output_state *) =
		(bool (*)(struct wlr_output *, const struct wlr_output_state *))dlsym(RTLD_NEXT, "wlr_output_commit_state");
	static unsigned int frames;
	if (asked("refuse", false) || (asked("flicker", false) && (state->committed & WLR_OUTPUT_STATE_BUFFER) && frames++ % 2)) {
		return false;
	}
	if ((state->committed & WLR_OUTPUT_STATE_BUFFER) && asked("lost", true)) {
		const struct wlr_output_impl *impl = output->impl;
		struct wlr_output_impl mute = *impl;
		mute.commit = taken_without_signal;
		output->impl = &mute;
		bool ok = real(output, state);
		output->impl = impl;
		return ok;
	}
	return real(output, state);
}

void
wlr_surface_map(struct wlr_surface *surface)
{
	void (*real)(struct wlr_surface *) = (void (*)(struct wlr_surface *))dlsym(RTLD_NEXT, "wlr_surface_map");
	if (!surface->mapped && asked("unmapped", true)) {
		return;
	}
	real(surface);
}
