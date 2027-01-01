/*
 * Host test of when the IFE is given the digital gain of a sensor's exposure (drivers/board/camera_gain.h): the frames of a
 * mode one after another, an exposure that comes with frame `from', and an IFE that takes over what is written to it as a
 * frame begins. The gain has to be there with that frame, whether the pause between two frames is long or short, and
 * whether the driver's thread comes at once or late into the pause. And of the exposure another lens begins with: its picture
 * is to be as bright as the last one's, in the light and in the dark.
 *
 *   camera_gain_test               the scenarios' names
 *   camera_gain_test SCENARIO      one scenario a process
 */
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include "../drivers/board/camera_gain.h"

static int checks, failures;

/* the first frame made with the gain, asked for after frame 10; 0: never given */
static uint64_t
first_with_it(uint64_t from, uint64_t pause, uint64_t late, bool together)
{
	for (uint64_t done = 10; done < 20; done++) {
		uint64_t written = late;                /* (ns after the frame's end; the next one begins at `pause') */

		switch (together ? CAMERA_GAIN_NOW : camera_gain_when(done, from, pause)) {
		case CAMERA_GAIN_LATER:
			continue;
		case CAMERA_GAIN_NEXT_BEGUN:
			written = late < pause + 300000 ? pause + 300000 : late;
			break;
		case CAMERA_GAIN_NOW:
			break;
		}
		return done + (written < pause ? 1 : 2);
	}
	return 0;
}

static void
mode(const char *name, uint64_t pause)
{
	static const uint64_t lates[] = { 50000, 400000, 900000, 1300000 };
	int wrong = 0;

	for (unsigned l = 0; l < sizeof(lates) / sizeof(lates[0]); l++) {
		for (uint64_t from = 12; from <= 13; from++) {
			const uint64_t first = first_with_it(from, pause, lates[l], false);

			checks++;
			if (first != from) {
				failures++;
				printf("FAIL %s, the thread %.2f ms into the pause: the exposure with frame %llu, its digital gain with %llu\n", name,
				    lates[l] / 1e6, (unsigned long long)from, (unsigned long long)first);
			}
			/* (as it was: written when the sensor is told) */
			wrong += first_with_it(from, pause, lates[l], true) != from;
		}
	}
	checks++;
	if (wrong == 0) {
		failures++;
		printf("FAIL %s: written with the exposure it would be right too, so this says nothing\n", name);
	}
}

/* an exposure whose frame has passed meanwhile (frames lost): the gain is given at once, not never */
static void
passed(void)
{
	for (uint64_t from = 5; from <= 11; from++) {
		checks += 2;
		failures += camera_gain_when(10, from, 1400000) != CAMERA_GAIN_NOW;
		failures += camera_gain_when(10, from, 9000000) != CAMERA_GAIN_NOW;
	}
}

/* as the SM8450's cameras: what one needs for the same picture, of 256 */
static const struct camera_sensor_limits wide = { 9243, 16, 0xfff0 - 48, 256, 64 * 256 }, ultra_wide = { 10780, 16, 0xfff0 - 48, 256, 64 * 256 };

static void
another_lens(void)
{
	static const struct { const char *what; struct camera_exposure now; uint32_t needs[2]; bool to_wide, short_of_it; } cases[] = {
		{ "a room, 1x to 0.5x", { 3558, 1024, 4096 }, { 256, 2048 }, false, false },
		{ "a room, 0.5x to 1x", { 3050, 8192, 4096 }, { 2048, 256 }, true, false },
		{ "a dim room, 0.5x to 1x: only its digital gain says how dark it is", { 3050, 16384, 12000 }, { 2048, 256 }, true, false },
		{ "a dim room, 1x to 0.5x: digital gain at the start", { 3558, 3000, 4096 }, { 256, 2048 }, false, false },
		{ "a dark one, 1x to 0.5x: all there is", { 3558, 13224, 4096 }, { 256, 2048 }, false, true },
		{ "the sun, 0.5x to 1x: a shorter time", { 120, 256, 4096 }, { 2048, 256 }, true, false },
		{ "a slider's four times as much, kept", { 3050, 16384, 40000 }, { 256, 256 }, true, false },
	};

	for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		const struct camera_sensor_limits *from = cases[i].to_wide ? &ultra_wide : &wide, *to = cases[i].to_wide ? &wide : &ultra_wide;
		const struct camera_exposure e = camera_exposure_as(&cases[i].now, from->line_ns, cases[i].needs[0], cases[i].needs[1], to);
		const double as = (double)camera_exposure_light(&e, to->line_ns) / cases[i].needs[1] /
		    ((double)camera_exposure_light(&cases[i].now, from->line_ns) / cases[i].needs[0]);

		checks += 2;
		if (cases[i].short_of_it ? e.gain != to->gain_max || e.digital != CAMERA_DIGITAL_MOST : as < 0.93 || as > 1.01) {
			failures++;
			printf("FAIL %s: %.2f as bright (%u lines, gain %u, digital %u)\n", cases[i].what, as, e.lines, e.gain, e.digital);
		}
		if (e.lines < to->lines_min || e.lines > to->lines_max || e.gain < to->gain_unity || e.gain > to->gain_max ||
		    (e.digital != CAMERA_DIGITAL_UNITY && e.gain != to->gain_max)) {
			failures++;
			printf("FAIL %s: %u lines, gain %u, digital %u\n", cases[i].what, e.lines, e.gain, e.digital);
		}
	}
	/* learned at a change, whichever way: the lens of 1x stays what the others are measured by, however often they change */
	uint32_t needs[4] = { 0 };
	const unsigned first = camera_need_learn(needs, 0, 0, 2, 1000000, 4980000), learned = needs[2];

	for (int i = 0; i < 1000; i++) {
		(void)camera_need_learn(needs, 0, 2, 0, 4980000, 1000000);
		(void)camera_need_learn(needs, 0, 0, 2, 1000000, 4980000);
		(void)camera_need_learn(needs, 0, 2, 3, 4980000, 2310000);
		(void)camera_need_learn(needs, 0, 3, 2, 2310000, 4980000);
	}
	checks++;
	if (first != 2 || learned != 1275 || camera_need(needs, 0) != 256 || needs[2] < 1274 || needs[2] > 1276 || needs[3] < 590 || needs[3] > 592) {
		failures++;
		printf("FAIL learned: %u %u %u, at first %u for the lens %u\n", camera_need(needs, 0), needs[2], needs[3], learned, first);
	}
	checks += 2;
	failures += camera_exposure_dark(&(struct camera_exposure){ 3558, 13224, 4096 }, 16384);
	failures += !camera_exposure_dark(&(struct camera_exposure){ 3050, 16384, 16384 }, 16384);
}

int
main(int argc, char **argv)
{
	if (argc < 2) {
		puts("photographs\nvideo\nslow_motion\npassed\nanother_lens");
		return 0;
	}
	if (strcmp(argv[1], "photographs") == 0) {
		mode(argv[1], 1400000);
	} else if (strcmp(argv[1], "video") == 0) {
		mode(argv[1], 9000000);
	} else if (strcmp(argv[1], "slow_motion") == 0) {
		mode(argv[1], 450000);
	} else if (strcmp(argv[1], "passed") == 0) {
		passed();
	} else if (strcmp(argv[1], "another_lens") == 0) {
		another_lens();
	} else {
		fprintf(stderr, "no scenario %s\n", argv[1]);
		return 2;
	}
	printf("camera_gain_test %s: %d checks, %d failed\n", argv[1], checks, failures);
	return failures ? 1 : 0;
}
