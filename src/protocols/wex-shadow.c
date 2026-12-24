/* SPDX-License-Identifier: GPL-2.0-only */

/*
 * The shadows of Windows 11 frames, as WineExplorer's X11 compositor draws them (src/dlls/wexhost/compose.c; the numbers
 * are the same and must stay so: scripts/wexbuild-root/dwm-frame-check.py there checks both). Windows has one picture for
 * windows of any size: fixed corners, and sides that are stretched between them. It is three blurred boxes, moved down,
 * which were fitted to measurements. Each kind is computed once, as eight small buffers.
 */
#include <math.h>
#include <stdlib.h>
#include "buffer.h"
#include "protocols/wex-surface.h"
#include "wex-scene.h"
#include "wex-shadow.h"

#define MAX_REACH 88
#define BOX_W 386
#define BOX_H 233
#define BOX_IN 12   /* the corner's part of a side */
#define MARGIN 8    /* around each picture */

enum { LEFT, TOP, RIGHT, BOTTOM };

static const struct shape {
	int radius;                  /* of the frame's corners */
	int reach[4];
	unsigned char first[4];      /* without boxes: the alpha beside the edge, which falls off cubically */
	const unsigned char *side[4];   /* or all of them, outwards */
	struct { double alpha, blur_x, blur_y, down, grow_x, grow_y; } box[3];
} shapes[WEX_SHADOW_KINDS] = {
	{ 8, { 48, 40, 48, MAX_REACH }, .box = {{ 0.212, 13.2, 13.8, 8.0, 3.1, 4.4 },
		{ 0.089, 15.1, 15.0, 81.4, 10.5, -33.5 }, { 0.081, 59.2, 16.0, 17.7, -64.4, 12.2 }} },
	{ 8, { 48, 40, 48, MAX_REACH }, .box = {{ 0.155, 7.2, 8.6, 3.6, -0.5, -0.3 },
		{ 0.049, 11.2, 14.0, 85.8, 12.5, -33.6 }, { 0.085, 27.4, 12.0, 20.1, -9.4, 10.5 }} },
	{ 8, { 48, 40, 48, MAX_REACH }, .box = {{ 0.473, 12.8, 14.4, 7.1, 3.8, 4.3 },
		{ 0.195, 16.2, 15.0, 80.6, 9.3, -32.7 }, { 0.201, 53.9, 14.2, 15.0, -64.7, 10.3 }} },
	{ 8, { 48, 40, 48, MAX_REACH }, .box = {{ 0.368, 6.7, 8.0, 3.0, -0.2, -0.1 },
		{ 0.101, 11.0, 14.6, 84.3, 12.4, -33.2 }, { 0.179, 28.0, 12.3, 20.2, -12.3, 9.6 }} },
	{ 4, { 16, 1, 16, 26 }, .first = { 8, 2, 8, 26 } },
#define SQUARE_SIDES .side = { \
	(const unsigned char[]){ 42, 34, 28, 23, 19, 16, 15, 13, 11, 9, 7, 5, 4, 3, 2, 1, 1 }, \
	(const unsigned char[]){ 39, 32, 26, 20, 16, 14, 13, 11, 9, 7, 5, 4, 3, 2, 1, 1 }, \
	(const unsigned char[]){ 56, 48, 42, 36, 31, 28, 25, 22, 20, 17, 15, 13, 11, 9, 7, 5, 4, 3, 2, 1, 1 }, \
	(const unsigned char[]){ 60, 52, 46, 40, 36, 32, 28, 25, 22, 20, 17, 15, 13, 11, 9, 7, 5, 4, 3, 2, 1, 1 } }
	{ 0, { 17, 16, 21, 22 }, .first = { 42, 39, 56, 60 }, SQUARE_SIDES },
	{ 0, { 18, 19, 17, 16 }, .first = { 30, 28, 50, 54 } },
	{ 6, { 17, 16, 21, 22 }, .first = { 42, 39, 56, 60 }, SQUARE_SIDES },
	{ 6, { 18, 19, 17, 16 }, .first = { 30, 28, 50, 54 } },
	{ 5, { 0, 0, 5, 5 }, .first = { 0, 0, 113, 113 } },   /* class_part */
#undef SQUARE_SIDES
};

/* corners: left top, right top, left bottom, right bottom; then the sides */
static struct lab_data_buffer *pictures[WEX_SHADOW_KINDS][8];

/* the part of the coverage of a blurred edge pair at pixel centre x of a box from 0 to size */
static double
blurred(double x, double size, double grow, double blur)
{
	double k = 1 / (blur * sqrt(2));
	return (erf((x + grow) * k) - erf((x - size - grow) * k)) / 2;
}

static double
fall(const struct shape *shape, int side, double d)
{
	int reach = shape->reach[side], i = d;
	double left = 1 - d / reach;

	if (d < 0) {
		return shape->first[side] * fmax(1 + d, 0);   /* under the smooth edge of the corner */
	}
	if (d >= reach) {
		return 0;
	}
	if (!shape->side[side]) {
		return shape->first[side] * left * left * left;
	}
	double a = shape->side[side][i], b = i + 1 < reach ? shape->side[side][i + 1] : 0;
	return a + (b - a) * (d - i);
}

/* the shadow of a class is a box moved to the right and down, which begins as softly as it ends */
static double
class_part(int at, int size)
{
	static const unsigned char side[] = { 113, 84, 43, 14, 3 };
	int i = at < 5 ? 4 - at : at - size;
	return i < 0 ? 1 : i < 5 ? side[i] / 113.0 : 0;
}

/* the alpha, 0 to 255, at pixel x, y of a frame of BOX_W x BOX_H */
static double
alpha_at(const struct shape *shape, int x, int y)
{
	int round = shape->radius - 1;
	/* nothing where the frame within its border covers all of a pixel: glass would show it */
	int in_x = (x < BOX_W - 1 - x ? x : BOX_W - 1 - x) - 1;
	int in_y = (y < BOX_H - 1 - y ? y : BOX_H - 1 - y) - 1;
	int dx = round > in_x ? round - in_x : 0, dy = round > in_y ? round - in_y : 0;

	if (shape == &shapes[WEX_SHADOW_CLASS]) {
		return x < BOX_W && y < BOX_H ? 0 : 113 * class_part(x, BOX_W) * class_part(y, BOX_H);
	}
	if (shape->box[0].alpha != 0) {
		if (in_x >= 0 && in_y >= 0 && dx * dx + dy * dy <= round * round) {
			return 0;
		}
		double light = 1;
		for (int i = 0; i < 3; i++) {
			light *= 1 - shape->box[i].alpha *
				blurred(x + 0.5, BOX_W, shape->box[i].grow_x, shape->box[i].blur_x) *
				blurred(y + 0.5 - shape->box[i].down, BOX_H, shape->box[i].grow_y, shape->box[i].blur_y);
		}
		return 255 * (1 - light);
	}
	/* by the distance from the middle of the corner's circle, the two sides blended by the angle */
	int h = x < BOX_W / 2 ? LEFT : RIGHT, v = y < BOX_H / 2 ? TOP : BOTTOM;
	double cx = fmax(h == LEFT ? shape->radius - x - 0.5 : x + 0.5 - BOX_W + shape->radius, 0);
	double cy = fmax(v == TOP ? shape->radius - y - 0.5 : y + 0.5 - BOX_H + shape->radius, 0);
	double sq = cx * cx + cy * cy;
	double d = sqrt(sq) - shape->radius - 0.5;
	return sq > 0 ? (fall(shape, h, d) * cx * cx + fall(shape, v, d) * cy * cy) / sq : 0;
}

/* where picture i is in the frame of BOX_W x BOX_H; the sides are one pixel deep into it, as the corners cover the rest */
static struct wlr_box
piece(const struct shape *shape, int i)
{
	const int *reach = shape->reach;
	int x1 = -reach[LEFT], x2 = BOX_W + reach[RIGHT], y1 = -reach[TOP], y2 = BOX_H + reach[BOTTOM];

	if (i < 4) {
		if (i & 1) x1 = BOX_W - BOX_IN; else x2 = BOX_IN;
		if (i & 2) y1 = BOX_H - BOX_IN; else y2 = BOX_IN;
	} else {
		if (i - 4 == LEFT) x2 = 1;
		else if (i - 4 == RIGHT) x1 = BOX_W - 1;
		else { x1 = BOX_IN; x2 = BOX_W - BOX_IN; }
		if (i - 4 == TOP) y2 = 1;
		else if (i - 4 == BOTTOM) y1 = BOX_H - 1;
		else { y1 = BOX_IN; y2 = BOX_H - BOX_IN; }
	}
	return (struct wlr_box){ x1, y1, x2 - x1, y2 - y1 };
}

/* The picture of piece i, with some pixels more on each side. A piece in logical pixels can be a little larger than the
 * picture, and begin elsewhere. Also, Pixman's bilinear filter can round to just beyond the end of the source box, and beyond
 * the picture it finds nothing, which was a light line in the shadow. */
static struct lab_data_buffer *
picture(enum wex_shadow_kind kind, int i)
{
	if (pictures[kind][i]) {
		return pictures[kind][i];
	}
	const struct shape *shape = &shapes[kind];
	struct wlr_box box = piece(shape, i);
	box = (struct wlr_box){ box.x - MARGIN, box.y - MARGIN, box.width + 2 * MARGIN, box.height + 2 * MARGIN };
	struct lab_data_buffer *buffer = buffer_create_cairo(box.width, box.height, 1);

	if (!buffer) {
		return NULL;
	}
	cairo_surface_flush(buffer->surface);
	for (int y = 0; y < box.height; y++) {
		uint32_t *line = (uint32_t *)((char *)buffer->data + y * buffer->stride);
		for (int x = 0; x < box.width; x++) {
			line[x] = (uint32_t)(alpha_at(shape, box.x + x, box.y + y) + 0.5) << 24;   /* black, premultiplied */
		}
	}
	cairo_surface_mark_dirty(buffer->surface);
	return pictures[kind][i] = buffer;
}

static bool
no_input(struct wlr_scene_buffer *buffer, double *sx, double *sy)
{
	return false;
}

static void
show(struct wlr_scene_tree *parent, struct lab_data_buffer *buffer, struct wlr_fbox source, struct wlr_box to)
{
	if (!buffer || to.width <= 0 || to.height <= 0 || source.width <= 0 || source.height <= 0) {
		return;
	}
	struct wlr_scene_buffer *node = wlr_scene_buffer_create(parent, &buffer->base);
	if (!node) {
		return;
	}
	node->point_accepts_input = no_input;
	wlr_scene_buffer_set_source_box(node, &source);
	wlr_scene_buffer_set_dest_size(node, to.width, to.height);
	wlr_scene_buffer_set_filter_mode(node, WLR_SCALE_FILTER_BILINEAR);
	wlr_scene_node_set_position(&node->node, to.x, to.y);
}

void
wex_shadow_create(struct wlr_scene_tree *parent, enum wex_shadow_kind kind, const struct wex_frame_place *place)
{
	const struct shape *shape = &shapes[kind];
	const int width = place->width, height = place->height, *off = place->off;
	const double scale = place->scale;
	int in_x = round(BOX_IN / scale), in_y = in_x, one = 1, reach[4];

	/* the pictures are for pixels, whatever the scale */
	for (int i = 0; i < 4; i++) {
		reach[i] = ceil(shape->reach[i] / scale);
	}
	if (in_x > width / 2) in_x = width / 2;
	if (in_y > height / 2) in_y = height / 2;
	for (int i = 0; i < 8; i++) {
		struct wlr_box from = piece(shape, i), to;
		/* the pixel of the picture where the frame's edge is */
		int side_x = i < 4 ? (i & 1 ? RIGHT : LEFT) : i - 4, side_y = i < 4 ? (i & 2 ? BOTTOM : TOP) : i - 4;
		double left = MARGIN + shape->reach[LEFT] - reach[LEFT] * scale - off[LEFT];
		double top = MARGIN + shape->reach[TOP] - reach[TOP] * scale - off[TOP];
		double right = MARGIN + (i < 4 ? BOX_IN - in_x * scale : 1 - one * scale) + off[RIGHT];
		double bottom = MARGIN + (i < 4 ? BOX_IN - in_y * scale : 1 - one * scale) + off[BOTTOM];
		struct wlr_fbox source;

		if (i < 4) {
			to.x = i & 1 ? width - in_x : -reach[LEFT];
			to.y = i & 2 ? height - in_y : -reach[TOP];
			to.width = in_x + reach[side_x];
			to.height = in_y + reach[side_y];
		} else if (side_x == LEFT || side_x == RIGHT) {
			to = (struct wlr_box){ side_x == LEFT ? -reach[LEFT] : width - one, in_y, reach[side_x] + one, height - 2 * in_y };
		} else {
			to = (struct wlr_box){ in_x, side_y == TOP ? -reach[TOP] : height - one, width - 2 * in_x, reach[side_y] + one };
		}
		source = (struct wlr_fbox){ side_x == LEFT ? left : right, side_y == TOP ? top : bottom, to.width * scale, to.height * scale };
		/* stretched: from the middle of the first pixel to that of the last */
		if (i >= 4 && (side_x == LEFT || side_x == RIGHT)) {
			source.y = MARGIN + 0.5;
			source.height = from.height - 1;
		} else if (i >= 4) {
			source.x = MARGIN + 0.5;
			source.width = from.width - 1;
		}
		/* a scale so large that its pixels are larger than the margin */
		if (source.x < 0) source.x = 0;
		if (source.y < 0) source.y = 0;
		if (source.width > from.width + 2 * MARGIN - source.x) source.width = from.width + 2 * MARGIN - source.x;
		if (source.height > from.height + 2 * MARGIN - source.y) source.height = from.height + 2 * MARGIN - source.y;
		if (to.width > 0 && to.height > 0) {
			show(parent, picture(kind, i), source, to);
		}
	}
}

/* how much of the pixel cx, cy is within a circle of radius r whose middle is mid pixels right of and below the origin */
static double
coverage(double mid, double r, int cx, int cy)
{
	int hits = 0;

	for (int i = 0; i < 8; i++) {
		for (int j = 0; j < 8; j++) {
			double dx = mid - cx - (i + 0.5) / 8, dy = mid - cy - (j + 0.5) / 8;
			hits += dx * dx + dy * dy <= r * r;
		}
	}
	return hits / 64.0;
}

static uint32_t
premultiplied(uint32_t argb, double part)
{
	double alpha = (argb >> 24) * part;
	uint32_t color = (uint32_t)(alpha + 0.5) << 24;

	for (int shift = 0; shift < 24; shift += 8) {
		color |= (uint32_t)((argb >> shift & 0xff) * alpha / 255 + 0.5) << shift;
	}
	return color;
}

static bool
covered(const struct wex_border_content *content, const struct wex_frame_place *place, int x, int y)
{
	for (size_t i = 0; i < content->count; i++) {
		const struct wlr_box *box = &content->boxes[i];
		if (x >= wex_surface_pixels(place->scale, place->origin_x, box->x) &&
				x < wex_surface_pixels(place->scale, place->origin_x, box->x + box->width) &&
				y >= wex_surface_pixels(place->scale, place->origin_y, box->y) &&
				y < wex_surface_pixels(place->scale, place->origin_y, box->y + box->height)) {
			return true;
		}
	}
	return false;
}

void
wex_border_create(struct wlr_scene_tree *parent, uint32_t argb, const struct wex_frame_place *place, double radius,
		int corner, bool sides, const struct wex_border_content *content)
{
	const double scale = place->scale;
	const int length[2] = { place->width, place->height }, origin[2] = { place->origin_x, place->origin_y };

	if (!(argb >> 24) || radius <= 0 || corner <= 0 || length[0] < 2 * corner || length[1] < 2 * corner) {
		return;
	}
	for (int i = 0; i < (sides ? 8 : 4); i++) {
		/* in both directions: which end of the frame, or 2 for a side's length; the piece; its first pixel, counted from the
		 * frame's edge inwards, and the next one's direction */
		int end[2] = { i < 4 ? i & 1 : i < 6 ? 2 : i & 1, i < 4 ? i >> 1 : i < 6 ? i & 1 : 2 };
		int at[2], size[2], pixels[2], first[2], step[2], begin[2] = {0};

		for (int d = 0; d < 2; d++) {
			int edge = end[d] == 1 ? wex_surface_pixels(scale, origin[d], length[d]) - 1 - place->off[RIGHT + d] : place->off[LEFT + d];

			if (end[d] == 2) {
				at[d] = corner;
				size[d] = length[d] - 2 * corner;
				pixels[d] = 3;   /* stretched from the middle one */
				first[d] = step[d] = 0;
				continue;
			}
			size[d] = corner;
			if (i >= 4) {
				/* deep enough for the line */
				for (size[d] = 1; size[d] < corner; size[d]++) {
					if (end[d] ? wex_surface_pixels(scale, origin[d], length[d] - size[d]) <= edge :
							wex_surface_pixels(scale, origin[d], size[d]) > edge) {
						break;
					}
				}
			}
			at[d] = end[d] ? length[d] - size[d] : 0;
			begin[d] = wex_surface_pixels(scale, origin[d], at[d]);
			pixels[d] = wex_surface_pixels(scale, origin[d], at[d] + size[d]) - begin[d];
			step[d] = end[d] ? -1 : 1;
			first[d] = end[d] ? edge - begin[d] : begin[d] - edge;
		}
		if (size[0] <= 0 || size[1] <= 0 || pixels[0] <= 0 || pixels[1] <= 0) {
			continue;
		}
		struct lab_data_buffer *buffer = buffer_create_cairo(pixels[0], pixels[1], 1);
		if (!buffer) {
			return;
		}
		cairo_surface_flush(buffer->surface);
		for (int y = 0; y < pixels[1]; y++) {
			uint32_t *line = (uint32_t *)((char *)buffer->data + y * buffer->stride);
			for (int x = 0; x < pixels[0]; x++) {
				int cx = first[0] + x * step[0], cy = first[1] + y * step[1];
				double part;

				if (cx < 0 || cy < 0) {
					part = 0;
				} else if (i >= 4) {
					part = (end[0] == 2 ? cy : cx) == 0;
				} else if (cx < radius && cy < radius) {
					part = coverage(radius, radius, cx, cy) - coverage(radius, radius - 1, cx, cy);
				} else {
					part = !cx || !cy;
				}
				line[x] = premultiplied(argb, part);
				if (content && i < 4 && cx > 0 && cy > 0 && !covered(content, place, begin[0] + x, begin[1] + y)) {
					line[x] += premultiplied(content->argb,
						cx < radius && cy < radius ? coverage(radius, radius - 1, cx, cy) : 1);
				}
			}
		}
		cairo_surface_mark_dirty(buffer->surface);
		struct wlr_fbox source = { end[0] == 2, end[1] == 2, end[0] == 2 ? 1 : pixels[0], end[1] == 2 ? 1 : pixels[1] };
		show(parent, buffer, source, (struct wlr_box){ at[0], at[1], size[0], size[1] });
		wlr_buffer_drop(&buffer->base);   /* the node holds it */
	}
}

void
wex_shadow_finish(void)
{
	for (int kind = 0; kind < WEX_SHADOW_KINDS; kind++) {
		for (int i = 0; i < 8; i++) {
			if (pictures[kind][i]) {
				wlr_buffer_drop(&pictures[kind][i]->base);
				pictures[kind][i] = NULL;
			}
		}
	}
}
