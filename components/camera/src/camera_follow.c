/*
 * The mask of somebody in one picture, moved to where they are in a later one. Portrait's network needs 86 ms of the GPU for
 * a mask, and between two of them who is seen goes on moving. So it looks at a few pictures a second (camera_depth.m), and for
 * each picture given its last mask is moved along here, in well under a millisecond of one core.
 *
 * Only what the mask has of the first picture is looked for in the second, never what is behind it: at somebody's edge the two
 * move differently, and it is their edge that is wanted. First where all of it went, by a quarter of the size; then, from
 * there, each block by itself, by half and by the whole. A block goes its own way only as far as that makes it more alike.
 */
#include <math.h>
#include <string.h>

#include "camera_follow.h"

#define GRID    (FOLLOW_LONG / FOLLOW_BLOCK)
#define FAR     8       /* how far all of it is looked for, in dots of the smallest: a quarter of the picture's height */
#define STAY    0.6f    /* so much more alike, in light of 255, has it to be elsewhere to have moved at all */
#define PULL    0.35f   /* and a block, for each dot it goes from where the others do */
#define STILL   0.35f   /* less than this, in dots, is noise */

/* The mask at each level, a dot's part of 255 */
struct weights {
	uint8_t         dot[FOLLOW_LEVELS][FOLLOW_LONG][FOLLOW_LONG];
};

static void
surround(struct follow_picture *p, int level)
{
	const uint32_t w = p->wide >> level, h = p->high >> level;

	for (uint32_t y = 0; y < h; y++) {
		uint8_t *line = p->dot[level][y + FOLLOW_ROUND];

		memset(line, line[FOLLOW_ROUND], FOLLOW_ROUND);
		memset(line + FOLLOW_ROUND + w, line[FOLLOW_ROUND + w - 1], FOLLOW_ROUND);
	}
	for (uint32_t y = 0; y < FOLLOW_ROUND; y++) {
		memcpy(p->dot[level][y], p->dot[level][FOLLOW_ROUND], FOLLOW_ROW);
		memcpy(p->dot[level][FOLLOW_ROUND + h + y], p->dot[level][FOLLOW_ROUND + h - 1], FOLLOW_ROW);
	}
}

void
follow_see(struct follow_picture *p, const uint8_t *luma, size_t row, uint32_t wide, uint32_t high, int turn)
{
	enum { DOTS = 4 };      /* of the picture along and down each, whose mean it is */
	uint32_t along[FOLLOW_LONG * DOTS], down[FOLLOW_LONG * DOTS];

	turn &= 3;
	p->wide = turn % 2 == 0 ? FOLLOW_LONG : FOLLOW_SHORT;
	p->high = turn % 2 == 0 ? FOLLOW_SHORT : FOLLOW_LONG;
	/* (a dot along the small picture is one along the large one's row or down its column) */
	for (uint32_t i = 0; i < p->wide * DOTS; i++) {
		const float u = (i + 0.5f) / (p->wide * DOTS);

		along[i] = turn == 0 ? (uint32_t)(u * wide) : turn == 1 ? high - 1 - (uint32_t)(u * high) : turn == 2 ?
		    wide - 1 - (uint32_t)(u * wide) : (uint32_t)(u * high);
	}
	for (uint32_t i = 0; i < p->high * DOTS; i++) {
		const float v = (i + 0.5f) / (p->high * DOTS);

		down[i] = turn == 0 ? (uint32_t)(v * high) : turn == 1 ? (uint32_t)(v * wide) : turn == 2 ?
		    high - 1 - (uint32_t)(v * high) : wide - 1 - (uint32_t)(v * wide);
	}
	for (uint32_t y = 0; y < p->high; y++) {
		uint8_t *line = p->dot[0][y + FOLLOW_ROUND] + FOLLOW_ROUND;

		for (uint32_t x = 0; x < p->wide; x++) {
			uint32_t sum = 0;

			for (int j = 0; j < DOTS; j++) {
				for (int i = 0; i < DOTS; i++) {
					const uint32_t a = along[x * DOTS + i], d = down[y * DOTS + j];

					sum += turn % 2 == 0 ? luma[d * row + a] : luma[a * row + d];
				}
			}
			line[x] = (uint8_t)((sum + DOTS * DOTS / 2) / (DOTS * DOTS));
		}
	}
	surround(p, 0);
	for (int l = 1; l < FOLLOW_LEVELS; l++) {
		for (uint32_t y = 0; y < p->high >> l; y++) {
			const uint8_t *a = p->dot[l - 1][2 * y + FOLLOW_ROUND] + FOLLOW_ROUND, *b = a + FOLLOW_ROW;
			uint8_t *line = p->dot[l][y + FOLLOW_ROUND] + FOLLOW_ROUND;

			for (uint32_t x = 0; x < p->wide >> l; x++) {
				line[x] = (uint8_t)((a[2 * x] + a[2 * x + 1] + b[2 * x] + b[2 * x + 1] + 2) / 4);
			}
		}
		surround(p, l);
	}
}

static void
weigh(struct weights *w, const uint8_t *mask, size_t row, uint32_t mask_wide, uint32_t mask_high, uint32_t wide, uint32_t high)
{
	for (uint32_t y = 0; y < high; y++) {
		const uint32_t y0 = y * mask_high / high, y1 = (2 * y + 1) * mask_high / (2 * high);

		for (uint32_t x = 0; x < wide; x++) {
			const uint32_t x0 = x * mask_wide / wide, x1 = (2 * x + 1) * mask_wide / (2 * wide);

			w->dot[0][y][x] = (uint8_t)((mask[y0 * row + x0] + mask[y0 * row + x1] + mask[y1 * row + x0] + mask[y1 * row + x1]) / 4);
		}
	}
	for (int l = 1; l < FOLLOW_LEVELS; l++) {
		for (uint32_t y = 0; y < high >> l; y++) {
			const uint8_t *a = w->dot[l - 1][2 * y], *b = w->dot[l - 1][2 * y + 1];

			for (uint32_t x = 0; x < wide >> l; x++) {
				w->dot[l][y][x] = (uint8_t)((a[2 * x] + a[2 * x + 1] + b[2 * x] + b[2 * x + 1]) / 4);
			}
		}
	}
}

/* The dots [x0, x1) [y0, y1) of a level */
struct part {
	int             level, x0, y0, x1, y1;
};

static uint32_t
weight(const struct weights *w, struct part p)
{
	uint32_t sum = 0;

	for (int y = p.y0; y < p.y1; y++) {
		for (int x = p.x0; x < p.x1; x++) {
			sum += w->dot[p.level][y][x];
		}
	}
	return sum;
}

/* How unlike that part of FROM is to TO's, DX, DY from there, each dot by its weight, ALL together; `lighter': what FROM has of light more */
static float
unlike(const struct follow_picture *from, const struct follow_picture *to, const struct weights *w, struct part p, int dx, int dy,
    int lighter, uint32_t all)
{
	uint32_t sum = 0;
	const int n = p.x1 - p.x0;

	for (int y = p.y0; y < p.y1; y++) {
		const uint8_t *a = from->dot[p.level][y + FOLLOW_ROUND] + FOLLOW_ROUND + p.x0;
		const uint8_t *b = to->dot[p.level][y + dy + FOLLOW_ROUND] + FOLLOW_ROUND + p.x0 + dx;
		const uint8_t *by = w->dot[p.level][y] + p.x0;

		for (int x = 0; x < n; x++) {
			const int d = a[x] - b[x] - lighter;

			sum += (uint32_t)(d < 0 ? -d : d) * by[x];
		}
	}
	return sum / (float)all;
}

/* A block of the grid at a level, with half a block around it */
static struct part
block(const struct follow_picture *p, int level, uint32_t i, uint32_t j)
{
	const int size = FOLLOW_BLOCK >> level, half = size / 2, w = (int)(p->wide >> level), h = (int)(p->high >> level);
	const int x = (int)i * size, y = (int)j * size;

	return (struct part) { level, x < half ? 0 : x - half, y < half ? 0 : y - half, x + size + half > w ? w : x + size + half,
	    y + size + half > h ? h : y + size + half };
}

/* Each block's by those around it, each by how much of the mask it has; `times' over, for those that have none */
static void
smooth(struct follow_moved *m, float has[GRID][GRID], int times)
{
	for (int t = 0; t < times; t++) {
		const struct follow_moved was = *m;
		float had[GRID][GRID];

		memcpy(had, has, sizeof(had));
		for (int j = 0; j < (int)m->high; j++) {
			for (int i = 0; i < (int)m->wide; i++) {
				float sum = 0, x = 0, y = 0;

				/* (after the first time only those that had nothing, from what the others now are) */
				if (t > 0 && had[j][i] > 0) {
					continue;
				}
				for (int v = -1; v <= 1; v++) {
					for (int u = -1; u <= 1; u++) {
						if (j + v < 0 || j + v >= (int)m->high || i + u < 0 || i + u >= (int)m->wide) {
							continue;
						}
						const float by = had[j + v][i + u] * (u == 0 ? 2 : 1) * (v == 0 ? 2 : 1);

						sum += by;
						x += by * was.x[j + v][i + u];
						y += by * was.y[j + v][i + u];
					}
				}
				if (sum > 0) {
					m->x[j][i] = x / sum;
					m->y[j][i] = y / sum;
					has[j][i] = had[j][i] > 0 ? had[j][i] : 0.01f;
				}
			}
		}
	}
}

void
follow_find(struct follow_moved *m, const struct follow_picture *from, const struct follow_picture *to, const uint8_t *mask,
    size_t row, uint32_t wide, uint32_t high)
{
	static __thread struct weights w;
	float has[GRID][GRID] = { { 0 } };

	memset(m, 0, sizeof(*m));
	m->wide = from->wide / FOLLOW_BLOCK;
	m->high = from->high / FOLLOW_BLOCK;
	if (from->wide != to->wide || from->high != to->high) {
		m->unlike = 255;
		return;
	}
	weigh(&w, mask, row, wide, high, from->wide, from->high);

	/* all of it */
	const int top = FOLLOW_LEVELS - 1;
	const struct part whole = { top, 0, 0, (int)(from->wide >> top), (int)(from->high >> top) };
	const uint32_t all = weight(&w, whole);
	if (all == 0) {
		return;
	}
	int32_t more = 0;
	for (int y = whole.y0; y < whole.y1; y++) {
		for (int x = whole.x0; x < whole.x1; x++) {
			more += from->dot[top][y + FOLLOW_ROUND][x + FOLLOW_ROUND] - to->dot[top][y + FOLLOW_ROUND][x + FOLLOW_ROUND];
		}
	}
	/* (the exposure's: of the whole picture, whatever moved in it) */
	int lighter = (int)lroundf(more / (float)(whole.x1 * whole.y1));
	int gx = 0, gy = 0;
	float best = unlike(from, to, &w, whole, 0, 0, lighter, all) - STAY;
	for (int dy = -FAR; dy <= FAR; dy++) {
		for (int dx = -FAR; dx <= FAR; dx++) {
			const float d = unlike(from, to, &w, whole, dx, dy, lighter, all);

			if (d < best) {
				best = d;
				gx = dx;
				gy = dy;
			}
		}
	}
	for (uint32_t j = 0; j < m->high; j++) {
		for (uint32_t i = 0; i < m->wide; i++) {
			m->x[j][i] = gx;
			m->y[j][i] = gy;
		}
	}

	/* each block */
	float sum = 0, by = 0;
	for (int l = top - 1; l >= 0; l--) {
		const int reach = l == 0 ? 2 : 3;

		for (uint32_t j = 0; j < m->high; j++) {
			for (uint32_t i = 0; i < m->wide; i++) {
				const struct part p = block(from, l, i, j);
				const uint32_t here = weight(&w, p);
				const float px = 2 * m->x[j][i], py = 2 * m->y[j][i];
				const int cx = (int)lroundf(px), cy = (int)lroundf(py);
				float d[7][7], least = INFINITY;
				int bx = 0, by_ = 0;

				m->x[j][i] = px;
				m->y[j][i] = py;
				/* (an eighth of it at least, to be told from its surroundings) */
				has[j][i] = here > (uint32_t)(p.x1 - p.x0) * (p.y1 - p.y0) * 255 / 8 ? here / 65536.0f : 0;
				if (has[j][i] == 0) {
					continue;
				}
				for (int v = -reach; v <= reach; v++) {
					for (int u = -reach; u <= reach; u++) {
						d[v + 3][u + 3] = unlike(from, to, &w, p, cx + u, cy + v, lighter, here);
						const float with = d[v + 3][u + 3] + PULL * (1 << l) * hypotf(cx + u - px, cy + v - py);

						if (with < least) {
							least = with;
							bx = u;
							by_ = v;
						}
					}
				}
				m->x[j][i] = cx + bx;
				m->y[j][i] = cy + by_;
				if (l == 0) {
					sum += d[by_ + 3][bx + 3] * here;
					by += here;
					/* between the dots: the lowest of a parabola through it and its neighbours */
					if (bx > -reach && bx < reach) {
						const float a = d[by_ + 3][bx + 2], b = d[by_ + 3][bx + 3], c = d[by_ + 3][bx + 4], k = a + c - 2 * b;
						m->x[j][i] += k > 0.1f ? fminf(0.5f, fmaxf(-0.5f, (a - c) / (2 * k))) : 0;
					}
					if (by_ > -reach && by_ < reach) {
						const float a = d[by_ + 2][bx + 3], b = d[by_ + 3][bx + 3], c = d[by_ + 4][bx + 3], k = a + c - 2 * b;
						m->y[j][i] += k > 0.1f ? fminf(0.5f, fmaxf(-0.5f, (a - c) / (2 * k))) : 0;
					}
				}
			}
		}
		smooth(m, has, l == 0 ? 4 : 2);
	}
	m->unlike = by > 0 ? sum / by : 0;
	for (uint32_t j = 0; j < m->high; j++) {
		for (uint32_t i = 0; i < m->wide; i++) {
			m->most = fmaxf(m->most, hypotf(m->x[j][i], m->y[j][i]));
		}
	}
	if (m->most < STILL) {
		memset(m->x, 0, sizeof(m->x));
		memset(m->y, 0, sizeof(m->y));
		m->most = 0;
	}
}

static float
between(const float f[GRID][GRID], const struct follow_moved *m, float x, float y)
{
	x = fminf(m->wide - 1.001f, fmaxf(0, x));
	y = fminf(m->high - 1.001f, fmaxf(0, y));
	const int i = (int)x, j = (int)y;
	const float u = x - i, v = y - j;

	return (f[j][i] * (1 - u) + f[j][i + 1] * u) * (1 - v) + (f[j + 1][i] * (1 - u) + f[j + 1][i + 1] * u) * v;
}

void
follow_move(const struct follow_moved *m, const uint8_t *mask, uint8_t *made, size_t row, uint32_t wide, uint32_t high)
{
	/* Where what is now at each block's middle was: what has moved there, which is known at where it came from */
	struct follow_moved back = *m;
	for (uint32_t j = 0; j < m->high; j++) {
		for (uint32_t i = 0; i < m->wide; i++) {
			float x = m->x[j][i], y = m->y[j][i];

			for (int k = 0; k < 3; k++) {
				const float a = i - x / FOLLOW_BLOCK, b = j - y / FOLLOW_BLOCK;

				x = between(m->x, m, a, b);
				y = between(m->y, m, a, b);
			}
			back.x[j][i] = x;
			back.y[j][i] = y;
		}
	}
	const float bx = m->wide / (float)wide, by = m->high / (float)high;     /* a dot of the mask, in blocks */
	const float dots_x = 1 / (bx * FOLLOW_BLOCK), dots_y = 1 / (by * FOLLOW_BLOCK);
	float move_x[GRID], move_y[GRID];

	for (uint32_t y = 0; y < high; y++) {
		const float b = (y + 0.5f) * by - 0.5f;

		for (uint32_t i = 0; i < m->wide; i++) {
			move_x[i] = between(back.x, m, i, b) * dots_x;
			move_y[i] = between(back.y, m, i, b) * dots_y;
		}
		for (uint32_t x = 0; x < wide; x++) {
			const float a = fminf(m->wide - 1.001f, fmaxf(0, (x + 0.5f) * bx - 0.5f)), f = a - (int)a;
			const int i = (int)a;
			const float px = fminf(wide - 1.001f, fmaxf(0, x - (move_x[i] * (1 - f) + move_x[i + 1] * f)));
			const float py = fminf(high - 1.001f, fmaxf(0, y - (move_y[i] * (1 - f) + move_y[i + 1] * f)));
			const uint32_t ix = (uint32_t)px, iy = (uint32_t)py;
			const float u = px - ix, v = py - iy;
			const uint8_t *d = mask + iy * row + ix;

			made[y * row + x] = (uint8_t)((d[0] * (1 - u) + d[1] * u) * (1 - v) + (d[row] * (1 - u) + d[row + 1] * u) * v + 0.5f);
		}
	}
}

void
follow_way(const struct follow_moved *m, const float at[2], float way[2])
{
	way[0] = way[1] = 0;
	if (m->most > 0) {
		const float x = at[0] * m->wide - 0.5f, y = at[1] * m->high - 0.5f;

		way[0] = between(m->x, m, x, y) / (m->wide * FOLLOW_BLOCK);
		way[1] = between(m->y, m, x, y) / (m->high * FOLLOW_BLOCK);
	}
}
