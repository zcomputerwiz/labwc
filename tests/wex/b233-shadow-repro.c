/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright 2026 WineExplorer contributors */

/*
 * B233 and BGFX-1 reproduction: SceneFX box_shadow.frag and tex.frag on the CPU, for the "Soft Shadow: Right edge pixels (840..860, 400)"
 * check of tests/wex/run-blur.sh (step 8: a 400x300 window at (440, 250), radius 16, blur_sigma 24, alpha 0.22,
 * over a blue background; the check reads the blue channel).
 *
 * It evaluates the shader per pixel with
 *   - the pixel centre GL defines (gl_FragCoord = pixel + 0.5) and one half a pixel lower (pixel + 0.0, integer
 *     centres, what Mesa svga under VirtualBox VMSVGA shows: the corner anti-aliasing band one pixel over),
 *   - float (highp) and emulated half (mediump: every operation rounded to an 11-bit significand),
 *   - the clip ramp SceneFX ships (clip box shrunk by 0.75 px) and the fixed one (shrunk by 1 px),
 * and prints the blue values without dither, then the worst neighbour drop the +-1/256 alpha dither can add.
 *
 * Build on the Windows host: cl /nologo /O2 b233-shadow-repro.c   (or: cc -O2 b233-shadow-repro.c -lm)
 */

#include <math.h>
#include <stdio.h>

static int half_mode;

/* Round to the precision in use: float, or an 11-bit significand (IEEE half; mediump's minimum is 10 bits). */
static float P(float x)
{
	if (!half_mode || x == 0.0f || !isfinite(x)) {
		return x;
	}
	int e;
	float m = frexpf(x, &e);            /* x = m * 2^e, 0.5 <= |m| < 1 */
	return ldexpf(roundf(m * 2048.0f) / 2048.0f, e);
}

static float sgn(float x) { return (float)((x > 0) - (x < 0)); }
static float clampf(float x, float lo, float hi) { return x < lo ? lo : x > hi ? hi : x; }

static float erf_approx(float x)
{
	float s = sgn(x), a = fabsf(x);
	float t = P(1.0f + P(P(0.278393f + P(P(0.230389f + P(0.078108f * P(a * a))) * a)) * a));
	t = P(t * t);
	return P(s - P(s / P(t * t)));
}

static float gaussian(float x, float sigma)
{
	const float pi = 3.141592653589793f;
	return P(P(expf(P(-P(x * x) / P(2.0f * sigma * sigma)))) / P(sqrtf(2.0f * pi) * sigma));
}

static float shadow_x(float x, float y, float sigma, float corner, float hx, float hy)
{
	float delta = fminf(P(hy - corner - fabsf(y)), 0.0f);
	float curved = P(hx - corner + P(sqrtf(fmaxf(0.0f, P(corner * corner - P(delta * delta))))));
	float k = P(sqrtf(0.5f) / sigma);
	float lo = P(0.5f + P(0.5f * erf_approx(P(P(x - curved) * k))));
	float hi = P(0.5f + P(0.5f * erf_approx(P(P(x + curved) * k))));
	return P(hi - lo);
}

static float rounded_box_shadow(float lx, float ly, float ux, float uy, float px, float py, float sigma, float corner)
{
	float cx = P((lx + ux) * 0.5f), cy = P((ly + uy) * 0.5f);
	float hx = P((ux - lx) * 0.5f), hy = P((uy - ly) * 0.5f);
	px = P(px - cx);
	py = P(py - cy);
	float low = P(py - hy), high = P(py + hy);
	float start = clampf(-3.0f * sigma, low, high);
	float end = clampf(3.0f * sigma, low, high);
	float step = P((end - start) / 4.0f);
	float y = P(start + P(step * 0.5f));
	float value = 0.0f;
	for (int i = 0; i < 4; i++) {
		value = P(value + P(P(shadow_x(px, P(py - y), sigma, corner, hx, hy) * gaussian(y, sigma)) * step));
		y = P(y + step);
	}
	return value;
}

static float get_dist(float qx, float qy, float r)
{
	float mx = fmaxf(qx, 0.0f), my = fmaxf(qy, 0.0f);
	return fminf(fmaxf(qx, qy), 0.0f) + P(sqrtf(P(mx * mx + my * my))) - r;
}

static float smoothstep01(float x)
{
	x = clampf(x, 0.0f, 1.0f);
	return x * x * (3.0f - 2.0f * x);
}

/* corner_alpha.frag with one radius for every corner */
static float corner_alpha(float sx, float sy, float ox, float oy, float r, float fx, float fy)
{
	float rx = P(fx - ox), ry = P(fy - oy);
	float d1 = get_dist(P(fabsf(rx - sx) - sx + r), P(fabsf(ry - sy) - sy + r), r);
	float d2 = get_dist(P(fabsf(rx) - sx + r), P(fabsf(ry - sy) - sy + r), r);
	float d3 = get_dist(P(fabsf(rx - sx) - sx + r), P(fabsf(ry) - sy + r), r);
	float d4 = get_dist(P(fabsf(rx) - sx + r), P(fabsf(ry) - sy + r), r);
	return smoothstep01(fmaxf(fmaxf(d1, d2), fmaxf(d3, d4)));
}

/* shadow alpha before dither, times the clip; inset = how far the clip ramp's start is moved inside the window */
static float pixel_alpha(int px, int py, float centre, float inset)
{
	const float pos_x = 416, pos_y = 228, size_x = 448, size_y = 348, sigma = 24, corner = 16, alpha = 0.22f;
	const float clip_x = 440, clip_y = 250, clip_w = 400, clip_h = 300;
	float fx = px + centre, fy = py + centre;
	float a = alpha * rounded_box_shadow(pos_x + sigma, pos_y + sigma, pos_x + size_x - sigma, pos_y + size_y - sigma,
		fx, fy, sigma * 0.5f, corner);
	return a * corner_alpha(clip_w - 2 * inset, clip_h - 2 * inset, clip_x + inset, clip_y + inset, corner, fx, fy);
}

static int blue(float a) { return (int)lroundf(255.0f * (1.0f - clampf(a, 0.0f, 1.0f))); }

static void run(const char *name, float centre, float inset)
{
	int vals[21], worst = 0, worst_i = 0;
	printf("%-34s", name);
	for (int i = 0; i < 21; i++) {
		vals[i] = blue(pixel_alpha(840 + i, 400, centre, inset));
		printf(" %3d", vals[i]);
	}
	/* worst drop with the dither: (random() - 0.5) / 128 alpha, i.e. up to +-1/256, chosen adversarially */
	for (int i = 1; i < 21; i++) {
		float a0 = pixel_alpha(840 + i - 1, 400, centre, inset), a1 = pixel_alpha(840 + i, 400, centre, inset);
		int drop = blue(a0 - 1.0f / 256) - blue(a1 + 1.0f / 256);
		if (drop > worst) {
			worst = drop;
			worst_i = i;
		}
	}
	int first_drop = 0;
	for (int i = 1; i < 21 && !first_drop; i++) {
		if (vals[i] < vals[i - 1] - 1) {
			first_drop = i;
		}
	}
	printf("  | %s", first_drop ? "FAIL" : "pass");
	if (first_drop) {
		printf(" step %d: %d -> %d", first_drop, vals[first_drop - 1], vals[first_drop]);
	}
	printf("; worst dithered drop %d at step %d\n", worst, worst_i);
}

/*
 * BGFX-1: tex.frag on an opaque red 200x200 buffer at (300, 250) over blue: the content shows where
 * corner_alpha(size - 2 * inset, position + inset) is 0. Prints red,blue at the pixels the svga screenshots read.
 */
static void run_tex(const char *name, float centre, float inset, float radius)
{
	static const int px[][2] = { { 300, 250 }, { 301, 251 }, { 300, 350 }, { 400, 250 }, { 499, 449 } };
	printf("%-40s", name);
	for (unsigned i = 0; i < sizeof(px) / sizeof(px[0]); i++) {
		float a = corner_alpha(200 - 2 * inset, 200 - 2 * inset, 300 + inset, 250 + inset, radius,
			px[i][0] + centre, px[i][1] + centre);
		printf(" (%d,%d) %3d,%3d", px[i][0], px[i][1], blue(a), 255 - blue(a));
	}
	printf("\n");
}

int main(void)
{
	printf("== BGFX-1 tex.frag ==   red,blue at corner, one in, left mid, top mid, bottom-right\n");
	run_tex("GL centres, inset 0.25, r 0 (old)", 0.5f, 0.25f, 0);
	run_tex("svga centres, inset 0.25, r 0 (old)", 0.0f, 0.25f, 0);
	run_tex("GL centres, inset 0, r 0 (fix)", 0.5f, 0.0f, 0);
	run_tex("svga centres, inset 0, r 0 (fix)", 0.0f, 0.0f, 0);
	run_tex("GL centres, inset 0.25, r 16 (old)", 0.5f, 0.25f, 16);
	run_tex("svga centres, inset 0.25, r 16 (old)", 0.0f, 0.25f, 16);
	run_tex("GL centres, inset 0, r 16 (fix)", 0.5f, 0.0f, 16);
	run_tex("svga centres, inset 0, r 16 (fix)", 0.0f, 0.0f, 16);

	for (half_mode = 0; half_mode < 2; half_mode++) {
		printf("== %s ==   blue at x = 840..860, y = 400 (no dither)\n", half_mode ? "mediump (half)" : "highp (float)");
		run("GL centres, clip inset 0.75 (old)", 0.5f, 0.75f);
		run("svga centres, clip inset 0.75 (old)", 0.0f, 0.75f);
		run("GL centres, clip inset 1.0 (fix)", 0.5f, 1.0f);
		run("svga centres, clip inset 1.0 (fix)", 0.0f, 1.0f);
	}
	return 0;
}
