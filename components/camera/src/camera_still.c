/*
 * A photograph's way into and out of the camera ISP's BPS and IPE: see camera_still.h.
 */
#include "camera_still.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define PIECES 16

bool
icp_place(const struct hakios_camera_frame *f, struct icp_place *p)
{
	/* (the order of the colours, 0 RGGB, 1 a column on, 2 a row on, 3 both: how far on blue is first) */
	const uint32_t dx = (f->bayer ^ 3) & 1, dy = (f->bayer ^ 3) >> 1 & 1;

	if (f->format != 1 || f->bayer > 3 || f->width < 1600 || f->height < 1200 || f->width > ICP_WIDTH + 128 ||
	    f->height > ICP_HEIGHT + 128 || f->width * 3 > f->height * 4 + 64 || f->height * 4 > f->width * 3 + 64) {
		return false;
	}
	p->width = (f->width - dx < ICP_WIDTH ? f->width - dx : ICP_WIDTH) & ~3u;
	p->height = (f->height - dy < ICP_HEIGHT ? f->height - dy : ICP_HEIGHT) & ~1u;
	p->from_x = ((f->width - dx - p->width) / 2 & ~1u) + dx;
	p->from_y = ((f->height - dy - p->height) / 2 & ~1u) + dy;
	p->x = (ICP_WIDTH - p->width) / 2 & ~3u;
	p->y = (ICP_HEIGHT - p->height) / 2 & ~1u;
	return true;
}

struct lay {
	const struct hakios_camera_frame *f;
	const struct icp_place *p;
	const uint8_t   *raw;
	uint8_t         *out;
};

/* groups of four pixels of RAW10, five bytes each, from pixel x of a line on */
static void
lay_groups(const uint8_t *line, uint32_t x, uint8_t *out, uint32_t groups)
{
	const uint8_t *s = line + x / 4 * 5;
	const unsigned by = x & 3;

	if (by == 0) {
		memcpy(out, s, (size_t)groups * 5);
		return;
	}
	for (uint32_t g = 0; g < groups; g++, s += 5, out += 5) {
		/* (each pixel's high eight bits, then the four's low two in the fifth) */
		for (unsigned i = 0; i < 4; i++) {
			const unsigned at = by + i;

			out[i] = s[at < 4 ? at : at + 1];
		}
		out[4] = (uint8_t)(s[4] >> 2 * by | s[9] << (8 - 2 * by));
	}
}

static void
lay_piece(void *context, size_t piece)
{
	const struct lay *l = context;
	const struct icp_place *p = l->p;
	const uint32_t rows = ICP_HEIGHT / PIECES, left = p->x / 4, groups = p->width / 4, right = ICP_WIDTH / 4 - left - groups;

	for (uint32_t y = (uint32_t)piece * rows; y < (piece + 1) * rows; y++) {
		/* (outside of it the nearest line of the same colours, and the nearest four pixels) */
		uint32_t row = y < p->y ? y & 1 : y >= p->y + p->height ? p->height - 2 + (y & 1) : y - p->y;
		uint8_t *out = l->out + (size_t)y * ICP_STRIDE, *first = out + left * 5, *last = first + (groups - 1) * 5;

		lay_groups(l->raw + (size_t)(p->from_y + row) * l->f->stride, p->from_x, first, groups);
		for (uint32_t g = 0; g < left; g++) {
			memcpy(out + g * 5, first, 5);
		}
		for (uint32_t g = 1; g <= right; g++) {
			memcpy(last + g * 5, last, 5);
		}
	}
}

void
icp_lay(const struct hakios_camera_frame *f, const struct icp_place *p, const uint8_t *raw, uint8_t *out, merge_each each)
{
	struct lay l = { f, p, raw, out };

	_Static_assert(ICP_HEIGHT % (2 * PIECES) == 0, "pieces of whole pairs of lines");
	each(PIECES, &l, lay_piece);
}

void
icp_shading(const struct isp *isp, const struct hakios_camera_frame *f, const struct icp_place *p,
    uint16_t gain[4][ICP_SHADING_H][ICP_SHADING_W])
{
	static const uint8_t colours[4] = { 0, 1, 1, 2 };

	for (int j = 0; j < ICP_SHADING_H; j++) {
		for (int i = 0; i < ICP_SHADING_W; i++) {
			/* the point on the sensor, then on isp's grid; a little outside of it as its last cell goes on */
			float u = (float)(252 * i - 16 - (int)p->x + (int)p->from_x) / f->width * (LSC_W - 1);
			float v = (float)(252 * j - 8 - (int)p->y + (int)p->from_y) / f->height * (LSC_H - 1);

			u = fminf(LSC_W, fmaxf(-1, u));
			v = fminf(LSC_H, fmaxf(-1, v));
			int x = (int)fminf(LSC_W - 2, fmaxf(0, floorf(u))), y = (int)fminf(LSC_H - 2, fmaxf(0, floorf(v)));
			float fx = u - x, fy = v - y;

			for (int c = 0; c < 4; c++) {
				const float (*t)[LSC_W] = isp->lsc.gain[colours[c]];
				float g = (t[y][x] * (1 - fx) + t[y][x + 1] * fx) * (1 - fy) + (t[y + 1][x] * (1 - fx) + t[y + 1][x + 1] * fx) * fy;

				gain[c][j][i] = !isp->lsc.on ? 1024 : (uint16_t)(fminf(fmaxf(g, 0.5f), 15.9f) * 1024 + 0.5f);
			}
		}
	}
}

struct scale {
	const struct nv12_part *from;
	uint8_t         *luma, *chroma;
	size_t          stride;
	uint32_t        width, height;
	uint16_t        *at[2];         /* for each column (luma, then pairs of chroma): the pixel left of it ... */
	uint8_t         *part[2];       /* ... and the share of the one right of it, of 128 */
	volatile bool   failed;
};

/* pixel i of `to', from `from' of them: the two it is between, i and part (of 128) */
static uint32_t
scale_at(uint32_t i, uint32_t to, uint32_t from, uint32_t *part)
{
	int64_t at = (int64_t)(2 * (uint64_t)i + 1) * from * 64 / to - 64;

	at = at < 0 ? 0 : at > (int64_t)(from - 1) * 128 ? (int64_t)(from - 1) * 128 : at;
	uint32_t whole = (uint32_t)(at >> 7);

	*part = (uint32_t)at & 127;
	if (whole + 1 >= from) {
		whole = from - 2;
		*part = 128;
	}
	return whole;
}

static void
scale_piece(void *context, size_t piece)
{
	struct scale *s = context;
	const struct nv12_part *f = s->from;
	uint8_t *line = malloc(f->width + 2);

	if (line == NULL) {
		s->failed = true;
		return;
	}
	for (unsigned plane = 0; plane < 2; plane++) {
		const uint32_t rows = s->height >> plane, src_rows = f->height >> plane, columns = s->width >> plane;
		const uint8_t *src = plane ? f->chroma : f->luma;
		uint8_t *dst = plane ? s->chroma : s->luma;
		const uint16_t *at = s->at[plane];
		const uint8_t *part = s->part[plane];

		for (uint32_t y = (uint32_t)(rows * piece / PIECES); y < rows * (piece + 1) / PIECES; y++) {
			uint32_t down, row = scale_at(y, rows, src_rows, &down);
			const uint8_t *a = src + row * f->stride, *b = a + f->stride;
			uint8_t *out = dst + y * s->stride;

			for (uint32_t x = 0; x < f->width; x++) {
				line[x] = (uint8_t)((a[x] * (128 - down) + b[x] * down + 64) >> 7);
			}
			if (plane == 0) {
				for (uint32_t x = 0; x < columns; x++) {
					const uint8_t *l = line + at[x];

					out[x] = (uint8_t)((l[0] * (128 - part[x]) + l[1] * part[x] + 64) >> 7);
				}
			} else {
				for (uint32_t x = 0; x < columns; x++) {
					const uint8_t *l = line + 2 * at[x];

					out[2 * x] = (uint8_t)((l[0] * (128 - part[x]) + l[2] * part[x] + 64) >> 7);
					out[2 * x + 1] = (uint8_t)((l[1] * (128 - part[x]) + l[3] * part[x] + 64) >> 7);
				}
			}
		}
	}
	free(line);
}

bool
nv12_scale(const struct nv12_part *from, uint8_t *luma, uint8_t *chroma, size_t stride, uint32_t width, uint32_t height,
    merge_each each)
{
	struct scale s = { .from = from, .luma = luma, .chroma = chroma, .stride = stride, .width = width, .height = height };
	const size_t columns = width + width / 2;
	uint16_t *at = malloc(columns * (sizeof(*at) + 1));

	if (at == NULL || from->width < 4 || from->height < 4) {
		free(at);
		return false;
	}
	s.at[0] = at;
	s.at[1] = at + width;
	s.part[0] = (uint8_t *)(at + columns);
	s.part[1] = s.part[0] + width;
	for (unsigned plane = 0; plane < 2; plane++) {
		for (uint32_t x = 0; x < width >> plane; x++) {
			uint32_t part;

			s.at[plane][x] = (uint16_t)scale_at(x, width >> plane, from->width >> plane, &part);
			s.part[plane][x] = (uint8_t)part;
		}
	}
	each(PIECES, &s, scale_piece);
	free(at);
	return !s.failed;
}

struct laying {
	const struct nv12_part *part;
	const struct nv12_seam *at;
	uint8_t         *luma, *chroma;
	size_t          stride;
	uint32_t        width, height;
};

/* how much of a part is there at `at', of 256, coming in from `from' on over `soft' */
static uint32_t
coming(uint32_t at, uint32_t from, uint32_t soft)
{
	return at < from ? 0 : from == 0 || at - from >= soft ? 256 : (at - from) * 256 / soft;
}

static void
nv12_lay_piece(void *context, size_t piece)
{
	const struct laying *l = context;
	const struct nv12_seam *at = l->at;
	const uint32_t rows = l->height / 2;

	/* (pairs of lines: two of luma and their one of chroma) */
	for (uint32_t pair = (uint32_t)(rows * piece / PIECES); pair < rows * (piece + 1) / PIECES; pair++) {
		for (unsigned line = 0; line < 3; line++) {
			const uint32_t y = pair * 2 + (line == 1);
			const int64_t row = (int64_t)y - at->y;
			const uint32_t down = coming(y, at->top, at->soft);

			if (row < 0 || row >= l->part->height || down == 0) {
				continue;
			}
			const uint8_t *in = line == 2 ? l->part->chroma + (size_t)row / 2 * l->part->stride : l->part->luma + (size_t)row * l->part->stride;
			uint8_t *out = line == 2 ? l->chroma + (size_t)pair * l->stride : l->luma + (size_t)y * l->stride;
			const int64_t first = at->x > (int64_t)at->left ? at->x : at->left;
			const int64_t end = (int64_t)at->x + l->part->width < l->width ? (int64_t)at->x + l->part->width : l->width;
			int64_t x = first;

			for (; x < end; x++) {
				const uint32_t a = coming((uint32_t)(line == 2 ? x & ~1ll : x), at->left, at->soft) * down;

				if (a == 256 * 256) {
					break;
				}
				out[x] = (uint8_t)((out[x] * (65536 - a) + in[x - at->x] * a + 32768) >> 16);
				if (down < 256 && x - (int64_t)at->left >= at->soft) {
					/* (the rest of the line all alike) */
					for (x++; x < end; x++) {
						out[x] = (uint8_t)((out[x] * (256 - down) + in[x - at->x] * down + 128) >> 8);
					}
				}
			}
			if (x < end) {
				memcpy(out + x, in + (x - at->x), (size_t)(end - x));
			}
		}
	}
}

void
nv12_lay(const struct nv12_part *part, const struct nv12_seam *at, uint8_t *luma, uint8_t *chroma, size_t stride, uint32_t width,
    uint32_t height, merge_each each)
{
	struct laying l = { part, at, luma, chroma, stride, width, height };

	each(PIECES, &l, nv12_lay_piece);
}
