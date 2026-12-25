/* The phone's motion as the frames of the camera carry it (camera_motion.c). */
#ifndef HAKIOS_CAMERA_MOTION_H
#define HAKIOS_CAMERA_MOTION_H

#include <CoreFoundation/CoreFoundation.h>
#include <stdbool.h>
#include <stdint.h>

/* the outputs of a stream the samples are counted for; the last one's are given by time alone (a photograph's) */
#define MOTION_OUTPUTS  3

/*
 * ISPMotionData for a frame exposed from `from' to `until' (mach_absolute_time()): the samples since that output's last
 * frame, their times moved on by `later'; `whole': those still on their way are waited for, some milliseconds. NULL without
 * memory.
 */
CFDataRef hakios_motion_copy(int output, uint64_t from, uint64_t until, uint64_t later, bool whole);

/* how a camera's picture is to be turned to stand upright, clockwise, in quarters, by how the phone is held as of the last copy */
int hakios_motion_turn(bool front);

#endif
