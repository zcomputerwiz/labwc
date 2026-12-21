/* SPDX-License-Identifier: GPL-2.0-or-later */

/*
 * BINT-35: a foreign client that keeps one xx_zone_v1 for every wl_output that exists, as a shell would: it calls get_zone
 * for each output it sees (including an output plugged later) and destroys the zone when the output goes away. Run against a
 * compositor whose outputs come and go (WEX_LAB_OUTPUT_HOTPLUG, SIGUSR2), it gives the compositor one zone per output and
 * cycle; the compositor must not keep the zone of an unplugged output after the client let it go.
 *
 * usage: zone-cycles-client QUITFILE
 * Prints "zone-cycles: outputs N zones N" after every change, and exits when QUITFILE exists.
 */

#define _GNU_SOURCE
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wayland-client.h>

#include "xx-zones-v1-client-protocol.h"

#pragma GCC diagnostic ignored "-Wunused-parameter"

#define MAX_OUTPUTS 32

struct out {
	uint32_t name;
	struct wl_output *output;
	struct xx_zone_v1 *zone;
};

static struct wl_display *display;
static struct xx_zone_manager_v1 *manager;
static struct out outs[MAX_OUTPUTS];

static void
report(const char *why)
{
	int n = 0, z = 0;
	for (int i = 0; i < MAX_OUTPUTS; i++) {
		if (outs[i].output) {
			n++;
		}
		if (outs[i].zone) {
			z++;
		}
	}
	printf("zone-cycles: %s: outputs %d zones %d\n", why, n, z);
	fflush(stdout);
}

static void
zone_size(void *data, struct xx_zone_v1 *zone, int32_t w, int32_t h)
{
}

static void
zone_handle(void *data, struct xx_zone_v1 *zone, const char *handle)
{
}

static void
zone_done(void *data, struct xx_zone_v1 *zone)
{
}

static void
zone_item_entered(void *data, struct xx_zone_v1 *zone, struct xx_zone_item_v1 *item)
{
}

static void
zone_item_left(void *data, struct xx_zone_v1 *zone, struct xx_zone_item_v1 *item)
{
}

static void
zone_item_blocked(void *data, struct xx_zone_v1 *zone, struct xx_zone_item_v1 *item)
{
}

static const struct xx_zone_v1_listener zone_listener = {
	.size = zone_size,
	.handle = zone_handle,
	.done = zone_done,
	.item_entered = zone_item_entered,
	.item_left = zone_item_left,
	.item_blocked = zone_item_blocked,
};

static void
registry_global(void *data, struct wl_registry *registry, uint32_t name, const char *interface, uint32_t version)
{
	if (!strcmp(interface, xx_zone_manager_v1_interface.name)) {
		manager = wl_registry_bind(registry, name, &xx_zone_manager_v1_interface, 1);
	} else if (!strcmp(interface, wl_output_interface.name)) {
		for (int i = 0; i < MAX_OUTPUTS; i++) {
			if (outs[i].output) {
				continue;
			}
			outs[i].name = name;
			outs[i].output = wl_registry_bind(registry, name, &wl_output_interface, version < 2 ? version : 2);
			if (manager) {
				outs[i].zone = xx_zone_manager_v1_get_zone(manager, outs[i].output);
				xx_zone_v1_add_listener(outs[i].zone, &zone_listener, NULL);
			}
			report("output added");
			return;
		}
	}
}

static void
registry_global_remove(void *data, struct wl_registry *registry, uint32_t name)
{
	for (int i = 0; i < MAX_OUTPUTS; i++) {
		if (outs[i].output && outs[i].name == name) {
			if (outs[i].zone) {
				xx_zone_v1_destroy(outs[i].zone);
			}
			wl_output_destroy(outs[i].output);
			memset(&outs[i], 0, sizeof(outs[i]));
			report("output removed");
			return;
		}
	}
}

static const struct wl_registry_listener registry_listener = {
	.global = registry_global,
	.global_remove = registry_global_remove,
};

int
main(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: %s QUITFILE\n", argv[0]);
		return 2;
	}
	display = wl_display_connect(NULL);
	if (!display) {
		fprintf(stderr, "cannot connect to the Wayland display\n");
		return 1;
	}
	struct wl_registry *registry = wl_display_get_registry(display);
	wl_registry_add_listener(registry, &registry_listener, NULL);
	wl_display_roundtrip(display);
	/* an output that arrived before the manager was bound has no zone yet */
	if (!manager) {
		fprintf(stderr, "the compositor does not offer xx_zone_manager_v1\n");
		return 1;
	}
	for (int i = 0; i < MAX_OUTPUTS; i++) {
		if (outs[i].output && !outs[i].zone) {
			outs[i].zone = xx_zone_manager_v1_get_zone(manager, outs[i].output);
			xx_zone_v1_add_listener(outs[i].zone, &zone_listener, NULL);
		}
	}
	wl_display_roundtrip(display);
	report("ready");

	while (access(argv[1], F_OK) != 0) {
		struct pollfd pfd = { .fd = wl_display_get_fd(display), .events = POLLIN };
		wl_display_flush(display);
		if (wl_display_prepare_read(display) != 0) {
			wl_display_dispatch_pending(display);
			continue;
		}
		if (poll(&pfd, 1, 500) > 0) {
			wl_display_read_events(display);
		} else {
			wl_display_cancel_read(display);
		}
		wl_display_dispatch_pending(display);
	}
	report("quit");
	return 0;
}
