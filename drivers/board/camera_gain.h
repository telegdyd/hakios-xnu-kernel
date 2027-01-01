/*
 * When the IFE is to be given the digital gain that goes with a sensor's exposure, so that the very frame with that
 * exposure is made with it. A frame earlier or later, and one frame is as much too dark or too bright as the gain changed.
 *
 * A sensor told of an exposure after frame n has it for n + 2 or n + 3. What is written to the IFE is taken over as a frame
 * begins: the next one's, n + 1, if it is written in the pause before that, else n + 2's. A pause of some milliseconds (the
 * modes for video) is long enough to be sure of; in a shorter one, whether the write comes in time is chance, so the next
 * frame is let begin first.
 */
#ifndef _BOARD_CAMERA_GAIN_H_
#define _BOARD_CAMERA_GAIN_H_

#include <stdint.h>

#define CAMERA_GAIN_PAUSE_NS    3000000u        /* a pause at least this long is surely met */

enum camera_gain_when {
	CAMERA_GAIN_LATER,              /* after one of the next frames: ask again */
	CAMERA_GAIN_NOW,
	CAMERA_GAIN_NEXT_BEGUN,         /* now, but once the next frame has begun */
};

/* `done': the last frame done; `from': the first frame with the exposure; `pause_ns': between two frames */
static inline enum camera_gain_when
camera_gain_when(uint64_t done, uint64_t from, uint64_t pause_ns)
{
	if (done + 1 >= from) {
		return CAMERA_GAIN_NOW;
	}
	return pause_ns < CAMERA_GAIN_PAUSE_NS && done + 2 == from ? CAMERA_GAIN_NEXT_BEGUN : CAMERA_GAIN_LATER;
}

#endif
