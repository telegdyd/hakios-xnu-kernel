/* How near each part of the camera's picture is, for Portrait (camera_depth.m) */
#ifndef CAMERA_DEPTH_H
#define CAMERA_DEPTH_H

#include <CoreVideo/CoreVideo.h>
#include <stdbool.h>

/*
 * A picture the camera gives, each of them: who was seen last is found in it, which takes some milliseconds. Now and then it is
 * looked at anew, on a thread of its own, and the caller goes on. `turn': how it is to be turned to stand upright, clockwise, in quarters.
 */
void hakios_depth_see(CVPixelBufferRef picture, int turn);

/*
 * Into MAP ('11.5'), how near things are in the newest of them: 1 over their distance in metres, in
 * HAKIOS_DEPTH_UNIT. `distance': the person's. False: nobody is seen, all of it is as far.
 */
bool hakios_depth_fill(CVPixelBufferRef map, float distance);
#define HAKIOS_DEPTH_UNIT       (1.0 / 2048)
/* Into TO ('L008'), who or what is seen in the newest of them: 255 where they are. False: nobody is, TO is as it was. */
bool hakios_depth_mask(CVPixelBufferRef to);
/* Into TO ('L008'), where their skin is, 255 where it is. It is looked for while it is asked for. False: not known, TO is as it was. */
bool hakios_depth_skin(CVPixelBufferRef to);
void hakios_depth_ask_skin(void);
/*
 * Their face in the newest of them, as AppleCVA is told of one (camera_face.h), for a picture of WIDE by HIGH: the caller releases it.
 * It is looked for while it is asked for. NULL: not known.
 */
CFDictionaryRef hakios_depth_face(size_t wide, size_t high);
void hakios_depth_ask_face(void);
/* One more each time what these give may be another: with the same number (and distance) it is the same */
unsigned hakios_depth_number(void);

/*
 * Where whoever is seen is, for the focus: the upper part of them, as fractions of the picture as it was given (x0, y0, x1, y1).
 * It moves only once they have. False: nobody is seen.
 */
bool hakios_depth_subject(float where[4]);

/*
 * A focus window of the picture that has somebody in part of it, made smaller to lie on them, or on what is behind them,
 * whichever is in its middle: half on the one and half on the other, its depth would be neither's, and nothing out of focus.
 */
void hakios_depth_narrow(float window[4]);

/* Portrait is over: what has been seen is forgotten */
void hakios_depth_over(void);

/* camera_device.c: a line for the console */
void hakios_camera_say(const char *format, ...) __attribute__((format(printf, 1, 2)));

#endif
