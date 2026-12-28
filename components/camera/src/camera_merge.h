#ifndef HAKIOS_CAMERA_MERGE_H
#define HAKIOS_CAMERA_MERGE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "../../../userland/userland/src/board/camera.h"

#define MERGE_MAX 12

/* run(context, i) for each i below n, in any order and at once if it can (dispatch_apply_f) */
typedef void (*merge_each)(size_t n, void *context, void (*run)(void *, size_t));

/*
 * n RAW10 frames of f's shape and one exposure made into one, in raw[0]'s place, its values above black times lift (1 or
 * more: digital gain that is to come anyway, given here, before the result is cut to 10 bits). How many frames' light the
 * picture has on average, 1 to n; 0: nothing was done, and raw[0] is as it was.
 */
float merge_raw(const struct hakios_camera_frame *f, uint8_t *const raw[], int n, float lift, merge_each each);

/*
 * The same frames made into a picture finer than any of them: the hand moves them against each other by parts of a pixel, so
 * that together they have seen the scene at more places than one has pixels. to: the larger frame's shape (its width, height
 * and stride; the colours lie as in f), 1 to 2 times f's each way; out: its RAW10. The frames stay as they are. Returns as
 * merge_raw() does; *spread: how far the frames lie apart, in pixels (under some 0.3 they have seen the same).
 */
float merge_large(const struct hakios_camera_frame *f, uint8_t *const raw[], int n, float lift,
    const struct hakios_camera_frame *to, uint8_t *out, float *spread, merge_each each);

/*
 * What merge_large() has softened made crisp again, from raw into out (as large): what the brightness differs by from that round
 * about it, `by' times over, for all colours alike. In a picture twice as fine as the sensor that is the sensor's own finest detail.
 */
#define MERGE_CRISP     4.0f    /* `by' for a picture twice as fine as its frames */
void merge_crisp(const struct hakios_camera_frame *f, const uint8_t *raw, uint8_t *out, float by, merge_each each);

/*
 * Light that raw has cut off at white, from a frame of ratio times less exposure (the same shape; laid over raw first), and
 * the whole range brought under white again: what is below 0.4 of it is as it was, the rest is drawn together by the light
 * around it, so that its detail stays. Light too bright for that frame too is white, or as the colours not cut off say. wb: the
 * white balance to come. The brightest there was, 1 being raw's white; up to 1.02, or 0 (no memory, or dark is not of that exposure:
 * the light changed between the two), raw is as it was.
 */
float merge_highlights(const struct hakios_camera_frame *f, uint8_t *raw, const uint8_t *dark, float ratio, const float wb[3],
    merge_each each);

#endif
