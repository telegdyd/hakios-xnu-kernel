/*
 * camera_merge: several RAW10 frames of one scene made into one with less noise.
 *
 * The first frame is the picture; the others only lend it light. Each is laid over it in tiles, by whole 2x2 cells (so
 * that the colours stay in their places), and counts, block by block, only where it differs from the first by no more
 * than noise does. What moved is therefore the first frame's alone: noisier there, never doubled. How much noise there
 * is, is read from the frames themselves, so no sensor has to be described.
 *
 * Of a cell the sum of its four values is looked at ("grey", half the size). The result goes in the first frame's place.
 */
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "camera_merge.h"

/* (MERGE_PLAIN: without the vectors, to compare with) */
#if defined(__ARM_NEON) && defined(__aarch64__) && !defined(MERGE_PLAIN)
#include <arm_neon.h>
#define VECTORS 1
#else
#define VECTORS 0
#endif

#define BLOCK   8               /* a weight's square, in cells */
#define TILE    32              /* a displacement's */
#define BINS    16
#define WIDEST  2880            /* cells in a line */
#define FULL    16              /* the weight of a frame that is the same but for its noise */

struct plane { int w, h; uint16_t *p; };
struct shift { int16_t x, y; };

struct merge {
	const struct hakios_camera_frame *f;
	uint8_t *const *raw;
	int n, w, h, bw, bh, tw, th;    /* frames; cells; blocks; tiles */
	float lift;
	struct plane grey[MERGE_MAX], small[MERGE_MAX], tiny[MERGE_MAX];
	struct shift whole[MERGE_MAX], exact[MERGE_MAX], *tile[MERGE_MAX]; /* (whole: in small's cells) */
	float *mean, *fine;             /* the first frame's blocks: level, noise of the finest detail */
	float *off[MERGE_MAX], *var[MERGE_MAX]; /* the others' against it: difference of level, variance of the difference */
	uint8_t *weight[MERGE_MAX];
	float noise0, noise1;           /* the variance of a difference at level x: noise0 + noise1 x */
};

static void
unpack(const uint8_t *g, int w, uint16_t *out)
{
	int x = 0;

#if VECTORS
	/* (the last eight one by one: sixteen bytes are read of their ten) */
	static const uint8_t high[16] = { 0, 255, 1, 255, 2, 255, 3, 255, 5, 255, 6, 255, 7, 255, 8, 255 };
	static const uint8_t low_bits[16] = { 4, 255, 4, 255, 4, 255, 4, 255, 9, 255, 9, 255, 9, 255, 9, 255 };
	static const int16_t down[8] = { 0, -2, -4, -6, 0, -2, -4, -6 };
	const uint8x16_t hi = vld1q_u8(high), lo = vld1q_u8(low_bits);
	const int16x8_t by = vld1q_s16(down);

	for (; x + 16 <= w; x += 8, g += 10) {
		const uint8x16_t v = vld1q_u8(g);
		const uint16x8_t two = vandq_u16(vshlq_u16(vreinterpretq_u16_u8(vqtbl1q_u8(v, lo)), by), vdupq_n_u16(3));

		vst1q_u16(out + x, vsliq_n_u16(two, vreinterpretq_u16_u8(vqtbl1q_u8(v, hi)), 2));
	}
#endif
	for (; x < w; x += 4, g += 5) {
		out[x] = (uint16_t)(g[0] << 2 | (g[4] & 3));
		out[x + 1] = (uint16_t)(g[1] << 2 | (g[4] >> 2 & 3));
		out[x + 2] = (uint16_t)(g[2] << 2 | (g[4] >> 4 & 3));
		out[x + 3] = (uint16_t)(g[3] << 2 | g[4] >> 6);
	}
}

static void
pack(const uint16_t *line, int w, uint8_t *g)
{
	int x = 0;

#if VECTORS
	static const int16_t up[8] = { 0, 2, 4, 6, 0, 2, 4, 6 };
	static const uint8_t order[16] = { 0, 1, 2, 3, 8, 4, 5, 6, 7, 9, 255, 255, 255, 255, 255, 255 };

	for (; x + 8 <= w; x += 8, g += 10) {
		const uint16x8_t v = vld1q_u16(line + x);
		uint16x8_t two = vshlq_u16(vandq_u16(v, vdupq_n_u16(3)), vld1q_s16(up));

		two = vpaddq_u16(two, two);
		two = vpaddq_u16(two, two);
		const uint8x16_t ten = vqtbl1q_u8(vcombine_u8(vshrn_n_u16(v, 2), vmovn_u16(two)), vld1q_u8(order));

		vst1_u8(g, vget_low_u8(ten));
		vst1q_lane_u8(g + 8, ten, 8);
		vst1q_lane_u8(g + 9, ten, 9);
	}
#endif
	for (; x < w; x += 4, g += 5) {
		g[0] = (uint8_t)(line[x] >> 2);
		g[1] = (uint8_t)(line[x + 1] >> 2);
		g[2] = (uint8_t)(line[x + 2] >> 2);
		g[3] = (uint8_t)(line[x + 3] >> 2);
		g[4] = (uint8_t)((line[x] & 3) | (line[x + 1] & 3) << 2 | (line[x + 2] & 3) << 4 | (line[x + 3] & 3) << 6);
	}
}

static void
quarter(const struct plane *from, struct plane *to)
{
	for (int y = 0; y < to->h; y++) {
		for (int x = 0; x < to->w; x++) {
			uint32_t sum = 8;
			for (int j = 0; j < 4; j++) {
				const uint16_t *l = from->p + (size_t)(y * 4 + j) * from->w + x * 4;
				sum += l[0] + l[1] + l[2] + l[3];
			}
			to->p[(size_t)y * to->w + x] = (uint16_t)(sum >> 4);
		}
	}
}

static void
make_grey(void *context, size_t k)
{
	struct merge *m = context;
	uint16_t *a = malloc((size_t)m->w * 4 * sizeof(*a)), *b = a + m->w * 2;

	if (a == NULL) {
		memset(m->grey[k].p, 0, (size_t)m->w * m->h * 2);       /* (like nothing: the frame gets no weight) */
	}
	for (int y = 0; a != NULL && y < m->h; y++) {
		const uint8_t *line = m->raw[k] + (size_t)y * 2 * m->f->stride;
		uint16_t *out = m->grey[k].p + (size_t)y * m->w;

		unpack(line, m->w * 2, a);
		unpack(line + m->f->stride, m->w * 2, b);
		int x = 0;
#if VECTORS
		for (; x + 8 <= m->w; x += 8) {
			vst1q_u16(out + x, vaddq_u16(vpaddq_u16(vld1q_u16(a + 2 * x), vld1q_u16(a + 2 * x + 8)),
			    vpaddq_u16(vld1q_u16(b + 2 * x), vld1q_u16(b + 2 * x + 8))));
		}
#endif
		for (; x < m->w; x++) {
			out[x] = (uint16_t)(a[2 * x] + a[2 * x + 1] + b[2 * x] + b[2 * x + 1]);
		}
	}
	free(a);
	quarter(&m->grey[k], &m->small[k]);
	quarter(&m->small[k], &m->tiny[k]);
}

/*
 * The mean difference of a rectangle of a (every step-th line of it) and the same of b moved by (dx, dy), of what lies in
 * both; huge: too little does.
 */
static float
difference(const struct plane *a, const struct plane *b, int x0, int y0, int x1, int y1, int step, int dx, int dy)
{
	const int whole = (x1 - x0) * (y1 - y0);
	uint64_t sum = 0;

	x0 = x0 < -dx ? -dx : x0;
	y0 = y0 < -dy ? -dy : y0;
	x1 = x1 > b->w - dx ? b->w - dx : x1;
	y1 = y1 > b->h - dy ? b->h - dy : y1;
	if (x1 <= x0 || y1 <= y0 || (x1 - x0) * (y1 - y0) * 2 < whole) {
		return 1e9f;
	}
	int lines = 0;
	for (int y = y0; y < y1; y += step, lines++) {
		const uint16_t *p = a->p + (size_t)y * a->w, *q = b->p + (size_t)(y + dy) * b->w + dx;
		uint32_t line = 0;
		int x = x0;

#if VECTORS
		uint32x4_t four = vdupq_n_u32(0);
		for (; x + 8 <= x1; x += 8) {
			four = vpadalq_u16(four, vabdq_u16(vld1q_u16(p + x), vld1q_u16(q + x)));
		}
		line = vaddvq_u32(four);
#endif
		for (; x < x1; x++) {
			int d = p[x] - q[x];
			line += (uint32_t)(d < 0 ? -d : d);
		}
		sum += line;
	}
	return (float)sum / (float)((x1 - x0) * lines);
}

/* the best displacement within reach of `from`; `from` itself unless another is clearly better (flat tiles only have noise) */
static struct shift
search(const struct plane *a, const struct plane *b, int x0, int y0, int x1, int y1, int step, struct shift from,
    int reach)
{
	struct shift best = from;
	float least = difference(a, b, x0, y0, x1, y1, step, from.x, from.y) * 0.98f;

	for (int dy = -reach; dy <= reach; dy++) {
		for (int dx = -reach; dx <= reach; dx++) {
			float d = difference(a, b, x0, y0, x1, y1, step, from.x + dx, from.y + dy);
			if (d < least) {
				least = d;
				best = (struct shift){ (int16_t)(from.x + dx), (int16_t)(from.y + dy) };
			}
		}
	}
	return best;
}

static struct shift
finer(struct shift s)
{
	return (struct shift){ (int16_t)(s.x * 4), (int16_t)(s.y * 4) };
}

static void
align_whole(void *context, size_t i)
{
	struct merge *m = context;
	const size_t k = i + 1;
	struct shift s = search(&m->tiny[0], &m->tiny[k], 0, 0, m->tiny[0].w, m->tiny[0].h, 1, (struct shift){ 0, 0 }, 6);

	m->whole[k] = search(&m->small[0], &m->small[k], 0, 0, m->small[0].w, m->small[0].h, 1, finer(s), 3);
	/* (to the cell, for the tiles that have nothing of their own to go by; 1 line in 16 of the whole is plenty) */
	m->exact[k] = search(&m->grey[0], &m->grey[k], 0, 0, m->w, m->h, 16, finer(m->whole[k]), 3);
}

static int
low(int a, int b)
{
	return a < b ? a : b;
}

/* one row of tiles of one frame: where they went, and how their blocks differ from the first's */
static void
align_row(void *context, size_t i)
{
	struct merge *m = context;
	const int k = (int)(i / (size_t)m->th) + 1, ty = (int)(i % (size_t)m->th);
	const struct plane *a = &m->grey[0], *b = &m->grey[k];

	for (int tx = 0; tx < m->tw; tx++) {
		const int x0 = tx * TILE, y0 = ty * TILE, x1 = low(x0 + TILE, m->w), y1 = low(y0 + TILE, m->h);
		/* (with half a tile around it: more to go by) */
		struct shift s = search(&m->small[0], &m->small[k], x0 / 4 > 4 ? x0 / 4 - 4 : 0, y0 / 4 > 4 ? y0 / 4 - 4 : 0,
		    low(x1 / 4 + 4, m->small[0].w), low(y1 / 4 + 4, m->small[0].h), 1, m->whole[k], 3);

		s = search(a, b, x0, y0, x1, y1, 2, finer(s), 3);       /* (every other line: grey's noise is a quarter as it is) */
		if (difference(a, b, x0, y0, x1, y1, 1, m->exact[k].x, m->exact[k].y) * 0.95f <=
		    difference(a, b, x0, y0, x1, y1, 1, s.x, s.y)) {
			s = m->exact[k];
		}
		m->tile[k][ty * m->tw + tx] = s;
		for (int by = y0 / BLOCK; by * BLOCK < y1; by++) {
			for (int bx = x0 / BLOCK; bx * BLOCK < x1; bx++) {
				const size_t at = (size_t)by * m->bw + bx;
				const int cx = low(bx * BLOCK, m->w - BLOCK), cy = low(by * BLOCK, m->h - BLOCK);
				int32_t sum = 0;
				int64_t squares = 0;

				if (cx + s.x < 0 || cy + s.y < 0 || cx + s.x + BLOCK > m->w || cy + s.y + BLOCK > m->h ||
				    bx * BLOCK + s.x + BLOCK > m->w || by * BLOCK + s.y + BLOCK > m->h) {
					m->var[k][at] = -1;     /* (not in that frame) */
					continue;
				}
#if VECTORS
				int32x4_t sums = vdupq_n_s32(0), of_squares = sums;
#endif
				for (int y = cy; y < cy + BLOCK; y++) {
					const uint16_t *p = a->p + (size_t)y * a->w + cx, *q = b->p + (size_t)(y + s.y) * b->w + cx + s.x;
#if VECTORS
					_Static_assert(BLOCK == 8, "a vector's");
					const int16x8_t d = vreinterpretq_s16_u16(vsubq_u16(vld1q_u16(q), vld1q_u16(p)));
					sums = vpadalq_s16(sums, d);
					of_squares = vmlal_high_s16(vmlal_s16(of_squares, vget_low_s16(d), vget_low_s16(d)), d, d);
#else
					for (int x = 0; x < BLOCK; x++) {
						int d = q[x] - p[x];
						sum += d;
						squares += d * d;
					}
#endif
				}
#if VECTORS
				sum = vaddvq_s32(sums);
				squares = vaddlvq_s32(of_squares);
#endif
				float off = (float)sum / (BLOCK * BLOCK);
				m->off[k][at] = off;
				m->var[k][at] = (float)squares / (BLOCK * BLOCK) - off * off;
			}
		}
	}
}

static void
measure_row(void *context, size_t by)
{
	struct merge *m = context;

	for (int bx = 0; bx < m->bw; bx++) {
		const int cx = low(bx * BLOCK, m->w - BLOCK), cy = low((int)by * BLOCK, m->h - BLOCK);
		uint32_t sum = 0;
		float fine = 0;

		for (int y = cy; y < cy + BLOCK; y += 2) {
			const uint16_t *p = m->grey[0].p + (size_t)y * m->w + cx, *q = p + m->w;
			for (int x = 0; x < BLOCK; x += 2) {
				float d = (float)(p[x] - p[x + 1] - q[x] + q[x + 1]);
				sum += p[x] + p[x + 1] + q[x] + q[x + 1];
				fine += d * d;
			}
		}
		m->mean[by * m->bw + bx] = (float)sum / (BLOCK * BLOCK);
		m->fine[by * m->bw + bx] = fine / (BLOCK * BLOCK / 4) / 2;      /* (four values' noise; a difference has two's) */
	}
}

static int
compare(const void *a, const void *b)
{
	const float x = *(const float *)a, y = *(const float *)b;

	return x < y ? -1 : x > y;
}

/*
 * The noise by level: a line through the quiet fifth of the blocks at each level (the rest has moved, or has detail).
 * Detail within the first frame bounds it, so that a scene where everything moved is not taken for a noisy one.
 */
static bool
measure_noise(struct merge *m)
{
	const size_t blocks = (size_t)m->bw * m->bh, room = 4096;
	const float black = 4.0f * m->f->black, top = 4 * 1023 - black;
	float *v = malloc(2 * room * sizeof(*v)), s = 0, sx = 0, sy = 0, sxx = 0, sxy = 0;

	if (v == NULL) {
		return false;
	}
	for (int bin = 0; bin < BINS; bin++) {
		const float from = top * 0.9f * bin / BINS, to = top * 0.9f * (bin + 1) / BINS;
		size_t moving = 0, still = 0;
		float level = 0;

		/* (a prime step: a sample from all over the picture) */
		for (size_t i = 0, at = 0; i < blocks && still < room; i++, at = (at + 7919) % blocks) {
			float x = m->mean[at] - black;
			const int k = 1 + (int)(i % (size_t)(m->n - 1));

			if ((x < from && bin > 0) || x >= to) {
				continue;
			}
			level += x;
			v[room + still++] = m->fine[at];
			if (m->var[k][at] >= 0) {
				v[moving++] = m->var[k][at];
			}
		}
		if (moving < 64) {
			continue;
		}
		level /= still;
		qsort(v, moving, sizeof(*v), compare);
		qsort(v + room, still, sizeof(*v), compare);
		/* (what the quiet fifth of 64 and of 16 samples is below the truth) */
		float a = v[moving / 5] * 1.17f, b = v[room + still / 5] * 1.45f, noise = a < b * 1.3f ? a : b * 1.3f;
		float share = (float)moving / (noise * noise + 1);

		s += share;
		sx += share * level;
		sy += share * noise;
		sxx += share * level * level;
		sxy += share * level * noise;
	}
	free(v);
	if (s <= 0) {
		return false;
	}
	const float spread = s * sxx - sx * sx;
	m->noise1 = spread > 1e-3f * s * sxx ? (s * sxy - sx * sy) / spread : 0;
	m->noise1 = m->noise1 > 0 ? m->noise1 : 0;
	m->noise0 = (sy - m->noise1 * sx) / s;
	m->noise0 = m->noise0 > 1 ? m->noise0 : 1;
	return true;
}

/* one frame's weights */
static void
weigh(void *context, size_t i)
{
	struct merge *m = context;
	const size_t k = i + 1, blocks = (size_t)m->bw * m->bh;
	const float black = 4.0f * m->f->black;
	float *r = m->var[k];

	for (size_t at = 0; at < blocks; at++) {
		if (r[at] < 0) {
			r[at] = 1e9f;
			continue;
		}
		float x = m->mean[at] - black;
		x = x > 0 ? x : 0;
		float noise = m->noise0 + m->noise1 * x;
		/* (2 % of the level is let be: lamps on the mains flicker) */
		float off = fabsf(m->off[k][at]) - 0.02f * x;
		float level = off > 0 ? off * off * (BLOCK * BLOCK) / (6 * noise) : 0, detail = r[at] / noise;

		r[at] = detail > level ? detail : level;
	}
	/* (the worst around: the weights are drawn smoothly from block to block, and what moved ends within its neighbours) */
	for (int by = 0; by < m->bh; by++) {
		for (int bx = 0; bx < m->bw; bx++) {
			float worst = 0;

			for (int y = by > 0 ? by - 1 : 0; y <= by + 1 && y < m->bh; y++) {
				for (int x = bx > 0 ? bx - 1 : 0; x <= bx + 1 && x < m->bw; x++) {
					worst = r[(size_t)y * m->bw + x] > worst ? r[(size_t)y * m->bw + x] : worst;
				}
			}
			float w = (3.2f - worst) / (3.2f - 1.8f);
			m->weight[k][(size_t)by * m->bw + bx] = w <= 0 ? 0 : w >= 1 ? FULL : (uint8_t)(w * FULL + 0.5f);
		}
	}
}

/* one row of blocks of the result, over the first frame's lines */
static void
draw_row(void *context, size_t by)
{
	struct merge *m = context;
	const int w = m->w, y0 = (int)by * BLOCK, y1 = low(y0 + BLOCK, m->h);
	const float black = (float)m->f->black;
	/* (80 KB, on the stack: a row that got no memory would be darker than the rest by lift) */
	float sum[WIDEST * 2], of[WIDEST], share[WIDEST];
	uint16_t line[WIDEST * 2];

	for (int y = y0 * 2; y < y1 * 2; y++) {
		const int cell = y / 2;
		/* (between the middles of the blocks) */
		const float v = ((float)(cell - y0) + 0.5f) / BLOCK - 0.5f;
		const int other = v < 0 ? (by > 0 ? (int)by - 1 : 0) : low((int)by + 1, m->bh - 1);
		const float down = fabsf(v);
		uint8_t *first = m->raw[0] + (size_t)y * m->f->stride;

		unpack(first, w * 2, line);
		for (int x = 0; x < w * 2; x++) {
			sum[x] = line[x] * (float)FULL;
		}
		for (int x = 0; x < w; x++) {
			of[x] = FULL;
		}
		for (int k = 1; k < m->n; k++) {
			const uint8_t *here = m->weight[k] + by * m->bw, *next = m->weight[k] + (size_t)other * m->bw;
			const struct shift *tiles = m->tile[k] + (size_t)(y0 / TILE) * m->tw;
			int have = -1;

			for (int bx = 0; bx < m->bw; bx++) {
				const struct shift s = tiles[bx * BLOCK / TILE];
				const int x0 = bx * BLOCK, x1 = low(x0 + BLOCK, w), before = bx > 0 ? bx - 1 : 0, after = low(bx + 1, m->bw - 1);

				if (here[bx] == 0) {
					continue;
				}
				if (have != y + 2 * s.y) {
					have = y + 2 * s.y;
					unpack(m->raw[k] + (size_t)have * m->f->stride, w * 2, line);
				}
				const float c = here[bx] + (next[bx] - here[bx]) * down;
				const float l = here[before] + (next[before] - here[before]) * down;
				const float r = here[after] + (next[after] - here[after]) * down;
				int x = x0;
#if VECTORS
				if (x1 - x0 == BLOCK) {
					static const float left[4] = { 0.4375f, 0.3125f, 0.1875f, 0.0625f }, right[4] = { 0.0625f, 0.1875f, 0.3125f, 0.4375f };
					const float32x4_t g[2] = { vfmaq_n_f32(vdupq_n_f32(c), vld1q_f32(left), l - c),
						vfmaq_n_f32(vdupq_n_f32(c), vld1q_f32(right), r - c) };

					for (int i = 0; i < 2; i++, x += 4) {
						const uint16x8_t v = vld1q_u16(line + 2 * (x + s.x));
						float *to = sum + 2 * x;

						vst1q_f32(to, vfmaq_f32(vld1q_f32(to), vcvtq_f32_u32(vmovl_u16(vget_low_u16(v))), vzip1q_f32(g[i], g[i])));
						vst1q_f32(to + 4, vfmaq_f32(vld1q_f32(to + 4), vcvtq_f32_u32(vmovl_high_u16(v)), vzip2q_f32(g[i], g[i])));
						vst1q_f32(of + x, vaddq_f32(vld1q_f32(of + x), g[i]));
					}
				}
#endif
				for (; x < x1; x++) {
					const float u = ((float)(x - x0) + 0.5f) / BLOCK - 0.5f, g = u < 0 ? c + (l - c) * -u : c + (r - c) * u;
					sum[2 * x] += g * line[2 * (x + s.x)];
					sum[2 * x + 1] += g * line[2 * (x + s.x) + 1];
					of[x] += g;
				}
			}
		}
		for (int x = 0; x < w; x++) {
			share[x] = m->lift / of[x];
		}
		int x = 0;
#if VECTORS
		const float32x4_t add = vdupq_n_f32(-black * m->lift + black + 0.5f);
		for (; x + 8 <= w * 2; x += 8) {
			const float32x4_t each = vld1q_f32(share + x / 2);
			/* (what is under 0 becomes 0) */
			const uint32x4_t a = vcvtq_u32_f32(vfmaq_f32(add, vld1q_f32(sum + x), vzip1q_f32(each, each)));
			const uint32x4_t b = vcvtq_u32_f32(vfmaq_f32(add, vld1q_f32(sum + x + 4), vzip2q_f32(each, each)));

			vst1q_u16(line + x, vminq_u16(vqmovn_high_u32(vqmovn_u32(a), b), vdupq_n_u16(1023)));
		}
#endif
		for (; x < w * 2; x++) {
			float p = sum[x] * share[x / 2] - black * m->lift + black + 0.5f;
			line[x] = (uint16_t)(p < 0 ? 0 : p > 1023 ? 1023 : p);
		}
		pack(line, w * 2, first);
	}
}

float
merge_raw(const struct hakios_camera_frame *f, uint8_t *const raw[], int n, float lift, merge_each each)
{
	struct merge m = { .f = f, .raw = raw, .n = n, .lift = lift, .w = (int)f->width / 2, .h = (int)f->height / 2 };
	float used = 0;

	if (n < 2 || n > MERGE_MAX || lift < 1 || f->format != 1 || f->width % 8 != 0 || f->height % 2 != 0 || m.w < 128 || m.w > WIDEST || m.h < 128 ||
	    f->stride < f->width / 4 * 5) {
		return 0;
	}
	m.bw = (m.w + BLOCK - 1) / BLOCK;
	m.bh = (m.h + BLOCK - 1) / BLOCK;
	m.tw = (m.w + TILE - 1) / TILE;
	m.th = (m.h + TILE - 1) / TILE;

	const size_t blocks = (size_t)m.bw * m.bh, tiles = (size_t)m.tw * m.th, grey = (size_t)m.w * m.h;
	const size_t small = (size_t)(m.w / 4) * (m.h / 4), tiny = (size_t)(m.w / 16) * (m.h / 16);
	const size_t one = blocks * 2 * sizeof(float) + tiles * sizeof(struct shift) + (grey + small + tiny) * 2 + blocks;
	uint8_t *room = malloc(one * n), *at = room;

	if (room == NULL) {
		return 0;
	}
	/* (in order of alignment: all the floats, then the pairs, then the bytes) */
	for (int k = 0; k < n; k++, at += blocks * 2 * sizeof(float)) {
		m.off[k] = (float *)(void *)at;
		m.var[k] = m.off[k] + blocks;
	}
	m.mean = m.off[0];
	m.fine = m.var[0];
	for (int k = 0; k < n; k++, at += tiles * sizeof(struct shift)) {
		m.tile[k] = (struct shift *)(void *)at;
	}
	for (int k = 0; k < n; k++, at += (grey + small + tiny) * 2) {
		m.grey[k] = (struct plane){ m.w, m.h, (uint16_t *)(void *)at };
		m.small[k] = (struct plane){ m.w / 4, m.h / 4, m.grey[k].p + grey };
		m.tiny[k] = (struct plane){ m.w / 16, m.h / 16, m.small[k].p + small };
	}
	for (int k = 0; k < n; k++, at += blocks) {
		m.weight[k] = at;
	}
	each((size_t)n, &m, make_grey);
	each((size_t)n - 1, &m, align_whole);
	each((size_t)(n - 1) * m.th, &m, align_row);
	each((size_t)m.bh, &m, measure_row);
	if (measure_noise(&m)) {
		each((size_t)n - 1, &m, weigh);
		each((size_t)m.bh, &m, draw_row);
		uint64_t sum = 0;
		for (int k = 1; k < n; k++) {
			for (size_t i = 0; i < blocks; i++) {
				sum += m.weight[k][i];
			}
		}
		used = 1 + (float)sum / (FULL * (float)blocks);
	}
	free(room);
	return used;
}

/* ---- a finer picture -------------------------------------------------------------------------------- */

/*
 * Each frame's displacement is found to a small part of a pixel, tile by tile (Lucas and Kanade's way, over what the search
 * by whole cells has found), and drawn towards one plain motion of the whole frame where a tile has little to go by. Then each
 * pixel of the finer picture is the mean of all the frames' pixels of its colour around its place, the near ones counting
 * most; a frame counts, four cells by four, where it shows what the first does. Where none does, the first frame's own are
 * drawn out more widely, which is as fine as one frame can be.
 */
#define SPOT    4               /* a weight's square here, in cells */
#define STEP    16              /* pixels of a finer line that share a displacement */
#define LINES   10              /* unpacked lines kept of each frame */
#define ALONE   0.4f            /* the weight of the first frame's wider mean */

struct large {
	struct merge m;
	const struct hakios_camera_frame *to;
	uint8_t *out;
	uint16_t *soft[MERGE_MAX];      /* grey under 1 2 1 by 1 2 1: 16 times its values */
	float *dx[MERGE_MAX], *dy[MERGE_MAX]; /* the tiles' displacements, in cells */
	float *sure[MERGE_MAX];         /* what a tile has to go by: gradients' squares xx, xy, yy */
	float plain[MERGE_MAX][2][3];   /* the whole frame's: 1, x, y (from its middle, in cells) */
	uint8_t *spot[MERGE_MAX];
	int sw, sh;
	bool wide;                      /* much finer than the frames: each pixel drawn out, or their own pattern shows */
	bool failed;
};

static void
soften_rows(void *context, size_t i)
{
	struct large *l = context;
	const int w = l->m.w, h = l->m.h, k = (int)(i / (size_t)l->m.th), from = (int)(i % (size_t)l->m.th) * TILE;

	for (int y = from; y < from + TILE && y < h; y++) {
		const uint16_t *b = l->m.grey[k].p + (size_t)y * w, *a = y > 0 ? b - w : b, *c = y + 1 < h ? b + w : b;
		uint16_t *to = l->soft[k] + (size_t)y * w;

		for (int x = 1; x + 1 < w; x++) {
			to[x] = (uint16_t)(a[x - 1] + c[x - 1] + a[x + 1] + c[x + 1] + 2 * (b[x - 1] + b[x + 1] + a[x] + c[x]) + 4 * b[x]);
		}
		to[0] = to[1];
		to[w - 1] = to[w - 2];
	}
}

/* a tile's displacement to a part of a cell; the tile and half another around it */
static void
exact_tile(struct large *l, int k, int tx, int ty)
{
	const struct merge *m = &l->m;
	const int w = m->w, h = m->h, at = ty * m->tw + tx;
	const struct shift s = m->tile[k][at];
	const uint16_t *a = l->soft[0], *b = l->soft[k];
	float dx = s.x, dy = s.y, *sure = l->sure[k] + 3 * at;

	for (int pass = 0; pass < 4; pass++) {
		const int ix = (int)floorf(dx), iy = (int)floorf(dy);
		const float fx = dx - ix, fy = dy - iy;
		const float w00 = (1 - fx) * (1 - fy), w10 = fx * (1 - fy), w01 = (1 - fx) * fy, w11 = fx * fy;
		int x0 = tx * TILE - TILE / 2, y0 = ty * TILE - TILE / 2, x1 = x0 + 2 * TILE, y1 = y0 + 2 * TILE;
		float xx = 0, xy = 0, yy = 0, ex = 0, ey = 0;

		x0 = x0 < 1 ? 1 : x0;
		x0 = x0 + ix < 0 ? -ix : x0;
		y0 = y0 < 1 ? 1 : y0;
		y0 = y0 + iy < 0 ? -iy : y0;
		x1 = low(low(x1, w - 1), w - 1 - ix);
		y1 = low(low(y1, h - 1), h - 1 - iy);
		if (x1 - x0 < TILE / 2 || y1 - y0 < TILE / 2) {
			break;
		}
		for (int y = y0; y < y1; y += 2) {
			const uint16_t *p = a + (size_t)y * w, *q = b + (ptrdiff_t)(y + iy) * w + ix, *r = q + w;

			int x = x0;
#if VECTORS
			float32x4_t sxx = vdupq_n_f32(0), sxy = sxx, syy = sxx, sex = sxx, sey = sxx;

			for (; x + 8 <= x1; x += 8) {
				const uint16x8_t here = vld1q_u16(p + x), q0 = vld1q_u16(q + x), q1 = vld1q_u16(q + x + 1), r0 = vld1q_u16(r + x),
				    r1 = vld1q_u16(r + x + 1);
				const int32x4_t across[2] = { vreinterpretq_s32_u32(vsubl_u16(vld1_u16(p + x + 1), vld1_u16(p + x - 1))),
					vreinterpretq_s32_u32(vsubl_u16(vld1_u16(p + x + 5), vld1_u16(p + x + 3))) };
				const int32x4_t along[2] = { vreinterpretq_s32_u32(vsubl_u16(vld1_u16(p + x + w), vld1_u16(p + x - w))),
					vreinterpretq_s32_u32(vsubl_u16(vld1_u16(p + x + w + 4), vld1_u16(p + x - w + 4))) };

				for (int half = 0; half < 2; half++) {
#define FLOATS(v) vcvtq_f32_u32(vmovl_u16(half == 0 ? vget_low_u16(v) : vget_high_u16(v)))
					const float32x4_t gx = vmulq_n_f32(vcvtq_f32_s32(across[half]), 1 / 32.0f);
					const float32x4_t gy = vmulq_n_f32(vcvtq_f32_s32(along[half]), 1 / 32.0f);
					float32x4_t e = vfmsq_n_f32(FLOATS(here), FLOATS(q0), w00);

					e = vfmsq_n_f32(e, FLOATS(q1), w10);
					e = vfmsq_n_f32(e, FLOATS(r0), w01);
					e = vmulq_n_f32(vfmsq_n_f32(e, FLOATS(r1), w11), 1 / 16.0f);
#undef FLOATS
					sxx = vfmaq_f32(sxx, gx, gx);
					sxy = vfmaq_f32(sxy, gx, gy);
					syy = vfmaq_f32(syy, gy, gy);
					sex = vfmaq_f32(sex, gx, e);
					sey = vfmaq_f32(sey, gy, e);
				}
			}
			xx += vaddvq_f32(sxx);
			xy += vaddvq_f32(sxy);
			yy += vaddvq_f32(syy);
			ex += vaddvq_f32(sex);
			ey += vaddvq_f32(sey);
#endif
			for (; x < x1; x++) {
				const float gx = ((float)p[x + 1] - p[x - 1]) * (1 / 32.0f), gy = ((float)p[x + w] - p[x - w]) * (1 / 32.0f);
				const float e = (p[x] - (w00 * q[x] + w10 * q[x + 1] + w01 * r[x] + w11 * r[x + 1])) * (1 / 16.0f);

				xx += gx * gx;
				xy += gx * gy;
				yy += gy * gy;
				ex += gx * e;
				ey += gy * e;
			}
		}
		sure[0] = xx;
		sure[1] = xy;
		sure[2] = yy;
		/* (a little held back: a tile of one edge's direction goes nowhere along it) */
		const float hold = 1e-3f * (xx + yy) + 1, d = (xx + hold) * (yy + hold) - xy * xy;
		const float mx = ((yy + hold) * ex - xy * ey) / d, my = ((xx + hold) * ey - xy * ex) / d;

		dx += mx;
		dy += my;
		if (fabsf(dx - s.x) > 1.5f || fabsf(dy - s.y) > 1.5f || !(d > 0)) {
			dx = s.x;
			dy = s.y;
			sure[0] = sure[1] = sure[2] = 0;
			break;
		}
		if (fabsf(mx) + fabsf(my) < 0.004f) {
			break;
		}
	}
	l->dx[k][at] = dx;
	l->dy[k][at] = dy;
}

static void
exact_row(void *context, size_t i)
{
	struct large *l = context;
	const int th = l->m.th, k = (int)(i / (size_t)th) + 1, ty = (int)(i % (size_t)th);

	for (int tx = 0; tx < l->m.tw; tx++) {
		exact_tile(l, k, tx, ty);
	}
}

/* three unknowns of a symmetric system; false: there is no one answer */
static bool
solve3(double a[3][4], float out[3])
{
	for (int i = 0; i < 3; i++) {
		int p = i;

		for (int r = i + 1; r < 3; r++) {
			p = fabs(a[r][i]) > fabs(a[p][i]) ? r : p;
		}
		if (fabs(a[p][i]) < 1e-9) {
			return false;
		}
		for (int c = 0; c < 4; c++) {
			const double t = a[i][c];
			a[i][c] = a[p][c];
			a[p][c] = t;
		}
		for (int r = 0; r < 3; r++) {
			const double f = a[r][i] / a[i][i];

			for (int c = i; c < 4 && r != i; c++) {
				a[r][c] -= f * a[i][c];
			}
		}
	}
	for (int i = 0; i < 3; i++) {
		out[i] = (float)(a[i][3] / a[i][i]);
	}
	return true;
}

/* the frame's plain motion from its tiles', those that go another way left out; and the tiles held to it by what they lack */
static void
settle(void *context, size_t i)
{
	struct large *l = context;
	const struct merge *m = &l->m;
	const int k = (int)i + 1;
	float *dx = l->dx[k], *dy = l->dy[k], *sure = l->sure[k];
	const float mx = m->w / 2.0f, my = m->h / 2.0f;

	memset(l->plain[k], 0, sizeof(l->plain[k]));
	l->plain[k][0][0] = m->exact[k].x;
	l->plain[k][1][0] = m->exact[k].y;
	for (int pass = 0; pass < 6; pass++) {
		const float within = pass == 0 ? 2.0f : pass == 1 ? 1.0f : 0.4f;
		double a[2][3][4] = { 0 };

		for (int ty = 0; ty < m->th; ty++) {
			for (int tx = 0; tx < m->tw; tx++) {
				const int at = ty * m->tw + tx;
				const double c[3] = { 1, (tx + 0.5) * TILE - mx, (ty + 0.5) * TILE - my };
				const float ox = dx[at] - (float)(l->plain[k][0][0] + l->plain[k][0][1] * c[1] + l->plain[k][0][2] * c[2]);
				const float oy = dy[at] - (float)(l->plain[k][1][0] + l->plain[k][1][1] * c[1] + l->plain[k][1][2] * c[2]);
				/* (strong edges count no more than good ones) */
				const float weak = 0.5f * (sure[3 * at] + sure[3 * at + 2]) - sqrtf(0.25f * (sure[3 * at] - sure[3 * at + 2]) *
				    (sure[3 * at] - sure[3 * at + 2]) + sure[3 * at + 1] * sure[3 * at + 1]);
				const float full = 40 * m->noise0 + 2000, by = weak < 0 ? 0 : weak > full ? 1 : weak / full;
				const float t = 1 - (ox * ox + oy * oy) / (within * within);

				if (t <= 0 || by <= 0) {
					continue;
				}
				for (int r = 0; r < 3; r++) {
					for (int q = 0; q < 3; q++) {
						a[0][r][q] += by * t * c[r] * c[q];
						a[1][r][q] += by * t * c[r] * c[q];
					}
					a[0][r][3] += by * t * c[r] * dx[at];
					a[1][r][3] += by * t * c[r] * dy[at];
				}
			}
		}
		float to[2][3];
		if (a[0][0][0] < 6 || !solve3(a[0], to[0]) || !solve3(a[1], to[1])) {
			continue;
		}
		memcpy(l->plain[k], to, sizeof(to));
	}
	for (int ty = 0; ty < m->th; ty++) {
		for (int tx = 0; tx < m->tw; tx++) {
			const int at = ty * m->tw + tx;
			const float cx = (tx + 0.5f) * TILE - mx, cy = (ty + 0.5f) * TILE - my;
			const float px = l->plain[k][0][0] + l->plain[k][0][1] * cx + l->plain[k][0][2] * cy;
			const float py = l->plain[k][1][0] + l->plain[k][1][1] * cx + l->plain[k][1][2] * cy;
			/* (as sure of the plain motion as of a tile that is a tenth of a cell off: soft's noise is a seventh of grey's) */
			const float level = m->mean[(size_t)low(ty * TILE / BLOCK + 1, m->bh - 1) * m->bw + low(tx * TILE / BLOCK + 1, m->bw - 1)] -
			    4.0f * m->f->black;
			const float hold = (m->noise0 + m->noise1 * (level > 0 ? level : 0)) * 0.15f / (0.1f * 0.1f);
			const float xx = sure[3 * at], xy = sure[3 * at + 1], yy = sure[3 * at + 2];
			const float ox = dx[at] - px, oy = dy[at] - py, gx = xx * ox + xy * oy, gy = xy * ox + yy * oy;
			const float d = (xx + hold) * (yy + hold) - xy * xy;

			dx[at] = px + ((yy + hold) * gx - xy * gy) / d;
			dy[at] = py + ((xx + hold) * gy - xy * gx) / d;
		}
	}
}

/* a frame's displacement at a cell, between the middles of the tiles */
static void
displaced(const struct large *l, int k, float x, float y, float *dx, float *dy)
{
	const struct merge *m = &l->m;
	float u = x / TILE - 0.5f, v = y / TILE - 0.5f;

	u = u < 0 ? 0 : u > m->tw - 1 ? m->tw - 1 : u;
	v = v < 0 ? 0 : v > m->th - 1 ? m->th - 1 : v;
	const int i = low((int)u, m->tw - 2), j = low((int)v, m->th - 2), at = j * m->tw + i;
	const float a = u - i, b = v - j, c00 = (1 - a) * (1 - b), c10 = a * (1 - b), c01 = (1 - a) * b, c11 = a * b;

	*dx = l->dx[k][at] * c00 + l->dx[k][at + 1] * c10 + l->dx[k][at + m->tw] * c01 + l->dx[k][at + m->tw + 1] * c11;
	*dy = l->dy[k][at] * c00 + l->dy[k][at + 1] * c10 + l->dy[k][at + m->tw] * c01 + l->dy[k][at + m->tw + 1] * c11;
}

/* one row of a frame's weights: the worst cell of each, against what noise, an edge a little off and fine detail explain */
static void
trust_row(void *context, size_t i)
{
	struct large *l = context;
	const struct merge *m = &l->m;
	const int w = m->w, h = m->h, k = (int)(i / (size_t)l->sh) + 1, sy = (int)(i % (size_t)l->sh);
	const float black = 4.0f * m->f->black, n0 = 0.15f * m->noise0, n1 = 0.15f * m->noise1;
	const uint16_t *a = l->soft[0], *b = l->soft[k], *g = m->grey[0].p;
	uint8_t *to = l->spot[k] + (size_t)sy * l->sw;

	for (int sx = 0; sx < l->sw; sx++) {
		const int x0 = sx * SPOT, y0 = sy * SPOT, x1 = low(x0 + SPOT, w), y1 = low(y0 + SPOT, h);
		float dx, dy, worst = 0;

		displaced(l, k, x0 + SPOT / 2.0f, y0 + SPOT / 2.0f, &dx, &dy);
		const int ix = (int)floorf(dx), iy = (int)floorf(dy);
		const float fx = dx - ix, fy = dy - iy;

		if (x0 + ix < 1 || y0 + iy < 1 || x1 + ix + 1 >= w || y1 + iy + 1 >= h) {
			to[sx] = 0;
			continue;
		}
		for (int y = y0; y < y1; y++) {
			const uint16_t *p = a + (size_t)y * w, *q = b + (size_t)(y + iy) * w + ix, *r = q + w;
			const uint16_t *up = y > 0 ? p - w : p, *down = y + 1 < h ? p + w : p;

			for (int x = x0; x < x1; x++) {
				const int before = x > 0 ? x - 1 : x, after = x + 1 < w ? x + 1 : x;
				const float here = p[x] * (1 / 16.0f), there = ((q[x] * (1 - fx) + q[x + 1] * fx) * (1 - fy) + (r[x] * (1 - fx) + r[x + 1] * fx) * fy) *
				    (1 / 16.0f);
				const float gx = (float)(p[after] - p[before]) * (1 / 32.0f), gy = (float)(down[x] - up[x]) * (1 / 32.0f);
				const float level = here > black ? here - black : 0, noise = n0 + n1 * level, fine = g[(size_t)y * w + x] - here;
				/* (grey's own noise is in fine: some seven times soft's, half of it a frame's) */
				const float detail = fine * fine - 2 * noise > 0 ? fine * fine - 2 * noise : 0;
				/* (2 % of the level is let be: lamps on the mains flicker) */
				const float off = fabsf(there - here) - 0.01f * level, d = off > 0 ? off * off : 0;
				const float t = d / (noise + 0.04f * (gx * gx + gy * gy) + 0.15f * detail);

				worst = t > worst ? t : worst;
			}
		}
		const float t = (10 - worst) / (10 - 4);
		to[sx] = t <= 0 ? 0 : t >= 1 ? 255 : (uint8_t)(t * 255 + 0.5f);
	}
}

/* what moved reaches into its neighbours */
static void
trust_around(void *context, size_t i)
{
	struct large *l = context;
	const int k = (int)i + 1, w = l->sw, h = l->sh;
	uint8_t *p = l->spot[k], *was = malloc((size_t)w * h);

	if (was == NULL) {
		memset(p, 0, (size_t)w * h);
		return;
	}
	memcpy(was, p, (size_t)w * h);
	for (int y = 0; y < h; y++) {
		for (int x = 0; x < w; x++) {
			uint8_t least = 255;

			for (int v = y > 0 ? y - 1 : 0; v <= y + 1 && v < h; v++) {
				for (int u = x > 0 ? x - 1 : 0; u <= x + 1 && u < w; u++) {
					least = was[(size_t)v * w + u] < least ? was[(size_t)v * w + u] : least;
				}
			}
			p[(size_t)y * w + x] = least;
		}
	}
	free(was);
}

static float
trusted(const struct large *l, int k, float x, float y)
{
	float u = x / SPOT - 0.5f, v = y / SPOT - 0.5f;

	u = u < 0 ? 0 : u > l->sw - 1 ? l->sw - 1 : u;
	v = v < 0 ? 0 : v > l->sh - 1 ? l->sh - 1 : v;
	const int i = low((int)u, l->sw - 2), j = low((int)v, l->sh - 2);
	const uint8_t *p = l->spot[k] + (size_t)j * l->sw + i, *q = p + l->sw;
	const float a = u - i, b = v - j;

	return ((p[0] * (1 - a) + p[1] * a) * (1 - b) + (q[0] * (1 - a) + q[1] * a) * b) * (1 / 255.0f);
}

/* how much a pixel d away counts, d up to 2: a bell of 0.35 (wide: 0.7) of a pixel's spread, (1 - d d / 4) by powers */
static inline float
bell(float d, bool wide)
{
	float t = 1 - d * d * 0.25f;

	t = t > 0 ? t : 0;
	t *= t;
	t *= t;
	if (!wide) {
		t *= t;
		t *= t;
	}
	return t;
}

/* some lines of a frame, unpacked, from column `from' on */
struct lines {
	int from, count, at[LINES];
	uint16_t *line[LINES];
};

static const uint16_t *
line_of(const struct large *l, struct lines *c, int k, int y)
{
	const int slot = y % LINES;

	if (c->at[slot] != y) {
		c->at[slot] = y;
		unpack(l->m.raw[k] + (size_t)y * l->m.f->stride + c->from / 4 * 5, c->count, c->line[slot]);
	}
	return c->line[slot] - c->from;
}

/* where a frame's pixels for STEP places of a finer line are, and how far it is trusted at both ends of them */
struct step { float dx, dy, from, to; };

#define KEPT 4                  /* finer lines that share these */

#if VECTORS
/*
 * What eight places (every second one of STEP) take of eight columns of one colour, the same on KEPT lines: which column is on
 * their left and which on their right, and how much each counts. By half floats: a weight's error is under a hundredth, and it
 * is in the light and in the weights alike; the sums are whole floats.
 */
struct eight { uint8x16_t left, right; float16x8_t by_left, by_right, both; int from; };
#define HALVES __attribute__((target("fullfp16"), always_inline)) static inline

/* the first of them at column g, `by' columns apart; from < 0: not all of it is in the frame */
HALVES void
prepare(struct eight *e, float g, float by, bool wide, int columns, float trust, float more)
{
	static const float16_t count[8] = { 0, 1, 2, 3, 4, 5, 6, 7 };
	const int j = (int)(g + 4) - 4;

	/* (the eight reach over fewer than seven columns: what they and their neighbours need is in eight) */
	e->from = j < 0 || j + 8 > columns || by > 0.85f ? -1 : j;
	if (e->from < 0) {
		return;
	}
	const float16x8_t n = vld1q_f16(count), one = vdupq_n_f16(1);
	const float16x8_t at = vfmaq_n_f16(vdupq_n_f16((float16_t)(g - j)), n, (float16_t)by);
	const uint16x8_t whole = vcvtq_u16_f16(at);
	const float16x8_t f = vsubq_f16(at, vcvtq_f16_u16(whole)), back = vsubq_f16(one, f);
	const float16x8_t t = vfmaq_n_f16(vdupq_n_f16((float16_t)trust), n, (float16_t)more);
	float16x8_t wl = vfmsq_f16(one, f, f), wr = vfmsq_f16(one, back, back);

	for (int i = wide ? 2 : 4; i > 0; i--) {
		wl = vmulq_f16(wl, wl);
		wr = vmulq_f16(wr, wr);
	}
	e->by_left = vmulq_f16(wl, t);
	e->by_right = vmulq_f16(wr, t);
	e->both = vaddq_f16(e->by_left, e->by_right);
	e->left = vreinterpretq_u8_u16(vmlaq_n_u16(vdupq_n_u16(0x0100), whole, 0x0202));
	e->right = vaddq_u8(e->left, vdupq_n_u8(2));
}

/* two lines of a colour's plane, wa of the one and wb of the other */
HALVES void
add_eight(const struct eight *e, const uint16_t *a, const uint16_t *b, float16_t wa, float16_t wb, float *sum, float *of)
{
	const uint16x8_t above = vuzp1q_u16(vld1q_u16(a + 2 * e->from), vld1q_u16(a + 2 * e->from + 8));
	const uint16x8_t below = vuzp1q_u16(vld1q_u16(b + 2 * e->from), vld1q_u16(b + 2 * e->from + 8));
	const uint8x16_t line = vreinterpretq_u8_f16(vfmaq_n_f16(vmulq_n_f16(vcvtq_f16_u16(above), wa), vcvtq_f16_u16(below), wb));
	const float16x8_t light = vfmaq_f16(vmulq_f16(e->by_left, vreinterpretq_f16_u8(vqtbl1q_u8(line, e->left))), e->by_right,
	    vreinterpretq_f16_u8(vqtbl1q_u8(line, e->right)));
	const float16x8_t weight = vmulq_n_f16(e->both, wa + wb);

	vst1q_f32(sum, vaddq_f32(vld1q_f32(sum), vcvt_f32_f16(vget_low_f16(light))));
	vst1q_f32(sum + 4, vaddq_f32(vld1q_f32(sum + 4), vcvt_high_f32_f16(light)));
	vst1q_f32(of, vaddq_f32(vld1q_f32(of), vcvt_f32_f16(vget_low_f16(weight))));
	vst1q_f32(of + 4, vaddq_f32(vld1q_f32(of + 4), vcvt_high_f32_f16(weight)));
}
#endif

/* the same one by one: the first at pixel u, `by' pixels apart, of the plane that starts at qx */
static void
add_each(const uint16_t *a, const uint16_t *b, float wa, float wb, bool wide, int qx, int columns, float u, float by, float trust,
    float more, float *sum, float *of)
{
	for (int i = 0; i < STEP / 2; i++, u += by, trust += more) {
		const float g = (u - qx) * 0.5f;
		int j = (int)(g + 4) - 4;
		const float f = g - j;

		j = j < 0 ? 0 : j > columns - 2 ? columns - 2 : j;
		const int x = 2 * j + qx;
		const float wl = bell(2 * f, wide) * trust, wr = bell(2 - 2 * f, wide) * trust;

		sum[i] += wl * (wa * a[x] + wb * b[x]) + wr * (wa * a[x + 2] + wb * b[x + 2]);
		of[i] += (wl + wr) * (wa + wb);
	}
}

/* (a piece of the finer picture: so small that all that twelve frames have of it stays in a core's own cache) */
#define PIECE_WIDTH  256
#define PIECE_HEIGHT 64
#define PIECE_STEPS  (PIECE_WIDTH / STEP)

/* what a piece's lines have been given so far: of each line the even places, then the odd ones */
#define HALF ((PIECE_WIDTH + STEP) / 2)
struct sums { float light[KEPT][2 * HALF], weight[KEPT][2 * HALF]; };

/* a frame's pixels laid into `lines' lines of a piece from y on */
#if VECTORS
__attribute__((target("fullfp16")))
#endif
static void
lay_frame(const struct large *l, struct lines *c, int k, bool wide, const struct step *all, int steps, int left, int y, int lines,
    struct sums *to)
{
	const struct merge *m = &l->m;
	const float across = m->w * 2.0f / l->to->width, down = m->h * 2.0f / l->to->height;
	/* (which pixels are green, 0 RGGB, 1 a column on, 2 a row on, 3 both) */
	const int green = (m->f->bayer == 0 || m->f->bayer == 3) ? 1 : 0;
	/* (the lines last taken of the planes of even lines and of odd ones) */
	const uint16_t *a[2] = { NULL, NULL }, *b[2] = { NULL, NULL };
	int has[2] = { -1, -1 };

	for (int t = 0; t < steps; t++) {
		const struct step one = all[t];
		const float u = (left + t * STEP + 0.5f) * across - 0.5f + 2 * one.dx, more = (one.to - one.from) * (2.0f / STEP);

		if (one.from + one.to <= 0) {
			continue;
		}
#if VECTORS
		struct eight eights[2][2];
		for (int i = 0; i < 4; i++) {
			prepare(&eights[i >> 1][i & 1], (u + (i >> 1) * across - (i & 1)) * 0.5f, across, wide, m->w, one.from, more);
		}
#endif
		for (int row = 0; row < lines; row++) {
			const float at = (y + row + 0.5f) * down - 0.5f + 2 * one.dy;
			float wa[2], wb[2];
			bool in[2];

			for (int qy = 0; qy < 2; qy++) {
				const float g = (at - qy) * 0.5f;
				int j = (int)(g + 4) - 4;
				const float part = g - j;

				in[qy] = k == 0 || (g >= 0 && j + 1 < m->h);
				if (!in[qy]) {
					continue;
				}
				j = j < 0 ? 0 : j > m->h - 2 ? m->h - 2 : j;
				if (has[qy] != j) {
					has[qy] = j;
					a[qy] = line_of(l, c, k, 2 * j + qy);
					b[qy] = line_of(l, c, k, 2 * j + 2 + qy);
				}
				wa[qy] = bell(2 * part, wide);
				wb[qy] = bell(2 - 2 * part, wide);
			}
			for (int side = 0; side < 2; side++) {
				const int odd = (y + row) & 1, planes = ((side + odd) & 1) == green ? 2 : 1, x = side * HALF + t * (STEP / 2);

				/* (green has two planes, both of which count for both) */
				for (int plane = 0; plane < planes; plane++) {
					const int qy = odd ^ plane, qx = side ^ plane;

					if (!in[qy]) {
						continue;
					}
#if VECTORS
					const struct eight *e = &eights[side][qx];
					if (e->from >= 0) {
						add_eight(e, a[qy] + qx, b[qy] + qx, (float16_t)wa[qy], (float16_t)wb[qy], to->light[row] + x,
						    to->weight[row] + x);
						continue;
					}
#endif
					add_each(a[qy], b[qy], wa[qy], wb[qy], wide, qx, m->w, u + side * across, 2 * across, one.from, more,
					    to->light[row] + x, to->weight[row] + x);
				}
			}
		}
	}
}

static void
large_piece(void *context, size_t i)
{
	struct large *l = context;
	const struct merge *m = &l->m;
	const int across_all = ((int)l->to->width + PIECE_WIDTH - 1) / PIECE_WIDTH, w = m->w * 2, h = m->h * 2;
	const int left = (int)(i % (size_t)across_all) * PIECE_WIDTH, top = (int)(i / (size_t)across_all) * PIECE_HEIGHT;
	const int width = low(PIECE_WIDTH, (int)l->to->width - left), height = low(PIECE_HEIGHT, (int)l->to->height - top);
	const int steps = (width + STEP - 1) / STEP;
	const float across = (float)w / l->to->width, down = (float)h / l->to->height, black = (float)m->f->black;
	struct step (*all)[PIECE_HEIGHT / KEPT][PIECE_STEPS] = calloc((size_t)m->n, sizeof(*all));
	struct lines cache[MERGE_MAX];
	uint16_t *room = NULL;
	size_t line = 0;

	for (int k = 0; all != NULL && k < m->n; k++) {
		float least = left * across, most = (left + width) * across;

		for (int t = 0; t < steps && k == 0; t++) {
			all[0][0][t].from = all[0][0][t].to = 1;
		}
		for (int y = 0; y < (height + KEPT - 1) / KEPT && k > 0; y++) {
			const float middle = ((top + y * KEPT + KEPT / 2) * down) * 0.5f;
			float next = trusted(l, k, left * across * 0.5f, middle);

			for (int t = 0; t < steps; t++) {
				struct step *one = &all[k][y][t];
				const float u = (left + t * STEP) * across;

				one->from = next;
				one->to = next = trusted(l, k, (u + STEP * across) * 0.5f, middle);
				if (one->from + next > 0) {
					displaced(l, k, (u + STEP / 2 * across) * 0.5f, middle, &one->dx, &one->dy);
					least = u + 2 * one->dx < least ? u + 2 * one->dx : least;
					most = u + STEP * across + 2 * one->dx > most ? u + STEP * across + 2 * one->dx : most;
				}
			}
		}
		/* (what lies outside the frame is its edge) */
		least = least < 0 ? 0 : least > w - 8 ? w - 8 : least;
		most = most < 8 ? 8 : most > w ? w : most;
		cache[k].from = ((int)least - 4 > 0 ? (int)least - 4 : 0) & ~3;
		cache[k].count = low(((int)most + 24) & ~3, w) - cache[k].from;
		line = line > (size_t)cache[k].count ? line : (size_t)cache[k].count;
	}
	line += 16;
	if (all != NULL) {
		room = malloc(line * LINES * m->n * sizeof(*room));
	}
	if (room == NULL) {
		l->failed = true;
		free(all);
		return;
	}
	for (int k = 0; k < m->n; k++) {
		for (int j = 0; j < LINES; j++) {
			cache[k].at[j] = -1;
			cache[k].line[j] = room + line * (size_t)(k * LINES + j);
		}
	}
	for (int y = 0; y < height; y += KEPT) {
		const int lines = low(KEPT, height - y);
		struct sums near, alone;
		uint16_t result[PIECE_WIDTH];

		memset(&near, 0, sizeof(near));
		memset(&alone, 0, sizeof(alone));
		lay_frame(l, &cache[0], 0, true, all[0][0], steps, left, top + y, lines, &alone);
		for (int k = 0; k < m->n; k++) {
			lay_frame(l, &cache[k], k, l->wide, all[k][k > 0 ? y / KEPT : 0], steps, left, top + y, lines, &near);
		}
		for (int row = 0; row < lines; row++) {
			for (int side = 0; side < 2; side++) {
				const float *s = near.light[row] + side * HALF, *o = near.weight[row] + side * HALF;
				const float *as = alone.light[row] + side * HALF, *ao = alone.weight[row] + side * HALF;

				for (int x = 0; x < width / 2; x++) {
					const float mean = (s[x] + ALONE * as[x] / (ao[x] + 1e-6f)) / (o[x] + ALONE);
					const float p = (mean - black) * m->lift + black + 0.5f;

					result[2 * x + side] = (uint16_t)(p < 0 ? 0 : p > 1023 ? 1023 : p);
				}
			}
			pack(result, width, l->out + (size_t)(top + y + row) * l->to->stride + left / 4 * 5);
		}
	}
	free(room);
	free(all);
}

float
merge_large(const struct hakios_camera_frame *f, uint8_t *const raw[], int n, float lift, const struct hakios_camera_frame *to,
    uint8_t *out, float *spread, merge_each each)
{
	struct large l = { .to = to, .out = out, .wide = to->width * 2 > f->width * 3 };
	struct merge *m = &l.m;
	float used = 0;

	*m = (struct merge){ .f = f, .raw = raw, .n = n, .lift = lift, .w = (int)f->width / 2, .h = (int)f->height / 2 };
	*spread = 0;
	if (n < 2 || n > MERGE_MAX || lift < 1 || f->format != 1 || f->bayer > 3 || f->width % 8 != 0 || f->height % 2 != 0 || m->w < 128 ||
	    m->w > WIDEST || m->h < 128 || f->stride < f->width / 4 * 5 || to->width % 8 != 0 || to->height % 2 != 0 || to->width < f->width ||
	    to->width > 2 * f->width || to->height < f->height || to->height > 2 * f->height || to->stride < to->width / 4 * 5) {
		return 0;
	}
	m->bw = (m->w + BLOCK - 1) / BLOCK;
	m->bh = (m->h + BLOCK - 1) / BLOCK;
	m->tw = (m->w + TILE - 1) / TILE;
	m->th = (m->h + TILE - 1) / TILE;
	l.sw = (m->w + SPOT - 1) / SPOT;
	l.sh = (m->h + SPOT - 1) / SPOT;

	const size_t blocks = (size_t)m->bw * m->bh, tiles = (size_t)m->tw * m->th, grey = (size_t)m->w * m->h, spots = (size_t)l.sw * l.sh;
	const size_t small = (size_t)(m->w / 4) * (m->h / 4), tiny = (size_t)(m->w / 16) * (m->h / 16);
	const size_t one = (blocks * 2 + tiles * 5) * sizeof(float) + tiles * sizeof(struct shift) + (2 * grey + small + tiny) * 2;
	/* (all nothing at first: `each' may leave out what is no longer wanted) */
	uint8_t *room = calloc((size_t)n, one), *trust = calloc((size_t)n, spots), *at = room;

	if (room == NULL || trust == NULL) {
		free(room);
		free(trust);
		return 0;
	}
	for (int k = 0; k < n; k++, at += (blocks * 2 + tiles * 5) * sizeof(float)) {
		m->off[k] = (float *)(void *)at;
		m->var[k] = m->off[k] + blocks;
		l.dx[k] = m->var[k] + blocks;
		l.dy[k] = l.dx[k] + tiles;
		l.sure[k] = l.dy[k] + tiles;
		l.spot[k] = trust + spots * k;
	}
	m->mean = m->off[0];
	m->fine = m->var[0];
	for (int k = 0; k < n; k++, at += tiles * sizeof(struct shift)) {
		m->tile[k] = (struct shift *)(void *)at;
	}
	for (int k = 0; k < n; k++, at += (2 * grey + small + tiny) * 2) {
		m->grey[k] = (struct plane){ m->w, m->h, (uint16_t *)(void *)at };
		m->small[k] = (struct plane){ m->w / 4, m->h / 4, m->grey[k].p + grey };
		m->tiny[k] = (struct plane){ m->w / 16, m->h / 16, m->small[k].p + small };
		l.soft[k] = m->tiny[k].p + tiny;
	}
	each((size_t)n, m, make_grey);
	each((size_t)n * m->th, &l, soften_rows);
	each((size_t)n - 1, m, align_whole);
	each((size_t)(n - 1) * m->th, m, align_row);
	each((size_t)m->bh, m, measure_row);
	if (measure_noise(m)) {
		each((size_t)(n - 1) * m->th, &l, exact_row);
		each((size_t)n - 1, &l, settle);
		each((size_t)(n - 1) * l.sh, &l, trust_row);
		each((size_t)n - 1, &l, trust_around);
		/* (how far apart: each frame counts by how much of it is taken, so one that lies wrong does not) */
		uint64_t sum = 0;
		float mean[2] = { 0, 0 }, square = 0, all = 1, share[MERGE_MAX] = { 1 };
		for (int k = 1; k < n; k++) {
			uint64_t own = 0;

			for (size_t i = 0; i < spots; i++) {
				own += l.spot[k][i];
			}
			sum += own;
			share[k] = (float)own / (255 * (float)spots);
			all += share[k];
			mean[0] += 2 * l.plain[k][0][0] * share[k];
			mean[1] += 2 * l.plain[k][1][0] * share[k];
		}
		for (int k = 0; k < n; k++) {
			const float x = 2 * l.plain[k][0][0] - mean[0] / all, y = 2 * l.plain[k][1][0] - mean[1] / all;
			square += (x * x + y * y) * share[k] / all;
		}
		*spread = sqrtf(square);
		each((size_t)((to->width + PIECE_WIDTH - 1) / PIECE_WIDTH) * ((to->height + PIECE_HEIGHT - 1) / PIECE_HEIGHT), &l, large_piece);
		used = l.failed ? 0 : 1 + (float)sum / (255 * (float)spots);
	}
	free(trust);
	free(room);
	return used;
}

/* ---- crispness --------------------------------------------------------------------------------------- */

/*
 * By the brightness, not by each colour: 1 2 1 by 1 2 1 of the pixels is a quarter red, half green and a quarter blue wherever it
 * is laid, so it has nothing of the colours' pattern in it. What that differs by from the same drawn out wider is the detail, and
 * all colours are made as much brighter or darker by it; the faintest of it, the pixels' own pattern in what is even, is let be.
 */
#define CRISP_LINES     32      /* lines at once */
#define CRISP_FAINT     0.015f  /* of the brightness: a difference as faint gets half of it, a fainter one next to nothing */

struct crisp {
	const struct hakios_camera_frame *f;
	const uint8_t *raw;
	uint8_t *out;
	float by;
};

/* a line on the other side of the edge as far from it: of the same colours */
static int
within(int y, int h)
{
	return y < 0 ? -y : y >= h ? 2 * h - 2 - y : y;
}

/* brightness of line y, 16 times over, from its unpacked neighbours; two more at each end */
static void
crisp_light(const struct crisp *c, int y, uint16_t *line[3], uint16_t *light)
{
	const int w = (int)c->f->width, h = (int)c->f->height;

	for (int k = 0; k < 3; k++) {
		unpack(c->raw + (size_t)within(within(y, h) - 1 + k, h) * c->f->stride, w, line[k]);
	}
	const uint16_t *a = line[0], *b = line[1], *d = line[2];
	uint16_t *sum = line[1];
	for (int x = 0; x < w; x++) {
		sum[x] = (uint16_t)(a[x] + 2 * b[x] + d[x]);
	}
	sum[-1] = sum[1];
	sum[w] = sum[w - 2];
	for (int x = 0; x < w; x++) {
		light[x] = (uint16_t)(sum[x - 1] + 2 * sum[x] + sum[x + 1]);
	}
	for (int k = 1; k <= 2; k++) {
		light[-k] = light[k];
		light[w - 1 + k] = light[w - 1 - k];
	}
}

static void
crisp_piece(void *context, size_t i)
{
	const struct crisp *c = context;
	const int w = (int)c->f->width, h = (int)c->f->height, from = (int)i * CRISP_LINES, end = low(from + CRISP_LINES, h), one = w + 8;
	const float black = (float)c->f->black, by = c->by;
	uint16_t *room = malloc((size_t)one * 9 * sizeof(*room)), *line[3], *light[5];
	uint32_t *down = malloc((size_t)one * sizeof(*down));

	if (room == NULL || down == NULL) {
		memcpy(c->out + from * (size_t)c->f->stride, c->raw + from * (size_t)c->f->stride, (size_t)(end - from) * c->f->stride);
		free(room);
		free(down);
		return;
	}
	for (int k = 0; k < 3; k++) {
		line[k] = room + k * one + 4;
	}
	for (int k = 0; k < 5; k++) {
		light[k] = room + (3 + k) * one + 4;
		if (k < 4) {
			crisp_light(c, from - 2 + k, line, light[k]);
		}
	}
	for (int y = from; y < end; y++) {
		uint32_t *sum = down + 4;
		uint16_t *to = room + 8 * one + 4;

		crisp_light(c, y + 2, line, light[4]);
		for (int x = -2; x < w + 2; x++) {
			sum[x] = light[0][x] + light[4][x] + 4u * (light[1][x] + light[3][x]) + 6u * light[2][x];
		}
		unpack(c->raw + (size_t)y * c->f->stride, w, to);
		for (int x = 0; x < w; x++) {
			const float round = (float)(sum[x - 2] + sum[x + 2] + 4 * (sum[x - 1] + sum[x + 1]) + 6 * sum[x]) * (1 / 256.0f);
			const float here = light[2][x], level = fmaxf(round - 16 * black, 16 * 8);
			const float off = (here - round) / level, square = off * off;
			const float more = fminf(1, fmaxf(-0.5f, by * off * square / (square + CRISP_FAINT * CRISP_FAINT)));
			const float v = to[x] + (to[x] - black) * more + 0.5f;

			to[x] = (uint16_t)(v < 0 ? 0 : v > 1023 ? 1023 : v);
		}
		pack(to, w, c->out + (size_t)y * c->f->stride);
		uint16_t *was = light[0];
		memmove(light, light + 1, 4 * sizeof(light[0]));
		light[4] = was;
	}
	free(room);
	free(down);
}

void
merge_crisp(const struct hakios_camera_frame *f, const uint8_t *raw, uint8_t *out, float by, merge_each each)
{
	struct crisp c = { f, raw, out, by };

	each((f->height + CRISP_LINES - 1) / CRISP_LINES, &c, crisp_piece);
}

/* ---- highlights -------------------------------------------------------------------------------------- */

#define KNEE    0.4f            /* of white: what is darker stays as it is */
#define TOP     0.88f           /* where the brightest light goes; the detail in it is above and below */
#define SOFT    0.8f            /* from here to white detail is bent, not cut off */
#define AROUND  3               /* the tone's neighbourhood, in blocks to each side */

struct bright {
	struct merge m;                 /* its two frames: the picture, and the dark one brought to its exposure */
	const uint8_t *dark;
	float ratio, wb[3], white, most, curve;
	int colour[4];
	float *a, *b;                   /* the light around a cell from its own: a x + b, by block (a guided filter) */
	uint16_t *rim;                  /* of each row of blocks, its first and its last row of cells' light (bright_lit()) */
};
#define LIT     1024            /* white, in those */

/* the dark frame as the picture would have it, cut off at white like it: to lay one over the other */
static void
bright_grey(void *context, size_t y)
{
	struct bright *t = context;
	struct merge *m = &t->m;
	uint16_t line[2][WIDEST * 2];
	const float black = m->f->black;

	for (int j = 0; j < 2; j++) {
		unpack(t->dark + (y * 2 + j) * m->f->stride, m->w * 2, line[j]);
		for (int x = 0; x < m->w * 2; x++) {
			float v = (line[j][x] - black) * t->ratio + black;
			line[j][x] = (uint16_t)(v < 0 ? 0 : v > 1023 ? 1023 : v);
		}
	}
	for (int x = 0; x < m->w; x++) {
		m->grey[1].p[y * m->w + x] = (uint16_t)(line[0][2 * x] + line[0][2 * x + 1] + line[1][2 * x] + line[1][2 * x + 1]);
	}
}

/*
 * Whether the dark frame, brought to the picture's exposure, is as light as that, by what is neither cut off nor lost in noise. (One
 * lighter than it is said to be was laid over the picture out of place, as the wrong place came nearer to it: letters twice.)
 */
static bool
bright_fits(const struct merge *m)
{
	const struct plane *a = &m->small[0], *b = &m->small[1];
	const float black = 4.0f * m->f->black, white = 4 * 1023 - black;
	const size_t cells = (size_t)a->w * a->h;
	double is = 0, said = 0;
	size_t n = 0;

	for (size_t i = 0; i < cells; i++) {
		const float v = (a->p[i] - black) / white;

		if (v > 0.1f && v < 0.5f) {
			is += b->p[i] - black;
			said += a->p[i] - black;
			n++;
		}
	}
	return n * 100 < cells || (is > 0.7 * said && is < 1.4 * said);
}

/*
 * A cell of light that the dark frame has cut off as well, by how much each value is (cut, 0 to 1): it was at least as bright as
 * that. Taken for what it was, the white balance made pink of it, red and blue being given more than green. Red and blue are
 * as bright as the brightest there, and green as the two are; what is not cut off stays, so a red lamp is still red.
 */
static void
bright_beyond(const struct bright *t, float v[4], const float cut[4])
{
	float top = 0, beside = 0;

	for (int i = 0; i < 4; i++) {
		top = fmaxf(top, v[i] * t->wb[t->colour[i]]);
	}
	for (int i = 0; i < 4; i++) {
		if (t->colour[i] != 1) {
			v[i] += cut[i] * (top / t->wb[t->colour[i]] - v[i]);
			beside += v[i] * t->wb[t->colour[i]] / 2;
		}
	}
	for (int i = 0; i < 4; i++) {
		if (t->colour[i] == 1) {
			v[i] += cut[i] * fmaxf(0, beside / t->wb[1] - v[i]);
		}
	}
}

/*
 * One row of cells with the dark frame's light where the picture has none left to give: v, four values to a cell, 1 at the
 * picture's white; peak, the brightest of a cell once the white balance is on it (what the processor would cut off).
 */
static void
bright_cells(const struct bright *t, int y, float (*v)[4], float *peak)
{
	const struct merge *m = &t->m;
	const float black = m->f->black;
	uint16_t line[2][WIDEST * 2], dark[2][WIDEST * 2];
	int have = -1;

	for (int j = 0; j < 2; j++) {
		unpack(m->raw[0] + (size_t)(y * 2 + j) * m->f->stride, m->w * 2, line[j]);
	}
	for (int x = 0; x < m->w; x++) {
		const uint16_t cell[4] = { line[0][2 * x], line[0][2 * x + 1], line[1][2 * x], line[1][2 * x + 1] };
		float full = 0, share;

		for (int i = 0; i < 4; i++) {
			v[x][i] = (cell[i] - black) / t->white;
			full = v[x][i] > full ? v[x][i] : full;
		}
		share = (full - 0.7f) / 0.2f;
		if (share > 0) {
			const struct shift s = m->tile[1][(size_t)(y / TILE) * m->tw + x / TILE];
			int from = y + s.y, at = x + s.x;

			share = share > 1 ? 1 : share * share * (3 - 2 * share);
			from = from < 0 ? 0 : from >= m->h ? m->h - 1 : from;
			at = at < 0 ? 0 : at >= m->w ? m->w - 1 : at;
			if (have != from) {
				have = from;
				unpack(t->dark + (size_t)from * 2 * m->f->stride, m->w * 2, dark[0]);
				unpack(t->dark + (size_t)(from * 2 + 1) * m->f->stride, m->w * 2, dark[1]);
			}
			const uint16_t other[4] = { dark[0][2 * at], dark[0][2 * at + 1], dark[1][2 * at], dark[1][2 * at + 1] };
			float cut[4], any = 0;
			for (int i = 0; i < 4; i++) {
				const float is = (other[i] - black) / t->white, over = fminf(1, fmaxf(0, (is - 0.9f) / 0.08f));

				v[x][i] += share * (is * t->ratio - v[x][i]);
				cut[i] = share * over * over * (3 - 2 * over);
				any = fmaxf(any, cut[i]);
			}
			if (any > 0) {
				bright_beyond(t, v[x], cut);
			}
		}
		peak[x] = 1.0f / 64;
		for (int i = 0; i < 4; i++) {
			float p = v[x][i] * t->wb[t->colour[i]];
			peak[x] = p > peak[x] ? p : peak[x];
		}
	}
}

/* the two lines of pixels of a row of cells, one after the other, each with the white balance on it */
static void
bright_lit(const struct bright *t, float (*v)[4], uint16_t *lit)
{
	const int n = t->m.w * 2;

	for (int i = 0; i < 4; i++) {
		const float by = t->wb[t->colour[i]] * LIT;
		uint16_t *to = lit + (i >> 1) * n + (i & 1);

		for (int x = 0; x < t->m.w; x++) {
			const float l = v[x][i] * by;

			to[2 * x] = (uint16_t)(l < 0 ? 0 : l > 65535 ? 65535 : l);
		}
	}
}

/*
 * What there is to tell the light by where each pixel of a line is. A pixel tells of one colour only; each square of four pixels
 * has all three, and its brightest is the light there: the least and the most of that in the four squares a pixel is in. And the
 * least and the most of its own colour, in the pixels of it beside, above and below. lines: the line in the middle of five, NULL
 * where there is none.
 */
struct about {
	uint16_t least[WIDEST * 2], most[WIDEST * 2], own_least[WIDEST * 2], own_most[WIDEST * 2];
};

static inline uint16_t
lesser(uint16_t a, uint16_t b)
{
	return a < b ? a : b;
}

static inline uint16_t
greater(uint16_t a, uint16_t b)
{
	return a > b ? a : b;
}

static void
bright_about(const uint16_t *const lines[5], int n, struct about *restrict to)
{
	const uint16_t *restrict one = lines[2];

	memset(to->least, 255, (size_t)n * sizeof(to->least[0]));
	memcpy(to->most, one, (size_t)n * sizeof(to->most[0]));
	memcpy(to->own_least, one, (size_t)n * sizeof(to->own_least[0]));
	memcpy(to->own_most, one, (size_t)n * sizeof(to->own_most[0]));
	for (int k = 0; k < 2; k++) {
		const uint16_t *restrict other = lines[1 + 2 * k], *restrict own = lines[4 * k];
		uint16_t pair[WIDEST * 2], square[WIDEST * 2];

		for (int x = 0; own != NULL && x < n; x++) {
			to->own_least[x] = lesser(to->own_least[x], own[x]);
			to->own_most[x] = greater(to->own_most[x], own[x]);
		}
		if (other == NULL) {
			continue;
		}
		for (int x = 0; x < n; x++) {
			pair[x] = greater(one[x], other[x]);
		}
		/* (the square from each pixel to its right) */
		for (int x = 0; x + 1 < n; x++) {
			square[x] = greater(pair[x], pair[x + 1]);
		}
		for (int x = 0; x + 1 < n; x++) {
			to->least[x] = lesser(to->least[x], square[x]);
			to->most[x] = greater(to->most[x], square[x]);
		}
		for (int x = 1; x < n; x++) {
			to->least[x] = lesser(to->least[x], square[x - 1]);
			to->most[x] = greater(to->most[x], square[x - 1]);
		}
	}
	for (int x = 2; x < n; x++) {
		to->own_least[x] = lesser(to->own_least[x], one[x - 2]);
		to->own_most[x] = greater(to->own_most[x], one[x - 2]);
	}
	for (int x = 0; x + 2 < n; x++) {
		to->own_least[x] = lesser(to->own_least[x], one[x + 2]);
		to->own_most[x] = greater(to->own_most[x], one[x + 2]);
	}
}

/*
 * The light where a pixel is, `is' its own. Beside a lamp it is that of the square that lies clear of the lamp. But green at the edge of a
 * red light has a square without any red in it as well: it is in the light if it is as green as the green within, and the light
 * is as much brighter than it as it is there.
 */
static inline float
bright_there(const struct about *n, int x, float is)
{
	const float least = n->least[x], most = n->most[x], low_own = n->own_least[x], top_own = n->own_most[x] + 1.0f;
	const float some = 0.05f * top_own, in = (is - low_own + some) / (top_own - low_own + 2 * some);
	const float within = fminf(is * most / top_own, most);

	return within > least * 1.1f ? least * powf(within / (least + 1), in) : least;
}

/* a row of blocks: the mean of its cells' light (in stops) and of its square */
static void
bright_blocks(void *context, size_t by)
{
	struct bright *t = context;
	struct merge *m = &t->m;
	float v[WIDEST][4], peak[WIDEST], *mean = m->mean + by * m->bw, *square = m->fine + by * m->bw;
	uint16_t *rim = t->rim + by * 8 * m->w;
	const int y0 = (int)by * BLOCK, y1 = low(y0 + BLOCK, m->h);

	memset(mean, 0, m->bw * sizeof(*mean));
	memset(square, 0, m->bw * sizeof(*square));
	for (int y = y0; y < y1; y++) {
		bright_cells(t, y, v, peak);
		/* (the rows beside these are drawn over, maybe, before their neighbours ask for them) */
		if (y == y0) {
			bright_lit(t, v, rim);
		}
		if (y == y1 - 1) {
			bright_lit(t, v, rim + 4 * m->w);
		}
		for (int x = 0; x < m->w; x++) {
			float l = log2f(peak[x]);
			mean[x / BLOCK] += l;
			square[x / BLOCK] += l * l;
		}
	}
	for (int bx = 0; bx < m->bw; bx++) {
		const float n = (float)((y1 - y0) * (low(bx * BLOCK + BLOCK, m->w) - bx * BLOCK));
		mean[bx] /= n;
		square[bx] /= n;
	}
}

/* the mean of a block's neighbourhood, of p and of q */
static void
bright_mean(const struct merge *m, const float *p, const float *q, int bx, int by, float *mp, float *mq)
{
	float sum = 0, other = 0;
	int n = 0;

	for (int y = by > AROUND ? by - AROUND : 0; y <= by + AROUND && y < m->bh; y++) {
		for (int x = bx > AROUND ? bx - AROUND : 0; x <= bx + AROUND && x < m->bw; x++, n++) {
			sum += p[(size_t)y * m->bw + x];
			other += q[(size_t)y * m->bw + x];
		}
	}
	*mp = sum / n;
	*mq = other / n;
}

static void
bright_guide(void *context, size_t by)
{
	struct bright *t = context;
	struct merge *m = &t->m;

	for (int bx = 0; bx < m->bw; bx++) {
		float mean, square;

		bright_mean(m, m->mean, m->fine, bx, (int)by, &mean, &square);
		float var = square - mean * mean;
		var = var > 0 ? var : 0;
		/* (an edge of a stop or more is one of light, and kept; less is detail of what is there) */
		m->off[1][by * m->bw + bx] = var / (var + 0.5f);
		m->var[1][by * m->bw + bx] = mean - var / (var + 0.5f) * mean;
	}
}

static void
bright_smooth(void *context, size_t by)
{
	struct bright *t = context;
	struct merge *m = &t->m;

	for (int bx = 0; bx < m->bw; bx++) {
		bright_mean(m, m->off[1], m->var[1], bx, (int)by, &t->a[by * m->bw + bx], &t->b[by * m->bw + bx]);
	}
}

/* where light x goes: as it is up to the knee, from there by its logarithm up to TOP at `most`, without a corner */
static float
bright_tone(const struct bright *t, float x)
{
	return x <= KNEE ? x : KNEE + (TOP - KNEE) * logf(1 + t->curve * (x - KNEE)) / logf(1 + t->curve * (t->most - KNEE));
}

/* what a pixel is multiplied by where the light is `is', the light around it being a x + b of that (in stops) */
static inline float
bright_gain(const struct bright *t, float is, float a, float b)
{
	const float light = exp2f(a * log2f(is) + b), gain = light > KNEE ? bright_tone(t, light) / light : 1;

	return is * gain > SOFT ? (1 - (1 - SOFT) * expf(-(is * gain - SOFT) / (1 - SOFT))) / is : gain;
}

/* what bright_draw() works in: too much for the stack of a worker */
struct drawing {
	float cells[2][WIDEST][4], peaks[2][WIDEST], a[WIDEST], b[WIDEST], gain[WIDEST];
	uint16_t lit[3][WIDEST * 4], line[2][WIDEST * 2];       /* (the light's lines of the row above, of this one and of the next) */
	struct about about[2];
};

/* one row of blocks drawn, a row of cells after the other, in the picture's own place */
static void
bright_draw(void *context, size_t by)
{
	struct bright *t = context;
	struct merge *m = &t->m;
	const float black = m->f->black;
	const int y0 = (int)by * BLOCK, y1 = low(y0 + BLOCK, m->h), n = m->w * 2;
	struct drawing *const d = malloc(sizeof(*d));

	if (d == NULL) {
		return;                 /* (as it was: cut off at white) */
	}
	uint16_t *rows[3] = { d->lit[0], d->lit[1], d->lit[2] };

	bright_cells(t, y0, d->cells[0], d->peaks[0]);
	bright_lit(t, d->cells[0], rows[1]);
	if (by > 0) {
		rows[0] = t->rim + (by - 1) * 8 * m->w + 2 * n;
	}
	for (int y = y0; y < y1; y++) {
		const float up = ((float)y + 0.5f) / BLOCK - 0.5f;
		const int b0 = up < 0 ? 0 : low((int)up, m->bh - 1), b1 = low(b0 + 1, m->bh - 1);
		const float fy = up < 0 ? 0 : up - (float)b0;
		float (*v)[4] = d->cells[(y - y0) & 1], (*next)[4] = d->cells[(y - y0 + 1) & 1];
		const float *peak = d->peaks[(y - y0) & 1];

		if (y + 1 < y1) {
			bright_cells(t, y + 1, next, d->peaks[(y - y0 + 1) & 1]);
			bright_lit(t, next, rows[2]);
		} else if (y1 < m->h) {
			rows[2] = t->rim + (by + 1) * 8 * m->w;
		}
		float least = 1;
		for (int x = 0; x < m->w; x++) {
			const float across = ((float)x + 0.5f) / BLOCK - 0.5f;
			const int c0 = across < 0 ? 0 : low((int)across, m->bw - 1), c1 = low(c0 + 1, m->bw - 1);
			const float fx = across < 0 ? 0 : across - (float)c0;
			const size_t p = (size_t)b0 * m->bw, q = (size_t)b1 * m->bw;

			d->a[x] = (t->a[p + c0] * (1 - fx) + t->a[p + c1] * fx) * (1 - fy) + (t->a[q + c0] * (1 - fx) + t->a[q + c1] * fx) * fy;
			d->b[x] = (t->b[p + c0] * (1 - fx) + t->b[p + c1] * fx) * (1 - fy) + (t->b[q + c0] * (1 - fx) + t->b[q + c1] * fx) * fy;
			d->gain[x] = bright_gain(t, peak[x], d->a[x], d->b[x]);
			least = d->gain[x] < least ? d->gain[x] : least;
		}
		/* (most rows have no light to be made less) */
		if (least < 1) {
			const uint16_t *const above = y > 0 ? rows[0] : NULL, *const here = rows[1], *const below = y + 1 < m->h ? rows[2] : NULL;

			bright_about((const uint16_t *const[5]){ above, above ? above + n : NULL, here, here + n, below }, n, &d->about[0]);
			bright_about((const uint16_t *const[5]){ above ? above + n : NULL, here, here + n, below, below ? below + n : NULL }, n, &d->about[1]);
		}
		for (int x = 0; x < m->w; x++) {
			for (int i = 0; i < 4; i++) {
				/*
				 * A cell at the edge of a lamp has pixels in its light and others beside it: made as much darker as the
				 * brightest of them, those beside it came out black, a comb along the edge. (A tenth is noise's.)
				 */
				float own = d->gain[x];

				if (own < 1) {
					const int at = 2 * x + (i & 1);
					const float is = fmaxf(bright_there(&d->about[i >> 1], at, rows[1][(i >> 1) * n + at]) * (1.1f / LIT), 1.0f / 64);

					own = is < peak[x] ? bright_gain(t, is, d->a[x], d->b[x]) : own;
				}
				const float out = v[x][i] * own * t->white + black + 0.5f;

				d->line[i >> 1][2 * x + (i & 1)] = (uint16_t)(out < 0 ? 0 : out > 1023 ? 1023 : out);
			}
		}
		for (int j = 0; j < 2; j++) {
			pack(d->line[j], n, m->raw[0] + (size_t)(y * 2 + j) * m->f->stride);
		}
		/* (the last one's room is the next one's, but for the first's: that is the rim's) */
		uint16_t *const free_one = y == y0 ? d->lit[0] : rows[0];
		rows[0] = rows[1];
		rows[1] = rows[2];
		rows[2] = free_one;
	}
	free(d);
}

float
merge_highlights(const struct hakios_camera_frame *f, uint8_t *raw, const uint8_t *dark, float ratio, const float wb[3], merge_each each)
{
	/* (where red and blue are in a cell: 0 RGGB, 1 GRBG, 2 GBRG, 3 BGGR) */
	static const int red[4] = { 0, 1, 2, 3 };
	uint8_t *const frames[1] = { raw };
	struct bright t = { .m = { .f = f, .raw = frames, .n = 2, .w = (int)f->width / 2, .h = (int)f->height / 2 }, .dark = dark, .ratio = ratio };
	struct merge *m = &t.m;
	float least = 1e9f;

	if (ratio <= 1 || f->format != 1 || f->bayer > 3 || f->width % 8 != 0 || f->height % 2 != 0 || m->w < 128 || m->w > WIDEST ||
	    m->h < 128 || f->stride < f->width / 4 * 5) {
		return 0;
	}
	t.white = 1023.0f - f->black;
	for (int c = 0; c < 3; c++) {
		least = wb[c] < least ? wb[c] : least;
	}
	for (int c = 0; c < 3; c++) {
		t.wb[c] = least > 0 ? wb[c] / least : 1;
	}
	for (int i = 0; i < 4; i++) {
		t.colour[i] = i == red[f->bayer] ? 0 : i == 3 - red[f->bayer] ? 2 : 1;
	}
	m->bw = (m->w + BLOCK - 1) / BLOCK;
	m->bh = (m->h + BLOCK - 1) / BLOCK;
	m->tw = (m->w + TILE - 1) / TILE;
	m->th = (m->h + TILE - 1) / TILE;

	const size_t blocks = (size_t)m->bw * m->bh, tiles = (size_t)m->tw * m->th, grey = (size_t)m->w * m->h;
	const size_t small = (size_t)(m->w / 4) * (m->h / 4), tiny = (size_t)(m->w / 16) * (m->h / 16);
	float *room = malloc(blocks * 6 * sizeof(float) + tiles * sizeof(struct shift) + (grey + small + tiny) * 2 * 2 +
	    (size_t)m->bh * m->w * 8 * 2);

	if (room == NULL) {
		return 0;
	}
	m->mean = room;
	m->fine = room + blocks;
	m->off[1] = room + 2 * blocks;
	m->var[1] = room + 3 * blocks;
	t.a = room + 4 * blocks;
	t.b = room + 5 * blocks;
	m->tile[1] = (struct shift *)(void *)(room + 6 * blocks);
	uint16_t *p = (uint16_t *)(void *)(m->tile[1] + tiles);
	for (int k = 0; k < 2; k++, p += grey + small + tiny) {
		m->grey[k] = (struct plane){ m->w, m->h, p };
		m->small[k] = (struct plane){ m->w / 4, m->h / 4, p + grey };
		m->tiny[k] = (struct plane){ m->w / 16, m->h / 16, p + grey + small };
	}
	t.rim = p;
	make_grey(m, 0);
	each((size_t)m->h, &t, bright_grey);
	quarter(&m->grey[1], &m->small[1]);
	quarter(&m->small[1], &m->tiny[1]);
	if (!bright_fits(m)) {
		free(room);
		return 0;
	}
	align_whole(m, 0);
	each((size_t)m->th, m, align_row);
	each((size_t)m->bh, &t, bright_blocks);
	t.most = -20;
	for (size_t i = 0; i < blocks; i++) {
		t.most = m->mean[i] > t.most ? m->mean[i] : t.most;
	}
	t.most = exp2f(t.most);
	if (t.most > 1.02f) {
		/* (the curve leaves the knee with a slope of 1) */
		t.curve = 4;
		for (int i = 0; i < 40; i++) {
			t.curve = logf(1 + t.curve * (t.most - KNEE)) / (TOP - KNEE);
		}
		each((size_t)m->bh, &t, bright_guide);
		each((size_t)m->bh, &t, bright_smooth);
		each((size_t)m->bh, &t, bright_draw);
	}
	free(room);
	return t.most;
}
