/* A face's shape, from where its eyes, nose and mouth are in a picture (camera_fit.c) */
#ifndef HAKIOS_CAMERA_FIT_H
#define HAKIOS_CAMERA_FIT_H

#include <stdbool.h>
#include <stdint.h>

/* What Vision finds of a face (65 places), each as (along, down) in the picture as it stands upright, its longer side 1 */
#define FIT_OUTLINE     11      /* from one temple, that at the left of the picture, by the chin to the other */
#define FIT_EYE         8       /* its corner at the left, the upper lid, the other corner, the lower lid back */
#define FIT_BROW        4       /* from the left */
#define FIT_NOSE        9       /* down its left side, along its base, up its right side */
#define FIT_RIDGE       3       /* from between the eyes to its tip */
#define FIT_LIPS        10      /* the upper one's edge from the left (5), the right corner, the lower one's back (3), the left corner */
struct fit_places {
	float outline[FIT_OUTLINE][2];
	float eye[2][FIT_EYE][2];       /* at the left of the picture first, whosever left that is */
	float brow[2][FIT_BROW][2];
	float nose[FIT_NOSE][2];
	float ridge[FIT_RIDGE][2];
	float lips[FIT_LIPS][2];
};

/*
 * A face as AppleCVA has it (CVAFaceTrackingCopySemantics): in millimetres, x to the face's own left, y up, z out of it; and where on it
 * the places are that have names, each a mean of three of its corners
 */
#define FIT_CORNERS     1220
#define FIT_ON_IT       53      /* the names from RightEyeOuterCorner to NoseAlaRight2 */
#define FIT_NAMES       66      /* and those of the outline: CheekRight0 to 5, ChinCenter, CheekLeft0 to 5 */
struct fit_mesh {
	float   corner[FIT_CORNERS][3];
	int32_t of[FIT_ON_IT][3];
	float   part[FIT_ON_IT][3];
};

/* How far the picture is seen from, in its longer side: that of a lens of 36 mm, about. What another one makes different is little. */
#define FIT_FAR         1.0f

struct fit_face {
	float corner[FIT_CORNERS][3];   /* the mesh, bent to be this face */
	float turned[3][3], at[3];      /* and how it lies before the camera, millimetres: x to the right, y down, z away */
	float name[FIT_NAMES][2];       /* its places in the picture, as Vision's are given */
	float off;                      /* by how much Vision's places and the mesh's, unbent, are apart: of the distance between the eyes */
};

/* False: there is no face that looks so */
bool fit_face(const struct fit_mesh *mesh, const struct fit_places *seen, struct fit_face *made);

#endif
