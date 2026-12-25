#ifndef HAKIOS_CAMERA_LARGE_H
#define HAKIOS_CAMERA_LARGE_H

#include <stdbool.h>

/*
 * Photographs of 24 megapixels, an iPhone's own size of them: the main camera's frames of 12, some twelve, made one finer
 * than any (camera_merge.c, merge_large()), which goes through the camera ISP in four parts. camera_device.c makes the
 * picture and gives it with the photograph of 12, as this attachment of its buffer; inject_capture.c says when one is wanted.
 */
#define HAKIOS_STILL_LARGE_WIDTH    5712
#define HAKIOS_STILL_LARGE_HEIGHT   4284
#define HAKIOS_STILL_LARGE          CFSTR("hakios.large")

/* whether this phone's main camera gives them */
bool hakios_camera_has_large(void);
/* whether the photographs asked for from now on are to be of that size */
void hakios_camera_want_large(bool wanted);
/*
 * Another photograph is asked for: the graph takes none before the one at hand is given, so if that one is just being made of 24
 * megapixels it stays of 12, and the next is of the moment the shutter was touched and not of a second later.
 */
void hakios_camera_hurry_large(void);

#endif
