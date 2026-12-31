/*
 * gpu-dcvs's policy (drivers/board/adreno_dcvs.h): the cap the GPU's sensors set, the speed a load asks for, and the
 * busy counter's readings, with three speeds (the OnePlus 10 Pro's 220, 317, 492 MHz) and with others.
 */
#include <assert.h>
#include <stdio.h>

#include "../drivers/board/adreno_dcvs.h"

int
main(void)
{
	uint64_t last = 0;

	/* the hotter sensor counts; one down a look from 95, one up from 90 down, the slowest from 105 or without a reading */
	assert(adreno_thermal_cap(3, 3, 3, 94000, 95000) == 2);
	assert(adreno_thermal_cap(2, 3, 3, 95000, 60000) == 1);
	assert(adreno_thermal_cap(1, 3, 3, 95000, 60000) == 1);
	assert(adreno_thermal_cap(3, 3, 3, 94999, 60000) == 3);
	assert(adreno_thermal_cap(2, 3, 3, 90001, 60000) == 2);
	assert(adreno_thermal_cap(2, 3, 3, 60000, 90000) == 3);
	assert(adreno_thermal_cap(3, 3, 3, 90000, 60000) == 3);
	assert(adreno_thermal_cap(5, 5, 3, 105000, 60000) == 1);
	assert(adreno_thermal_cap(0, 3, 3, 92000, 0) == 1);
	assert(adreno_thermal_cap(9, 3, 3, 92000, 0) == 3);
	for (unsigned valid = 0; valid < 3; valid++) {
		assert(adreno_thermal_cap(3, 3, valid, 30000, 30000) == 1);
	}
	assert(adreno_thermal_cap(5, 5, 3, 96000, 0) == 4);
	assert(adreno_thermal_cap(1, 1, 3, 30000, 30000) == 1);

	/* the SoC's limiter: nothing held back the top, all of it the slowest, in between to the nearest speed */
	assert(adreno_battery_cap(12, 0) == 12 && adreno_battery_cap(12, 2) == 10 && adreno_battery_cap(12, 7) == 5);
	assert(adreno_battery_cap(3, 2) == 1 && adreno_battery_cap(3, 3) == 1 && adreno_battery_cap(3, 7) == 1);
	assert(adreno_soc_cap(3, 0, 10) == 3);
	assert(adreno_soc_cap(3, 0, 0) == 3);
	assert(adreno_soc_cap(3, 5, 0) == 3);
	assert(adreno_soc_cap(3, 2, 10) == 3);
	assert(adreno_soc_cap(3, 3, 10) == 2);
	assert(adreno_soc_cap(3, 7, 10) == 2);
	assert(adreno_soc_cap(3, 8, 10) == 1);
	assert(adreno_soc_cap(3, 10, 10) == 1);
	assert(adreno_soc_cap(3, 12, 10) == 1);
	assert(adreno_soc_cap(3, 4, 17) == 3);    /* (the phone: 17 rows; a run at 64-69 C held back 1 to 4) */
	assert(adreno_soc_cap(3, 5, 17) == 2);
	assert(adreno_soc_cap(3, 13, 17) == 1);
	assert(adreno_soc_cap(5, 1, 8) == 4);    /* (half a speed: rounded up) */
	assert(adreno_soc_cap(5, 7, 8) == 1);
	assert(adreno_soc_cap(5, 6, 8) == 2);
	assert(adreno_soc_cap(5, 0, 17) == 5);
	assert(adreno_soc_cap(5, 2, 17) == 5);
	assert(adreno_soc_cap(5, 3, 17) == 4);
	assert(adreno_soc_cap(5, 6, 17) == 4);
	assert(adreno_soc_cap(5, 7, 17) == 3);
	assert(adreno_soc_cap(5, 17, 17) == 1);
	assert(adreno_soc_cap(1, 3, 8) == 1);
	assert(adreno_soc_cap(0, 0, 8) == 1);

	/* with the busy counter (top = 3) */
	assert(adreno_dcvs_target(3, 3, 3, true, 0, false, false, 199999999, &last) == 3);
	assert(adreno_dcvs_target(3, 3, 3, true, 0, false, false, 200000000, &last) == 2);
	assert(adreno_dcvs_target(2, 3, 3, true, 0, false, false, 399999999, &last) == 2);
	assert(adreno_dcvs_target(2, 3, 3, true, 0, false, false, 400000000, &last) == 1);
	assert(adreno_dcvs_target(1, 3, 3, true, 40, false, false, 450000000, &last) == 3);
	assert(adreno_dcvs_target(1, 3, 3, true, 39, false, false, 460000000, &last) == 2);
	assert(adreno_dcvs_target(3, 3, 3, true, 25, false, false, 470000000, &last) == 3);   /* hysteresis at top */
	assert(adreno_dcvs_target(3, 3, 3, true, 24, false, false, 480000000, &last) == 2);
	assert(adreno_dcvs_target(3, 3, 3, true, 20, false, false, 500000000, &last) == 2);
	assert(adreno_dcvs_target(1, 3, 3, true, 19, true, true, 600000000, &last) == 1);   /* (pending: the counter says) */
	assert(adreno_dcvs_target(1, 3, 2, true, 100, false, false, 650000000, &last) == 2);
	/* 5-speed table (220/317/492/640/818 MHz) */
	assert(adreno_dcvs_target(1, 5, 5, true, 40, false, false, 660000000, &last) == 5);
	assert(adreno_dcvs_target(5, 5, 5, true, 25, false, false, 670000000, &last) == 5);
	assert(adreno_dcvs_target(5, 5, 5, true, 24, false, false, 680000000, &last) == 4);
	assert(adreno_dcvs_target(1, 5, 5, true, 30, false, false, 690000000, &last) == 4);   /* interactive burst */
	assert(adreno_dcvs_target(1, 5, 4, true, 100, false, false, 700000000, &last) == 4);  /* cap respected */
	assert(adreno_dcvs_target(5, 5, 5, true, 10, false, false, 900000000, &last) == 4);   /* idle wallpaper step-down */
	assert(adreno_dcvs_target(4, 5, 5, true, 10, false, false, 1100000000, &last) == 3);
	assert(adreno_dcvs_target(3, 5, 5, true, 10, false, false, 1300000000, &last) == 2);
	assert(adreno_dcvs_target(2, 5, 5, true, 10, false, false, 1500000000, &last) == 1);
	/* without it: queued work, recent work */
	assert(adreno_dcvs_target(1, 3, 3, false, 0, true, false, 1600000000, &last) == 3);
	assert(adreno_dcvs_target(3, 3, 3, false, 0, false, true, 1650000000, &last) == 2);
	assert(adreno_dcvs_target(2, 3, 3, false, 0, false, false, 1850000000, &last) == 1);
	for (unsigned top = 1; top <= 5; top++) {
		for (unsigned cap = 1; cap <= top; cap++) {
			for (unsigned level = 1; level <= top; level++) {
				for (unsigned busy = 0; busy <= 100; busy++) {
					unsigned got = adreno_dcvs_target(level, top, cap, busy & 1, busy, busy & 2, busy & 4,
					    2000000000ull + busy * 300000000ull, &last);
					assert(got >= 1 && got <= cap);
				}
			}
		}
	}

	/* the counter: 19.2 MHz ticks over the time between two looks */
	assert(adreno_busy_pct(960000, 0, 50000000) == 100);
	assert(adreno_busy_pct(480000, 0, 50000000) == 50);
	assert(adreno_busy_pct(969600, 0, 50000000) == 100);           /* 1 % over: sampling skew */
	assert(adreno_busy_pct(969601, 0, 50000000) == -1);
	assert(adreno_busy_pct(10, 20, 50000000) == -1);                /* backwards: a reset */
	assert(adreno_busy_pct(1000, 0, 999999) == -1);
	assert(adreno_busy_pct(1000, 0, 1000000001) == -1);
	assert(adreno_busy_pct(0, 0, 50000000) == 0);

	/* --- the frame-deadline policy: a phone of `top` speeds, its GPU taking cycles / kHz for each submission --- */
	{
		static const uint32_t khz5[5] = { 220000, 317000, 492000, 640000, 818000 };
		static const uint32_t khz12[12] = {
			220000, 285000, 317000, 350000, 421000, 492000, 545000, 599000, 640000, 734000, 791000, 818000
		};
		const uint64_t light = 1856000000ull;           /* 2.9 ms at 640 MHz */
		struct adreno_dcvs_deadline st;
		uint64_t t;                                     /* microseconds; the counter's ticks and ns come from it */
		unsigned level, lowest, highest;

#define TICKS(us)       ((us) * 192ull / 10)
#define NS(us)          ((us) * 1000ull)
/* one submission given at `at`, begun `wait` later, seen done `seen` after its end */
#define DONE(ws, at, wait, work, khz, top, seen) \
		(level = adreno_dcvs_done(&st, ws, TICKS(at), TICKS((at) + (wait)), \
		    TICKS((at) + (wait) + (work) / (khz)[level - 1]), (khz)[level - 1], level, top, khz, \
		    NS((at) + (wait) + (work) / (khz)[level - 1] + (seen))))

		/* 120 Hz, light: 492 of five speeds (3.8 ms; 317 MHz's 5.9 are too many), 421 of twelve (4.4 ms) */
		adreno_dcvs_deadline_init(&st, 4);
		for (level = 4, t = 1000000; t < 2000000; t += 8333) {
			DONE(true, t, 10, light, khz5, 5, 0);
		}
		assert(level == 3 && st.last_needed == 3);
		adreno_dcvs_deadline_init(&st, 12);
		for (level = 12, t = 1000000; t < 3000000; t += 8333) {
			DONE(true, t, 10, light, khz12, 12, 0);
		}
		assert(level == 5 && st.last_needed == 5);

		/* the same frame in two submissions and the presenter's copy: one frame, one sum; the copy's end is not lateness */
		adreno_dcvs_deadline_init(&st, 4);
		for (level = 4, t = 1000000; t < 2000000; t += 8333) {
			DONE(true, t, 10, light / 2, khz5, 5, 0);
			DONE(true, t + 2500, 10, light / 4, khz5, 5, 0);
			DONE(false, t + 8000, 10, light / 4, khz5, 5, 0);
		}
		assert(level == 3 && st.peak_cycles > light * 98 / 100 && st.peak_cycles <= light);

		/* a wallpaper, ten light frames a second, seen done only when the next is given: the slowest speed throughout, and
		 * from the fastest down to it in two seconds */
		adreno_dcvs_deadline_init(&st, 1);
		for (level = 1, t = 1000000; t < 5000000; t += 100000) {
			DONE(true, t, 10, 330000000ull, khz5, 5, 98000);
			assert(level == 1);
			level = adreno_dcvs_look(&st, level, 5, khz5, true, 2, false, true, NS(t + 99900));
			assert(level == 1);
		}
		adreno_dcvs_deadline_init(&st, 5);
		for (level = 5, t = 1000000; t < 3000000; t += 100000) {
			DONE(true, t, 10, 330000000ull, khz5, 5, 98000);
			level = adreno_dcvs_look(&st, level, 5, khz5, true, 2, false, true, NS(t + 99900));
		}
		assert(level == 1);

		/* the phone's own wallpaper, 5.15 ms at 220 MHz and now and then 6.1: the slowest speed throughout when they come
		 * ten a second; at 120 Hz the same frame keeps the speed above */
		adreno_dcvs_deadline_init(&st, 5);
		for (level = 5, t = 1000000; t < 3000000; t += 100000) {
			DONE(true, t, 10, 1133000000ull, khz5, 5, 0);
			level = adreno_dcvs_look(&st, level, 5, khz5, true, 6, false, true, NS(t + 99900));
		}
		assert(level == 1);
		for (; t < 9000000; t += 100000) {
			DONE(true, t, 10, t % 700000 == 0 ? 1342000000ull : 1133000000ull, khz5, 5, 0);
			level = adreno_dcvs_look(&st, level, 5, khz5, true, 6, false, true, NS(t + 99900));
			assert(level == 1);
		}
		adreno_dcvs_deadline_init(&st, 5);
		for (level = 5, t = 1000000; t < 3000000; t += 8333) {
			DONE(true, t, 10, 1133000000ull, khz5, 5, 0);
		}
		assert(level == 2);

		/* Control Center: 10 ms at 492 MHz, the speed up as soon as that work is seen, not when the next frame is complete */
		adreno_dcvs_deadline_init(&st, 3);
		level = 3, t = 1000000;
		DONE(true, t, 10, 4920000000ull, khz5, 5, 0);
		assert(level == 5);

		/* a light frame done 12 ms after it was given, behind another program's: one speed up; not for a wait in time */
		adreno_dcvs_deadline_init(&st, 2);
		level = 2, t = 1000000;
		DONE(true, t, 11000, 317000000ull, khz5, 5, 0);
		assert(level == 2);
		DONE(true, t + 16666, 5000, 317000000ull, khz5, 5, 0);
		assert(level == 3);
		level = adreno_dcvs_look(&st, level, 5, khz5, true, 10, false, true, NS(t + 40000));
		assert(level == 3);

		/* Camera's: two light ones 6 ms apart are one frame, done 8.5 ms after it began, and nothing waited: no speed up */
		adreno_dcvs_deadline_init(&st, 2);
		for (level = 2, t = 1000000; t < 2000000; t += 16666) {
			DONE(true, t, 10, 380000000ull, khz5, 5, 0);
			DONE(true, t + 6000, 10, 380000000ull * 2, khz5, 5, 0);
			assert(level <= 2);
		}
		assert(st.frames > 50 && st.frames_late == 0);

		/* after a pause: what the frames last needed, not the fastest; one more, the middle at least, after a touch */
		adreno_dcvs_deadline_init(&st, 1);
		assert(adreno_dcvs_wake(&st, true, true, false, 1, 5, NS(1000000)) == 1);
		assert(adreno_dcvs_wake(&st, true, true, true, 1, 5, NS(1000000)) == 3);
		st.last_needed = 4, st.last_frame_ns = NS(1000000);
		assert(adreno_dcvs_wake(&st, true, true, false, 1, 5, NS(1500000)) == 4);
		assert(adreno_dcvs_wake(&st, true, true, true, 1, 5, NS(1500000)) == 5);
		assert(adreno_dcvs_wake(&st, true, true, true, 1, 5, NS(1100000)) == 1);        /* (no pause) */
		/* a program's: what load there last was, the middle at most */
		assert(adreno_dcvs_wake(&st, false, true, true, 1, 5, NS(1500000)) == 1);
		st.load_needed = 5;
		assert(adreno_dcvs_wake(&st, false, true, false, 1, 5, NS(1500000)) == 3);
		assert(adreno_dcvs_wake(&st, false, false, false, 1, 5, NS(1500000)) == 1);

		/* work of programs nobody sees, the GPU full of it: the middle speed at most */
		adreno_dcvs_deadline_init(&st, 1);
		for (level = 1, t = 1000000; t < 2000000; t += 50000) {
			level = adreno_dcvs_look(&st, level, 5, khz5, true, 100, true, true, NS(t));
		}
		assert(level == 3);
		/* ... the app in front its owner: the fastest, after a moment; a light load of its own, no more than that asks */
		adreno_dcvs_deadline_init(&st, 1);
		for (level = 1; t < 2500000; t += 50000) {
			adreno_dcvs_front(&st, NS(t));
			level = adreno_dcvs_look(&st, level, 5, khz5, true, 100, true, true, NS(t));
			assert(level <= (t < 2150000 ? 3u : 5u) && (t < 2300000 || level == 5));
		}
		assert(level == 5);
		for (; t < 4500000; t += 50000) {
			adreno_dcvs_front(&st, NS(t));
			level = adreno_dcvs_look(&st, level, 5, khz5, true, 30ull * 492000 / khz5[level - 1] > 100 ? 100 :
			    (unsigned)(30ull * 492000 / khz5[level - 1]), true, true, NS(t));
		}
		assert(level == 1);
		/* ... and with it gone to the back, still at work: the middle at most */
		for (; t < 6000000; t += 50000) {
			level = adreno_dcvs_look(&st, level, 5, khz5, true, 100, true, true, NS(t));
		}
		assert(level == 3);
		/* a game drawing the whole screen itself, no work of the window server's: up to the fastest */
		for (t = 6000000; t < 7000000; t += 50000) {
			for (unsigned f = 0; f < 3; f++) {
				adreno_dcvs_app_frame(&st, NS(t + f * 16666));
			}
			level = adreno_dcvs_look(&st, level, 5, khz5, true, 100, true, true, NS(t + 49999));
		}
		assert(level == 5);
		/* ... a light one, 4 ms at 492 MHz sixty times a second: no higher than its load asks */
		for (; t < 10000000; t += 50000) {
			unsigned busy = (unsigned)(4000ull * 492000 / khz5[level - 1] * 100 / 16666);

			for (unsigned f = 0; f < 3; f++) {
				adreno_dcvs_app_frame(&st, NS(t + f * 16666));
			}
			level = adreno_dcvs_look(&st, level, 5, khz5, true, busy, true, true, NS(t + 49999));
		}
		assert(level == 1);     /* (54 % busy at 220 MHz) */
		/* ... it stops, and something behind goes on: down to the middle again */
		for (; t < 12000000; t += 50000) {
			level = adreno_dcvs_look(&st, level, 5, khz5, true, 100, true, true, NS(t));
		}
		assert(level == 3);
		/* a picture now and then is no game */
		for (unsigned f = 0; f < 20; f++, t += 150000) {
			adreno_dcvs_app_frame(&st, NS(t));
			assert(!adreno_dcvs_app(&st, NS(t)));
		}

		/* a game composed by the window server, whose own part is light: held where the load is served, no up and down */
		adreno_dcvs_deadline_init(&st, 3);
		lowest = 5, highest = 1;
		for (level = 3, t = 1000000; t < 5000000; t += 50000) {
			unsigned busy;

			for (unsigned f = 0; f < 6; f++) {
				DONE(true, t + f * 8333, 10, 317000000ull, khz5, 5, 0);
				adreno_dcvs_app_frame(&st, NS(t + f * 8333));
				if (t > 2000000) {
					lowest = level < lowest ? level : lowest;
					highest = level > highest ? level : highest;
				}
			}
			busy = (unsigned)(5000ull * 640000 / khz5[level - 1] * 100 / 8333);    /* 5 ms of 8.3 at 640 MHz */
			level = adreno_dcvs_look(&st, level, 5, khz5, true, busy > 100 ? 100 : busy, true, true, NS(t + 49999));
		}
		assert(lowest == 4 && highest == 4);

		/* without the counter: queued work up to the limit, then down one each 200 ms */
		adreno_dcvs_deadline_init(&st, 1);
		assert(adreno_dcvs_look(&st, 1, 5, khz5, false, 0, true, true, NS(1000000)) == 3);
		assert(adreno_dcvs_look(&st, 3, 5, khz5, false, 0, false, false, NS(1100000)) == 3);
		assert(adreno_dcvs_look(&st, 3, 5, khz5, false, 0, false, false, NS(1200000)) == 2);
		assert(adreno_dcvs_look(&st, 2, 5, khz5, false, 0, false, false, NS(1400000)) == 1);

		/* a submission without times says nothing, nor do counters that do not agree say it was late */
		adreno_dcvs_deadline_init(&st, 2);
		assert(adreno_dcvs_done(&st, true, 100, 0, 0, 317000, 2, 5, khz5, 1) == 2 && !st.open);
		assert(adreno_dcvs_done(&st, true, TICKS(99000000), TICKS(1000), TICKS(2000), 317000, 2, 5, khz5, 1) == 2);
		assert(adreno_dcvs_frame(&st, 2, 5, khz5, 2) == 2);

		/* whatever comes: 1 to top */
		for (unsigned top = 1; top <= 12; top++) {
			uint32_t random = top;

			adreno_dcvs_deadline_init(&st, top);
			for (level = 1, t = 1000000; t < 60000000; t += random % 40000) {
				random = random * 1103515245u + 12345u;
				if (random >> 30 == 0) {
					adreno_dcvs_app_frame(&st, NS(t));
				} else if (random >> 30 == 1) {
					level = adreno_dcvs_look(&st, level, top, khz12, random >> 28 & 1, random % 101, random >> 27 & 1,
					    random >> 26 & 1, NS(t));
				} else {
					DONE(random >> 29 & 1, t, random % 9000, random % 4000 * 1000000ull, khz12, top, random % 5000);
					level = adreno_dcvs_wake(&st, random >> 28 & 1, random >> 27 & 1, random >> 26 & 1, level, top, NS(t + 20000));
				}
				assert(level >= 1 && level <= top && st.last_needed >= 1 && st.last_needed <= top);
			}
		}
	}

	puts("adreno_dcvs_test: ok");
	return 0;
}
