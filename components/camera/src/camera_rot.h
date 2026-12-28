#ifndef HAKIOS_CAMERA_ROT_H
#define HAKIOS_CAMERA_ROT_H

#include <CoreVideo/CoreVideo.h>
#include <stdbool.h>

/*
 * Rotate, crop and scale a two-plane 4:2:0 preview buffer ('x420', '420f', '420v') on Metal instead of
 * VideoToolbox's compute session (VTMTSComputeFunction1x1: 6-10 ms in 10-bit HDR). Returns true on success;
 * callers fall back to the original VideoToolbox transfer on false.
 */
bool hakios_camera_metal_rot(void *vt_session, CVPixelBufferRef src, double sx, double sy, double sw, double sh,
    CVPixelBufferRef dst, double dx, double dy, double dw, double dh, bool black_fill);

#endif
