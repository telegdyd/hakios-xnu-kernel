/*
 * From one lens of the back to the next while the zoom goes on: the two do not stand in the same place, are not quite as long as
 * their makers say and do not see quite the same light. What an iPhone's stitcher does with both running: the new lens's first
 * picture is laid where the last one's was, as bright and of its colour, the one goes over into the other, and all that
 * was done to it is let go of over the next half second. (camera_device.c has the pictures and the times.)
 *
 * No more than arithmetic: tested on the host (workbench/camera_blend_test.c).
 */
#include "camera_blend.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>
#ifdef __aarch64__
#include <arm_neon.h>
#endif

#define SMALL_W 64
#define SMALL_H 48              /* (at most: as many as the picture's shape has) */

/* a sample of 256: of ten bits the upper eight */
static inline unsigned
sample(const struct blend_picture *p, const uint8_t *plane, uint32_t stride, uint32_t x, uint32_t y)
{
	return plane[(size_t)y * stride + (p->wide ? 2 * x + 1 : x)];
}

struct small {
	int w, h;
	float at[2 * SMALL_H][2 * SMALL_W];
};

/* the luma, w across: each the mean of 16 places in its part of the picture */
static void
shrink(const struct blend_picture *p, int w, struct small *s)
{
	s->w = w;
	s->h = (int)((uint64_t)w * p->height / p->width);
	if (s->h > w * SMALL_H / SMALL_W) {
		s->h = w * SMALL_H / SMALL_W;
	}
	for (int y = 0; y < s->h; y++) {
		for (int x = 0; x < w; x++) {
			unsigned sum = 0;

			for (int k = 0; k < 16; k++) {
				const uint32_t py = (uint32_t)((uint64_t)(8 * y + 2 * (k / 4) + 1) * p->height / (8 * (unsigned)s->h));
				const uint32_t px = (uint32_t)((uint64_t)(8 * x + 2 * (k % 4) + 1) * p->width / (8 * (unsigned)w));

				sum += sample(p, p->luma, p->luma_stride, px, py);
			}
			s->at[y][x] = sum / 16.0f;
		}
	}
	/*
	 * Less what is only lighter to one side, or darker towards the corners as every lens has it: that would be alike in any
	 * two pictures, and a plain wall "found" where the lenses' middles are.
	 */
	const float cx = (w - 1) / 2.0f, cy = (s->h - 1) / 2.0f, every = (float)w * s->h;
	const float round_mean = ((float)(w * w - 1) + (float)(s->h * s->h - 1)) / 12;
	double mean = 0, along = 0, down = 0, out = 0, along2 = 0, down2 = 0, out2 = 0;

	for (int y = 0; y < s->h; y++) {
		for (int x = 0; x < w; x++) {
			const float u = x - cx, v = y - cy, r = u * u + v * v - round_mean, a = s->at[y][x];

			mean += a, along += a * u, down += a * v, out += a * r, along2 += u * u, down2 += v * v, out2 += (double)r * r;
		}
	}
	for (int y = 0; y < s->h; y++) {
		for (int x = 0; x < w; x++) {
			const float u = x - cx, v = y - cy, r = u * u + v * v - round_mean;

			s->at[y][x] -= (float)(mean / every + along / along2 * u + down / down2 * v + out / out2 * r);
		}
	}
}

/* how alike they are where the old one lies in the new one so (normalized: neither's light nor contrast matters) */
static float
alike(const struct small *o, const struct small *n, float scale, float dx, float dy, int step)
{
	const float cx = (o->w - 1) / 2.0f, cy = (o->h - 1) / 2.0f, nx = (n->w - 1) / 2.0f, ny = (n->h - 1) / 2.0f;
	double so = 0, sn = 0, oo = 0, nn = 0, on = 0;
	int count = 0, all = 0;

	for (int y = 0; y < o->h; y += step) {
		const float v = (y - cy) * scale + dy * n->w + ny;
		const int y0 = (int)floorf(v);

		for (int x = 0; x < o->w; x += step) {
			const float u = (x - cx) * scale + dx * n->w + nx;
			const int x0 = (int)floorf(u);

			all++;
			if (x0 < 0 || y0 < 0 || x0 + 1 >= n->w || y0 + 1 >= n->h) {
				continue;
			}
			const float fx = u - x0, fy = v - y0;
			const float *r = n->at[y0], *q = n->at[y0 + 1];
			const float b = (r[x0] * (1 - fx) + r[x0 + 1] * fx) * (1 - fy) + (q[x0] * (1 - fx) + q[x0 + 1] * fx) * fy;
			const float a = o->at[y][x];

			so += a, sn += b, oo += a * a, nn += b * b, on += a * b;
			count++;
		}
	}
	/* (zooming out all of the old one is in the new one, zooming in its middle: a fifth is little enough) */
	if (count * 5 < all) {
		return -1;
	}
	const double vo = oo - so * so / count, vn = nn - sn * sn / count;

	/* (a plain wall, or the dark: nothing to go by) */
	if (vo < 1.0 * count || vn < 1.0 * count) {
		return -1;
	}
	return (float)((on - so * sn / count) / sqrt(vo * vn));
}

#define SCALES  13
struct search {
	const struct small *o, *n;
	float reckoned;
	struct blend_place best[SCALES];
};

static void
search_scale(void *context, size_t i)
{
	struct search *s = context;
	struct blend_place best = { .alike = -1 };
	const float scale = s->reckoned * powf(1.03f, (float)i - SCALES / 2);

	for (int y = -5; y <= 5; y++) {
		for (int x = -8; x <= 8; x++) {
			const float dx = x * 1.0f / SMALL_W, dy = y * 1.0f / SMALL_W, q = alike(s->o, s->n, scale, dx, dy, 2);

			if (q > best.alike) {
				best = (struct blend_place){ .scale = scale, .dx = dx, .dy = dy, .alike = q };
			}
		}
	}
	s->best[i] = best;
}

struct blend_place
blend_find(const struct blend_picture *from, const struct blend_picture *to, float reckoned, blend_apply apply)
{
	struct blend_place best = { .scale = reckoned }, none = best;
	struct small *o = malloc(2 * sizeof(*o)), *n = o + 1;
	float plain;

	if (o == NULL) {
		return none;
	}
	shrink(from, SMALL_W, o);
	shrink(to, SMALL_W, n);
	struct search s = { .o = o, .n = n, .reckoned = reckoned };
	if (apply != NULL) {
		apply(SCALES, &s, search_scale);
	} else {
		for (size_t i = 0; i < SCALES; i++) {
			search_scale(&s, i);
		}
	}
	best.alike = -1;
	for (size_t i = 0; i < SCALES; i++) {
		best = s.best[i].alike > best.alike ? s.best[i] : best;
	}
	if (best.alike < 0.5f) {
		free(o);
		none.alike = best.alike;
		return none;
	}
	shrink(from, 2 * SMALL_W, o);
	shrink(to, 2 * SMALL_W, n);
	best.alike = alike(o, n, best.scale, best.dx, best.dy, 1);
	/* each of the three by turns, ever finer */
	for (float step = 1; step > 0.1f; step /= 2) {
		for (bool moved = true; moved;) {
			moved = false;
			for (int k = 0; k < 6; k++) {
				struct blend_place p = best;
				const float d = (k & 1 ? -1 : 1) * step;

				if (k < 2) {
					p.dx += d / (2 * SMALL_W);
				} else if (k < 4) {
					p.dy += d / (2 * SMALL_W);
				} else {
					p.scale *= 1 + 0.015f * d;
				}
				p.alike = alike(o, n, p.scale, p.dx, p.dy, 1);
				if (p.alike > best.alike + 1e-5f && fabsf(p.dx) < 0.2f && fabsf(p.dy) < 0.2f && p.scale < reckoned * 1.3f &&
				    p.scale > reckoned / 1.3f) {
					best = p;
					moved = true;
				}
			}
		}
	}
	plain = alike(o, n, reckoned, 0, 0, 1);
	free(o);
	/* (sure of it: they look alike there, and more so than where they were thought to be) */
	if (best.alike < 0.7f || best.alike < plain) {
		none.alike = best.alike;
		return none;
	}
	best.sure = true;
	return best;
}

void
blend_ease(struct blend_mix *m, float t, float old, float more)
{
	t = t < 0 ? 0 : t > 1 ? 1 : t;
	const float w = t * t * (3 - 2 * t);
	float room;

	m->old = old < 0 ? 0 : old > 1 ? 1 : old;
	/* (under 1 while the zoom goes out faster than the lens's own cut follows: as wide as there is) */
	if (fabsf(more - 1) < 0.002f) {
		more = 1;
	}
	/* (what is shown, of the new picture: from the old one's part to its own; then as much more as is cropped away after this) */
	m->a = m->crop * powf(m->place.scale / m->crop_was, w) * powf(1 / (more * m->crop), 1 - w);
	m->bx = m->by = 0;
	if (m->place.sure) {
		m->bx = m->place.dx * w;
		m->by = m->place.dy * w;
	}
	if (m->a > 1) {
		m->a = 1;
	}
	/* (at 1x the main lens has nothing to spare: what it lacks beside it while it is moved is the old picture's: blend_rows()) */
	if (m->fill) {
		return;
	}
	/* no further than the new picture goes; m->by is in widths, its room less in a picture wider than high */
	room = (1 - m->a) / 2;
	m->bx = m->bx > room ? room : m->bx < -room ? -room : m->bx;
	m->by = m->by > room * 0.5f ? room * 0.5f : m->by < -room * 0.5f ? -room * 0.5f : m->by;
}

/*
 * Where the new picture, moved over, ends within the made one: on the side `side' (1, -1; 0: it does not), `half' from its
 * middle, and over how much of it before that it goes over into the old one.
 */
struct blend_end {
	float           side, half, soft;
};

static struct blend_end
end_of(const struct blend_mix *m, float b, float half)
{
	const float over = fabsf(b) - (1 - m->a) * half;

	/* (less than a pixel of any picture is none) */
	return m->fill && over > 1e-4f ? (struct blend_end){ b > 0 ? 1 : -1, half, fminf(over, 0.04f) } : (struct blend_end){ 0, half, 1 };
}

/* how much of the new one there is at a place of it: 1 to 0 */
static inline float
end_at(const struct blend_end *e, float at)
{
	const float in = (e->half - e->side * at) / e->soft;

	return e->side == 0 || in > 1 ? 1 : in < 0 ? 0 : in;
}

/* where, in the old picture, the place is that the made one has at x (all from the middle, in widths) */
static inline float
in_old(const struct blend_mix *m, float x, float b, float d, float scale)
{
	return (m->a * x + b - d) / scale;
}

void
blend_match(struct blend_mix *m, const struct blend_picture *from, const struct blend_picture *to)
{
	const float shape = (float)to->height / to->width;
	double yo = 0, yn = 0, co[2] = { 0 }, cn[2] = { 0 };
	int count = 0;

	for (int j = 0; j < 40; j++) {
		const float y = ((j + 0.5f) / 40 - 0.5f) * shape, oy = (y - m->place.dy) / m->place.scale;

		for (int i = 0; i < 64; i++) {
			const float x = (i + 0.5f) / 64 - 0.5f, ox = (x - m->place.dx) / m->place.scale;

			if (fabsf(ox) > 0.49f || fabsf(oy) > 0.49f * shape) {
				continue;
			}
			const uint32_t nx = (uint32_t)((x + 0.5f) * to->width), ny = (uint32_t)((y / shape + 0.5f) * to->height);
			const uint32_t px = (uint32_t)((ox + 0.5f) * from->width), py = (uint32_t)((oy / shape + 0.5f) * from->height);
			const int a = (int)sample(from, from->luma, from->luma_stride, px, py), b = (int)sample(to, to->luma, to->luma_stride, nx, ny);

			/* (what is white in either says nothing) */
			if (a > 230 || b > 230) {
				continue;
			}
			yo += a - m->black;
			yn += b - m->black;
			for (int k = 0; k < 2; k++) {
				co[k] += sample(from, from->chroma, from->chroma_stride, (px & ~1u) + k, py / 2);
				cn[k] += sample(to, to->chroma, to->chroma_stride, (nx & ~1u) + k, ny / 2);
			}
			count++;
		}
	}
	m->light = 1;
	m->cb = m->cr = 0;
	if (count < 100) {
		return;
	}
	const double light = (yo / count + 2) / (yn / count + 2);

	m->light = light < 0.5 ? 0.5f : light > 2 ? 2 : (float)light;
	m->cb = (float)fmin(fmax((co[0] - cn[0]) / count, -24), 24);
	m->cr = (float)fmin(fmax((co[1] - cn[1]) / count, -24), 24);
}

/* Where a row's samples come from: the left one of two, and the right one's part in 256ths. */
struct columns {
	uint32_t *at;
	uint8_t *part;
	/* for eight bytes made at once: where their samples begin, and which of the sixteen from there on each is of */
	struct eight {
		uint32_t from;
		uint8_t left[8], right[8], part[8];
	} *eights;              /* NULL: the samples are too far apart for it */
};

/* The columns' eights, `step' bytes a sample; false when some eight of them are not within sixteen bytes. */
static bool
columns_eights(struct columns *c, uint32_t n, uint32_t step)
{
	const uint32_t each = 8 / step;

	for (uint32_t i = 0; i + each <= n; i += each) {
		struct eight *e = &c->eights[i / each];

		e->from = c->at[i] * step;
		for (uint32_t k = 0; k < 8; k++) {
			const uint32_t at = (c->at[i + k / step] * step + k % step) - e->from;

			if (at + step > 15) {
				return false;
			}
			e->left[k] = (uint8_t)at;
			e->right[k] = (uint8_t)(at + step);
			e->part[k] = c->part[i + k / step];
		}
	}
	return true;
}

/* a row of 'step' (1 luma, 2 chroma) interleaved bytes, between two rows and along them */
static void
sample_row(const uint8_t *src, uint32_t stride, uint32_t rows, uint32_t bytes, float y, const struct columns *c, uint32_t n, uint32_t step,
    uint8_t *tmp, uint8_t *to)
{
	y = y < 0 ? 0 : y > rows - 1 ? (float)(rows - 1) : y;
	const uint32_t y0 = (uint32_t)y, y1 = y0 + 1 < rows ? y0 + 1 : y0, f = (uint32_t)((y - y0) * 256), g = 256 - f;
	const uint8_t *restrict a = src + (size_t)y0 * stride, *restrict b = src + (size_t)y1 * stride;

	if (f != 0) {
		uint8_t *restrict t = tmp;

		for (uint32_t i = 0; i < bytes; i++) {
			t[i] = (uint8_t)((a[i] * g + b[i] * f + 128) >> 8);
		}
		a = tmp;
	}
	if (c == NULL) {
		memcpy(to, a, bytes);
		return;
	}
	uint32_t done = 0;
#ifdef __aarch64__
	if (c->eights != NULL) {
		const uint32_t each = 8 / step;

		/* (sixteen bytes are read for eight: not past the row's end) */
		for (; done + each <= n && c->eights[done / each].from + 16 <= bytes; done += each) {
			const struct eight *e = &c->eights[done / each];
			const uint8x16_t src16 = vld1q_u8(a + e->from);
			const uint8x8_t l = vqtbl1_u8(src16, vld1_u8(e->left)), r = vqtbl1_u8(src16, vld1_u8(e->right)), q = vld1_u8(e->part);
			/* l * (256 - q) + r * q */
			const uint16x8_t sum = vmlsl_u8(vmlal_u8(vshll_n_u8(l, 8), r, q), l, q);

			vst1_u8(to + (size_t)done * step, vrshrn_n_u16(sum, 8));
		}
	}
#endif
	if (step == 1) {
		for (uint32_t i = done; i < n; i++) {
			const uint8_t *p = a + c->at[i];
			const uint32_t q = c->part[i];

			to[i] = (uint8_t)((p[0] * (256 - q) + p[1] * q + 128) >> 8);
		}
	} else {
		for (uint32_t i = done; i < n; i++) {
			const uint8_t *p = a + 2 * c->at[i];
			const uint32_t q = c->part[i];

			to[2 * i] = (uint8_t)((p[0] * (256 - q) + p[2] * q + 128) >> 8);
			to[2 * i + 1] = (uint8_t)((p[1] * (256 - q) + p[3] * q + 128) >> 8);
		}
	}
}

static inline uint8_t
byte(int v)
{
	return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
}

/* The same of P010: a place's two columns and rows, 32768ths between them; no more bits than ten in what is made. */
struct wide_column {
	uint32_t at;
	int32_t part, share;    /* (share: the old picture's, 0 to 32767; of a column of the new one, how much there is of it) */
};

static void
wide_row(const uint8_t *src, uint32_t stride, uint32_t rows, float y, const struct wide_column *c, uint32_t n, uint32_t step, int32_t *to)
{
	y = y < 0 ? 0 : y > rows - 1 ? (float)(rows - 1) : y;
	const uint32_t y0 = (uint32_t)y, y1 = y0 + 1 < rows ? y0 + 1 : y0;
	const int32_t f = (int32_t)((y - y0) * 1024), g = 1024 - f;
	const uint16_t *restrict a = (const uint16_t *)(const void *)(src + (size_t)y0 * stride);
	const uint16_t *restrict b = (const uint16_t *)(const void *)(src + (size_t)y1 * stride);

	/* (ten bits by ten of the rows' parts and eleven of the columns') */
	for (uint32_t i = 0; i < n; i++) {
		const uint32_t at = c[i].at * step;

		for (uint32_t k = 0; k < step; k++) {
			const int32_t l = (a[at + k] >> 6) * g + (b[at + k] >> 6) * f;
			const int32_t r = (a[at + step + k] >> 6) * g + (b[at + step + k] >> 6) * f;

			to[i * step + k] = l + (int32_t)(((int64_t)(r - l) * c[i].part) >> 15);         /* 1024ths */
		}
	}
}

static void
wide_rows(const struct blend_mix *m, const struct blend_picture *from, const struct blend_picture *to,
    const struct blend_picture *made, uint32_t first, uint32_t end)
{
	const uint32_t w = made->width, h = made->height;
	const float shape = (float)h / w;
	const struct blend_end ends = end_of(m, m->bx, 0.5f), under = end_of(m, m->by, 0.5f * shape);
	const bool both = from != NULL && (m->old > 0 || ends.side != 0 || under.side != 0);
	struct wide_column *cn = malloc(2 * (size_t)w * sizeof(*cn) + 2 * (size_t)w * sizeof(int32_t)), *co = cn + w;

	if (cn == NULL) {
		return;
	}
	int32_t *row_n = (int32_t *)(void *)(co + w), *row_o = row_n + w;

	for (int k = 0; k < 2; k++) {
		const uint32_t n = w >> k, rows = h >> k, step = k + 1;
		const int32_t zero = k ? 0 : m->black * 4 * 1024;
		const float light = k ? 1 : m->light, add[2] = { k ? m->cb * 4 * 1024 : 0, k ? m->cr * 4 * 1024 : 0 };

		for (uint32_t i = 0; i < n; i++) {
			const float x = (i + 0.5f) / n - 0.5f;
			float u = (m->a * x + m->bx + 0.5f) * n - 0.5f;

			u = u < 0 ? 0 : u > n - 1.001f ? n - 1.001f : u;
			cn[i] = (struct wide_column){ (uint32_t)u, (int32_t)((u - (uint32_t)u) * 32767),
				(int32_t)(end_at(&ends, m->a * x + m->bx) * 32767) };
			if (both) {
				const float ox = in_old(m, x, m->bx, m->place.dx, m->place.scale);
				float edge = (0.5f - fabsf(ox)) / 0.06f;

				edge = edge < 0 ? 0 : edge > 1 ? 1 : edge;
				u = (ox + 0.5f) * n - 0.5f;
				u = u < 0 ? 0 : u > n - 1.001f ? n - 1.001f : u;
				co[i] = (struct wide_column){ (uint32_t)u, (int32_t)((u - (uint32_t)u) * 32767), (int32_t)(edge * m->old * 32767) };
			}
		}
		for (uint32_t j = first >> k; j < end >> k; j++) {
			const float y = ((j + 0.5f) / rows - 0.5f) * shape;
			uint16_t *restrict out = (uint16_t *)(void *)((k ? made->chroma : made->luma) +
			    (size_t)j * (k ? made->chroma_stride : made->luma_stride));
			const float oy = both ? in_old(m, y, m->by, m->place.dy, m->place.scale) / shape : 1;
			float edge = (0.5f - fabsf(oy)) / 0.06f;

			edge = edge < 0 ? 0 : edge > 1 ? 1 : edge;
			const float there = end_at(&under, m->a * y + m->by);
			const bool lacks = both && (ends.side != 0 || there < 1);
			wide_row(k ? to->chroma : to->luma, k ? to->chroma_stride : to->luma_stride, rows,
			    ((m->a * y + m->by) / shape + 0.5f) * rows - 0.5f, cn, n, step, row_n);
			if (edge > 0 || lacks) {
				wide_row(k ? from->chroma : from->luma, k ? from->chroma_stride : from->luma_stride, rows,
				    (oy + 0.5f) * rows - 0.5f, co, n, step, row_o);
			}
			for (uint32_t i = 0; i < w; i++) {
				float v = (row_n[i] - zero) * light + zero + add[i & 1];

				if (edge > 0 || lacks) {
					float q = co[i / step].share * (1 / 32767.0f) * edge;

					if (lacks) {
						q = fmaxf(q, 1 - cn[i / step].share * (1 / 32767.0f) * there);
					}
					v += (row_o[i] - v) * q;
				}
				const int32_t t = ((int32_t)v + 512) >> 10;

				out[i] = (uint16_t)((t < 0 ? 0 : t > 1023 ? 1023 : t) << 6);
			}
		}
	}
	free(cn);
}

void
blend_rows(const struct blend_mix *m, const struct blend_picture *from, const struct blend_picture *to,
    const struct blend_picture *made, uint32_t first, uint32_t end)
{
	const uint32_t w = made->width, h = made->height;
	const float shape = (float)h / w;
	const struct blend_end ends = end_of(m, m->bx, 0.5f), under = end_of(m, m->by, 0.5f * shape);
	const bool still = m->a == 1 && m->bx == 0 && m->by == 0;
	const bool both = from != NULL && (m->old > 0 || ends.side != 0 || under.side != 0);

	if (to->wide) {
		wide_rows(m, from, to, made, first, end);
		return;
	}
	/* the two pictures' columns, then the old one's part at each; rows of the two and for between; how much of the new one there is at
	 * each, and a row's parts by it; the columns by eights */
	const size_t eights = w / 8 + 1;
	uint8_t *room = malloc((size_t)w * (4 * sizeof(uint32_t) + 4 + 2 + 3) + 4 * ((size_t)w + 64) + 4096 +
	    4 * eights * sizeof(struct eight));

	if (room == NULL) {
		return;
	}
	struct eight *by_eight = (struct eight *)(void *)room;
	uint32_t *at = (uint32_t *)(void *)(by_eight + 4 * eights);
	uint8_t *share[2] = { (uint8_t *)(at + 4 * w), (uint8_t *)(at + 4 * w) + w };    /* a byte of the row its own */
	uint8_t *part = share[1] + w, *tmp = part + 4 * w, *row_n = tmp + w + 1024, *row_o = row_n + w + 1024;
	uint8_t *there[2] = { row_o + w + 1024, row_o + 2 * w + 1024 }, *parts = there[1] + w;
	struct columns cn[2], co[2];

	for (int k = 0; k < 2; k++) {
		const uint32_t n = w >> k;

		cn[k] = (struct columns){ at + (0 + k) * w, part + (0 + k) * w, by_eight + (0 + k) * eights };
		co[k] = (struct columns){ at + (2 + k) * w, part + (2 + k) * w, by_eight + (2 + k) * eights };
		for (uint32_t i = 0; i < n; i++) {
			const float x = (i + 0.5f) / n - 0.5f;
			float u = (m->a * x + m->bx + 0.5f) * n - 0.5f;

			u = u < 0 ? 0 : u > n - 1.001f ? n - 1.001f : u;
			cn[k].at[i] = (uint32_t)u;
			cn[k].part[i] = (uint8_t)((u - (uint32_t)u) * 255.99f);
			if (both) {
				const float ox = in_old(m, x, m->bx, m->place.dx, m->place.scale);
				float edge = (0.5f - fabsf(ox)) / 0.06f;        /* (it ends softly within the new one) */

				edge = edge < 0 ? 0 : edge > 1 ? 1 : edge;
				memset(share[k] + ((size_t)i << k), (int)(edge * m->old * 255), 1u << k);
				memset(there[k] + ((size_t)i << k), (int)(end_at(&ends, m->a * x + m->bx) * 255), 1u << k);
				u = (ox + 0.5f) * n - 0.5f;
				u = u < 0 ? 0 : u > n - 1.001f ? n - 1.001f : u;
				co[k].at[i] = (uint32_t)u;
				co[k].part[i] = (uint8_t)((u - (uint32_t)u) * 255.99f);
			}
		}
	}
	for (int k = 0; k < 2; k++) {
		if (!columns_eights(&cn[k], w >> k, k + 1)) {
			cn[k].eights = NULL;
		}
		if (both && !columns_eights(&co[k], w >> k, k + 1)) {
			co[k].eights = NULL;
		}
	}
	uint8_t light[256];
	for (int i = 0; i < 256; i++) {
		light[i] = byte((int)lrintf((i - m->black) * m->light) + m->black);
	}
	const int add[2] = { (int)lrintf(m->cb), (int)lrintf(m->cr) };

	for (int k = 0; k < 2; k++) {
		const uint32_t n = w >> k, rows = h >> k;
		const uint8_t *sn = k ? to->chroma : to->luma, *so = both ? (k ? from->chroma : from->luma) : NULL;
		const uint32_t tn = k ? to->chroma_stride : to->luma_stride, ts = both ? (k ? from->chroma_stride : from->luma_stride) : 0;

		for (uint32_t j = first >> k; j < end >> k; j++) {
			const float y = ((j + 0.5f) / rows - 0.5f) * shape;
			uint8_t *restrict out = (k ? made->chroma : made->luma) + (size_t)j * (k ? made->chroma_stride : made->luma_stride);

			sample_row(sn, tn, rows, w, still ? j : ((m->a * y + m->by) / shape + 0.5f) * rows - 0.5f, still ? NULL : &cn[k], n, k + 1,
			    tmp, row_n);
			if (k == 0) {
				uint32_t i = 0;
#ifdef __aarch64__
				/* (x - black) * light + black, light in 8192ths */
				const int16x8_t black = vdupq_n_s16((int16_t)m->black);
				const int16_t by = (int16_t)lrintf(m->light * 8192);

				for (; i + 8 <= w; i += 8) {
					const int16x8_t x = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vld1_u8(row_n + i))), black);

					vst1_u8(out + i, vqmovun_s16(vaddq_s16(vqrdmulhq_n_s16(vshlq_n_s16(x, 2), by), black)));
				}
#endif
				for (; i < w; i++) {
					out[i] = light[row_n[i]];
				}
			} else if (add[0] | add[1]) {
				for (uint32_t i = 0; i < n; i++) {
					out[2 * i] = byte(row_n[2 * i] + add[0]);
					out[2 * i + 1] = byte(row_n[2 * i + 1] + add[1]);
				}
			} else {
				memcpy(out, row_n, w);
			}
			if (!both) {
				continue;
			}
			const float oy = in_old(m, y, m->by, m->place.dy, m->place.scale) / shape;
			float edge = (0.5f - fabsf(oy)) / 0.06f;

			const uint32_t new_down = (uint32_t)(end_at(&under, m->a * y + m->by) * 256);
			const bool lacks = ends.side != 0 || new_down < 256;

			if (edge <= 0 && !lacks) {
				continue;
			}
			uint32_t down = (uint32_t)((edge < 0 ? 0 : edge > 1 ? 1 : edge) * 256);
			const uint8_t *much_of = share[k];

			if (lacks) {
				/* (the old one's part, or all that the new one lacks there) */
				const uint8_t *restrict s = share[k], *restrict t = there[k];
				uint8_t *restrict p = parts;

				for (uint32_t i = 0; i < w; i++) {
					const uint32_t q = s[i] * down >> 8, lack = 255 - (t[i] * new_down >> 8);

					p[i] = (uint8_t)(q > lack ? q : lack);
				}
				much_of = parts;
				down = 256;
			}

			sample_row(so, ts, rows, w, (oy + 0.5f) * rows - 0.5f, &co[k], n, k + 1, tmp, row_o);
			uint32_t i = 0;
#ifdef __aarch64__
			const uint16x8_t much = vdupq_n_u16((uint16_t)down);

			for (; i + 16 <= w; i += 16) {
				const uint8x16_t s = vld1q_u8(much_of + i), n16 = vld1q_u8(out + i), o16 = vld1q_u8(row_o + i);
				const uint8x8_t ql = vshrn_n_u16(vmulq_u16(vmovl_u8(vget_low_u8(s)), much), 8),
				    qh = vshrn_n_u16(vmulq_u16(vmovl_high_u8(s), much), 8);
				/* n * (256 - q) + o * q */
				const uint16x8_t l = vmlsl_u8(vmlal_u8(vshll_n_u8(vget_low_u8(n16), 8), vget_low_u8(o16), ql), vget_low_u8(n16), ql),
				    h = vmlsl_u8(vmlal_u8(vshll_n_u8(vget_high_u8(n16), 8), vget_high_u8(o16), qh), vget_high_u8(n16), qh);

				vst1q_u8(out + i, vrshrn_high_n_u16(vrshrn_n_u16(l, 8), h, 8));
			}
#endif
			for (; i < w; i++) {
				const uint32_t q = much_of[i] * down >> 8;

				out[i] = (uint8_t)((out[i] * (256 - q) + row_o[i] * q + 128) >> 8);
			}
		}
	}
	free(room);
}
