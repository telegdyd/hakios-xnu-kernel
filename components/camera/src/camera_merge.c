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
#define WIDEST  2048            /* cells in a line */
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
};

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
			for (int i = 0; i < 4; i++) {
				v[x][i] += share * ((other[i] - black) * t->ratio / t->white - v[x][i]);
			}
		}
		peak[x] = 1.0f / 64;
		for (int i = 0; i < 4; i++) {
			float p = v[x][i] * t->wb[t->colour[i]];
			peak[x] = p > peak[x] ? p : peak[x];
		}
	}
}

/* a row of blocks: the mean of its cells' light (in stops) and of its square */
static void
bright_blocks(void *context, size_t by)
{
	struct bright *t = context;
	struct merge *m = &t->m;
	float v[WIDEST][4], peak[WIDEST], *mean = m->mean + by * m->bw, *square = m->fine + by * m->bw;
	const int y0 = (int)by * BLOCK, y1 = low(y0 + BLOCK, m->h);

	memset(mean, 0, m->bw * sizeof(*mean));
	memset(square, 0, m->bw * sizeof(*square));
	for (int y = y0; y < y1; y++) {
		bright_cells(t, y, v, peak);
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

static void
bright_draw(void *context, size_t row)
{
	struct bright *t = context;
	struct merge *m = &t->m;
	const int y = (int)row;
	float v[WIDEST][4], peak[WIDEST];
	uint16_t line[2][WIDEST * 2];
	const float black = m->f->black, up = ((float)y + 0.5f) / BLOCK - 0.5f;
	const int b0 = up < 0 ? 0 : low((int)up, m->bh - 1), b1 = low(b0 + 1, m->bh - 1);
	const float fy = up < 0 ? 0 : up - (float)b0;

	bright_cells(t, y, v, peak);
	for (int x = 0; x < m->w; x++) {
		const float across = ((float)x + 0.5f) / BLOCK - 0.5f;
		const int c0 = across < 0 ? 0 : low((int)across, m->bw - 1), c1 = low(c0 + 1, m->bw - 1);
		const float fx = across < 0 ? 0 : across - (float)c0;
		const size_t p = (size_t)b0 * m->bw, q = (size_t)b1 * m->bw;
		const float a = (t->a[p + c0] * (1 - fx) + t->a[p + c1] * fx) * (1 - fy) + (t->a[q + c0] * (1 - fx) + t->a[q + c1] * fx) * fy;
		const float b = (t->b[p + c0] * (1 - fx) + t->b[p + c1] * fx) * (1 - fy) + (t->b[q + c0] * (1 - fx) + t->b[q + c1] * fx) * fy;
		const float light = exp2f(a * log2f(peak[x]) + b), is = peak[x];
		float gain = light > KNEE ? bright_tone(t, light) / light : 1;

		if (is * gain > SOFT) {
			gain = (1 - (1 - SOFT) * expf(-(is * gain - SOFT) / (1 - SOFT))) / is;
		}

		for (int i = 0; i < 4; i++) {
			float out = v[x][i] * gain * t->white + black + 0.5f;
			line[i >> 1][2 * x + (i & 1)] = (uint16_t)(out < 0 ? 0 : out > 1023 ? 1023 : out);
		}
	}
	for (int j = 0; j < 2; j++) {
		pack(line[j], m->w * 2, m->raw[0] + (size_t)(y * 2 + j) * m->f->stride);
	}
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
	float *room = malloc(blocks * 6 * sizeof(float) + tiles * sizeof(struct shift) + (grey + small + tiny) * 2 * 2);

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
	make_grey(m, 0);
	each((size_t)m->h, &t, bright_grey);
	quarter(&m->grey[1], &m->small[1]);
	quarter(&m->small[1], &m->tiny[1]);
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
		each((size_t)m->h, &t, bright_draw);
	}
	free(room);
	return t.most;
}
