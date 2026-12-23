/*
 * One lens's picture laid on the next one's (components/camera/src/camera_blend.c), against pictures made here of one scene
 * from two places, with two lengths, lights and noises: where it is found, that a plain or dark one is not "found", and that the
 * first picture made after a change shows what the last one of the old lens did, the last one the new lens's untouched.
 */
#include <assert.h>
#include <math.h>
#include <stdio.h>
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

int
main(int argc, char **argv)
{
	(void)argv;
	if (argc < 2) {
		puts("lens-to-lens");
		return 0;
	}
	static const struct { float s, dx, dy, reckoned, gain; int cb, noise; } cases[] = {
		{ 1.00f, 0.00f, 0.00f, 1.00f, 1.0f, 0, 0 }, { 1.05f, 0.03f, -0.01f, 1.00f, 1.0f, 0, 2 },
		{ 0.93f, -0.06f, 0.02f, 1.00f, 0.7f, 8, 4 }, { 0.62f, 0.02f, 0.01f, 0.65f, 1.2f, -6, 6 },
		{ 1.70f, -0.05f, 0.03f, 1.60f, 0.8f, 4, 6 }, { 1.12f, 0.08f, 0.04f, 1.00f, 1.1f, 0, 10 },
	};

	for (unsigned k = 0; k < sizeof(cases) / sizeof(cases[0]); k++) {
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
	puts("camera_blend_test: all passed");
	return 0;
}
