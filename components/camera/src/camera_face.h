/* The face in the camera's picture, for Portrait's lights (camera_face.m) */
#ifndef CAMERA_FACE_H
#define CAMERA_FACE_H

#include <CoreVideo/CoreVideo.h>
#include <stdbool.h>
#include <stddef.h>

/* A face as it was found in a picture */
typedef struct hakios_face *hakios_face;

/*
 * The nearest face in PICTURE ('BGRA', upright), and how it lies before the camera. BEFORE: the one found last, or NULL; it has moved since
 * by ALONG and DOWN, in parts of the picture, and is let go of with it. One thread at a time. NULL: there is none, or what finds it
 * is not ready yet.
 */
hakios_face hakios_face_look(CVPixelBufferRef picture, hakios_face before, float along, float down);
void hakios_face_free(hakios_face face);

/* Where its middle is, in parts of the picture it was found in */
void hakios_face_middle(hakios_face face, float where[2]);

/*
 * What CMCapture's face tracking tells AppleCVA of it (a sample buffer's TrackedFaces), in a picture of WIDE by HIGH that is to be turned
 * by `turn' quarters clockwise to stand upright, where it has moved by ALONG and DOWN of the upright one. The caller releases it.
 */
CFDictionaryRef hakios_face_tracked(hakios_face face, int turn, size_t wide, size_t high, float along, float down);

/* camera_device.c: a line for the console */
void hakios_camera_say(const char *format, ...) __attribute__((format(printf, 1, 2)));

#endif
