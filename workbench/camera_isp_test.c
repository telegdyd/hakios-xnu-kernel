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

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "frames_taken", scenario_frames_taken },
		{ "odd_frames", scenario_odd_frames },
		{ "still_in_pieces", scenario_still_in_pieces },
		{ "no_memory", scenario_no_memory },
		{ "white_balance", scenario_white_balance },
		{ "preview_sharpness", scenario_preview_sharpness },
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
