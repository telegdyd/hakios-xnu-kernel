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

	/* --- C1 frame-deadline policy (5-speed and 12-speed tables) --- */
	{
		static const uint32_t khz5[5] = { 220000, 317000, 492000, 640000, 818000 };
		static const uint32_t khz12[12] = {
			220000, 285000, 317000, 350000, 421000, 492000,
			545000, 599000, 640000, 734000, 791000, 818000
		};
		struct adreno_dcvs_deadline st;
		uint64_t t = 1000000000ull;
		unsigned lvl;

		/* 1. Steady 120 Hz light UI (2.9 ms at 640 MHz = 1.856e9 cycles -> fits 5.55 ms at 350 MHz on 12-speed) */
		adreno_dcvs_deadline_init(&st, 4);
		lvl = 4; /* 640 MHz on 5-speed */
		for (unsigned f = 0; f < 30; f++) {
			/* simulate constant GPU work (~1.856e9 cycles) scaled by current speed */
			uint32_t gpu_us = (uint32_t)(1856000000ull / khz5[lvl - 1]);
			t += 8333333ull;
			lvl = adreno_dcvs_frame(&st, lvl, 5, 5, khz5, gpu_us, 8333, 5500, false, t);
		}
		/* 1.856e9 / 492000 = 3772 us <= 5500*0.85=4675 us; 1.856e9 / 317000 = 5854 us > 5500 -> settles at level 3 (492 MHz) */
		assert(lvl == 3);

		/* Same workload on 12-speed table: 1.856e9 / 421000 = 4408 us <= 4675 us -> settles at level 5 (421 MHz) or 4 (350 MHz) */
		adreno_dcvs_deadline_init(&st, 9);
		lvl = 9; /* 640 MHz on 12-speed */
		for (unsigned f = 0; f < 60; f++) {
			uint32_t gpu_us = (uint32_t)(1856000000ull / khz12[lvl - 1]);
			t += 8333333ull;
			lvl = adreno_dcvs_frame(&st, lvl, 12, 12, khz12, gpu_us, 8333, 5500, false, t);
		}
		assert(lvl == 5); /* 421 MHz: 4.4 ms < 4.675 ms margin; 350 MHz would be 5.3 ms > 4.675 ms margin */

		/* 2. Sudden burst / heavy Control Center frame (10 ms at 492 MHz) raises speed at once */
		adreno_dcvs_deadline_init(&st, 3);
		t += 8333333ull;
		lvl = adreno_dcvs_frame(&st, 3, 5, 5, khz5, 10000, 8333, 5500, true, t);
		assert(lvl == 5); /* 4.92e9 cycles > 5500 * 640000 = 3.52e9 -> jumps to top */

		/* 3. Late frame bumps at least one level even if gpu_us was small */
		adreno_dcvs_deadline_init(&st, 2);
		t += 8333333ull;
		lvl = adreno_dcvs_frame(&st, 2, 5, 5, khz5, 1000, 8333, 5500, true, t);
		assert(lvl == 3);

		/* 4. 10 fps idle wallpaper (light 1.5 ms frames every 100 ms): stays at speed 1, does not boost to top */
		adreno_dcvs_deadline_init(&st, 1);
		lvl = 1;
		for (unsigned f = 0; f < 20; f++) {
			t += 100000000ull;
			lvl = adreno_dcvs_frame(&st, lvl, 5, 5, khz5, 1500, 8333, 5500, false, t);
			assert(lvl == 1);
			t += 50000000ull;
			lvl = adreno_dcvs_deadline_tick(&st, lvl, 5, 5, true, 5, false, true, false, t);
			assert(lvl == 1);
		}

		/* 5. Wake after pause: non-touch returns to last_needed (not top); touch bumps by 1 */
		adreno_dcvs_deadline_init(&st, 2);
		st.last_needed = 2;
		t += 500000000ull;
		assert(adreno_dcvs_wake(&st, 1, 5, 5, false, t) == 2);
		assert(adreno_dcvs_wake(&st, 1, 5, 5, true, t) == 3);

		/* 6. Background work without WS frames is capped at middle speed; full-screen app can reach cap */
		adreno_dcvs_deadline_init(&st, 1);
		t += 500000000ull; /* WS quiet */
		lvl = 1;
		for (unsigned i = 0; i < 10; i++) {
			t += 50000000ull;
			lvl = adreno_dcvs_deadline_tick(&st, lvl, 5, 5, true, 90, true, true, false, t);
		}
		assert(lvl == 3); /* capped at bg_cap(5) = 3 (492 MHz) */
		for (unsigned i = 0; i < 10; i++) {
			t += 50000000ull;
			lvl = adreno_dcvs_deadline_tick(&st, lvl, 5, 5, true, 90, true, true, true, t);
		}
		assert(lvl == 5); /* full-screen app allowed up to cap */

		/* 7. Heat cap always respected across frame, wake, and tick */
		assert(adreno_dcvs_frame(&st, 3, 5, 2, khz5, 10000, 8333, 5500, true, t) == 2);
		assert(adreno_dcvs_wake(&st, 1, 5, 2, true, t) == 2);
		assert(adreno_dcvs_deadline_tick(&st, 5, 5, 2, true, 95, true, true, true, t) == 2);

		/* 8. No busy reading (busy_valid = false): pending -> bg_cap, idle -> steps down */
		adreno_dcvs_deadline_init(&st, 1);
		t += 500000000ull;
		lvl = adreno_dcvs_deadline_tick(&st, 1, 5, 5, false, 0, true, true, false, t);
		assert(lvl == 3);
		t += 200000000ull;
		lvl = adreno_dcvs_deadline_tick(&st, lvl, 5, 5, false, 0, false, false, false, t);
		assert(lvl == 2);
		t += 200000000ull;
		lvl = adreno_dcvs_deadline_tick(&st, lvl, 5, 5, false, 0, false, false, false, t);
		assert(lvl == 1);

		/* 9. Exhaustive bounds check for 1..12 speeds */
		for (unsigned top = 1; top <= 12; top++) {
			for (unsigned cap = 1; cap <= top; cap++) {
				adreno_dcvs_deadline_init(&st, 1);
				unsigned g1 = adreno_dcvs_frame(&st, 1, top, cap, khz12, 4000, 8333, 5500, false, t);
				unsigned g2 = adreno_dcvs_wake(&st, 1, top, cap, true, t);
				unsigned g3 = adreno_dcvs_deadline_tick(&st, top, top, cap, true, 80, true, true, false, t + 500000000ull);
				assert(g1 >= 1 && g1 <= cap);
				assert(g2 >= 1 && g2 <= cap);
				assert(g3 >= 1 && g3 <= cap);
			}
		}
	}

	puts("adreno_dcvs_test: ok");
	return 0;
}
