/*
 * The exposures of a camera's sensors, and the digital gain that goes with them, in what needs no hardware.
 *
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

#include <stdbool.h>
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

/* An exposure: the sensor's lines of line_ns each, its gain (gain_unity for 1x) and the digital gain (4096 for 1). */
struct camera_exposure {
	uint32_t lines, gain, digital;
};

#define CAMERA_DIGITAL_UNITY    4096u
#define CAMERA_DIGITAL_MOST     (4u * CAMERA_DIGITAL_UNITY)     /* as much as the exposure control gives by itself */

struct camera_sensor_limits {
	uint32_t line_ns, lines_min, lines_max, gain_unity, gain_max;
};

/* all of an exposure in one number: time times both gains */
static inline uint64_t
camera_exposure_light(const struct camera_exposure *e, uint32_t line_ns)
{
	return (uint64_t)e->lines * line_ns * e->gain / 16 * e->digital / 256;
}

/* whether it is near the most there is: how dark it is decides then, not how much light the lens has */
static inline bool
camera_exposure_dark(const struct camera_exposure *e, uint32_t gain_max)
{
	return (uint64_t)e->gain * e->digital >= (uint64_t)gain_max * CAMERA_DIGITAL_UNITY * 2;
}

/*
 * What each lens needs for the same picture (256ths), as learned: the one of 1x is what the others are measured by, always 256.
 * 0: not learned, as if it were like that one.
 */
static inline uint32_t
camera_need(const uint32_t *needs, unsigned lens)
{
	return needs[lens] != 0 ? needs[lens] : 256;
}

/* From `before' to `now' in front of the same scene, each with the light its exposure control had come to: the lens learned of. */
static inline unsigned
camera_need_learn(uint32_t *needs, unsigned main, unsigned before, unsigned now, uint64_t light_before, uint64_t light_now)
{
	const unsigned of = now == main ? before : now, by = now == main ? now : before;
	const uint64_t light = now == main ? light_before : light_now, than = now == main ? light_now : light_before;
	const uint64_t need = (light * camera_need(needs, by) + than / 2) / (than != 0 ? than : 1);

	needs[of] = need < 16 ? 16 : need > 4096 ? 4096 : (uint32_t)need;
	return of;
}

/*
 * Another lens's exposure for a picture as bright as this one's `now', which has `light' of light where that lens needs
 * `other' (256ths, each by the same measure): the same time, as far as it goes, then the sensor's gain, then digital gain.
 */
static inline struct camera_exposure
camera_exposure_as(const struct camera_exposure *now, uint32_t line_ns, uint32_t light, uint32_t other,
    const struct camera_sensor_limits *to)
{
	const uint64_t time = (uint64_t)now->lines * line_ns;
	/* (time times gain, the gain with the digital one in it) */
	const uint64_t want = camera_exposure_light(now, line_ns) / light * other;
	struct camera_exposure e = { .digital = CAMERA_DIGITAL_UNITY };
	uint64_t lines = time / to->line_ns, gain;

	lines = lines < to->lines_min ? to->lines_min : lines > to->lines_max ? to->lines_max : lines;
	gain = want / (lines * to->line_ns);
	if (gain < to->gain_unity) {
		gain = to->gain_unity;
		lines = want / (gain * to->line_ns);
		lines = lines < to->lines_min ? to->lines_min : lines;
	} else if (gain > to->gain_max) {
		const uint64_t digital = gain * CAMERA_DIGITAL_UNITY / to->gain_max;
		const uint32_t most = now->digital > CAMERA_DIGITAL_MOST ? now->digital : CAMERA_DIGITAL_MOST;

		e.digital = digital > most ? most : (uint32_t)digital;
		gain = to->gain_max;
	}
	e.lines = (uint32_t)lines;
	e.gain = (uint32_t)gain;
	return e;
}

#endif
