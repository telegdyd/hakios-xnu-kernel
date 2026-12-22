#ifndef HAKIOS_CAMERA_MERGE_H
#define HAKIOS_CAMERA_MERGE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "../../../userland/userland/src/board/camera.h"

#define MERGE_MAX 8

/* run(context, i) for each i below n, in any order and at once if it can (dispatch_apply_f) */
typedef void (*merge_each)(size_t n, void *context, void (*run)(void *, size_t));

/*
 * n RAW10 frames of f's shape and one exposure made into one, in raw[0]'s place, its values above black times lift (1 or
 * more: digital gain that is to come anyway, given here, before the result is cut to 10 bits). How many frames' light the
 * picture has on average, 1 to n; 0: nothing was done, and raw[0] is as it was.
 */
float merge_raw(const struct hakios_camera_frame *f, uint8_t *const raw[], int n, float lift, merge_each each);

/*
 * Light that raw has cut off at white, from a frame of ratio times less exposure (the same shape; laid over raw first), and
 * the whole range brought under white again: what is below 0.4 of it is as it was, the rest is drawn together by the light
 * around it, so that its detail stays. wb: the white balance to come. The brightest there was, 1 being raw's white; up to
 * 1.02, or 0 (no memory), raw is as it was.
 */
float merge_highlights(const struct hakios_camera_frame *f, uint8_t *raw, const uint8_t *dark, float ratio, const float wb[3],
    merge_each each);

#endif
