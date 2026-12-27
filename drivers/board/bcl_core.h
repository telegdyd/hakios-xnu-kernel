/*
 * The arithmetic of the battery's current limiter (board/bcl.c): what the registers of a PMIC5's monitor say in
 * millivolts and milliamperes, and what each of its three levels holds back. Plain C, tested on the host
 * (workbench/bcl_driver_test.c). The steps are Linux's (drivers/thermal/qcom/bcl_pmic5.c).
 */
#ifndef HAKIOS_BCL_CORE_H
#define HAKIOS_BCL_CORE_H

#include <stdbool.h>
#include <stdint.h>

#define BCL_LEVELS              3
#define BCL_ALL_LEVELS          0x7u            /* a bit per level, as the monitor's status has them */

#define BCL_VOLTAGE_UV          49827u          /* the voltage read and level 0's trip: a step */
#define BCL_VOLTAGE_NONE        0x7f            /* ... no reading */
#define BCL_COMPARE_BASE_MV     2250u           /* the trips of levels 1 and 2: from here, 25 mV a step, 3.6 V at most */
#define BCL_COMPARE_STEP_MV     25u
#define BCL_COMPARE_MOST_MV     3600u
#define BCL_CURRENT_UA          78127           /* the current read and its two trips: a step, + out of the battery */

/* a voltage reading, or level 0's trip */
static inline uint32_t
bcl_mv(uint8_t code)
{
	return code * BCL_VOLTAGE_UV / 1000;
}

/* the trips of levels 1 and 2 */
static inline uint32_t
bcl_compare_mv(uint8_t code)
{
	uint32_t mv = BCL_COMPARE_BASE_MV + BCL_COMPARE_STEP_MV * code;

	return mv > BCL_COMPARE_MOST_MV ? BCL_COMPARE_MOST_MV : mv;
}

static inline int32_t
bcl_ma(uint8_t code)
{
	return (int32_t)(int8_t)code * BCL_CURRENT_UA / 1000;
}

/* the trip for that current: the step at or below it, at most the most the register can say */
static inline uint8_t
bcl_ma_code(uint32_t ma)
{
	uint64_t code = (uint64_t)ma * 1000 / BCL_CURRENT_UA;

	return code > 0x7f ? 0x7f : (uint8_t)code;
}

/* the cores not to be used with those levels under way: each level's own */
static inline uint32_t
bcl_cores(uint32_t held, const uint32_t pause_cores[BCL_LEVELS])
{
	uint32_t cores = 0;

	for (unsigned level = 0; level < BCL_LEVELS; level++) {
		cores |= (held >> level & 1) ? pause_cores[level] : 0;
	}
	return cores;
}

/* ... and how many speeds below its fastest the GPU is to stay: the most any of them wants */
static inline uint32_t
bcl_gpu(uint32_t held, const uint8_t gpu_down[BCL_LEVELS])
{
	uint32_t down = 0;

	for (unsigned level = 0; level < BCL_LEVELS; level++) {
		if ((held >> level & 1) && gpu_down[level] > down) {
			down = gpu_down[level];
		}
	}
	return down;
}

#endif /* HAKIOS_BCL_CORE_H */
