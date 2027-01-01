/*
 * Host tests of the cameras' picture processor (components/camera/src/camera_isp.c), as libhakios-media builds it: the
 * frames it takes and the photograph's rendering, which the capture device runs in pieces on dispatch's worker
 * threads. Its allocations are counted (malloc, calloc and free are this file's for it), and one of them can be
 * refused.
 *
 *   camera_isp_test                 the scenarios' names
 *   camera_isp_test SCENARIO        one scenario a process
 */
#define _POSIX_C_SOURCE 200809L
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

static pthread_mutex_t counted_lock = PTHREAD_MUTEX_INITIALIZER;
static long outstanding;        /* the processor's allocations not given back */
static int allocations;         /* made (or refused) since the scenario began */
static int refuse;              /* the allocation (from 1) to refuse; 0: none */

static void *
counted(void *p, bool asked)
{
	pthread_mutex_lock(&counted_lock);
	allocations += asked;
	if (asked && allocations == refuse) {
		free(p);
		p = NULL;
	}
	outstanding += p != NULL;
	pthread_mutex_unlock(&counted_lock);
	return p;
}

static void *
counted_malloc(size_t n)
{
	return counted(malloc(n), true);
}

static void *
counted_calloc(size_t n, size_t size)
{
	return counted(calloc(n, size), true);
}

static void
counted_free(void *p)
{
	if (p != NULL) {
		pthread_mutex_lock(&counted_lock);
		outstanding--;
		pthread_mutex_unlock(&counted_lock);
	}
	free(p);
}

#define malloc(n)       counted_malloc(n)
#define calloc(n, s)    counted_calloc(n, s)
#define free(p)         counted_free(p)
#include "../components/camera/src/camera_isp.c"
#include "../components/camera/src/camera_merge.c"
#undef malloc
#undef calloc
#undef free

static int failures, checks;

#define CHECK(cond, ...) do { \
	checks++; \
	if (!(cond)) { \
		failures++; \
		printf("FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
		printf(__VA_ARGS__); \
		printf("\n"); \
	} \
} while (0)

/* a frame as the kernel's header describes one, its RAW10 lines a grey ramp, in a buffer of exactly its size */
struct frame {
	struct hakios_camera_frame f;
	uint8_t *raw;
};

static void
frame_make(struct frame *fr, uint32_t width, uint32_t height, uint32_t stride)
{
	memset(fr, 0, sizeof(*fr));
	fr->f.header_bytes = sizeof(fr->f);
	fr->f.format = 1;
	fr->f.width = width;
	fr->f.height = height;
	fr->f.stride = stride;
	fr->f.black = 64;
	fr->f.gain = fr->f.gain_unity = 256;
	fr->raw = malloc((size_t)stride * height);
	for (size_t i = 0; i < (size_t)stride * height; i++) {
		fr->raw[i] = (uint8_t)(40 + i % 151);
	}
}

/* a picture's planes, each in a buffer of exactly its size, filled with a mark nothing renders over by chance */
struct picture {
	uint32_t width, height;
	size_t y_stride, uv_stride;
	uint8_t *y, *uv;
};

static void
picture_make(struct picture *p, uint32_t width, uint32_t height)
{
	p->width = width;
	p->height = height;
	p->y_stride = width;
	p->uv_stride = ((size_t)width + 1) / 2 * 2;
	p->y = malloc(p->y_stride * height);
	p->uv = malloc(p->uv_stride * ((height + 1) / 2));
	memset(p->y, 0xa5, p->y_stride * height);
	memset(p->uv, 0xa5, p->uv_stride * ((height + 1) / 2));
}

static bool
picture_untouched(const struct picture *p)
{
	for (size_t i = 0; i < p->y_stride * p->height; i++) {
		if (p->y[i] != 0xa5) {
			return false;
		}
	}
	for (size_t i = 0; i < p->uv_stride * ((p->height + 1) / 2); i++) {
		if (p->uv[i] != 0xa5) {
			return false;
		}
	}
	return true;
}

static void
picture_free(struct picture *p)
{
	free(p->y);
	free(p->uv);
}

static struct isp isp;

static void
still(const struct frame *fr, struct picture *p, uint32_t first, uint32_t end)
{
	isp_render_still_nv12(&isp, &fr->f, fr->raw, p->y, p->y_stride, p->uv, p->uv_stride, p->width, p->height, first, end, false);
}

/* ---- scenarios ---------------------------------------------------------------------------------- */

/*
 * The frames the processor takes: RAW10 only, at least 4x4, and lines of at least five bytes for every four pixels,
 * the last group's whole. Everything a stride one byte shorter would have read past is refused, the widths one
 * more than a multiple of 4 among them, which need a group more than half the width's cells do.
 */
static void
scenario_frames_taken(void)
{
	struct hakios_camera_frame f = { .format = 1, .width = 4000, .height = 3000, .stride = 5008 };

	CHECK(isp_frame_readable(&f), "the kernel's 4000x3000 frame, 16-byte lines");
	f.format = 0;
	CHECK(!isp_frame_readable(&f), "format 0");
	f.format = 2;
	CHECK(!isp_frame_readable(&f), "format 2");
	f.format = 1;
	for (uint32_t width = 1; width <= 4003; width += width < 40 ? 1 : 997) {
		uint32_t least = (width + 3) / 4 * 5;

		f.width = width;
		f.stride = least;
		CHECK(isp_frame_readable(&f) == (width >= 4), "width %u, stride %u", width, least);
		f.stride = least - 1;
		CHECK(!isp_frame_readable(&f), "width %u, stride %u (one short)", width, least - 1);
	}
	f.width = 4001;
	f.stride = ((4001 / 2 - 1) / 2) * 5 + 5;    /* (what cell() alone reads: unpack_line() reads one group further) */
	CHECK(!isp_frame_readable(&f), "width 4001, stride %u", f.stride);
	f.width = 4000;
	f.stride = 5000;
	for (uint32_t height = 0; height < 6; height++) {
		f.height = height;
		CHECK(isp_frame_readable(&f) == (height >= 4), "height %u", height);
	}
	f.height = 3000;
	f.width = 0;
	CHECK(!isp_frame_readable(&f), "no width");
	f.width = 0xffffffffu;
	f.stride = 0xffffffffu;
	CHECK(!isp_frame_readable(&f), "a width whose lines would not fit 32 bits");
}

/*
 * A refused frame is not read and nothing is drawn of it (the buffers are exactly the frame's and the picture's:
 * under the sanitizers a read past them fails the scenario); the smallest of every shape the processor takes,
 * odd widths and heights among them, at the least stride, is drawn whole, still and full, and every allocation
 * is given back.
 */
static void
scenario_odd_frames(void)
{
	static const uint32_t refused[][3] = {
		{ 4000, 3000, 4000 }, { 4001, 3000, 5000 }, { 4000, 1, 5008 }, { 4000, 3, 5008 }, { 3, 8, 5 }, { 64, 64, 79 },
	};
	struct frame fr;
	struct picture p;

	isp_init(&isp);
	for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
		frame_make(&fr, refused[i][0], refused[i][1], refused[i][2]);
		picture_make(&p, 64, 48);
		still(&fr, &p, 0, p.height);
		CHECK(picture_untouched(&p), "%ux%u, stride %u: drawn", refused[i][0], refused[i][1], refused[i][2]);
		picture_free(&p);
		picture_make(&p, refused[i][0] < 64 ? refused[i][0] : 64, refused[i][1] < 48 ? refused[i][1] : 48);
		isp_render_full_nv12(&isp, &fr.f, fr.raw, p.y, p.y_stride, p.uv, p.uv_stride, 0, p.height, false);
		CHECK(picture_untouched(&p), "%ux%u, stride %u: drawn in full", refused[i][0], refused[i][1], refused[i][2]);
		picture_free(&p);
		free(fr.raw);
	}
	for (uint32_t width = 4; width <= 13; width++) {
		for (uint32_t height = 4; height <= 7; height++) {
			frame_make(&fr, width, height, (width + 3) / 4 * 5);
			picture_make(&p, 2 * width + 1, 2 * height + 1);
			still(&fr, &p, 0, p.height);
			CHECK(!picture_untouched(&p), "%ux%u: not drawn", width, height);
			picture_free(&p);
			picture_make(&p, width, height);
			isp_render_full_nv12(&isp, &fr.f, fr.raw, p.y, p.y_stride, p.uv, p.uv_stride, 0, height, false);
			CHECK(!picture_untouched(&p), "%ux%u: not drawn in full", width, height);
			picture_free(&p);
			free(fr.raw);
		}
	}
	CHECK(outstanding == 0, "%ld allocations not given back", outstanding);
}

struct piece {
	const struct frame *fr;
	struct picture *p;
	uint32_t first, end;
};

static void *
piece(void *context)
{
	struct piece *pc = context;

	still(pc->fr, pc->p, pc->first, pc->end);
	return NULL;
}

/*
 * A photograph drawn in eight pieces, each on a thread of its own that then ends, as dispatch's workers come and
 * go: the same picture as drawn in one piece, and nothing of the processor's left allocated once each piece is
 * done -- the lines it works in were the thread's, kept when the thread ended, some 96 KB a thread at 4032.
 */
static void
scenario_still_in_pieces(void)
{
	struct frame fr;
	struct picture whole, pieces;
	pthread_t threads[8];
	struct piece pc[8];

	isp_init(&isp);
	isp.zoom = 1.5f;
	isp.turned = true;
	frame_make(&fr, 4032, 64, 5040);
	picture_make(&whole, 4032, 48);
	picture_make(&pieces, 4032, 48);
	still(&fr, &whole, 0, whole.height);
	CHECK(outstanding == 0, "%ld allocations not given back by a picture drawn whole", outstanding);
	for (int i = 0; i < 8; i++) {
		pc[i] = (struct piece){ &fr, &pieces, (uint32_t)i * 6, (uint32_t)i * 6 + 6 };
		CHECK(pthread_create(&threads[i], NULL, piece, &pc[i]) == 0, "thread %d", i);
	}
	for (int i = 0; i < 8; i++) {
		pthread_join(threads[i], NULL);
	}
	CHECK(outstanding == 0, "%ld allocations not given back once the pieces' threads ended", outstanding);
	CHECK(memcmp(whole.y, pieces.y, whole.y_stride * whole.height) == 0, "the pieces' luma is not the whole's");
	CHECK(memcmp(whole.uv, pieces.uv, whole.uv_stride * (whole.height / 2)) == 0, "the pieces' chroma is not the whole's");
	picture_free(&whole);
	picture_free(&pieces);
	free(fr.raw);
}

/* each of a render's allocations refused in turn: nothing drawn, nothing written through a null, nothing left allocated */
static void
scenario_no_memory(void)
{
	struct frame fr;
	struct picture p;
	int made;

	isp_init(&isp);
	frame_make(&fr, 64, 32, 80);
	picture_make(&p, 48, 32);
	allocations = 0;
	still(&fr, &p, 0, p.height);
	made = allocations;
	CHECK(made >= 1 && outstanding == 0, "a still: %d allocations, %ld not given back", made, outstanding);
	picture_free(&p);
	for (refuse = 1; refuse <= made; refuse++) {
		picture_make(&p, 48, 32);
		allocations = 0;
		still(&fr, &p, 0, p.height);
		CHECK(picture_untouched(&p), "a still, its allocation %d refused: drawn", refuse);
		CHECK(outstanding == 0, "a still, its allocation %d refused: %ld not given back", refuse, outstanding);
		picture_free(&p);
	}
	refuse = 0;
	picture_make(&p, 64, 32);
	allocations = 0;
	isp_render_full_nv12(&isp, &fr.f, fr.raw, p.y, p.y_stride, p.uv, p.uv_stride, 0, p.height, false);
	made = allocations;
	CHECK(made >= 1 && outstanding == 0, "in full: %d allocations, %ld not given back", made, outstanding);
	picture_free(&p);
	for (refuse = 1; refuse <= made; refuse++) {
		picture_make(&p, 64, 32);
		allocations = 0;
		isp_render_full_nv12(&isp, &fr.f, fr.raw, p.y, p.y_stride, p.uv, p.uv_stride, 0, p.height, false);
		CHECK(picture_untouched(&p), "in full, its allocation %d refused: drawn", refuse);
		CHECK(outstanding == 0, "in full, its allocation %d refused: %ld not given back", refuse, outstanding);
		picture_free(&p);
	}
	refuse = 0;
	free(fr.raw);
}

/* a RAW10 frame (Bayer 3, BGGR) of one light: each surface its red and blue over its green, 0 to 1 of the width each */
struct surface { float share, red, green, blue; };

static void
frame_lit(struct frame *fr, const struct surface *s, unsigned count, float light_red, float light_blue)
{
	frame_make(fr, 1280, 960, 1600);
	fr->f.bayer = 3;
	for (uint32_t y = 0; y < fr->f.height; y++) {
		for (uint32_t x = 0; x < fr->f.width; x++) {
			float at = (float)x / fr->f.width, v;
			unsigned i = 0;

			while (i + 1 < count && at >= s[i].share) {
				at -= s[i++].share;
			}
			v = (y & 1) == 0 && (x & 1) == 0 ? s[i].blue * light_blue : (y & 1) == 1 && (x & 1) == 1 ? s[i].red * light_red :
			    s[i].green;
			uint32_t value = 64 + (uint32_t)(v + 0.5f);
			uint8_t *group = fr->raw + (size_t)y * fr->f.stride + (size_t)(x / 4) * 5;

			group[x % 4] = (uint8_t)(value >> 2);
			group[4] = (uint8_t)((group[4] & ~(3u << (x % 4 * 2))) | (value & 3) << (x % 4 * 2));
		}
	}
}

/* the white balance found for a frame, from the one of the light `start', run until it stays */
static float
balanced(const struct frame *fr, struct isp_tuning *t, int start, float lux)
{
	struct isp_stats s;

	isp_init(&isp);
	isp.tuning = t;
	isp.lux = lux;
	isp.wb[0] = 1 / t->ref[start][0];
	isp.wb[2] = 1 / t->ref[start][1];
	for (int i = 0; i < 60; i++) {
		isp_measure(&isp, &fr->f, fr->raw, NULL, &s);
		isp_awb(&isp, &s, 0.3f);
	}
	return 1e6f / isp_cct(&isp);
}

/*
 * The white balance: a grey wall's light found from wherever it starts, beside more of brown wood and a blue coat than
 * there is of the wall; brown ground in daylight not taken for a lamp's light; kept when it is locked; and the same
 * pace however often it is run.
 */
static void
scenario_white_balance(void)
{
	/* (the IMX789's ten lights, rounded) */
	static struct isp_tuning t = { .refs = 10, .ref = { { 0.228f, 1.17f, 10000 }, { 0.382f, 0.779f, 7500 }, { 0.407f, 0.735f, 6500 },
	    { 0.461f, 0.602f, 5000 }, { 0.469f, 0.422f, 4150 }, { 0.501f, 0.432f, 4000 }, { 0.533f, 0.442f, 3800 },
	    { 0.751f, 0.34f, 2850 }, { 0.902f, 0.276f, 2300 }, { 1.188f, 0.163f, 1900 } } };
	static const struct surface room[] = { { 0.40f, 300, 300, 300 }, { 0.40f, 330, 220, 130 }, { 0.20f, 60, 90, 260 } };
	static const struct surface ground[] = { { 0.30f, 300, 300, 300 }, { 0.70f, 300, 220, 150 } };
	struct frame fr;

	frame_lit(&fr, room, 3, t.ref[7][0], t.ref[7][1]);
	for (int start = 1; start < 9; start++) {
		float mired = balanced(&fr, &t, start, 300);

		CHECK(fabsf(mired - 1e6f / 2850) < 40, "a room under 2850 K, from light %d: %.0f mired, not 351", start, mired);
	}
	float r = isp.wb[0], b = isp.wb[2];
	free(fr.raw);

	frame_lit(&fr, ground, 2, t.ref[2][0], t.ref[2][1]);
	float day = balanced(&fr, &t, 3, -50);
	CHECK(day > 130 && day < 250, "brown ground in daylight: %.0f mired", day);

	struct isp_stats s;
	isp.wb[0] = r;
	isp.wb[2] = b;
	isp.wb_locked = true;
	isp_measure(&isp, &fr.f, fr.raw, NULL, &s);
	isp_awb(&isp, &s, 1);
	CHECK(isp.wb[0] == r && isp.wb[2] == b, "locked, and changed");
	free(fr.raw);

	/* a module that sees more red and less blue than the tuning's: its greys by a bulb are still a bulb's */
	struct isp_tuning own = t;
	struct isp module = { .tuning = &own };
	isp_module_lights(&module, (const float[2]){ 1.02f, 0.98f }, (const float[2]){ 1.1f, 0.9f });
	CHECK(fabsf(own.ref[2][0] - 0.407f * 1.02f) < 1e-4f && fabsf(own.ref[2][1] - 0.735f * 0.98f) < 1e-4f, "daylight's by daylight's ratio");
	CHECK(fabsf(own.ref[9][0] - 1.188f * 1.1f) < 1e-4f && fabsf(own.ref[9][1] - 0.163f * 0.9f) < 1e-4f, "a bulb's by a bulb's ratio");
	CHECK(own.ref[5][0] > 0.501f * 1.021f && own.ref[5][0] < 0.501f * 1.099f, "between the two, between the ratios");
	frame_lit(&fr, room, 3, own.ref[7][0], own.ref[7][1]);
	float grey = balanced(&fr, &own, 3, 300);
	CHECK(fabsf(grey - 1e6f / 2850) < 40, "a room under 2850 K by its own lights: %.0f mired, not 351", grey);
	free(fr.raw);
	isp_init(&isp);

	float often = 1, once = 1 - isp_share(1000000000, 0.5f);
	for (int i = 0; i < 30; i++) {
		often *= 1 - isp_share(1000000000 / 30, 0.5f);
	}
	CHECK(fabsf(often - once) < 0.001f, "in a second, run 30 times %.4f is left, once %.4f", often, once);
}

/* from the main lens to the 3x one, which has nothing but the thing in the middle of the room: what light it comes to, in mired */
static float
longer(const struct frame *wide, struct isp_tuning *main_t, const struct frame *close, struct isp_tuning *own, float lux, bool match, bool *matched)
{
	struct isp_stats s;
	float parts[ISP_PARTS][2], mine[ISP_PARTS][2], wb[3], by[2];

	balanced(wide, main_t, 3, 300);
	const float light = isp_cct(&isp);

	isp_measure(&isp, &wide->f, wide->raw, NULL, &s);
	isp_parts(&isp, &wide->f, wide->raw, 4, parts);
	memcpy(wb, isp.wb, sizeof(wb));
	isp_around(&isp, &s, 8);
	CHECK(isp.around > 0, "what the main lens saw is not kept");
	isp.tuning = own;
	isp_light(&isp, light);
	isp_parts(&isp, &close->f, close->raw, 1, mine);
	*matched = match && isp_match(&isp, light, wb, parts, mine, by) > 0;
	isp.lux = lux;
	for (int i = 0; i < 60; i++) {
		isp_measure(&isp, &close->f, close->raw, NULL, &s);
		isp_awb(&isp, &s, 0.3f);
	}
	return 1e6f / isp_cct(&isp);
}

/*
 * The white balance of a longer lens: brown wood that fills its picture stays brown under the light the wider one found, and
 * goes by its own once the light is another; and a lamp whose grey the two have in other places than the reference lights
 * say comes out grey in both, unless it is not the same scene.
 */
static void
scenario_longer_lens(void)
{
	/* (the IMX789's and the OV08A10's lights) */
	static const struct isp_tuning main_t = { .refs = 10, .ref = { { 0.228f, 1.17f, 10000 }, { 0.382f, 0.779f, 7500 }, { 0.407f, 0.735f, 6500 },
	    { 0.461f, 0.602f, 5000 }, { 0.469f, 0.422f, 4150 }, { 0.501f, 0.432f, 4000 }, { 0.533f, 0.442f, 3800 },
	    { 0.751f, 0.34f, 2850 }, { 0.902f, 0.276f, 2300 }, { 1.188f, 0.163f, 1900 } } };
	static const struct isp_tuning tele_t = { .refs = 10, .ref = { { 0.125f, 1.026f, 10000 }, { 0.437f, 0.741f, 7500 }, { 0.471f, 0.713f, 6500 },
	    { 0.545f, 0.613f, 5000 }, { 0.562f, 0.468f, 4150 }, { 0.586f, 0.485f, 4000 }, { 0.61f, 0.502f, 3800 },
	    { 0.875f, 0.417f, 2850 }, { 1.082f, 0.365f, 2300 }, { 1.403f, 0.271f, 1900 } } };
	/* a wall, brown wood in the middle and a blue coat; and the wood alone, brown and browner */
	static const struct surface room[] = { { 0.36f, 300, 300, 300 }, { 0.14f, 330, 220, 130 }, { 0.14f, 300, 220, 115 }, { 0.21f, 300, 300, 300 }, { 0.15f, 60, 90, 260 } };
	static const struct surface wood[] = { { 0.5f, 330, 220, 130 }, { 0.5f, 300, 220, 115 } };
	static const struct surface wall[] = { { 1, 300, 300, 300 } };
	struct isp_tuning m = main_t, t = tele_t;
	struct frame wide, close;
	bool matched;

	/* by daylight, where brown wood alone is taken for a lamp's light */
	frame_lit(&wide, room, 5, m.ref[3][0], m.ref[3][1]);
	frame_lit(&close, wood, 2, t.ref[3][0], t.ref[3][1]);
	float alone = balanced(&close, &t, 3, 300), with = longer(&wide, &m, &close, &t, 300, true, &matched);
	CHECK(fabsf(alone - 200) > 45, "the wood alone is no trap: %.0f mired", alone);
	CHECK(fabsf(with - 200) < 25, "brown wood filling the 3x lens's picture: %.0f mired, not 200 (alone %.0f)", with, alone);
	CHECK(matched && fabsf(t.ref[3][0] / 0.545f - 1) < 0.03f && fabsf(t.ref[3][1] / 0.613f - 1) < 0.03f, "lights that were right are changed: %.3f %.3f",
	    t.ref[3][0], t.ref[3][1]);
	free(close.raw);

	/* the wall alone, under a lamp in the next room, 3 stops darker: the light there is */
	t = tele_t;
	frame_lit(&close, wall, 1, t.ref[7][0], t.ref[7][1]);
	float next = longer(&wide, &m, &close, &t, 300 + 3 * 46, false, &matched);
	CHECK(fabsf(next - 351) < 40, "in the next room: %.0f mired, not 351", next);
	/* (and the same wall with that in place of the wood: not the same scene) */
	t = tele_t;
	(void)longer(&wide, &m, &close, &t, 300, true, &matched);
	CHECK(!matched && t.ref[3][0] == 0.545f, "matched with another scene");
	free(close.raw);
	free(wide.raw);

	/* a lamp that is 5 % less red and 7 % less blue to the 3x lens than its lights say: a grey wall is grey in both */
	t = tele_t;
	frame_lit(&wide, room, 5, m.ref[7][0], m.ref[7][1]);
	frame_lit(&close, wood, 2, t.ref[7][0] * 0.95f, t.ref[7][1] * 0.93f);
	(void)longer(&wide, &m, &close, &t, 300, true, &matched);
	float red = isp.wb[0] * tele_t.ref[7][0] * 0.95f, blue = isp.wb[2] * tele_t.ref[7][1] * 0.93f;
	balanced(&wide, &m, 3, 300);
	red /= isp.wb[0] * m.ref[7][0];
	blue /= isp.wb[2] * m.ref[7][1];
	CHECK(matched && fabsf(red - 1) < 0.03f && fabsf(blue - 1) < 0.03f, "a grey wall under that lamp, 3x against 1x: red %.3f blue %.3f", red, blue);
	free(wide.raw);
	/* (parts too dark to tell are neither: it is asked again when there is more light) */
	float some[ISP_PARTS][2], none[ISP_PARTS][2] = { { 0 } }, by[2];
	for (int i = 0; i < ISP_PARTS; i++) {
		some[i][0] = some[i][1] = 1;
	}
	isp.tuning = &t;
	CHECK(isp_match(&isp, 2850, isp.wb, some, none, by) == 0, "all too dark, and yet told");
	free(close.raw);
	isp_init(&isp);
}

/* The sharpness of the IFE's picture: more of a sharp edge than of a soft one, and the same with its middle lines alone. */
static void
scenario_preview_sharpness(void)
{
	enum { W = 960, H = 720 };
	struct hakios_camera_frame f = { .width = 1920, .height = 1440, .preview_width = W, .preview_height = H, .preview_stride = W };
	uint8_t *sharp = malloc(W * H), *soft = malloc(W * H);
	float level;

	isp_init(&isp);
	for (int y = 0; y < H; y++) {
		for (int x = 0; x < W; x++) {
			int at = x % 64;

			sharp[y * W + x] = at < 32 ? 60 : 180;
			soft[y * W + x] = (uint8_t)(at < 32 ? 60 + at * 120 / 32 : 180 - (at - 32) * 120 / 32);
		}
	}
	float a = isp_sharpness_preview(&isp, &f, sharp, 0.3f, 0.3f, 0.7f, 0.7f, &level);
	float b = isp_sharpness_preview(&isp, &f, soft, 0.3f, 0.3f, 0.7f, 0.7f, NULL);
	CHECK(a > 2 * b && b > 0 && level > 0, "sharp %g, soft %g, level %g", a, b, level);
	f.preview_height = W * 9 / 16;
	float middle = isp_sharpness_preview(&isp, &f, sharp + (H - f.preview_height) / 2 * W, 0.3f, 0.3f, 0.7f, 0.7f, NULL);
	CHECK(fabsf(middle / a - 1) < 0.05f, "the middle 16:9 alone: %g, the whole %g", middle, a);
	/* (a window that is all above the lines there are: nothing to measure, nothing read) */
	CHECK(isp_sharpness_preview(&isp, &f, sharp, 0, 0, 1, 0.05f, NULL) == 0, "a window outside of the lines");
	CHECK(isp_sharpness_preview(&isp, &f, sharp, 0, 0, 1, 1, NULL) > 0, "the whole");
	free(sharp);
	free(soft);
}

static void
one_by_one(size_t n, void *context, void (*run)(void *, size_t))
{
	for (size_t i = 0; i < n; i++) {
		run(context, i);
	}
}

static uint32_t merge_seed = 1;

/* near enough to a normal deviate */
static float
merge_noise(void)
{
	float sum = 0;

	for (int i = 0; i < 12; i++) {
		merge_seed = merge_seed * 1664525u + 1013904223u;
		sum += (float)(merge_seed >> 8) / (1 << 24);
	}
	return sum - 6;
}

#define MW 1024
#define MH 768

/* the scene at a cell: soft detail over a slope, and a bright square whose left edge is at `square` */
static float
merge_scene(int x, int y, int colour, int square)
{
	float v = 30 + 60 * (float)y / MH + 18 * sinf(x * 0.11f) * cosf(y * 0.07f) + 9 * sinf(x * 0.031f + y * 0.043f);

	if (x >= square && x < square + 60 && y >= 200 && y < 260) {
		v = 230;
	}
	return v * (colour == 0 ? 0.6f : colour == 3 ? 0.8f : 1);
}

/* a frame whose camera moved by (dx, dy) cells, with noise */
static void
merge_frame(uint8_t *raw, int dx, int dy, int square, float noise)
{
	for (int y = 0; y < MH; y++) {
		for (int x = 0; x < MW; x += 4) {
			uint8_t *g = raw + y * (MW / 4 * 5) + x / 4 * 5;

			g[4] = 0;
			for (int i = 0; i < 4; i++) {
				int c = (y & 1) * 2 + (i & 1);
				float t = merge_scene((x + i) / 2 + dx, y / 2 + dy, c, square), v = 64 + t + noise * sqrtf(1 + t / 40) * merge_noise() + 0.5f;
				int q = v < 0 ? 0 : v > 1023 ? 1023 : (int)v;
				g[i] = (uint8_t)(q >> 2);
				g[4] |= (uint8_t)((q & 3) << (2 * i));
			}
		}
	}
}

/* the error against the first frame's scene, of a rectangle of cells */
static float
merge_error(const uint8_t *raw, int x0, int y0, int x1, int y1, int square, float lift)
{
	double sum = 0;
	long n = 0;

	for (int y = y0 * 2; y < y1 * 2; y++) {
		for (int x = x0 * 2; x < x1 * 2; x++) {
			const uint8_t *g = raw + y * (MW / 4 * 5) + x / 4 * 5;
			float v = (float)(g[x & 3] << 2 | (g[4] >> (2 * (x & 3)) & 3));
			float d = (v - 64) / lift - merge_scene(x / 2, y / 2, (y & 1) * 2 + (x & 1), square);
			sum += d * d;
			n++;
		}
	}
	return (float)sqrt(sum / n);
}

/* several frames made one: less noise, nothing doubled, nothing coloured */
static void
scenario_merge(void)
{
	static const int moved[6][2] = { { 0, 0 }, { 3, -2 }, { -7, 5 }, { 12, 9 }, { 40, -30 }, { -1, 1 } };
	struct hakios_camera_frame f = { .width = MW, .height = MH, .stride = MW / 4 * 5, .format = 1, .black = 64 };
	uint8_t *raw[6];

	for (int k = 0; k < 6; k++) {
		raw[k] = malloc((size_t)f.stride * MH);
		merge_frame(raw[k], moved[k][0], moved[k][1], 100, 8);
	}
	float before = merge_error(raw[0], 64, 64, 448, 320, 100, 1), used = merge_raw(&f, raw, 6, 2, one_by_one);
	float after = merge_error(raw[0], 64, 64, 448, 320, 100, 2);
	CHECK(used > 4.5f && used <= 6, "a hand-held six: %g frames' light", used);
	CHECK(after < before / 2, "noise %g, then %g", before, after);

	/* a thing that moves through a scene that does not: where it was in the others there is no trace of it */
	for (int k = 0; k < 6; k++) {
		merge_frame(raw[k], 0, 0, 100 + 25 * k, 8);
	}
	float at = merge_error(raw[0], 162, 205, 290, 255, 100, 1);
	used = merge_raw(&f, raw, 6, 1, one_by_one);
	float trace = merge_error(raw[0], 162, 205, 290, 255, 100, 1), thing = merge_error(raw[0], 104, 204, 156, 256, 100, 1);
	CHECK(used > 4.5f, "a thing that moves: %g frames' light", used);
	CHECK(trace <= at * 1.05f, "beside the thing: %g, then %g", at, trace);
	CHECK(thing < 25, "the thing itself: %g", thing);

	/* other scenes altogether: the first frame, as it was */
	for (int k = 0; k < 6; k++) {
		merge_frame(raw[k], 97 * k * k, 61 * k, 100, 1);
	}
	before = merge_error(raw[0], 64, 64, 448, 320, 100, 1);
	used = merge_raw(&f, raw, 6, 1, one_by_one);
	after = merge_error(raw[0], 64, 64, 448, 320, 100, 1);
	CHECK(after < before * 1.3f, "other scenes: %g, then %g (%g frames)", before, after, used);

	CHECK(merge_raw(&f, raw, 1, 1, one_by_one) == 0, "one frame is no burst");
	f.width = 100;
	CHECK(merge_raw(&f, raw, 6, 1, one_by_one) == 0, "too small");
	for (int k = 0; k < 6; k++) {
		free(raw[k]);
	}
}

/* a window of 2.6 times white with bars in it, in a room; light 1 is white at the picture's exposure */
static float
window_scene(int x, int y)
{
	if (x >= 200 && x < 330 && y >= 90 && y < 250) {
		return (x / 6) % 2 ? 2.6f : 2.0f;
	}
	return 0.12f + 0.1f * (float)x / (MW / 2) + ((x / 9 + y / 9) % 2 ? 0.02f : 0);
}

static void
window_frame(uint8_t *raw, int dx, int dy, float exposure)
{
	for (int y = 0; y < MH; y++) {
		for (int x = 0; x < MW; x += 4) {
			uint8_t *g = raw + y * (MW / 4 * 5) + x / 4 * 5;

			g[4] = 0;
			for (int i = 0; i < 4; i++) {
				float v = 64 + 959 * exposure * window_scene((x + i) / 2 + dx, y / 2 + dy) + 0.5f;
				int q = v > 1023 ? 1023 : (int)v;
				g[i] = (uint8_t)(q >> 2);
				g[4] |= (uint8_t)((q & 3) << (2 * i));
			}
		}
	}
}

/* the mean of the cells in a rectangle whose bar is odd or even, 1 at white */
static float
window_level(const uint8_t *raw, int x0, int y0, int x1, int y1, int bar)
{
	double sum = 0;
	long n = 0;

	for (int y = y0; y < y1; y++) {
		for (int x = x0; x < x1; x++) {
			const uint8_t *g = raw + y * 2 * (MW / 4 * 5) + x / 2 * 5;
			int i = (x & 1) * 2;
			if (bar < 0 || (x / 6) % 2 == bar) {
				sum += (g[i] << 2 | (g[4] >> (2 * i) & 3)) - 64;
				n++;
			}
		}
	}
	return (float)(sum / n / 959);
}

/* what is cut off at white, from a darker frame that was held a little elsewhere */
static void
scenario_highlights(void)
{
	struct hakios_camera_frame f = { .width = MW, .height = MH, .stride = MW / 4 * 5, .format = 1, .black = 64, .bayer = 3 };
	const float even[3] = { 1, 1, 1 };
	uint8_t *raw = malloc((size_t)f.stride * MH), *dark = malloc((size_t)f.stride * MH), *was = malloc((size_t)f.stride * MH);

	window_frame(raw, 0, 0, 1);
	window_frame(dark, 5, -3, 0.25f);
	memcpy(was, raw, (size_t)f.stride * MH);
	float most = merge_highlights(&f, raw, dark, 4, even, one_by_one);
	float high = window_level(raw, 215, 105, 315, 235, 1), less = window_level(raw, 215, 105, 315, 235, 0);
	CHECK(most > 2 && most < 2.8f, "the brightest: %g", most);
	CHECK(high < 1 && high > 0.7f, "the window's bars at %g and %g", high, less);
	CHECK(high / less > 1.12f, "the bars apart: %g and %g", high, less);
	float room = window_level(raw, 20, 20, 120, 360, -1), before = window_level(was, 20, 20, 120, 360, -1);
	CHECK(fabsf(room / before - 1) < 0.01f, "the room: %g, then %g", before, room);

	/* nothing is cut off: nothing is done */
	window_frame(raw, 0, 0, 0.3f);
	window_frame(dark, 0, 0, 0.075f);
	memcpy(was, raw, (size_t)f.stride * MH);
	most = merge_highlights(&f, raw, dark, 4, even, one_by_one);
	CHECK(most <= 1.02f && memcmp(was, raw, (size_t)f.stride * MH) == 0, "a scene within white: %g", most);
	CHECK(merge_highlights(&f, raw, dark, 1, even, one_by_one) == 0, "no darker frame");

	/* the darker frame is as light as the picture: its sensor had the exposure a frame later than said */
	window_frame(raw, 0, 0, 1);
	window_frame(dark, 0, 0, 1);
	memcpy(was, raw, (size_t)f.stride * MH);
	most = merge_highlights(&f, raw, dark, 4, even, one_by_one);
	CHECK(most == 0 && memcmp(was, raw, (size_t)f.stride * MH) == 0, "a frame that is not darker is laid over the picture: %g", most);
	free(raw);
	free(dark);
	free(was);
}

static int
raw10_at(const uint8_t *raw, uint32_t stride, int x, int y)
{
	const uint8_t *g = raw + (size_t)y * stride + x / 4 * 5;

	return g[x & 3] << 2 | (g[4] >> (2 * (x & 3)) & 3);
}

/* four lamps in a dim room, in the light they send: red, green and blue, 1 being what cuts green off in the picture */
static const struct lamp {
	const char *what;
	int x;                          /* in cells, 40 wide */
	float light[3];
} lamps[] = {
	{ "far brighter than the darker frame can tell", 60, { 12, 12, 12 } },
	{ "somewhat brighter than it can tell", 160, { 6, 6, 6 } },
	{ "within what it can tell", 260, { 3, 3, 3 } },
	{ "red, brighter than it can tell", 360, { 20, 0.6f, 0.4f } },
};
static const float lamp_wb[3] = { 1.87f, 1, 2.27f };

static void
lamp_frame(uint8_t *raw, float exposure)
{
	static const int colour[4] = { 2, 1, 1, 0 };            /* BGGR */

	memset(raw, 0, (size_t)(MW / 4 * 5) * MH);
	for (int y = 0; y < MH; y++) {
		for (int x = 0; x < MW; x++) {
			const int c = colour[(y & 1) * 2 + (x & 1)];
			float light = 0.15f;

			for (size_t i = 0; i < sizeof(lamps) / sizeof(lamps[0]); i++) {
				if (x / 2 >= lamps[i].x && x / 2 < lamps[i].x + 40 && y / 2 >= 100 && y / 2 < 140) {
					light = lamps[i].light[c];
				}
			}
			const float v = 64 + 959 * exposure * light / lamp_wb[c] + 0.5f;
			const int q = v > 1023 ? 1023 : (int)v;
			uint8_t *g = raw + (size_t)y * (MW / 4 * 5) + x / 4 * 5;

			g[x & 3] = (uint8_t)(q >> 2);
			g[4] |= (uint8_t)((q & 3) << (2 * (x & 3)));
		}
	}
}

/* a lamp too bright for the darker frame too is white, not the colour that the white balance makes of the sensor's white */
static void
scenario_glare(void)
{
	const struct hakios_camera_frame f = { .width = MW, .height = MH, .stride = MW / 4 * 5, .format = 1, .black = 64, .bayer = 3 };
	uint8_t *raw = malloc((size_t)f.stride * MH), *dark = malloc((size_t)f.stride * MH);

	lamp_frame(raw, 1);
	lamp_frame(dark, 0.25f);
	CHECK(merge_highlights(&f, raw, dark, 4, lamp_wb, one_by_one) > 2, "there is light above white");
	for (size_t i = 0; i < sizeof(lamps) / sizeof(lamps[0]); i++) {
		float sum[3] = { 0, 0, 0 };

		for (int y = 210; y < 270; y += 2) {
			for (int x = 2 * lamps[i].x + 10; x < 2 * lamps[i].x + 70; x += 2) {
				const float n = 900 * 959;
				sum[2] += (float)(raw10_at(raw, f.stride, x, y) - 64) * lamp_wb[2] / n;
				sum[1] += (float)(raw10_at(raw, f.stride, x + 1, y) + raw10_at(raw, f.stride, x, y + 1) - 128) / 2 / n;
				sum[0] += (float)(raw10_at(raw, f.stride, x + 1, y + 1) - 64) * lamp_wb[0] / n;
			}
		}
		if (lamps[i].light[1] == lamps[i].light[0]) {
			CHECK(fabsf(sum[0] / sum[1] - 1) < 0.03f && fabsf(sum[2] / sum[1] - 1) < 0.03f, "a white lamp, %s: red %.2f, green %.2f, blue %.2f",
			    lamps[i].what, sum[0], sum[1], sum[2]);
			CHECK(sum[1] > 0.6f && sum[1] < 1.01f, "a white lamp, %s: at %.2f of white", lamps[i].what, sum[1]);
		} else {
			CHECK(sum[1] < 0.35f * sum[0] && sum[2] < 0.35f * sum[0], "a lamp, %s: red %.2f, green %.2f, blue %.2f", lamps[i].what, sum[0],
			    sum[1], sum[2]);
		}
	}
	free(raw);
	free(dark);
}

/* a slanted band of glare and a round one, as far as each pixel is from their edge (under 0: in the light) */
static float
glare_edge(int x, int y)
{
	const float band = fabsf((x - 110) * 0.96f + (y - 380) * 0.28f) - 40, disc = hypotf(x - 700.0f, y - 380.0f) - 120;

	return band < disc ? band : disc;
}

/* light 1 cuts green off in the picture; every pixel its own, so that the edge goes through the cells anyhow */
static void
glare_frame(uint8_t *raw, float exposure, const float light[3], float soft)
{
	static const int colour[4] = { 2, 1, 1, 0 };            /* BGGR */

	memset(raw, 0, (size_t)(MW / 4 * 5) * MH);
	for (int y = 0; y < MH; y++) {
		for (int x = 0; x < MW; x++) {
			const int c = colour[(y & 1) * 2 + (x & 1)];
			const float in = 0.5f - 0.5f * erff(glare_edge(x, y) / (soft * 1.414f));
			const float v = 64 + 959 * exposure * (0.15f + (light[c] - 0.15f) * in) / lamp_wb[c] + 0.5f;
			const int q = v > 1023 ? 1023 : (int)v;
			uint8_t *g = raw + (size_t)y * (MW / 4 * 5) + x / 4 * 5;

			g[x & 3] = (uint8_t)(q >> 2);
			g[4] |= (uint8_t)((q & 3) << (2 * (x & 3)));
		}
	}
}

/* beside glare the room is as light as it is: no pixel of it comes out black for sharing a cell with the light */
static void
scenario_glare_edge(void)
{
	static const struct { const char *what; float light[3], soft; } cases[] = {
		{ "three times white", { 3, 3, 3 }, 0.5f }, { "twelve times white", { 12, 12, 12 }, 0.5f },
		{ "twelve times white, softer", { 12, 12, 12 }, 1 }, { "a red lamp", { 12, 0.5f, 0.4f }, 0.5f },
	};
	static const int colour[4] = { 2, 1, 1, 0 };
	const struct hakios_camera_frame f = { .width = MW, .height = MH, .stride = MW / 4 * 5, .format = 1, .black = 64, .bayer = 3 };
	uint8_t *raw = malloc((size_t)f.stride * MH), *dark = malloc((size_t)f.stride * MH);

	for (size_t k = 0; k < sizeof(cases) / sizeof(cases[0]); k++) {
		float least = 9;
		double red = 0, green = 0, deep = 0;
		long in = 0, deeper = 0;
		long rim = 0, light = 0;

		glare_frame(raw, 1, cases[k].light, cases[k].soft);
		glare_frame(dark, 0.25f, cases[k].light, cases[k].soft);
		CHECK(merge_highlights(&f, raw, dark, 4, lamp_wb, one_by_one) > 2, "there is light above white");
		for (int y = 0; y < MH; y++) {
			for (int x = 0; x < MW; x++) {
				const int c = colour[(y & 1) * 2 + (x & 1)];
				const float v = (float)(raw10_at(raw, f.stride, x, y) - 64) * lamp_wb[c] / 959, far = glare_edge(x, y);

				/* (in a red light green and blue are dark by right; the outermost pixels have no neighbours to tell by) */
				if (far > (cases[k].light[1] < 1 ? 1.5f : -6) && far < 6 && x > 0 && y > 0 && x < MW - 1 && y < MH - 1) {
					least = v < least ? v : least;
				}
				if (c == 1 && far < -8 && far > -14) {
					deep += v;
					deeper++;
				}
				/* (the light itself keeps its colour up to its edge) */
				if (far > -12 && far < -3 && c != 2) {
					red += c == 0 ? 2 * v : 0;
					green += c == 1 ? v : 0;
					in++;
				}
			}
		}
		CHECK(least > 0.13f, "%s: the darkest pixel by the edge at %.3f, the room at 0.150", cases[k].what, least);
		/* the last greens within the light are made as much less as those further in, but for some that are half out of it */
		for (int y = 2; y < MH - 2; y++) {
			for (int x = 2 + (y & 1 ? 0 : 1); x < MW - 2; x += 2) {
				const float far = glare_edge(x, y);

				if (far < -0.5f && far > -1) {
					rim++;
					light += raw10_at(raw, f.stride, x, y) - 64 > 1.3 * 959 * deep / deeper;
				}
			}
		}
		CHECK(rim > 100 && light * 10 < rim * 3, "%s: %ld of the last %ld greens in the light are lighter than those within", cases[k].what,
		    light, rim);
		if (cases[k].light[1] < 1) {
			CHECK(in > 0 && green < 0.35 * red, "%s: green %.2f of red by the edge", cases[k].what, green / red);
		} else {
			CHECK(in > 0 && fabs(green / red - 1) < 0.05, "%s: green %.2f of red by the edge", cases[k].what, green / red);
		}
	}
	free(raw);
	free(dark);
}

/* ---- a finer picture of the middle of several frames */

/* light at a place of the sensor, in pixels: soft detail, and faint stripes that come every three of them */
static float
stripes(float x, float y)
{
	return 300 + 0.1f * x + 90 * sinf(x * 0.055f) * cosf(y * 0.035f) + 45 * sinf(x * 0.31f + y * 0.043f) * sinf(y * 0.27f - x * 0.019f) +
	    24 * sinf(x * 1.95f + y * 0.35f);
}

static void
stripes_frame(uint8_t *raw, float dx, float dy, float noise)
{
	for (int y = 0; y < MH; y++) {
		for (int x = 0; x < MW; x += 4) {
			uint8_t *g = raw + y * (MW / 4 * 5) + x / 4 * 5;

			g[4] = 0;
			for (int i = 0; i < 4; i++) {
				const int q = (int)(64 + stripes(x + i - dx, y - dy) + noise * merge_noise() + 0.5f);

				g[i] = (uint8_t)(q >> 2);
				g[4] |= (uint8_t)((q & 3) << (2 * i));
			}
		}
	}
}

/*
 * The zoomed photograph's: the middle half of twelve frames that lie apart by parts of a pixel, taken where it lies in them, made
 * twice as fine each way. It is what the middles by themselves would give, and, made crisp, nearer to the scene than one frame
 * drawn larger.
 */
static void
scenario_finer(void)
{
	enum { N = 12, X = MW / 4, Y = MH / 4, W = MW / 2, H = MH / 2 };
	const uint32_t stride = MW / 4 * 5, own = W / 4 * 5;
	const struct hakios_camera_frame in = { .width = W, .height = H, .stride = stride, .format = 1, .black = 64, .bayer = 3 };
	const struct hakios_camera_frame to = { .width = 2 * W, .height = 2 * H, .stride = 2 * own, .format = 1, .black = 64, .bayer = 3 };
	struct hakios_camera_frame alone = in;
	uint8_t *raw[N], *part[N], *middle[N], *out = malloc((size_t)to.stride * to.height), *same = malloc((size_t)to.stride * to.height);
	float spread = 0, unused = 0;

	alone.stride = own;
	for (int k = 0; k < N; k++) {
		raw[k] = malloc((size_t)stride * MH);
		stripes_frame(raw[k], (float)(k * 5 % 12) / 6 - 0.9f * (k > 0), (float)(k * 7 % 12) / 6 - 0.9f * (k > 0), 6);
		middle[k] = raw[k] + (size_t)Y * stride + X / 4 * 5;
		part[k] = malloc((size_t)own * H);
		for (int y = 0; y < H; y++) {
			memcpy(part[k] + (size_t)y * own, middle[k] + (size_t)y * stride, own);
		}
	}
	const float light = merge_large(&in, middle, N, 1, &to, out, &spread, one_by_one);
	CHECK(light > 8, "the light of %g frames", light);
	CHECK(spread > 0.4f && spread < 1.2f, "%g pixels apart", spread);
	CHECK(merge_large(&alone, part, N, 1, &to, same, &unused, one_by_one) == light && memcmp(out, same, (size_t)to.stride * to.height) == 0,
	    "the middle where it lies is as the middle by itself");

	/* one that shows something else altogether is let be, and is not what says how far they lie apart */
	float with = 0;
	for (int y = 0; y < H; y++) {
		for (uint32_t x = 0; x < own; x++) {
			part[5][(size_t)y * own + x] = (uint8_t)(60 + ((x / 45 + y / 23) % 3) * 50);
		}
	}
	CHECK(merge_large(&alone, part, N, 1, &to, same, &with, one_by_one) > 7, "the others count");
	CHECK(fabsf(with - spread) < 0.15f, "%g pixels apart, with a stranger among them %g", spread, with);

	/* the green ones, against the scene there: the finer picture's, and one frame's drawn between its nearest greens */
	merge_crisp(&to, out, same, MERGE_CRISP, one_by_one);
	double finer = 0, larger = 0;
	long n = 0;
	for (int y = 32; y < 2 * H - 32; y++) {
		for (int x = 32 + ((y & 1) == 0); x < 2 * W - 32; x += 2) {
			const float u = X + (x + 0.5f) / 2 - 0.5f, v = Y + (y + 0.5f) / 2 - 0.5f, is = stripes(u, v);
			const float d = raw10_at(same, to.stride, x, y) - 64 - is;
			float sum = 0, of = 0;

			for (int j = (int)v - 1; j <= (int)v + 2; j++) {
				for (int i = (int)u - 1; i <= (int)u + 2; i++) {
					const float w = ((i ^ j) & 1) == 0 ? 0 : fmaxf(0, 1.5f - hypotf(i - u, j - v));

					sum += w * (raw10_at(raw[0], stride, i, j) - 64);
					of += w;
				}
			}
			finer += d * d;
			larger += (sum / of - is) * (sum / of - is);
			n++;
		}
	}
	finer = sqrt(finer / n);
	larger = sqrt(larger / n);
	CHECK(finer < 0.8 * larger, "off the scene by %g, one frame drawn larger by %g", finer, larger);
	for (int k = 0; k < N; k++) {
		free(raw[k]);
		free(part[k]);
	}
	free(out);
	free(same);
}

/* that colour, with stripes so strong from the 512th pixel on */
static void
crisp_frame(const struct hakios_camera_frame *f, const int colour[4], float strong, uint8_t *raw)
{
	for (int y = 0; y < (int)f->height; y++) {
		for (int x = 0; x < MW; x++) {
			const float by = x < 512 ? 1 : 1 + strong * sinf(x * 1.2f);
			const int v = (int)(64 + (colour[(y & 1) * 2 + (x & 1)] - 64) * by + 0.5f);
			uint8_t *g = raw + (size_t)y * f->stride + x / 4 * 5;

			g[x & 3] = (uint8_t)(v >> 2);
			g[4] = (uint8_t)((g[4] & ~(3 << 2 * (x & 3))) | (v & 3) << 2 * (x & 3));
		}
	}
}

/* pixels from x0 to x1 that are more than one of 1023 off */
static int
crisp_changed(const struct hakios_camera_frame *f, const uint8_t *raw, const uint8_t *out, int x0, int x1)
{
	int n = 0;

	for (int y = 0; y < (int)f->height; y++) {
		for (int x = x0; x < x1; x++) {
			n += abs(raw10_at(out, f->stride, x, y) - raw10_at(raw, f->stride, x, y)) > 1;
		}
	}
	return n;
}

/* a picture made crisp: an even colour stays as it is, to the last line, and so does what is faint; detail gets stronger, evenly */
static void
scenario_crisp(void)
{
	static const int colour[4] = { 200, 480, 500, 130 };    /* (B Gb, Gr R: far from grey) */
	const struct hakios_camera_frame f = { .width = MW, .height = 70, .stride = MW / 4 * 5, .format = 1, .black = 64, .bayer = 3 };
	uint8_t *raw = calloc(f.stride, f.height), *out = calloc(f.stride, f.height);
	int most = 0, least = 9999, n;

	crisp_frame(&f, colour, 0.006f, raw);
	merge_crisp(&f, raw, out, MERGE_CRISP, one_by_one);
	n = crisp_changed(&f, raw, out, 0, MW);
	CHECK(n == 0, "%d pixels of an even colour and of stripes of 6 thousandths are changed", n);
	crisp_frame(&f, colour, 0.1f, raw);
	merge_crisp(&f, raw, out, 1.5f, one_by_one);
	n = crisp_changed(&f, raw, out, 0, 500);
	CHECK(n == 0, "%d pixels beside stripes are changed", n);
	for (int y = 0; y < (int)f.height; y++) {
		for (int x = 640; x < 900; x++) {
			const int at = (y & 1) * 2 + (x & 1), v = (raw10_at(out, f.stride, x, y) - 64) * 1000 / (colour[at] - 64);

			most = v > most ? v : most;
			least = v < least ? v : least;
		}
	}
	CHECK(most > 1130 && most < 1260 && least < 870 && least > 740, "stripes of a tenth are from %d to %d thousandths", least, most);
	merge_crisp(&f, raw, out, 0, one_by_one);
	CHECK(memcmp(raw, out, (size_t)f.stride * f.height) == 0, "by nothing: the same");
	refuse = allocations + 1;
	merge_crisp(&f, raw, out, 1.5f, one_by_one);
	refuse = 0;
	CHECK(memcmp(raw, out, (size_t)f.stride * 32) == 0, "without memory for a piece: that piece as it was");
	free(raw);
	free(out);
}

/* the lens shading of a part of the frame is the whole one's there */
static void
scenario_shading_part(void)
{
	static struct isp isp, part;
	float whole[3], there[3];

	isp_init(&isp);
	isp.lsc.on = true;
	for (int c = 0; c < 3; c++) {
		for (int y = 0; y < LSC_H; y++) {
			for (int x = 0; x < LSC_W; x++) {
				isp.lsc.gain[c][y][x] = 1 + 0.02f * (c + 1) * (x - 8) * (x - 8) + 0.03f * (y - 6) * (y - 6);
			}
		}
	}
	part = isp;
	isp_lsc_part(&part, (const float[4]){ 0, 0, 1, 1 });
	CHECK(memcmp(&part.lsc, &isp.lsc, sizeof(isp.lsc)) == 0, "the whole of it is as it was");
	isp_lsc_part(&part, (const float[4]){ 0.25f, 0.25f, 0.5f, 0.5f });
	for (int i = 0; i <= 8; i++) {
		lsc_at(&isp, 0.25f + i / 16.0f, 0.25f + i / 16.0f, whole);
		lsc_at(&part, i / 8.0f, i / 8.0f, there);
		for (int c = 0; c < 3; c++) {
			CHECK(fabsf(whole[c] - there[c]) < 0.01f, "place %d, colour %d: %g, in the part %g", i, c, whole[c], there[c]);
		}
	}
	part.lsc.on = false;
	isp_lsc_part(&part, (const float[4]){ 0, 0, 0.5f, 0.5f });
	CHECK(!part.lsc.on, "none stays none");
}

/* ---- the exposure, and the digital gain that goes with it ------------------------------------------------------ */

/* a sensor that has what it is asked three frames later; `says': its frames tell their digital gain (camera-sm8450's do) */
struct sensor {
	struct hakios_camera_frame f;
	struct hakios_camera_command to;
	uint64_t from;
	uint32_t digital;
	bool says;
};

static void
sensor_start(struct sensor *s, uint32_t gain, uint32_t digital, bool says)
{
	*s = (struct sensor){ .digital = digital, .says = says, .f = { .exposure_lines = 3096, .line_ns = 10600, .gain = gain,
	    .gain_unity = 256, .gain_max = 64 * 256, .frame_lines = 3144, .frame_lines_min = 3144, .frame_lines_max = 0xfff0,
	    .margin = 48, .exposure_lines_min = 16, .digital = says ? digital : 0 } };
}

static void
sensor_next(struct sensor *s, const struct hakios_camera_command *asked)
{
	if (asked != NULL) {
		s->to = *asked;
		s->from = s->f.sequence + 3;
	}
	s->f.sequence++;
	if (s->from != 0 && s->f.sequence >= s->from) {
		s->f.exposure_lines = s->to.a;
		s->f.gain = s->to.b;
		s->f.frame_lines = s->to.c;
		s->digital = s->to.d != 0 ? s->to.d : s->digital;
		s->f.digital = s->says ? s->digital : 0;
		s->from = 0;
	}
}

/* green's level in the sensor's frame: `light' at the longest exposure of a usual frame and 1x */
static double
sensor_level(const struct sensor *s, double light)
{
	return fmin(959, light * s->f.exposure_lines / 3096 * s->f.gain / s->f.gain_unity);
}

/*
 * After a change of lens: the new one begins with the last one's digital gain, and AE takes it back for the sensor's own. The
 * picture -- a frame times the digital gain it is drawn with -- goes to its light without a frame darker than the first or
 * much brighter than the last. (The gain given up before the sensor had its own, there was one at a quarter.)
 */
static void
scenario_exposure(void)
{
	for (int says = 0; says < 2; says++) {
		for (int video = 0; video < 2; video++) {
			struct sensor s;
			struct isp isp;
			const double first = 4 * sensor_level(&(struct sensor){ .f = { .exposure_lines = 3096, .gain = 16, .gain_unity = 1 } },
			    0.8 * 0.15 * 959 / 64);
			double darkest = 1e9, brightest = 0, last = 0;
			uint32_t asked = 0;

			sensor_start(&s, 16 * 256, 4 * 4096, says);
			isp_init(&isp);
			isp.digital = 4;
			isp.max_frame_lines = video ? 3144 : 0;
			for (int i = 0; i < 40; i++) {
				struct hakios_camera_command c;
				struct isp_stats st = { 0 };
				/* (that exposure makes 0.8 of what AE goes for) */
				const double level = sensor_level(&s, 0.8 * 0.15 * 959 / 64);

				isp_exposed(&isp, &s.f);
				st.mean[1] = level;
				st.bright = 2 * level;
				const bool ask = isp_ae(&isp, &s.f, &st, &c);
				const double drawn = level * isp.digital;

				darkest = fmin(darkest, drawn);
				brightest = fmax(brightest, drawn);
				last = drawn;
				asked += ask;
				sensor_next(&s, ask ? &c : NULL);
			}
			CHECK(asked > 0 && isp.digital < 2, "%s, %s: asked %u times, digital %.2fx at the end", says ? "told" : "not told",
			    video ? "a video" : "a photograph", asked, isp.digital);
			CHECK(darkest > 0.99 * first, "%s, %s: a frame at %.2f of the first's light", says ? "told" : "not told",
			    video ? "a video" : "a photograph", darkest / first);
			CHECK(brightest < 1.1 * last && last > 0.9 * 0.15 * 959 && last < 1.1 * 0.15 * 959, "%s, %s: a frame at %.2f of the last's "
			    "light, which is %.0f", says ? "told" : "not told", video ? "a video" : "a photograph", brightest / last, last);
		}
	}
}

/*
 * An exposure held, and the slider moved meanwhile: the picture follows by the digital gain alone, one step after another
 * (the next is not asked before the last has come), and what is held is not left behind.
 */
static void
scenario_exposure_held(void)
{
	for (int says = 0; says < 2; says++) {
		struct sensor s;
		struct isp isp;
		uint32_t asked = 0, lines, gain;

		sensor_start(&s, 1024, 4096, says);
		isp_init(&isp);
		lines = s.f.exposure_lines;
		gain = s.f.gain;
		for (int i = 0; i < 40; i++) {
			struct hakios_camera_command c;
			/* (a stop more over ten frames, and left there) */
			const float want = exp2f(i < 10 ? i / 10.0f : 1);

			isp_exposed(&isp, &s.f);
			const bool ask = isp_hold(&isp, &s.f, want, &c);

			CHECK(!ask || (c.a == lines && c.b == gain && c.c == s.f.frame_lines), "asked for %u lines, gain %u", c.a, c.b);
			CHECK(!ask || !says || s.from == 0, "asked again before the last has come, at frame %d", i);
			asked += ask;
			sensor_next(&s, ask ? &c : NULL);
		}
		/* (a driver that knows no digital gain has nothing to come) */
		CHECK(asked >= 3 && asked <= (says ? 6 : 10), "%s: asked %u times", says ? "told" : "not told", asked);
		CHECK(fabsf(isp.digital - 2) < 0.001f, "%s: digital %.3fx at the end, of 2", says ? "told" : "not told", isp.digital);
	}
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "frames_taken", scenario_frames_taken },
		{ "odd_frames", scenario_odd_frames },
		{ "still_in_pieces", scenario_still_in_pieces },
		{ "no_memory", scenario_no_memory },
		{ "white_balance", scenario_white_balance },
		{ "longer_lens", scenario_longer_lens },
		{ "preview_sharpness", scenario_preview_sharpness },
		{ "merge", scenario_merge },
		{ "glare", scenario_glare },
		{ "glare_edge", scenario_glare_edge },
		{ "finer", scenario_finer },
		{ "crisp", scenario_crisp },
		{ "shading_part", scenario_shading_part },
		{ "highlights", scenario_highlights },
		{ "exposure", scenario_exposure },
		{ "exposure_held", scenario_exposure_held },
	};

	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			printf("%s\n", scenarios[i].name);
		}
		return 0;
	}
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenarios[i].run();
			printf("camera_isp_test %s: %d checks, %d failed\n", argv[1], checks, failures);
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
