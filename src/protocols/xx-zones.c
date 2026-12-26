/* SPDX-License-Identifier: GPL-2.0-only */

#include <assert.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/box.h>
#include <wlr/util/log.h>
#include "common/macros.h"
#include "protocols/xx-zones.h"
#include "protocols/wex-window.h"
#include "xx-zones-v1-protocol.h"
#include "labwc.h"
#include "view.h"
#include "ssd.h"
#include "common/mem.h"

static const struct xx_zone_manager_v1_interface zone_manager_impl;
static const struct xx_zone_v1_interface zone_impl;
static const struct xx_zone_item_v1_interface zone_item_impl;

static void zone_resource_destroy(struct wl_resource *resource);
static void zone_item_resource_destroy(struct wl_resource *resource);

/*
 * A handle gives any client that knows it the zone (get_zone_from_handle),
 * including the desktop-wide zones of privileged clients, so it must not be
 * guessable. Without random bytes the zone gets no handle: it is still usable
 * but cannot be looked up.
 */
static char *
generate_zone_token(void)
{
	char token[37];
	uint8_t rand_bytes[16];
	size_t len = 0;
	while (len < sizeof(rand_bytes)) {
		ssize_t ret = getrandom(rand_bytes + len,
			sizeof(rand_bytes) - len, 0);
		if (ret < 0) {
			if (errno == EINTR) {
				continue;
			}
			wlr_log_errno(WLR_ERROR, "getrandom() failed, zone has no handle");
			return NULL;
		}
		len += ret;
	}
	snprintf(token, sizeof(token),
		"%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
		rand_bytes[0], rand_bytes[1], rand_bytes[2], rand_bytes[3],
		rand_bytes[4], rand_bytes[5], rand_bytes[6], rand_bytes[7],
		rand_bytes[8], rand_bytes[9], rand_bytes[10], rand_bytes[11],
		rand_bytes[12], rand_bytes[13], rand_bytes[14], rand_bytes[15]);
	return xstrdup(token);
}

static size_t
zone_count(struct lab_zone_manager *manager)
{
	size_t n = 0;
	struct lab_zone *z;
	wl_list_for_each(z, &manager->zones, link) {
		n++;
	}
	return n;
}

/* A zone made for an output that was unplugged is freed as soon as no client resource and no zone item uses it (BINT-35;
 * before, one per plug/unplug cycle stayed until shutdown). A zone that never lost its output is kept, so its handle stays
 * valid for the clients that stored it. A handle of a freed zone no longer resolves: get_zone_from_handle looks it up in
 * manager->zones. */
static void
zone_free_if_unused(struct lab_zone *zone)
{
	struct lab_zone_manager *manager = zone->manager;
	struct lab_zone_item *item;

	if (!zone->rehomed || !wl_list_empty(&zone->resources)) {
		return;
	}
	wl_list_for_each(item, &manager->items, link) {
		if (item->zone == zone) {
			return;
		}
	}
	wl_list_remove(&zone->output_destroy.link);
	wl_list_remove(&zone->link);
	free(zone->handle);
	free(zone);
	wlr_log(WLR_INFO, "zone freed, %zu zones left", zone_count(manager));
}

/* The output went away (an unplug). Before this the zone kept a pointer to the freed output, and the next set_position of
 * one of its items crashed (BINT-33). The zone moves to the first remaining output (BINT-35), as Windows moves windows to a
 * remaining monitor: a desktop-wide zone anchored at the unplugged output would otherwise place nothing any more. The
 * clients get the new size. With no output left the zone has none, and every user checks for that. */
static void
handle_zone_output_destroy(struct wl_listener *listener, void *data)
{
	struct lab_zone *zone = wl_container_of(listener, zone, output_destroy);
	struct wlr_output *dying = data;
	struct output *output, *next = NULL;

	wl_list_remove(&zone->output_destroy.link);
	wl_list_init(&zone->output_destroy.link);
	zone->output = NULL;
	zone->rehomed = true;
	wl_list_for_each(output, &zone->manager->server->outputs, link) {
		if (output->wlr_output != dying && output_is_usable(output)) {
			next = output;
			break;
		}
	}
	if (!next) {
		zone_free_if_unused(zone);
		return;
	}
	zone->output = next;
	wl_signal_add(&next->wlr_output->events.destroy, &zone->output_destroy);
	lab_zone_update_output(zone);
	zone_free_if_unused(zone);
}

struct lab_zone *
lab_zone_get_or_create(struct lab_zone_manager *manager, struct output *output,
		bool desktop_wide)
{
	assert(manager);
	assert(output);

	struct lab_zone *zone, *rehomed = NULL;
	wl_list_for_each(zone, &manager->zones, link) {
		if (zone->output == output && zone->desktop_wide == desktop_wide) {
			if (!zone->rehomed) {
				return zone;
			}
			if (!rehomed) {
				rehomed = zone;
			}
		}
	}
	/* Only a zone re-homed to this output matches (BINT-35): it becomes the output's own zone, kept like any other, so the
	 * handle it already gave out stays valid. */
	if (rehomed) {
		rehomed->rehomed = false;
		return rehomed;
	}

	zone = znew(*zone);
	zone->manager = manager;
	zone->output = output;
	zone->output_destroy.notify = handle_zone_output_destroy;
	wl_signal_add(&output->wlr_output->events.destroy, &zone->output_destroy);
	zone->desktop_wide = desktop_wide;
	zone->handle = generate_zone_token();
	wl_list_init(&zone->resources);
	wl_list_insert(manager->zones.prev, &zone->link);
	wlr_log(WLR_INFO, "zone created, %zu zones", zone_count(manager));

	return zone;
}

static void
handle_zone_manager_destroy(struct wl_client *client, struct wl_resource *resource)
{
	wl_resource_destroy(resource);
}

static void
handle_zone_destroy(struct wl_client *client, struct wl_resource *resource)
{
	wl_resource_destroy(resource);
}

static void
handle_zone_item_destroy(struct wl_client *client, struct wl_resource *resource)
{
	wl_resource_destroy(resource);
}

static void
send_zone_initial_events(struct lab_zone *zone, struct wl_resource *resource)
{
	struct output *output = zone->output;
	struct wlr_box box = { 0 };
	if (!zone->desktop_wide && output && output->wlr_output) {
		wlr_output_effective_resolution(output->wlr_output, &box.width, &box.height);
	}
	xx_zone_v1_send_size(resource, box.width, box.height);
	xx_zone_v1_send_handle(resource, zone->handle ? zone->handle : "");
	xx_zone_v1_send_done(resource);
}

static void
handle_zone_manager_get_zone(struct wl_client *client,
		struct wl_resource *resource, uint32_t id,
		struct wl_resource *output_resource)
{
	struct lab_zone_manager *manager = wl_resource_get_user_data(resource);
	struct output *output = NULL;

	if (output_resource) {
		struct wlr_output *wlr_output = wlr_output_from_resource(output_resource);
		if (wlr_output) {
			output = output_from_wlr_output(manager->server, wlr_output);
		}
	}
	if (!output) {
		output = output_nearest_to_cursor(manager->server);
	}
	if (!output && !wl_list_empty(&manager->server->outputs)) {
		output = wl_container_of(manager->server->outputs.next, output, link);
	}

	uint32_t version = wl_resource_get_version(resource);

	if (!output) {
		struct wl_resource *res = wl_resource_create(client,
			&xx_zone_v1_interface, version, id);
		if (!res) {
			wl_client_post_no_memory(client);
			return;
		}
		wl_resource_set_implementation(res, &zone_impl, NULL, zone_resource_destroy);
		xx_zone_v1_send_size(res, -1, -1);
		xx_zone_v1_send_handle(res, "");
		xx_zone_v1_send_done(res);
		return;
	}

	/* Wine's shared desktop coordinates span outputs. The standard protocol's
	 * infinite zone keeps the preferred output as its stable origin; public
	 * native clients retain the existing per-output policy. */
	struct lab_zone *zone = lab_zone_get_or_create(manager, output,
		wex_client_is_privileged(client, manager->server));
	struct lab_zone_resource *zr = znew(*zr);
	zr->zone = zone;
	zr->resource = wl_resource_create(client,
		&xx_zone_v1_interface, version, id);
	if (!zr->resource) {
		free(zr);
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(zr->resource, &zone_impl, zr, zone_resource_destroy);
	wl_list_insert(zone->resources.prev, &zr->link);

	send_zone_initial_events(zone, zr->resource);
}

static void
handle_zone_manager_get_zone_from_handle(struct wl_client *client,
		struct wl_resource *resource, uint32_t id,
		const char *handle)
{
	struct lab_zone_manager *manager = wl_resource_get_user_data(resource);
	struct lab_zone *zone = NULL;

	if (handle && *handle) {
		struct lab_zone *z;
		wl_list_for_each(z, &manager->zones, link) {
			if (z->handle && !strcmp(z->handle, handle)) {
				zone = z;
				break;
			}
		}
	}

	uint32_t version = wl_resource_get_version(resource);

	if (!zone) {
		struct wl_resource *res = wl_resource_create(client,
			&xx_zone_v1_interface, version, id);
		if (!res) {
			wl_client_post_no_memory(client);
			return;
		}
		wl_resource_set_implementation(res, &zone_impl, NULL, zone_resource_destroy);
		xx_zone_v1_send_size(res, -1, -1);
		xx_zone_v1_send_handle(res, "");
		xx_zone_v1_send_done(res);
		return;
	}

	struct lab_zone_resource *zr = znew(*zr);
	zr->zone = zone;
	zr->resource = wl_resource_create(client,
		&xx_zone_v1_interface, version, id);
	if (!zr->resource) {
		free(zr);
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(zr->resource, &zone_impl, zr, zone_resource_destroy);
	wl_list_insert(zone->resources.prev, &zr->link);

	send_zone_initial_events(zone, zr->resource);
}

static bool
being_resized(struct view *view)
{
	/* also while the client has acknowledged the last size, but still shows an older one */
	return view->resize_ending || view_just_resized(view, view->resized_edges) || (view->server->grabbed_view == view
		&& view->server->input_mode == LAB_INPUT_STATE_RESIZE);
}

static void
remember_told(struct lab_zone_item *item, int x, int y)
{
	unsigned int i = item->told_count++ % ARRAY_SIZE(item->told);
	item->told[i].x = x;
	item->told[i].y = y;
}

static bool
was_told(struct lab_zone_item *item, int x, int y)
{
	for (unsigned int i = 0; i < MIN(item->told_count, ARRAY_SIZE(item->told)); i++) {
		if (item->told[i].x == x && item->told[i].y == y) {
			return true;
		}
	}
	return false;
}

void
lab_zone_item_before_resize(struct view *view)
{
	struct lab_zone_item *item = view->zone_item;
	if (item) {
		item->told_count = 0;
		remember_told(item, item->x, item->y);
	}
}

void
lab_zone_item_after_drag(struct view *view)
{
	struct lab_zone_item *item = view->zone_item;
	if (!item || !item->refused || view->server->grabbed_view == view || view->resize_ending) {
		return;
	}
	item->refused = false;
	lab_zone_item_notify_moved(item);
}

void
lab_zone_item_on_view_destroy(struct lab_zone_item *item)
{
	if (!item) {
		return;
	}
	if (item->resource) {
		xx_zone_item_v1_send_closed(item->resource);
	}
	item->view = NULL;
}

static void
handle_zone_manager_get_zone_item(struct wl_client *client,
		struct wl_resource *resource, uint32_t id,
		struct wl_resource *toplevel_resource)
{
	struct lab_zone_manager *manager = wl_resource_get_user_data(resource);
	struct wlr_xdg_toplevel *toplevel =
		wlr_xdg_toplevel_from_resource(toplevel_resource);
	if (!toplevel || !toplevel->base) {
		return;
	}

	struct view *view = toplevel->base->data;
	if (!view) {
		view = lookup_view_by_xdg_toplevel_public(manager->server, toplevel);
	}
	if (!view) {
		return;
	}

	uint32_t version = wl_resource_get_version(resource);
	struct lab_zone_item *item = znew(*item);
	item->manager = manager;
	item->view = view;

	item->resource = wl_resource_create(client,
		&xx_zone_item_v1_interface, version, id);
	if (!item->resource) {
		free(item);
		wl_client_post_no_memory(client);
		return;
	}
	view->zone_item = item;
	wl_resource_set_implementation(item->resource, &zone_item_impl, item, zone_item_resource_destroy);
	wl_list_insert(manager->items.prev, &item->link);
}

static const struct xx_zone_manager_v1_interface zone_manager_impl = {
	.destroy = handle_zone_manager_destroy,
	.get_zone_item = handle_zone_manager_get_zone_item,
	.get_zone = handle_zone_manager_get_zone,
	.get_zone_from_handle = handle_zone_manager_get_zone_from_handle,
};

static void
zone_resource_destroy(struct wl_resource *resource)
{
	struct lab_zone_resource *zr = wl_resource_get_user_data(resource);
	if (zr) {
		struct lab_zone *zone = zr->zone;
		wl_list_remove(&zr->link);
		free(zr);
		zone_free_if_unused(zone);
	}
}

static void
handle_zone_add_item(struct wl_client *client,
		struct wl_resource *resource,
		struct wl_resource *item_resource)
{
	struct lab_zone_resource *zr = wl_resource_get_user_data(resource);
	struct lab_zone_item *item = wl_resource_get_user_data(item_resource);
	if (!zr || !item || !item->view) {
		return;
	}

	struct lab_zone *zone = zr->zone;
	struct lab_zone *old_zone = item->zone;
	if (item->zone && item->zone != zone) {
		/* Emit item_left on previous zone resources for this client */
		struct lab_zone_resource *prev_zr;
		wl_list_for_each(prev_zr, &item->zone->resources, link) {
			if (wl_resource_get_client(prev_zr->resource) == client) {
				xx_zone_v1_send_item_left(prev_zr->resource, item_resource);
			}
		}
	}

	item->zone = zone;
	if (old_zone && old_zone != zone) {
		zone_free_if_unused(old_zone);
	}
	xx_zone_v1_send_item_entered(resource, item_resource);

	struct border margin = ssd_get_margin(item->view->ssd);
	xx_zone_item_v1_send_frame_extents(item->resource,
		margin.top, margin.bottom, margin.left, margin.right);

	if (item->has_pos) {
		xx_zone_item_v1_send_position(item->resource, item->x, item->y);
	} else if (item->has_pending_pos) {
		xx_zone_item_v1_send_position(item->resource, item->pending_x, item->pending_y);
	} else if (item->view->mapped && zone->output) {
		struct wlr_box out_box = { 0 };
		wlr_output_layout_get_box(item->manager->server->output_layout,
			zone->output->wlr_output, &out_box);
		int fx = item->view->current.x - margin.left - out_box.x;
		int fy = item->view->current.y - margin.top - out_box.y;
		item->x = fx;
		item->y = fy;
		item->has_pos = true;
		xx_zone_item_v1_send_position(item->resource, fx, fy);
	} else {
		item->x = 0;
		item->y = 0;
		item->has_pos = true;
		xx_zone_item_v1_send_position(item->resource, 0, 0);
	}
}

static void
handle_zone_remove_item(struct wl_client *client,
		struct wl_resource *resource,
		struct wl_resource *item_resource)
{
	struct lab_zone_item *item = wl_resource_get_user_data(item_resource);
	if (!item) {
		return;
	}

	xx_zone_v1_send_item_left(resource, item_resource);
	struct lab_zone *old_zone = item->zone;
	item->zone = NULL;
	if (old_zone) {
		zone_free_if_unused(old_zone);
	}
}

static const struct xx_zone_v1_interface zone_impl = {
	.destroy = handle_zone_destroy,
	.add_item = handle_zone_add_item,
	.remove_item = handle_zone_remove_item,
};

/*
 * The output for a place in a zone: the one nearest to the middle of the window
 * there, or to its corner while its size is not known. A desktop-wide zone has
 * a home output, which says nothing about where the window is.
 */
static struct output *
output_for_place(struct lab_zone_item *item, int x, int y)
{
	struct wlr_box *size = &item->view->pending;
	bool sized = !wlr_box_empty(size);
	if (!item->zone->desktop_wide) {
		return item->zone->output;
	}
	return output_nearest_to(item->manager->server,
		x + (sized ? size->width / 2 : 0),
		y + (sized ? size->height / 2 : 0));
}

static void
handle_zone_item_set_position(struct wl_client *client,
		struct wl_resource *resource,
		int32_t x, int32_t y)
{
	struct lab_zone_item *item = wl_resource_get_user_data(resource);
	if (!item || !item->view || !item->zone || !item->zone->output) {
		xx_zone_item_v1_send_position_failed(resource);
		return;
	}

	struct output *output = item->zone->output;
	struct wlr_box out_box = { 0 };
	wlr_output_layout_get_box(item->manager->server->output_layout,
		output->wlr_output, &out_box);

	int w = item->view->current.width > 0 ? item->view->current.width : item->view->pending.width;
	int h = item->view->current.height > 0 ? item->view->current.height : item->view->pending.height;
	/* A window that was not shown yet has no size: whether it can be seen at this place is asked when it is shown. */
	bool unsized = !item->view->mapped && (w <= 0 || h <= 0);
	if (w <= 0) {
		w = 100;
	}
	if (h <= 0) {
		h = 100;
	}

	struct wlr_box target = {out_box.x + x, out_box.y + y, w, h};
	/* Infinite private zones still reject placement off the entire desktop. */
	bool visible = item->zone->desktop_wide
		? wlr_output_layout_intersects(item->manager->server->output_layout,
			NULL, &target)
		: x + w > 0 && x < out_box.width && y + h > 0 && y < out_box.height;
	if (!visible && !unsized) {
		xx_zone_item_v1_send_position_failed(resource);
		return;
	}

	/* The frame of a client that draws its own one is dragged here (handle_request_move, handle_request_resize), and
	 * Wine follows. At a fractional scale its rounding makes requests of its own from the place before the last one; taken
	 * in the middle of the drag, they put the window back there. */
	struct view *view = item->view;
	/* A place of an earlier step may also arrive just after the last size. It is not a wish for that place either. */
	bool sent_back = view->mapped && was_told(item, x, y) &&
		(being_resized(view) || (view_resize_ended_lately(view) && (x != item->x || y != item->y)));
	if (view->mapped && view->wex_window && view->wex_window->scene &&
			!wex_scene_server_decorated(view->wex_window->scene) &&
			(view->server->grabbed_view == view || view->resize_ending || sent_back)) {
		item->refused = true;
		xx_zone_item_v1_send_position_failed(resource);
		if (!being_resized(view)) {
			lab_zone_item_after_drag(view);   /* nothing else will tell the place it has */
		}
		return;
	}
	/* A program that is behind the mouse sends the places of the steps before back. They are answered in turn, as Wine
	 * counts on (item_position), and move nothing: the place of the newest step comes with its size. */
	if (sent_back) {
		xx_zone_item_v1_send_position(resource, x, y);
		return;
	}

	item->has_pending_pos = true;
	item->pending_x = x;
	item->pending_y = y;
	item->view->zone_positioned = true;

	/*
	 * A maximized window has its output's place, and only goes to another
	 * output: the one the point is on. Its size is that of the old one.
	 */
	if (item->view->mapped && item->view->maximized == VIEW_AXIS_BOTH
			&& !item->view->fullscreen && item->zone->desktop_wide
			&& !(item->view->wex_window && item->view->wex_window->scene
				&& wex_scene_server_decorated(item->view->wex_window->scene))) {
		struct output *goal = output_nearest_to(item->manager->server,
			out_box.x + x, out_box.y + y);
		item->has_pending_pos = false;
		if (output_is_usable(goal) && goal != item->view->output) {
			view_move_to_output(item->view, goal);
		}
		xx_zone_item_v1_send_position(resource, x, y);
		return;
	}

	if (item->view->mapped) {
		/* Shown maximized first and restored now, its size comes with its next picture. */
		item->placed_unsized = wlr_box_empty(&item->view->pending);
		struct border margin = ssd_get_margin(item->view->ssd);
		int target_x = out_box.x + x + margin.left;
		int target_y = out_box.y + y + margin.top;

		view_set_output(item->view, output_for_place(item, target_x, target_y));
		view_move(item->view, target_x, target_y);

		item->x = x;
		item->y = y;
		item->has_pos = true;
		item->has_pending_pos = false;

		xx_zone_item_v1_send_position(resource, x, y);
	}
}

static const struct xx_zone_item_v1_interface zone_item_impl = {
	.destroy = handle_zone_item_destroy,
	.set_position = handle_zone_item_set_position,
};

static void
zone_item_resource_destroy(struct wl_resource *resource)
{
	struct lab_zone_item *item = wl_resource_get_user_data(resource);
	if (item) {
		if (item->view) {
			item->view->zone_item = NULL;
		}
		struct lab_zone *zone = item->zone;
		wl_list_remove(&item->link);
		free(item);
		if (zone) {
			zone_free_if_unused(zone);
		}
	}
}

/* The output of a window that is maximized before it is shown is the one it was placed on. */
void
lab_zone_item_choose_output(struct lab_zone_item *item)
{
	if (!item || !item->view || !item->has_pending_pos || !item->zone || !item->zone->output) {
		return;
	}

	struct wlr_box out_box = { 0 };
	wlr_output_layout_get_box(item->manager->server->output_layout,
		item->zone->output->wlr_output, &out_box);
	struct output *output = output_for_place(item,
		out_box.x + item->pending_x, out_box.y + item->pending_y);
	if (output_is_usable(output)) {
		view_set_output(item->view, output);
	}
	item->has_pending_pos = false;
}

void
lab_zone_item_notify_moved(struct lab_zone_item *item)
{
	if (!item || !item->view || !item->zone || !item->zone->output || !item->resource) {
		return;
	}

	struct wlr_box out_box = { 0 };
	wlr_output_layout_get_box(item->manager->server->output_layout,
		item->zone->output->wlr_output, &out_box);

	struct border margin = ssd_get_margin(item->view->ssd);
	int fx = item->view->current.x - margin.left - out_box.x;
	int fy = item->view->current.y - margin.top - out_box.y;

	item->x = fx;
	item->y = fy;
	item->has_pos = true;
	if (being_resized(item->view)) {
		remember_told(item, fx, fy);
	}

	xx_zone_item_v1_send_position(item->resource, fx, fy);
}

/* A zone left with no output (the last one was unplugged) goes to an output that appears, so the items of its clients can be
 * placed again (BINT-35 follow-up). Called when an output's layout is arranged; zones that have an output are not touched. */
void
lab_zone_adopt_orphans(struct lab_zone_manager *manager, struct output *output)
{
	struct lab_zone *zone;

	if (!manager || !output_is_usable(output)) {
		return;
	}
	wl_list_for_each(zone, &manager->zones, link) {
		if (zone->output) {
			continue;
		}
		zone->output = output;
		wl_signal_add(&output->wlr_output->events.destroy, &zone->output_destroy);
		lab_zone_update_output(zone);
		wlr_log(WLR_INFO, "zone without an output moved to %s", output->wlr_output->name);
	}
}

void
lab_zone_update_output(struct lab_zone *zone)
{
	if (!zone || !zone->output || !zone->output->wlr_output) {
		return;
	}
	struct wlr_box box = { 0 };
	if (!zone->desktop_wide) {
		wlr_output_effective_resolution(zone->output->wlr_output, &box.width, &box.height);
	}

	struct lab_zone_resource *zr;
	wl_list_for_each(zr, &zone->resources, link) {
		xx_zone_v1_send_size(zr->resource, box.width, box.height);
	}
}

static void
handle_zone_manager_bind(struct wl_client *client, void *data,
		uint32_t version, uint32_t id)
{
	struct lab_zone_manager *manager = data;
	struct wl_resource *resource = wl_resource_create(client,
		&xx_zone_manager_v1_interface, version, id);
	if (!resource) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(resource, &zone_manager_impl, manager, NULL);
}

static void
handle_display_destroy(struct wl_listener *listener, void *data)
{
	struct lab_zone_manager *manager =
		wl_container_of(listener, manager, display_destroy);
	lab_zone_manager_finish(manager->server);
}

void
lab_zone_manager_init(struct server *server)
{
	struct lab_zone_manager *manager = znew(*manager);
	manager->server = server;
	wl_list_init(&manager->zones);
	wl_list_init(&manager->items);

	manager->global = wl_global_create(server->wl_display,
		&xx_zone_manager_v1_interface, 1, manager, handle_zone_manager_bind);
	if (!manager->global) {
		wlr_log(WLR_ERROR, "failed to create xx_zone_manager_v1 global");
		free(manager);
		return;
	}

	manager->display_destroy.notify = handle_display_destroy;
	wl_display_add_destroy_listener(server->wl_display, &manager->display_destroy);

	server->zone_manager = manager;
}

void
lab_zone_manager_finish(struct server *server)
{
	struct lab_zone_manager *manager = server->zone_manager;
	if (!manager) {
		return;
	}

	struct lab_zone *zone, *zone_tmp;
	wl_list_for_each_safe(zone, zone_tmp, &manager->zones, link) {
		struct lab_zone_resource *zr, *zr_tmp;
		wl_list_for_each_safe(zr, zr_tmp, &zone->resources, link) {
			wl_resource_set_user_data(zr->resource, NULL);
			wl_list_remove(&zr->link);
			free(zr);
		}
		wl_list_remove(&zone->link);
		wl_list_remove(&zone->output_destroy.link);
		free(zone->handle);
		free(zone);
	}

	struct lab_zone_item *item, *item_tmp;
	wl_list_for_each_safe(item, item_tmp, &manager->items, link) {
		if (item->view) {
			item->view->zone_item = NULL;
		}
		if (item->resource) {
			wl_resource_set_user_data(item->resource, NULL);
		}
		wl_list_remove(&item->link);
		free(item);
	}

	wl_global_destroy(manager->global);
	wl_list_remove(&manager->display_destroy.link);
	free(manager);
	server->zone_manager = NULL;
}
