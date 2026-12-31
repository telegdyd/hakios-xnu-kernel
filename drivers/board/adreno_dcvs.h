/*
 * How fast the GPU is asked to run (board feature gpu-dcvs; board/adreno.c): the pure part, shared with the host
 * test (workbench/adreno_dcvs_test.c). Speeds are counted from 1 (the slowest of the board's gpu { } speeds-khz) to
 * `top` (the fastest); times are of a monotonic clock, in nanoseconds; temperatures in thousandths of a degree.
 *
 * From the OnePlus 10 Pro's port (negroni-dev's hakios.dcvs.h, measured there with 220, 317 and 492 MHz: idle
 * 0.7 % busy, a command processor kept at work 98.5 %), with the speeds of a board instead of three.
 */
#ifndef _HAKIOS_ADRENO_DCVS_H
#define _HAKIOS_ADRENO_DCVS_H

#include <stdbool.h>
#include <stdint.h>

#define ADRENO_DCVS_IDLE_NS     200000000ull    /* this long without load: one speed down; a submission after this
                                                 * long without one: a new burst, at the fastest allowed at once */

/*
 * The fastest speed the GPU's own two sensors allow, from what they allowed at the last look: from 95 degrees on (the
 * hotter of the two; Qualcomm's junction limit for the Adreno, stock's gpuss trip "tj_cfg", its 5 degrees back) one
 * less each look, up again one each look from 90 down; the slowest at once from 105. A sensor without a reading: the
 * slowest, as for the hottest (missing is not 0 degrees). `valid`: bit 0 and 1, which of the two have a reading.
 */
static inline unsigned
adreno_thermal_cap(unsigned previous, unsigned top, unsigned valid, int32_t t0, int32_t t1)
{
	int32_t hottest = t0 > t1 ? t0 : t1;

	if (valid != 3 || hottest >= 105000) {
		return 1;
	}
	previous = previous < 1 ? 1 : previous > top ? top : previous;
	if (hottest >= 95000) {
		return previous > 1 ? previous - 1 : 1;
	}
	return hottest <= 90000 && previous < top ? previous + 1 : previous;
}

/*
 * The fastest speed the SoC's thermal limiter allows (board/thermal.c, hakios_thermal_step(): `step` of `most`, how far
 * it holds the processors back for the hottest of all the SoC's sensors): the top while it holds nothing back, the
 * slowest when it holds back all it can, and in between as far down the GPU's speeds as it is down its own rows, to
 * the nearest speed: a row or two of the processors' many costs the GPU nothing (the phone sits between thermal's
 * clear and trip most of a run, held back a row or so, and the GPU at one speed less lost its fastest for all of
 * it). A phone hot from its processors draws less with its GPU too.
 */
static inline unsigned
adreno_soc_cap(unsigned top, uint32_t step, uint32_t most)
{
	uint32_t down;

	if (top <= 1 || most == 0 || step == 0) {
		return top < 1 ? 1 : top;
	}
	if (step >= most) {
		return 1;
	}
	down = (step * (top - 1) + most / 2) / most;
	return down >= top ? 1 : top - down;
}

/* The fastest speed `down` speeds below the top: what board/bcl.c leaves the GPU while the battery cannot give more. */
static inline unsigned
adreno_battery_cap(unsigned top, uint32_t down)
{
	return down < top ? top - down : 1;
}

/*
 * The speed wanted now, from `level`, the speed it runs at. With the GMU's busy counter (`busy_valid`): from 40 %
 * busy the fastest (kept while at least 25 % so an active burst does not oscillate between the top two speeds),
 * from 20 % one below it; without it, work still queued for the fastest and a submission in the last 200 ms for
 * one below. Otherwise one speed down every 200 ms. Never above `cap`. `last_load`: when load was last seen,
 * kept between calls.
 */
static inline unsigned
adreno_dcvs_target(unsigned level, unsigned top, unsigned cap, bool busy_valid, unsigned busy_pct, bool pending,
    bool recent, uint64_t now, uint64_t *last_load)
{
	unsigned want = level, middle = top > 1 ? top - 1 : 1;
	bool high = busy_valid ? (busy_pct >= 40 || (level >= top && busy_pct >= 25)) : pending;
	bool some = busy_valid ? busy_pct >= 20 : recent;

	if (high) {
		want = top;
		*last_load = now;
	} else if (some) {
		want = middle;
		*last_load = now;
	} else if (now - *last_load >= ADRENO_DCVS_IDLE_NS) {
		want = level > 1 ? level - 1 : 1;
		*last_load = now;
	}
	if (want < 1) {
		want = 1;
	}
	return want > cap ? cap : want;
}

/* The GMU's busy counter (19.2 MHz ticks while the GPU is busy) over `elapsed_ns`: a percentage, or -1 for a reading
 * that cannot be (a reset, a gap under 1 ms or over a second, more busy than time with 1 % to spare). */
static inline int
adreno_busy_pct(uint64_t ticks, uint64_t previous, uint64_t elapsed_ns)
{
	uint64_t delta = ticks - previous, most = elapsed_ns * 192 / 10000;

	if (ticks < previous || elapsed_ns < 1000000 || elapsed_ns > 1000000000 || delta > most + most / 100) {
		return -1;
	}
	return delta >= most ? 100 : (int)(delta * 100 / most);
}

/*
 * The frame-deadline policy (kern.hakios.gpu_dcvs_policy=0 is adreno_dcvs_target() above). Three things
 * ask for a speed:
 *   - the window server's frames: the slowest speed at which a recent high of their GPU cycles fits the budget. Their
 *     cost is what the core itself wrote down (board/adreno_usage.h), all submissions of a frame together, with the
 *     presenter's copy: never the time until a processor noticed, which for a wallpaper drawn ten times a second is
 *     a hundred milliseconds. Up at once, down one speed after some frames with room.
 *   - a submission of theirs done later than a refresh after it was given, whatever it waited for: one speed up.
 *   - everybody's load: the slowest speed that stays under ADRENO_DCVS_LOAD_PCT busy. At most the middle speed, but for
 *     a program whose own full-screen pictures are on the screen steadily (a game, Maps), then any, and for the app in
 *     front when the load has wanted more for a while (a computation somebody waits for: Geekbench ran at half speed).
 * After a pause the window server gets the speed its frames last needed, one more after a touch; not the fastest.
 * Speeds are 1 to `top`, khz[0] to khz[top - 1]; `given`, `begin` and `end` are of the 19.2 MHz counter, `now` in ns.
 */
#define ADRENO_DCVS_PERIOD      160000u         /* a refresh at 120 Hz, in the counter's ticks */
#define ADRENO_DCVS_PERIOD_NS   8333333ull
#define ADRENO_DCVS_BUDGET_US   5500u           /* of a frame's 8333: the processors' work on it comes first */
#define ADRENO_DCVS_MARGIN_PCT  85u             /* down only when it fits this much of the budget there */
#define ADRENO_DCVS_SPARSE      4u              /* a frame so many refreshes after the last (a wallpaper's, ten a second) ... */
#define ADRENO_DCVS_SPARSE_US   7500u           /* ... may take nearly all of one: nothing is right behind it */
#define ADRENO_DCVS_DOWN_FRAMES 6u              /* ... for this many frames, or for ADRENO_DCVS_IDLE_NS */
#define ADRENO_DCVS_LOAD_PCT    75u
#define ADRENO_DCVS_HEAVY_NS    150000000ull    /* the load has wanted more than the middle speed for so long: the app in front gets it */
#define ADRENO_DCVS_APP_FRAMES  8u              /* an app's pictures shown one after another, each within APP_GAP_NS */
#define ADRENO_DCVS_APP_GAP_NS  100000000ull

struct adreno_dcvs_deadline {
	/* the frame whose submissions are being added up */
	bool            open;
	uint64_t        given;                  /* its first submission's */
	uint64_t        given_before;           /* ... and the frame's before it (0: none) */
	uint64_t        took;                   /* the longest from one of the window server's given to its end (not the copy's) */
	uint64_t        cycles;                 /* microseconds times kHz */
	uint64_t        seen_ns;                /* when its last one was added */
	/* the window server */
	uint64_t        peak_cycles;            /* a recent high of its frames' */
	uint64_t        last_frame_ns;          /* its last frame's work seen (0: none yet) */
	uint64_t        room_ns;                /* frames have had room since then */
	unsigned        room_frames;
	unsigned        last_needed;            /* the speed its frames last asked for */
	/* everybody */
	uint64_t        last_load_ns;
	uint64_t        heavy_ns;               /* since when it has wanted more than the middle speed (0: it does not) */
	uint64_t        front_ns;               /* when the GPU last had work of the app in front (0: never) */
	unsigned        load_level;             /* the speed the load asks for, within its limit (1: none) */
	unsigned        load_needed;            /* ... when there last was a load to speak of */
	/* a program's own frames on the screen */
	uint64_t        app_last_ns;
	unsigned        app_frames;
	/* for the five-second report, which starts them again */
	unsigned        frames, frames_late;
};

static inline void
adreno_dcvs_deadline_init(struct adreno_dcvs_deadline *st, unsigned level)
{
	*st = (struct adreno_dcvs_deadline){ .last_needed = level >= 1 ? level : 1, .load_level = 1, .load_needed = 1 };
}

static inline unsigned
adreno_dcvs_within(unsigned level, unsigned top)
{
	return level < 1 || top < 1 ? 1 : level > top ? top : level;
}

/* The slowest speed that does `cycles` in `budget_us`; the fastest if none does. */
static inline unsigned
adreno_dcvs_speed_for(uint64_t cycles, uint32_t budget_us, const uint32_t *khz, unsigned top)
{
	for (unsigned s = 1; s < top; s++) {
		if (cycles <= (uint64_t)budget_us * khz[s - 1]) {
			return s;
		}
	}
	return top < 1 ? 1 : top;
}

static inline unsigned
adreno_dcvs_middle(unsigned top)
{
	return top <= 1 ? 1 : (top + 1) / 2;
}

static inline bool
adreno_dcvs_app(const struct adreno_dcvs_deadline *st, uint64_t now)
{
	return st->app_frames >= ADRENO_DCVS_APP_FRAMES && now - st->app_last_ns < ADRENO_DCVS_IDLE_NS;
}

static inline bool
adreno_dcvs_drawing(const struct adreno_dcvs_deadline *st, uint64_t now)
{
	return st->last_frame_ns != 0 && now - st->last_frame_ns < ADRENO_DCVS_IDLE_NS;
}

/* A new picture of a program's own, about the size of the screen, is shown or composed. */
static inline void
adreno_dcvs_app_frame(struct adreno_dcvs_deadline *st, uint64_t now)
{
	if (st->app_frames == 0 || now - st->app_last_ns > ADRENO_DCVS_APP_GAP_NS) {
		st->app_frames = 0;
	}
	if (st->app_frames < ADRENO_DCVS_APP_FRAMES) {
		st->app_frames++;
	}
	st->app_last_ns = now;
}

/* The GPU has work of the app in front. */
static inline void
adreno_dcvs_front(struct adreno_dcvs_deadline *st, uint64_t now)
{
	st->front_ns = now;
}

/* The time the frame being added up has on the GPU. */
static inline uint32_t
adreno_dcvs_budget(const struct adreno_dcvs_deadline *st)
{
	return st->given_before != 0 && st->given - st->given_before >= ADRENO_DCVS_SPARSE * ADRENO_DCVS_PERIOD ?
	       ADRENO_DCVS_SPARSE_US : ADRENO_DCVS_BUDGET_US;
}

/* The window server's frame is complete: the speed from `level` on. */
static inline unsigned
adreno_dcvs_frame(struct adreno_dcvs_deadline *st, unsigned level, unsigned top, const uint32_t *khz, uint64_t now)
{
	bool late = st->took > ADRENO_DCVS_PERIOD;
	uint32_t budget_us = adreno_dcvs_budget(st), roomy_us = budget_us * ADRENO_DCVS_MARGIN_PCT / 100;
	unsigned want;

	st->open = false;
	st->given_before = st->given;
	st->frames++;
	st->frames_late += late;
	st->peak_cycles = st->cycles >= st->peak_cycles ? st->cycles : (st->peak_cycles * 7 + st->cycles) / 8;
	want = adreno_dcvs_speed_for(st->peak_cycles, budget_us, khz, top);
	if (late && want <= level) {
		want = adreno_dcvs_within(level + 1, top);
	}
	if (want >= level) {
		if (late || want > level ||
		    adreno_dcvs_speed_for(st->peak_cycles, roomy_us, khz, top) >= level) {
			st->room_frames = 0;
		}
		st->last_needed = want;
		return want;
	}
	if (adreno_dcvs_speed_for(st->peak_cycles, roomy_us, khz, top) >= level) {
		st->room_frames = 0;
		st->last_needed = level;
		return level;
	}
	if (st->room_frames++ == 0) {
		st->room_ns = now;
	}
	if (st->room_frames < ADRENO_DCVS_DOWN_FRAMES && now - st->room_ns < ADRENO_DCVS_IDLE_NS) {
		return level;
	}
	st->room_frames = 0;
	st->last_needed = level - 1;
	/* (what the others need holds it, but is not what the window server's next frame after a pause asks for) */
	return level - 1 < st->load_level ? level : level - 1;
}

/*
 * A submission of the window server's (`window_server`) or the presenter's copy is done, `begin` to `end`, having run
 * at `ran_khz`: the speed from `level` on. One given within three quarters of a refresh of a frame's first belongs to
 * that frame; a later one of the window server's begins the next. A frame too heavy for `level` raises it before it is
 * complete.
 */
static inline unsigned
adreno_dcvs_done(struct adreno_dcvs_deadline *st, bool window_server, uint64_t given, uint64_t begin, uint64_t end,
    uint32_t ran_khz, unsigned level, unsigned top, const uint32_t *khz, uint64_t now)
{
	unsigned want;

	level = adreno_dcvs_within(level, top);
	if (begin == 0 || end <= begin) {
		return level;                   /* (given up in a recovery: it says nothing) */
	}
	if (given == 0 || given > begin) {
		given = begin;                  /* (the two counters do not agree: its wait is not known) */
	}
	if (window_server && st->open && (given < st->given || given - st->given >= ADRENO_DCVS_PERIOD * 3 / 4)) {
		level = adreno_dcvs_frame(st, level, top, khz, now);
	}
	if (!st->open) {
		if (!window_server) {
			return level;
		}
		st->open = true;
		st->given = given;
		st->took = 0;
		st->cycles = 0;
	} else if (!window_server && (given < st->given || given - st->given >= ADRENO_DCVS_PERIOD)) {
		return level;
	}
	st->cycles += (end - begin) * 10 / 192 * ran_khz;
	st->took = window_server && end - given > st->took ? end - given : st->took;
	st->seen_ns = st->last_frame_ns = now;
	want = adreno_dcvs_speed_for(st->cycles, adreno_dcvs_budget(st), khz, top);
	if (want > level) {
		st->peak_cycles = st->cycles > st->peak_cycles ? st->cycles : st->peak_cycles;
		st->last_needed = want;
		st->room_frames = 0;
		return want;
	}
	return level;
}

/*
 * A submission after a pause: the window server's own pause for its frames, everybody's (`rested`) for a program's.
 * `touched`: a finger was on the screen a moment ago.
 */
static inline unsigned
adreno_dcvs_wake(const struct adreno_dcvs_deadline *st, bool window_server, bool rested, bool touched, unsigned level,
    unsigned top, uint64_t now)
{
	unsigned want = level;

	if (window_server && !adreno_dcvs_drawing(st, now)) {
		want = st->last_needed;
		if (touched) {
			want = want + 1 > adreno_dcvs_middle(top) ? want + 1 : adreno_dcvs_middle(top);
		}
	} else if (!window_server && rested) {
		want = st->load_needed < adreno_dcvs_middle(top) ? st->load_needed : adreno_dcvs_middle(top);
	}
	return adreno_dcvs_within(want > level ? want : level, top);
}

/* The look every 50 ms, once what is done has been added up: the load of everybody, and the speeds down of a rest. */
static inline unsigned
adreno_dcvs_look(struct adreno_dcvs_deadline *st, unsigned level, unsigned top, const uint32_t *khz, bool busy_valid,
    unsigned busy_pct, bool pending, bool recent, uint64_t now)
{
	unsigned limit = adreno_dcvs_app(st, now) ? adreno_dcvs_within(top, top) : adreno_dcvs_middle(top), need;
	bool heavy;

	level = adreno_dcvs_within(level, top);
	if (st->open && now - st->seen_ns >= ADRENO_DCVS_PERIOD_NS) {
		level = adreno_dcvs_frame(st, level, top, khz, now);    /* (nothing more came: that was all of it) */
	}
	if (busy_valid) {
		need = adreno_dcvs_speed_for((uint64_t)busy_pct * khz[level - 1], ADRENO_DCVS_LOAD_PCT, khz, top);
	} else {
		need = pending ? top : recent ? level : 1;
	}
	/* (without the counter a program that has something queued at every look is not told from one that needs the speed) */
	heavy = busy_valid && need > adreno_dcvs_middle(top);
	st->heavy_ns = !heavy ? 0 : st->heavy_ns != 0 ? st->heavy_ns : now;
	if (heavy && now - st->heavy_ns >= ADRENO_DCVS_HEAVY_NS && st->front_ns != 0 &&
	    now - st->front_ns < ADRENO_DCVS_IDLE_NS) {
		limit = adreno_dcvs_within(top, top);
	}
	need = need > limit ? limit : need;
	st->load_level = need;
	if (busy_valid ? busy_pct >= 20 : pending) {
		st->load_needed = need;
	}
	if (need >= level) {
		st->last_load_ns = now;
		return need;
	}
	if (adreno_dcvs_drawing(st, now)) {
		st->last_load_ns = now;
		return level;                   /* (down is for its frames to say) */
	}
	if (now - st->last_load_ns >= ADRENO_DCVS_IDLE_NS) {
		st->last_load_ns = now;
		return level - 1;
	}
	return level;
}

#endif
