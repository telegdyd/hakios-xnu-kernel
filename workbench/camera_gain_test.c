/*
 * Host test of when the IFE is given the digital gain of a sensor's exposure (drivers/board/camera_gain.h): the frames of a
 * mode one after another, an exposure that comes with frame `from', and an IFE that takes over what is written to it as a
 * frame begins. The gain has to be there with that frame, whether the pause between two frames is long or short, and
 * whether the driver's thread comes at once or late into the pause.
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

int
main(int argc, char **argv)
{
	if (argc < 2) {
		puts("photographs\nvideo\nslow_motion\npassed");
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
	} else {
		fprintf(stderr, "no scenario %s\n", argv[1]);
		return 2;
	}
	printf("camera_gain_test %s: %d checks, %d failed\n", argv[1], checks, failures);
	return failures ? 1 : 0;
}
