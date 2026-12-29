/*
 * What a thread and its app ask of a processor core, worked out as board/app_load.c is told of each switch: the arithmetic
 * alone, compiled by workbench/app_load_test.c as well.
 *
 * A load is a share of what the fastest core does at its top speed: APP_LOAD_FULL is all of it. A core at a lower speed, or of
 * a slower kind, can give less, and a thread that runs on it all the time has that much. So a load says what the work
 * needs, wherever it ran and however fast that core was.
 */
#ifndef HAKIOS_BOARD_APP_LOAD_CORE_H
#define HAKIOS_BOARD_APP_LOAD_CORE_H

#include <stdint.h>

#define APP_LOAD_FULL           (1u << 20)

/*
 * How fast a load follows: half of the way in 8 ms, a frame of the panel's 120 a second. A thread that begins to work all the
 * time has 7/8 of it after three frames. The most it was fades by half in 64 ms, eight frames: a thread that works once in a frame
 * of 60, 30 or 24 a second is known by its work and not by the pause after it.
 * Its mean goes half of the way in the same 64 ms: a few ms of hard work in each frame are a high peak and a low mean.
 */
#define APP_LOAD_HALF_MS        8
#define APP_LOAD_PEAK_HALF_MS   64

/* a thread never told of a frame; it has, and is between two; it is at one */
enum { APP_LOAD_FRAME_NONE, APP_LOAD_FRAME_TOLD, APP_LOAD_FRAME_OPEN };

/* what is kept for each thread, in the 64 bytes XNU has for a performance controller there (struct perfcontrol_state); 0 at first */
struct app_load_thread {
	uint64_t at;                    /* the time the load is worked out to, in ticks of the clock */
	uint32_t load;
	uint32_t peak;                  /* the most it was, fading */
	uint64_t did;                   /* its work since it was made: ticks x capacity, without ... */
	uint64_t stalled;               /* ... the ticks its core stood still for the memory meanwhile, which no clock shortens */
	uint32_t frame;                 /* APP_LOAD_FRAME_*: whether it tells the kernel when it is at a frame's work */
	uint32_t mean;                  /* the load over eight frames */
};

/* 2^-(ticks/half) in 2^32nds: a cubic that is right to 1 in 12,000, and at both of its ends */
static inline uint64_t
app_load_fade(uint64_t ticks, uint64_t half)
{
	const uint64_t whole = ticks / half;
	uint64_t part, t;

	if (whole >= 32) {
		return 0;
	}
	part = ((ticks % half) << 32) / half;
	t = 0x3b2fec57ull - (part * 0x0a2339c1ull >> 32);
	t = 0xb10cb296ull - (part * t >> 32);
	return ((1ull << 32) - (part * t >> 32)) >> whole;
}

static inline uint32_t
app_load_faded(uint32_t load, uint64_t ticks, uint64_t half)
{
	return (uint32_t)(load * app_load_fade(ticks, half) >> 32);
}

/* T ran from START to END on a core that gave CAPACITY (of APP_LOAD_FULL), after the pause since it was looked at last */
static inline void
app_load_ran(struct app_load_thread *t, uint64_t start, uint64_t end, uint32_t capacity, uint64_t half, uint64_t peak_half)
{
	uint64_t left;

	if (end <= start) {
		return;
	}
	if (t->at != 0 && start > t->at) {
		t->load = app_load_faded(t->load, start - t->at, half);
	}
	left = app_load_fade(end - start, half);
	t->load = (uint32_t)((t->load * left + capacity * ((1ull << 32) - left)) >> 32);
	t->peak = t->at != 0 && end > t->at ? app_load_faded(t->peak, end - t->at, peak_half) : t->peak;
	if (t->at != 0 && start > t->at) {
		t->mean = app_load_faded(t->mean, start - t->at, peak_half);
	}
	left = app_load_fade(end - start, peak_half);
	t->mean = (uint32_t)((t->mean * left + capacity * ((1ull << 32) - left)) >> 32);
	if (t->peak < t->load) {
		t->peak = t->load;
	}
	t->at = end;
}

/* what a core at KHZ gives, of APP_LOAD_FULL: PER_MHZ is what its kind does in a MHz, BEST the most any core does (its kHz x that) */
static inline uint32_t
app_load_capacity(uint32_t khz, uint32_t per_mhz, uint64_t best)
{
	const uint64_t gives = best != 0 ? ((uint64_t)khz * per_mhz << 20) / best : APP_LOAD_FULL;

	return gives < APP_LOAD_FULL ? (uint32_t)gives : APP_LOAD_FULL;
}

#endif /* HAKIOS_BOARD_APP_LOAD_CORE_H */
