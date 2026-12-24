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
 * Frame-deadline DCVS policy (IOS27-GPU-OPTIMIZATION-PLAN-261223.md, C1):
 * Keeps the old adreno_dcvs_target() above intact for A/B comparison.
 *
 * Speeds are 1..top, with khz[0..top-1] holding each level's frequency in kHz (ascending).
 * Window-server frames report actual GPU execution time (`gpu_us`, from GPU-side busy ticks or timestamps — not
 * presenter `gpuWaitUs`), and the policy picks the slowest speed whose budget fits a recent high estimate of GPU
 * cycles per frame. Late frames and touches after rest raise speed at once; lowering steps down one level at a time
 * after ADRENO_DCVS_DOWN_FRAMES consecutive frames with headroom. After a pause, non-touch work returns to the last
 * speed that was needed rather than `top`. Background clients without active window-server frames are capped at a
 * middle speed unless a steady full-screen producer (game, Maps) is active.
 */
#define ADRENO_DCVS_DOWN_FRAMES 6u              /* consecutive frames with headroom before stepping down one level */
#define ADRENO_DCVS_MARGIN_PCT  85u             /* step down only when peak cycles fit inside this % of next-lower budget */
#define ADRENO_DCVS_WS_ACTIVE_NS 200000000ull   /* window server considered active for this long after a frame */

struct adreno_dcvs_deadline {
	uint64_t        peak_cycles;            /* recent high estimate of GPU cycles per frame (gpu_us * khz) */
	uint64_t        last_frame_ns;          /* timestamp of last window-server frame */
	uint64_t        last_load_ns;           /* timestamp of last load/step-down for idle decay */
	unsigned        last_needed;            /* last speed needed during active frames (1..top; 0 = unset) */
	unsigned        headroom_frames;        /* consecutive frames that would fit at a lower speed */
};

static inline void
adreno_dcvs_deadline_init(struct adreno_dcvs_deadline *st, unsigned initial_level)
{
	st->peak_cycles = 0;
	st->last_frame_ns = 0;
	st->last_load_ns = 0;
	st->last_needed = initial_level >= 1 ? initial_level : 1;
	st->headroom_frames = 0;
}

/* Slowest level in 1..top whose frequency completes `cycles` within `budget_us`. */
static inline unsigned
adreno_dcvs_speed_for_cycles(uint64_t cycles, uint32_t budget_us, const uint32_t *khz, unsigned top)
{
	if (top <= 1 || khz == 0 || budget_us == 0) {
		return top < 1 ? 1 : top;
	}
	for (unsigned s = 1; s <= top; s++) {
		if (khz[s - 1] != 0 && cycles <= (uint64_t)budget_us * khz[s - 1]) {
			return s;
		}
	}
	return top;
}

/* Middle speed cap for non-window-server background work (e.g. level 3 of 5 = 492 MHz; level 6 of 12 = 545 MHz). */
static inline unsigned
adreno_dcvs_bg_cap(unsigned top)
{
	return top <= 1 ? 1 : (top + 1) / 2;
}

/*
 * Window-server frame completed: `gpu_us` is actual GPU execution time at `level` (1..top), `period_us` is the frame
 * period (e.g. 8333 for 120 Hz), `budget_us` is the GPU budget (0 -> 2/3 of `period_us`, ~5.55 ms at 120 Hz), `late`
 * indicates the frame missed or ran close to its deadline. Returns the new target speed clamped to 1..cap.
 */
static inline unsigned
adreno_dcvs_frame(struct adreno_dcvs_deadline *st, unsigned level, unsigned top, unsigned cap,
    const uint32_t *khz, uint32_t gpu_us, uint32_t period_us, uint32_t budget_us, bool late, uint64_t now)
{
	unsigned want, cur = level < 1 ? 1 : level > top ? top : level;
	uint32_t eff_budget = budget_us != 0 ? budget_us : (period_us != 0 ? period_us * 2 / 3 : 5500);
	uint64_t cycles;

	if (top < 1) {
		return 1;
	}
	if (cap < 1) {
		cap = 1;
	}
	if (cap > top) {
		cap = top;
	}
	cycles = (khz != 0 && khz[cur - 1] != 0) ? (uint64_t)gpu_us * khz[cur - 1] : 0;
	/* Fast attack on heavier frames; gentle decay so a single light frame does not drop speed prematurely. */
	if (cycles >= st->peak_cycles) {
		st->peak_cycles = cycles;
	} else {
		st->peak_cycles = (st->peak_cycles * 7 + cycles) / 8;
	}
	want = adreno_dcvs_speed_for_cycles(st->peak_cycles, eff_budget, khz, top);
	if (late || (eff_budget != 0 && gpu_us > eff_budget)) {
		unsigned bump = cur < top ? cur + 1 : top;

		if (want < bump) {
			want = bump;
		}
		st->headroom_frames = 0;
	} else if (want > cur) {
		st->headroom_frames = 0;
	} else if (want < cur) {
		/* Require headroom with margin at (cur - 1) for several consecutive frames before stepping down. */
		uint32_t down_budget = eff_budget * ADRENO_DCVS_MARGIN_PCT / 100;
		unsigned down_need = adreno_dcvs_speed_for_cycles(st->peak_cycles, down_budget != 0 ? down_budget : 1, khz, top);

		if (down_need < cur) {
			st->headroom_frames++;
			if (st->headroom_frames >= ADRENO_DCVS_DOWN_FRAMES) {
				want = cur - 1;
				st->headroom_frames = 0;
			} else {
				want = cur;
			}
		} else {
			st->headroom_frames = 0;
			want = cur;
		}
	} else {
		st->headroom_frames = 0;
	}

	st->last_frame_ns = now;
	st->last_load_ns = now;
	st->last_needed = want;
	return want > cap ? cap : want;
}

/*
 * Activity after a quiet gap (`now - last_submit >= ADRENO_DCVS_IDLE_NS`) or on user touch:
 * - Touch wakes at `last_needed` bumped by one step (at least middle speed if unset) so the first frame lands on time.
 * - Non-touch submission returns to `last_needed` (not `top`), clamped to `cap`.
 */
static inline unsigned
adreno_dcvs_wake(struct adreno_dcvs_deadline *st, unsigned level, unsigned top, unsigned cap, bool touch, uint64_t now)
{
	unsigned want = st->last_needed >= 1 ? st->last_needed : 1;

	if (top < 1) {
		return 1;
	}
	if (cap < 1) {
		cap = 1;
	}
	if (cap > top) {
		cap = top;
	}
	if (want > top) {
		want = top;
	}
	if (touch) {
		unsigned floor = adreno_dcvs_bg_cap(top);

		if (want < top) {
			want++;
		}
		if (want < floor) {
			want = floor;
		}
	}
	if (want < level && level <= top) {
		want = level;
	}
	st->headroom_frames = 0;
	st->last_load_ns = now;
	return want > cap ? cap : want;
}

/*
 * Periodic 50 ms tick for the deadline policy:
 * - While the window server is actively presenting frames (`now - last_frame_ns < ADRENO_DCVS_WS_ACTIVE_NS`),
 *   frame events drive the clock; the tick only enforces `cap` (and bumps up if the GPU is near-saturated).
 * - Otherwise (idle screen, 10 fps wallpaper between frames, or background work), background load is capped at
 *   `adreno_dcvs_bg_cap(top)` unless `app_fullscreen` is true, and idle periods step down one speed every 200 ms.
 */
static inline unsigned
adreno_dcvs_deadline_tick(struct adreno_dcvs_deadline *st, unsigned level, unsigned top, unsigned cap,
    bool busy_valid, unsigned busy_pct, bool pending, bool recent, bool app_fullscreen, uint64_t now)
{
	unsigned cur = level < 1 ? 1 : level > top ? top : level;
	unsigned want = cur;
	bool ws_active = st->last_frame_ns != 0 && now >= st->last_frame_ns &&
	    (now - st->last_frame_ns) < ADRENO_DCVS_WS_ACTIVE_NS;

	if (top < 1) {
		return 1;
	}
	if (cap < 1) {
		cap = 1;
	}
	if (cap > top) {
		cap = top;
	}
	if (ws_active) {
		if (busy_valid && busy_pct >= 85 && cur < top) {
			want = cur + 1;
			st->last_load_ns = now;
		}
		return want > cap ? cap : want;
	}

	/* Window server is quiet: handle background / full-screen app load or idle decay. */
	unsigned eff_cap = app_fullscreen ? cap : (adreno_dcvs_bg_cap(top) < cap ? adreno_dcvs_bg_cap(top) : cap);

	if (busy_valid) {
		if (busy_pct >= 70) {
			want = cur < eff_cap ? cur + 1 : eff_cap;
			st->last_load_ns = now;
		} else if (busy_pct >= 30) {
			want = cur > eff_cap ? eff_cap : cur;
			st->last_load_ns = now;
		} else if (now >= st->last_load_ns && now - st->last_load_ns >= ADRENO_DCVS_IDLE_NS) {
			want = cur > 1 ? cur - 1 : 1;
			st->last_load_ns = now;
			st->peak_cycles /= 2;
		}
	} else {
		if (pending) {
			want = eff_cap;
			st->last_load_ns = now;
		} else if (recent) {
			want = cur > eff_cap ? eff_cap : cur;
			st->last_load_ns = now;
		} else if (now >= st->last_load_ns && now - st->last_load_ns >= ADRENO_DCVS_IDLE_NS) {
			want = cur > 1 ? cur - 1 : 1;
			st->last_load_ns = now;
			st->peak_cycles /= 2;
		}
	}
	if (want < 1) {
		want = 1;
	}
	return want > cap ? cap : want;
}

#endif
