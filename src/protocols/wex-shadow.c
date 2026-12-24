/* SPDX-License-Identifier: GPL-2.0-only */

/*
 * The shadows of Windows 11 frames, as WineExplorer's X11 compositor draws them (src/dlls/wexhost/compose.c; the numbers
 * are the same and must stay so). Windows has one picture for windows of any size: fixed corners, and sides that are
 * stretched between them. It is three blurred boxes, moved down, which were fitted to measurements. Each kind is computed
 * once, as eight small buffers.
 */
#include <math.h>
#include <stdlib.h>
#include "buffer.h"
#include "wex-scene.h"
#include "wex-shadow.h"

#define MAX_REACH 88
#define BOX_W 386
#define BOX_H 233
#define BOX_IN 12   /* the corner's part of a side */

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

/* The picture of piece i, with a pixel more on each side: Pixman's bilinear filter can round to just beyond the end of the
 * source box, and beyond the picture it finds nothing, which was a light line in the shadow. */
static struct lab_data_buffer *
picture(enum wex_shadow_kind kind, int i)
{
	if (pictures[kind][i]) {
		return pictures[kind][i];
	}
	const struct shape *shape = &shapes[kind];
	struct wlr_box box = piece(shape, i);
	box = (struct wlr_box){ box.x - 1, box.y - 1, box.width + 2, box.height + 2 };
	struct lab_data_buffer *buffer = buffer_create_cairo(box.width, box.height, 1);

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
wex_shadow_create(struct wlr_scene_tree *parent, enum wex_shadow_kind kind, int width, int height, double scale)
{
	const struct shape *shape = &shapes[kind];
	int in_x = round(BOX_IN / scale), in_y = in_x, one = 1, reach[4];

	/* the pictures are for pixels, whatever the scale */
	for (int i = 0; i < 4; i++) {
		reach[i] = ceil(shape->reach[i] / scale);
	}
	if (in_x > width / 2) in_x = width / 2;
	if (in_y > height / 2) in_y = height / 2;
	for (int i = 0; i < 8; i++) {
		struct wlr_box from = piece(shape, i), to;
		struct wlr_fbox source = { 0, 0, from.width, from.height };

		if (i < 4) {
			/* a frame that is smaller than two corners: less of their inner part */
			double cut_x = BOX_IN - fmin(in_x * scale, BOX_IN), cut_y = BOX_IN - fmin(in_y * scale, BOX_IN);

			source.width -= cut_x;
			source.height -= cut_y;
			if (i & 1) source.x = cut_x;
			if (i & 2) source.y = cut_y;
			to.x = i & 1 ? width - in_x : -reach[LEFT];
			to.y = i & 2 ? height - in_y : -reach[TOP];
			to.width = in_x + reach[i & 1 ? RIGHT : LEFT];
			to.height = in_y + reach[i & 2 ? BOTTOM : TOP];
		} else if (i - 4 == LEFT || i - 4 == RIGHT) {
			to = (struct wlr_box){ i - 4 == LEFT ? -reach[LEFT] : width - one, in_y, reach[i - 4] + one, height - 2 * in_y };
			/* stretched: from the middle of the first pixel to that of the last */
			source.y = 0.5;
			source.height -= 1;
		} else {
			to = (struct wlr_box){ in_x, i - 4 == TOP ? -reach[TOP] : height - one, width - 2 * in_x, reach[i - 4] + one };
			source.x = 0.5;
			source.width -= 1;
		}
		source.x += 1;   /* the pixel around the picture */
		source.y += 1;
		if (to.width > 0 && to.height > 0) {
			show(parent, picture(kind, i), source, to);
		}
	}
}

/* how much of the pixel cx, cy is within a circle of radius r whose middle is mid pixels right of and below the origin */
static double
coverage(int mid, int r, int cx, int cy)
{
	int hits = 0;

	for (int i = 0; i < 8; i++) {
		for (int j = 0; j < 8; j++) {
			double dx = mid - cx - (i + 0.5) / 8, dy = mid - cy - (j + 0.5) / 8;
			hits += dx * dx + dy * dy <= (double)r * r;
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

void
wex_border_create(struct wlr_scene_tree *parent, uint32_t argb, int width, int height, int radius, bool sides)
{
	if (!(argb >> 24) || radius <= 0 || width < 2 * radius || height < 2 * radius) {
		return;
	}
	/* one corner in each quarter, and in the middle a pixel for the sides */
	int size = 2 * radius + 1;
	struct lab_data_buffer *buffer = buffer_create_cairo(size, size, 1);
	if (!buffer) {
		return;
	}
	cairo_surface_flush(buffer->surface);
	for (int y = 0; y < size; y++) {
		uint32_t *line = (uint32_t *)((char *)buffer->data + y * buffer->stride);
		for (int x = 0; x < size; x++) {
			int cx = x < radius ? x : size - 1 - x, cy = y < radius ? y : size - 1 - y;
			line[x] = premultiplied(argb, x == radius || y == radius ? 1 :
				coverage(radius, radius, cx, cy) - coverage(radius, radius - 1, cx, cy));
		}
	}
	cairo_surface_mark_dirty(buffer->surface);
	for (int i = 0; i < 4; i++) {
		struct wlr_fbox source = { i & 1 ? radius + 1 : 0, i & 2 ? radius + 1 : 0, radius, radius };
		show(parent, buffer, source, (struct wlr_box){ i & 1 ? width - radius : 0, i & 2 ? height - radius : 0, radius, radius });
	}
	if (sides) {
		struct wlr_fbox middle = { radius, radius, 1, 1 };
		show(parent, buffer, middle, (struct wlr_box){ radius, 0, width - 2 * radius, 1 });
		show(parent, buffer, middle, (struct wlr_box){ radius, height - 1, width - 2 * radius, 1 });
		show(parent, buffer, middle, (struct wlr_box){ 0, radius, 1, height - 2 * radius });
		show(parent, buffer, middle, (struct wlr_box){ width - 1, radius, 1, height - 2 * radius });
	}
	wlr_buffer_drop(&buffer->base);   /* the nodes hold it */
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
