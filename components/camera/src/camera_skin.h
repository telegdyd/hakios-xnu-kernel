/* Where skin is in the camera's picture, for Portrait's lights (camera_skin.m) */
#ifndef CAMERA_SKIN_H
#define CAMERA_SKIN_H

#include <CoreVideo/CoreVideo.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * Where skin is in PICTURE ('BGRA', upright, as large as the network is to see it: 192 by 256 or so): into TO, rows of `row', 255
 * where it is. One thread at a time. False: not known; the first ones are, while the network is made ready on a thread of its own.
 */
bool hakios_skin_look(CVPixelBufferRef picture, uint8_t *to, size_t row);

/* Nobody asks for some time: the network and its memory are let go of. On the thread that looks. */
void hakios_skin_over(void);

/* camera_device.c: a line for the console */
void hakios_camera_say(const char *format, ...) __attribute__((format(printf, 1, 2)));

#endif
