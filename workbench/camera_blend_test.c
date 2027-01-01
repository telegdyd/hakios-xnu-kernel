/*
 * One lens's picture laid on the next one's (components/camera/src/camera_blend.c), against pictures made here of one scene
 * from two places, with two lengths, lights and noises: where it is found, that a plain or dark one is not "found", and that the
 * first picture made after a change shows what the last one of the old lens did, the last one the new lens's untouched.
 */
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../components/camera/src/camera_blend.c"

static float
scene(float x, float y, int c)
{
	float v = 0;

	for (int i = 1; i <= 9; i++) {
		v += sinf(x * i * 7.3f + i * i * 1.7f + c) * cosf(y * i * 5.9f + i * 2.3f) / sqrtf((float)i);
	}
	return v;
}

static struct blend_picture
picture(uint32_t w, uint32_t h, float scale, float dx, float dy, float gain, int cb, int noise, float contrast)
{
	struct blend_picture p = { .width = w, .height = h, .luma_stride = w + 64, .chroma_stride = w + 64 };

	p.luma = malloc((size_t)p.luma_stride * h);
	p.chroma = malloc((size_t)p.chroma_stride * h / 2);
	for (uint32_t j = 0; j < h; j++) {
		for (uint32_t i = 0; i < w; i++) {
			/* (a place in this picture, to the scene) */
			const float x = ((i + 0.5f) / w - 0.5f - dx) / scale, y = ((j + 0.5f) / w - 0.5f * h / w - dy) / scale;
			const float v = 16 + gain * (80 + contrast * 14 * scene(x, y, 0)) + (noise ? rand() % (2 * noise + 1) - noise : 0);

			p.luma[(size_t)j * p.luma_stride + i] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
			if ((j & 1) == 0) {
				p.chroma[(size_t)(j / 2) * p.chroma_stride + i] = (uint8_t)(128 + contrast * 6 * scene(x, y, 2) + (i & 1 ? 0 : cb));
			}
		}
	}
	return p;
}

static double
unlike(const struct blend_picture *a, const struct blend_picture *b)
{
	double sum = 0;
	long n = 0;

	/* (not the edges, where one of them ends) */
	for (uint32_t j = a->height / 8; j < a->height * 7 / 8; j += 3) {
		for (uint32_t i = a->width / 8; i < a->width * 7 / 8; i += 3, n++) {
			sum += abs(a->luma[(size_t)j * a->luma_stride + i] - b->luma[(size_t)j * b->luma_stride + i]);
		}
	}
	return sum / n;
}

static double
ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

/* the same picture of ten bits a sample, the upper ones of sixteen */
static struct blend_picture
widened(const struct blend_picture *p)
{
	struct blend_picture q = { .width = p->width, .height = p->height, .luma_stride = 2 * p->width + 128, .chroma_stride = 2 * p->width + 128,
		.wide = true };

	q.luma = malloc((size_t)q.luma_stride * q.height);
	q.chroma = malloc((size_t)q.chroma_stride * q.height / 2);
	for (uint32_t k = 0; k < 2; k++) {
		for (uint32_t y = 0; y < p->height >> k; y++) {
			const uint8_t *from = (k ? p->chroma : p->luma) + (size_t)y * (k ? p->chroma_stride : p->luma_stride);
			uint16_t *to = (uint16_t *)(void *)((k ? q.chroma : q.luma) + (size_t)y * q.luma_stride);

			for (uint32_t x = 0; x < p->width; x++) {
				to[x] = (uint16_t)(from[x] << 8);
			}
		}
	}
	return q;
}

/* Ten bits' mix as eight bits': false when it is another picture. */
static bool
wide_alike(void)
{
	struct blend_picture o = picture(2304, 1296, 1, 0, 0, 1, 0, 3, 1), n = picture(2304, 1296, 1.05f, 12, -7, 0.8f, 4, 3, 1);
	struct blend_picture made = picture(2304, 1296, 1, 0, 0, 1, 0, 0, 0), wo = widened(&o), wn = widened(&n), wm = widened(&made);
	struct blend_mix m = { .place = blend_find(&o, &n, 1.03f, NULL), .light = 1, .black = 16, .crop_was = 1, .crop = 1 }, w = m;
	unsigned most = 0;
	double sum = 0;
	struct timespec a, b;

	w.place = blend_find(&wo, &wn, 1.03f, NULL);
	blend_ease(&m, 0.6f, 0.5f, 1.08f);
	blend_match(&m, &o, &n);
	blend_ease(&w, 0.6f, 0.5f, 1.08f);
	blend_match(&w, &wo, &wn);
	const bool same = fabsf(m.place.dx - w.place.dx) < 1e-4f && fabsf(m.light - w.light) < 1e-3f && fabsf(m.cb - w.cb) < 0.01f;

	blend_rows(&m, &o, &n, &made, 0, made.height);
	clock_gettime(CLOCK_MONOTONIC, &a);
	blend_rows(&w, &wo, &wn, &wm, 0, wm.height);
	clock_gettime(CLOCK_MONOTONIC, &b);
	for (uint32_t k = 0; k < 2; k++) {
		for (uint32_t y = 0; y < made.height >> k; y++) {
			const uint8_t *p = (k ? made.chroma : made.luma) + (size_t)y * made.luma_stride;
			const uint16_t *q = (const uint16_t *)(const void *)((k ? wm.chroma : wm.luma) + (size_t)y * wm.luma_stride);

			for (uint32_t x = 0; x < made.width; x++) {
				const unsigned d = (unsigned)abs(p[x] * 4 - (q[x] >> 6));

				most = d > most ? d : most;
				sum += d;
			}
		}
	}
	sum /= made.width * made.height * 1.5;
	printf("ten bits: %.2f of 1023 from the eight bits' on average, %u at the most; found and matched %s; %.1f ms on one processor\n", sum,
	    most, same ? "alike" : "OTHERWISE", (b.tv_sec - a.tv_sec) * 1e3 + (b.tv_nsec - a.tv_nsec) / 1e6);
	return same && sum < 3 && most < 24;
}

/* how unlike two pictures are in the strip along each side of them, a sixteenth wide: the worst of the four */
static double
unlike_sides(const struct blend_picture *a, const struct blend_picture *b)
{
	double worst = 0;

	for (int side = 0; side < 4; side++) {
		const uint32_t w = side < 2 ? a->width / 16 : a->width, h = side < 2 ? a->height : a->height / 16;
		const uint32_t x0 = side == 1 ? a->width - w : 0, y0 = side == 3 ? a->height - h : 0;
		double sum = 0;

		for (uint32_t j = y0; j < y0 + h; j++) {
			for (uint32_t i = x0; i < x0 + w; i++) {
				sum += a->wide ? abs(((const uint16_t *)(const void *)(a->luma + (size_t)j * a->luma_stride))[i] -
				    ((const uint16_t *)(const void *)(b->luma + (size_t)j * b->luma_stride))[i]) / 256.0 :
				    abs(a->luma[(size_t)j * a->luma_stride + i] - b->luma[(size_t)j * b->luma_stride + i]);
			}
		}
		worst = fmax(worst, sum / w / h);
	}
	return worst;
}

/*
 * A thing some cm away as the zoom gets to 1x: the main lens has it elsewhere, and nothing beside its picture to be moved in. At
 * the change it stands where the old lens had it, up to the picture's sides, and goes over from there a little at a time.
 */
static bool
near_thing(float dx, float dy, bool wide)
{
	struct blend_picture p[4] = { picture(1654, 1240, 1, 0, 0, 1, 0, 0, 1), picture(1654, 1240, 1, dx, dy, 1, 0, 0, 1),
		picture(1654, 1240, 1, 0, 0, 1, 0, 0, 0), { 0 } };
	struct blend_picture o = p[0], n = p[1], made = p[2], ws[3];
	bool good = true;
	float was = 0, step = 0;

	for (int i = 0; wide && i < 3; i++) {
		ws[i] = widened(&p[i]);
	}
	if (wide) {
		o = ws[0], n = ws[1], made = ws[2];
	}
	struct blend_mix m = { .place = blend_find(&o, &n, 1, NULL), .crop_was = 1, .crop = 1, .light = 1, .black = 16, .fill = true };
	const double apart = unlike(&p[0], &p[1]);

	/* (the old picture itself has gone over by then: what is seen of it is only what the new one lacks) */
	blend_ease(&m, 1, 0, 1);
	blend_rows(&m, &o, &n, &made, 0, made.height);
	const double sides = unlike_sides(&o, &made), whole = wide ? 0 : unlike(&o, &made);

	good = good && m.place.sure && sides < 3 && whole < 2.5;
	for (int i = 0; i <= 15; i++) {
		blend_ease(&m, 1 - i / 15.0f, 0, 1);
		const float at = hypotf(m.bx, m.by);

		step = i > 0 && fabsf(at - was) > step ? fabsf(at - was) : step;
		was = at;
	}
	good = good && step < 0.12f * hypotf(dx, dy) && was == 0;
	blend_rows(&m, &o, &n, &made, 0, made.height);
	good = good && unlike_sides(&n, &made) == 0;
	printf("near, %.2f %.2f%s: %.1f apart; at the change %.2f off, %.2f at the sides; then at most %.4f a picture%s\n", dx, dy,
	    wide ? " in ten bits" : "", apart, whole, sides, step, good ? "" : ": FAILED");
	for (int i = 0; i < 3; i++) {
		free(p[i].luma), free(p[i].chroma);
		if (wide) {
			free(ws[i].luma), free(ws[i].chroma);
		}
	}
	return good;
}

/* one lens's picture on the next one's: found, matched, gone over to and left */
static bool
lens_to_lens(unsigned k)
{
	static const struct { float s, dx, dy, reckoned, gain; int cb, noise; } cases[] = {
		{ 1.00f, 0.00f, 0.00f, 1.00f, 1.0f, 0, 0 }, { 1.05f, 0.03f, -0.01f, 1.00f, 1.0f, 0, 2 },
		{ 0.93f, -0.06f, 0.02f, 1.00f, 0.7f, 8, 4 }, { 0.62f, 0.02f, 0.01f, 0.65f, 1.2f, -6, 6 },
		{ 1.70f, -0.05f, 0.03f, 1.60f, 0.8f, 4, 6 }, { 1.12f, 0.08f, 0.04f, 1.00f, 1.1f, 0, 10 },
	};

	{
		struct blend_picture o = picture(1654, 1240, 1, 0, 0, 1, 0, cases[k].noise, 1);
		struct blend_picture n = picture(1654, 1240, cases[k].s, cases[k].dx, cases[k].dy, cases[k].gain, cases[k].cb, cases[k].noise, 1);
		struct blend_picture made = picture(1654, 1240, 1, 0, 0, 1, 0, 0, 0);
		const double t0 = ms();
		const struct blend_place p = blend_find(&o, &n, cases[k].reckoned, NULL);
		const double t1 = ms();

		printf("%u: scale %.3f (%.3f) at %.4f %.4f (%.4f %.4f), alike %.3f%s, %.1f ms\n", k, p.scale, cases[k].s, p.dx, p.dy, cases[k].dx,
		    cases[k].dy, p.alike, p.sure ? "" : ", NOT SURE", t1 - t0);
		assert(p.sure && fabsf(p.scale / cases[k].s - 1) < 0.015f && fabsf(p.dx - cases[k].dx) < 0.005f && fabsf(p.dy - cases[k].dy) < 0.005f);

		struct blend_mix m = { .place = p, .crop_was = 1, .crop = 1, .black = 16 };
		blend_match(&m, &o, &n);
		assert(fabsf(m.light * cases[k].gain - 1) < 0.06f && fabsf(m.cb + cases[k].cb) < 3 && fabsf(m.cr) < 3);
		/* over: the new one as it is */
		struct blend_mix over = { .place = p, .crop_was = 1, .crop = 1, .light = 1, .black = 16 };
		blend_ease(&over, 0, 0, 1);
		blend_rows(&over, NULL, &n, &made, 0, made.height);
		for (uint32_t j = 0; j < n.height; j++) {
			assert(memcmp(made.luma + (size_t)j * made.luma_stride, n.luma + (size_t)j * n.luma_stride, n.width) == 0);
			assert(j & 1 || memcmp(made.chroma + (size_t)(j / 2) * made.chroma_stride, n.chroma + (size_t)(j / 2) * n.chroma_stride, n.width) == 0);
		}
		/* at the change, the new picture alone and the old one laid on it show the same: nothing moves as one goes over to the other */
		struct blend_picture alone = picture(1654, 1240, 1, 0, 0, 1, 0, 0, 0);
		const double t2 = ms();
		blend_ease(&m, 1, 0, 1);
		blend_rows(&m, NULL, &n, &alone, 0, made.height);
		blend_ease(&m, 1, 1, 1);
		const double t3 = ms();
		blend_rows(&m, &o, &n, &made, 0, made.height);
		printf("   goes over with %.2f a pixel, drawn in %.1f and %.1f ms\n", unlike(&alone, &made), t3 - t2, ms() - t3);
		assert(unlike(&alone, &made) < 2.5 + cases[k].noise * 0.7);
		/* cropped after this, by another part each time: the same is shown at the change, and the new one's own at the end */
		for (float crop = 1; crop < 1.5f; crop += 0.2f) {
			struct blend_mix c = { .place = p, .crop_was = 1.3f, .crop = crop, .light = 1 };

			blend_ease(&c, 1, 0, 1.1f);
			assert(p.scale / 1.3f * crop > 1 ? c.a == 1 : fabsf(c.a / crop - p.scale / 1.3f) < 1e-4f);
			blend_ease(&c, 0, 0, 1.1f);
			assert(fabsf(c.a - 1 / 1.1f) < 1e-4f && c.bx == 0 && c.by == 0);
		}
		free(o.luma), free(o.chroma), free(n.luma), free(n.chroma), free(made.luma), free(made.chroma), free(alone.luma), free(alone.chroma);
	}
	return true;
}

static bool
nothing_to_go_by(void)
{
	/* the dark, a wall, another scene, and a wall by two lenses that are both darker towards their corners: not found */
	for (int k = 0; k < 4; k++) {
		struct blend_picture o = picture(2304, 1296, 1, 0, 0, k ? 1 : 0.02f, 0, 3, k == 1 || k == 3 ? 0 : 1);
		struct blend_picture n = picture(2304, 1296, 1, k == 2 ? 40 : 0, 0, k ? 1 : 0.02f, 0, 3, k == 1 || k == 3 ? 0 : 1);
		for (uint32_t j = 0; k == 3 && j < o.height; j++) {
			for (uint32_t i = 0; i < o.width; i++) {
				const float x = i / 2304.0f - 0.5f, y = j / 2304.0f - 0.28f, dark = 1 - 1.5f * (x * x + y * y);

				o.luma[(size_t)j * o.luma_stride + i] = (uint8_t)(o.luma[(size_t)j * o.luma_stride + i] * dark);
				n.luma[(size_t)j * n.luma_stride + i] = (uint8_t)(n.luma[(size_t)j * n.luma_stride + i] * dark);
			}
		}
		const struct blend_place p = blend_find(&o, &n, 1.1f, NULL);

		printf("nothing to go by, %d: alike %.3f\n", k, p.alike);
		assert(!p.sure && p.scale == 1.1f && p.dx == 0 && p.dy == 0);
		free(o.luma), free(o.chroma), free(n.luma), free(n.chroma);
	}
	return true;
}

int
main(int argc, char **argv)
{
	static const char *const names[] = { "ten-bits", "lens-0", "lens-1", "lens-2", "lens-3", "lens-4", "lens-5", "nothing-to-go-by",
		"near-right", "near-left", "near-below", "near-ten-bits", "near-hardly" };
	static const struct { float dx, dy; bool wide; } near[] = { { 0.06f, 0, false }, { -0.09f, 0.03f, false }, { 0.02f, -0.05f, false },
		{ 0.06f, 0.02f, true }, { -0.004f, 0, false } };
	unsigned i = 0;

	if (argc < 2) {
		for (; i < sizeof(names) / sizeof(names[0]); i++) {
			puts(names[i]);
		}
		return 0;
	}
	while (i < sizeof(names) / sizeof(names[0]) && strcmp(argv[1], names[i]) != 0) {
		i++;
	}
	const bool good = i == 0 ? wide_alike() : i < 7 ? lens_to_lens(i - 1) : i == 7 ? nothing_to_go_by() :
	    i < sizeof(names) / sizeof(names[0]) && near_thing(near[i - 8].dx, near[i - 8].dy, near[i - 8].wide);

	printf("camera_blend_test %s: %s\n", argv[1], good ? "passed" : "FAILED");
	return good ? 0 : 1;
}
