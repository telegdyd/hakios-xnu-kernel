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
	puts("adreno_dcvs_test: ok");
	return 0;
}
