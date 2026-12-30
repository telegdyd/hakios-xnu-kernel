/* Who or what a Portrait photograph is of, hair by hair (camera_matte.m) */
#ifndef CAMERA_MATTE_H
#define CAMERA_MATTE_H

#include <CoreVideo/CoreVideo.h>

/*
 * PHOTOGRAPH's matte: 'L008', HAKIOS_MATTE_WIDE by HAKIOS_MATTE_HIGH and lying as the photograph does, 255 where the subject
 * is and 0 where it is not. `near' ('11.5', of any size, lying as it does as well) is how near things were seen in it, a quick
 * look: who is the nearest there is the subject. `turn': how the photograph is turned to stand upright, clockwise, in quarters.
 * It takes a second or two. NULL: nobody is in `near', or it cannot be made. The caller's to release.
 *
 * `faces': the faces in the photograph as it stands upright, VNFaceObservations with their landmarks; NULL when there are none.
 * The caller's to release as well.
 */
CVPixelBufferRef hakios_matte_make(CVPixelBufferRef photograph, CVPixelBufferRef near, int turn, CFArrayRef *faces);
#define HAKIOS_MATTE_WIDE       2016
#define HAKIOS_MATTE_HIGH       1512

#endif
