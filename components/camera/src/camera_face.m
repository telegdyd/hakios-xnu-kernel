/*
 * The face in the camera's picture: Portrait's Studio, Contour and Stage lights are painted on it. In the viewfinder AppleCVA does
 * that by the face's shape and how it lies before the camera, which CMCapture has from the iPhone's tracking of faces (BWFaceTrackingNode,
 * CVAFaceTracking). Its networks are in the system for the Neural Engine alone. So Vision finds the face's places here, on the GPU, and the
 * face AppleCVA begins with is fitted to them (camera_fit.c); it is told in the tracking's own words.
 */
#import <Foundation/Foundation.h>
#import <Vision/Vision.h>    /* (its classes are asked for by their names: the camera's daemon does not load it before Portrait is) */
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "camera_face.h"
#include "camera_fit.h"

#define APPLE_CVA       "/System/Library/PrivateFrameworks/AppleCVA.framework/AppleCVA"
#define PLACES_65       2       /* the request's revision whose network is there for the GPU */
/*
 * Where in the picture a face is takes twice as long to find as its places do then: it is looked for this many ms after the last time
 * only, and goes along with the face until then
 */
#define LOOK_WHERE      2500
/* What is seen anew is taken as it is when it is this far from what was, of the distance between the eyes, and a third of it from here on */
#define SAME            0.02f
#define ANOTHER         0.10f
/* Of two as near as each other, the light stays on the one it is on: the other is to be larger by this */
#define NEARER          1.25

struct hakios_face {
	struct fit_places       places;
	struct fit_face         shape;
	CFDataRef               corners;
	uint32_t                wide, high;     /* of the picture it was found in */
	CGRect                  box;            /* where in it, as Vision has that: in parts of it, from below */
	uint64_t                looked;         /* when that was looked for, not taken from the one before */
};

/* AppleCVA's words */
enum {
	FACES, CONFIDENCE, CAMERA, INSIDE, OUTSIDE, TURNED, MOVED, SMOOTH, POSE, GEOMETRY, CORNERS, NAMED, HOLES_FILLED, TRIANGLES, MESH, NAMES_OF,
	NAMES_PART, NAMES_ON_IT, WORDS
};
static NSString *word[WORDS];
static const char *const word_is[WORDS] = {
	"TrackedFacesArray", "Confidence", "CameraColor", "Intrinsics", "Extrinsics", "Rotation", "Translation", "SmoothData", "Pose", "Geometry",
	"GeometryVertices", "GeometryLandmarks", "HoleFilledMesh", "TriangulatedMesh", "MeshVertices", "LandmarkCoordinateIds",
	"LandmarkCoordinateWeights", "LandmarkCoordinates",
};
static struct fit_mesh mesh;
static atomic_int ready;
enum { NOT_ASKED, MADE_READY, READY, NOT_TO_BE_HAD };

static bool
take(NSDictionary *from, NSString *key, void *to, size_t size)
{
	NSData *data = [from objectForKey:key];

	if (![data isKindOfClass:[NSData class]] || data.length != size) {
		return false;
	}
	memcpy(to, data.bytes, size);
	return true;
}

/* The face to begin with, from AppleCVA */
static bool
find_mesh(void)
{
	void *cva = dlopen(APPLE_CVA, RTLD_LAZY);
	int (*copy)(CFDictionaryRef options, CFDictionaryRef *made) = cva != NULL ? dlsym(cva, "CVAFaceTrackingCopySemantics") : NULL;
	NSString **of = cva != NULL ? dlsym(cva, "kCVAFaceTracking_Mesh") : NULL;
	CFDictionaryRef made = NULL;
	char name[64];

	if (copy == NULL || of == NULL) {
		return false;
	}
	for (int i = 0; i < WORDS; i++) {
		(void)snprintf(name, sizeof(name), "kCVAFaceTracking_%s", word_is[i]);
		NSString **is = dlsym(cva, name);

		if (is == NULL) {
			hakios_camera_say("face: AppleCVA has no %s", name);
			return false;
		}
		word[i] = *is;
	}
	if (copy((CFDictionaryRef) @{ word[HOLES_FILLED] : @NO, word[TRIANGLES] : @YES }, &made) != 0 || made == NULL) {
		return false;
	}
	NSDictionary *all = (NSDictionary *)made, *corners = [all objectForKey:*of], *names = [all objectForKey:word[NAMES_ON_IT]];
	bool done = take(corners, word[MESH], mesh.corner, sizeof(mesh.corner)) && take(names, word[NAMES_OF], mesh.of, sizeof(mesh.of)) &&
	    take(names, word[NAMES_PART], mesh.part, sizeof(mesh.part));

	for (int i = 0; done && i < FIT_ON_IT * 3; i++) {
		done = mesh.of[i / 3][i % 3] >= 0 && mesh.of[i / 3][i % 3] < FIT_CORNERS;
	}
	CFRelease(made);
	return done;
}

/* One of the places Vision finds, in the picture as fit_places has it */
static bool
places_of(VNFaceLandmarkRegion2D *region, CGRect box, float wide, float high, float (*to)[2], NSUInteger count)
{
	if (region == nil || region.pointCount != count) {
		return false;
	}
	const CGPoint *p = region.normalizedPoints;
	const float longer = fmaxf(wide, high);

	for (NSUInteger i = 0; i < count; i++) {
		to[i][0] = (float)((box.origin.x + p[i].x * box.size.width - 0.5) * wide / longer);
		to[i][1] = (float)((0.5 - box.origin.y - p[i].y * box.size.height) * high / longer);
	}
	return true;
}

/*
 * The places of the face in BOX, or, where that is empty, of the nearest, whose box that is then; the last one was at WAS. False: Vision
 * cannot, or sees none.
 */
static bool
find_places(CVPixelBufferRef picture, struct fit_places *to, CGRect *box, CGRect was, bool *can)
{
	VNDetectFaceLandmarksRequest *request = [[NSClassFromString(@"VNDetectFaceLandmarksRequest") new] autorelease];
	VNImageRequestHandler *handler = [[[NSClassFromString(@"VNImageRequestHandler") alloc] initWithCVPixelBuffer:picture orientation:1 options:@{}] autorelease];
	const float wide = CVPixelBufferGetWidth(picture), high = CVPixelBufferGetHeight(picture);
	NSError *error = nil;

	request.revision = PLACES_65;
	if (!CGRectIsEmpty(*box)) {
		request.inputFaceObservations = @[ [NSClassFromString(@"VNFaceObservation") observationWithRequestRevision:PLACES_65 boundingBox:*box] ];
	}
	*can = request != nil && handler != nil && [handler performRequests:@[ request ] error:&error];
	if (!*can) {
		hakios_camera_say("face: Vision finds none: %s", error != nil ? error.description.UTF8String : "it is not there");
		return false;
	}
	VNFaceObservation *nearest = nil;
	double largest = 0;

	for (VNFaceObservation *one in request.results) {
		const CGRect is = one.boundingBox;
		const double size = is.size.height * (CGRectContainsPoint(was, CGPointMake(CGRectGetMidX(is), CGRectGetMidY(is))) ? NEARER : 1);

		if (size > largest) {
			largest = size;
			nearest = one;
		}
	}
	VNFaceLandmarks2D *marks = nearest.landmarks;

	if (marks == nil) {
		return false;
	}
	const CGRect in = *box = nearest.boundingBox;

	return places_of(marks.faceContour, in, wide, high, to->outline, FIT_OUTLINE) &&
	    places_of(marks.leftEye, in, wide, high, to->eye[0], FIT_EYE) && places_of(marks.rightEye, in, wide, high, to->eye[1], FIT_EYE) &&
	    places_of(marks.leftEyebrow, in, wide, high, to->brow[0], FIT_BROW) &&
	    places_of(marks.rightEyebrow, in, wide, high, to->brow[1], FIT_BROW) && places_of(marks.nose, in, wide, high, to->nose, FIT_NOSE) &&
	    places_of(marks.noseCrest, in, wide, high, to->ridge, FIT_RIDGE) && places_of(marks.outerLips, in, wide, high, to->lips, FIT_LIPS);
}

static void
make_ready(CVPixelBufferRef picture)
{
	const uint64_t from = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
	struct fit_places any;
	CGRect box = CGRectZero;
	bool can = false;

	@autoreleasepool {
		/* (the first look has Vision load its networks) */
		if (find_mesh()) {
			(void)find_places(picture, &any, &box, CGRectZero, &can);
		}
	}
	hakios_camera_say(can ? "face: ready in %.1f s" : "face: not to be had (%.1f s): the lights leave faces as they are",
	    (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - from) / 1e9);
	atomic_store(&ready, can ? READY : NOT_TO_BE_HAD);
}

static CVPixelBufferRef
copy_picture(CVPixelBufferRef of)
{
	const size_t high = CVPixelBufferGetHeight(of);
	CVPixelBufferRef made = NULL;

	(void)CVPixelBufferCreate(NULL, CVPixelBufferGetWidth(of), high, CVPixelBufferGetPixelFormatType(of),
	    (CFDictionaryRef) @{ (id)kCVPixelBufferIOSurfacePropertiesKey : @{} }, &made);
	if (made != NULL) {
		CVPixelBufferLockBaseAddress(of, kCVPixelBufferLock_ReadOnly);
		CVPixelBufferLockBaseAddress(made, 0);
		const size_t row = CVPixelBufferGetBytesPerRow(of), to = CVPixelBufferGetBytesPerRow(made);

		for (size_t y = 0; y < high; y++) {
			memcpy((uint8_t *)CVPixelBufferGetBaseAddress(made) + y * to, (uint8_t *)CVPixelBufferGetBaseAddress(of) + y * row, MIN(row, to));
		}
		CVPixelBufferUnlockBaseAddress(made, 0);
		CVPixelBufferUnlockBaseAddress(of, kCVPixelBufferLock_ReadOnly);
	}
	return made;
}

/*
 * What is SEEN now, and what was BEFORE, moved by ALONG and DOWN: that trembles from one look to the next, and the light would. How far
 * the one is from the other, of the distance between the eyes.
 */
static float
steady(struct fit_places *seen, const struct fit_places *before, float along, float down)
{
	float *now = &seen->outline[0][0];
	const float *was = &before->outline[0][0];
	const size_t count = sizeof(*seen) / sizeof(float) / 2;
	const float apart = hypotf(seen->eye[1][0][0] - seen->eye[0][0][0], seen->eye[1][0][1] - seen->eye[0][0][1]);
	float off = 0;

	for (size_t i = 0; i < count; i++) {
		off += hypotf(now[2 * i] - was[2 * i] - along, now[2 * i + 1] - was[2 * i + 1] - down) / count;
	}
	off = apart > 0 ? off / apart : 1;
	const float part = off >= ANOTHER ? 1 : off <= SAME ? 0.33f : 0.33f + 0.67f * (off - SAME) / (ANOTHER - SAME);

	for (size_t i = 0; i < count; i++) {
		now[2 * i] = part * now[2 * i] + (1 - part) * (was[2 * i] + along);
		now[2 * i + 1] = part * now[2 * i + 1] + (1 - part) * (was[2 * i + 1] + down);
	}
	return off;
}

hakios_face
hakios_face_look(CVPixelBufferRef picture, hakios_face before, float along, float down)
{
	static unsigned looks, found, again;
	static double took, elsewhere;
	const uint64_t from = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
	const int is = atomic_load(&ready);
	const uint32_t wide = (uint32_t)CVPixelBufferGetWidth(picture), high = (uint32_t)CVPixelBufferGetHeight(picture);
	struct fit_places seen;
	hakios_face made = NULL;
	CGRect box = CGRectZero, was = CGRectZero;
	bool can = true;

	if (is == NOT_ASKED) {
		CVPixelBufferRef copy = copy_picture(picture);

		if (copy != NULL) {
			atomic_store(&ready, MADE_READY);
			dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
				make_ready(copy);
				CVPixelBufferRelease(copy);
			});
		}
	}
	if (is != READY) {
		return NULL;
	}
	const bool same = before != NULL && before->wide == wide && before->high == high;

	if (same) {
		was = CGRectIntersection(CGRectOffset(before->box, along, -down), CGRectMake(0, 0, 1, 1));
		if (from - before->looked < LOOK_WHERE * NSEC_PER_MSEC) {
			box = was;
		}
	}
	const uint64_t looked = CGRectIsEmpty(box) ? from : before->looked;

	@autoreleasepool {
		if (find_places(picture, &seen, &box, was, &can) && (made = calloc(1, sizeof(*made))) != NULL) {
			if (same) {
				const float longer = MAX(wide, high);

				elsewhere += steady(&seen, &before->places, along * wide / longer, down * high / longer);
				again++;
			}
			made->box = box;
			made->looked = looked;
			made->places = seen;
			made->wide = wide;
			made->high = high;
			if (fit_face(&mesh, &seen, &made->shape)) {
				made->corners = CFDataCreate(NULL, (const UInt8 *)made->shape.corner, sizeof(made->shape.corner));
			}
			if (made->corners == NULL) {
				hakios_face_free(made);
				made = NULL;
			}
		}
	}
	found += made != NULL;
	took += (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - from) / 1e6;
	if (++looks == 50) {
		hakios_camera_say("face: 50 pictures looked at, %.0f ms each, one in %u, %.2f of its eyes' distance from where it was thought to be; "
		    "the last %.0f mm away, %.2f off", took / looks, found, again > 0 ? elsewhere / again : 0, made != NULL ? made->shape.at[2] : 0,
		    made != NULL ? made->shape.off : 0);
		looks = found = again = 0;
		took = elsewhere = 0;
	}
	return made;
}

void
hakios_face_free(hakios_face face)
{
	if (face != NULL) {
		if (face->corners != NULL) {
			CFRelease(face->corners);
		}
		free(face);
	}
}

void
hakios_face_middle(hakios_face face, float where[2])
{
	const float longer = MAX(face->wide, face->high);

	/* (the tip of the nose) */
	where[0] = face->places.ridge[FIT_RIDGE - 1][0] * longer / face->wide + 0.5f;
	where[1] = face->places.ridge[FIT_RIDGE - 1][1] * longer / face->high + 0.5f;
}

/* A way along and down the upright picture, in the one to be turned */
static void
turn_back(int turn, float along, float down, float to[2])
{
	to[0] = turn == 0 ? along : turn == 1 ? down : turn == 2 ? -along : -down;
	to[1] = turn == 0 ? down : turn == 1 ? -along : turn == 2 ? -down : along;
}

static NSArray *
three(const float v[3])
{
	return @[ @(v[0]), @(v[1]), @(v[2]) ];
}

CFDictionaryRef
hakios_face_tracked(hakios_face face, int turn, size_t wide, size_t high, float along, float down)
{
	static const float NOWHERE[3] = { 0, 0, 0 }, ONE[3][3] = { { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } };
	const float longer = MAX(face->wide, face->high), dots = MAX(wide, high);
	const float by[2] = { along * face->wide / longer, down * face->high / longer };
	const float far = face->shape.at[2];
	float turned[3][3], at[3], names[FIT_NAMES][2];
	CFDictionaryRef made = NULL;

	turn &= 3;
	for (int k = 0; k < 3; k++) {
		float to[2];

		turn_back(turn, face->shape.turned[0][k], face->shape.turned[1][k], to);
		turned[0][k] = to[0];
		turned[1][k] = to[1];
		turned[2][k] = face->shape.turned[2][k];
	}
	turn_back(turn, face->shape.at[0] + by[0] * far / FIT_FAR, face->shape.at[1] + by[1] * far / FIT_FAR, at);
	at[2] = far;
	for (int n = 0; n < FIT_NAMES; n++) {
		turn_back(turn, face->shape.name[n][0] + by[0], face->shape.name[n][1] + by[1], names[n]);
		names[n][0] = names[n][0] * dots + wide / 2.0f;
		names[n][1] = names[n][1] * dots + high / 2.0f;
	}
	/* (AppleCVA adds the half of a dot) */
	const float inside[3][3] = { { FIT_FAR * dots, 0, wide / 2.0f - 0.5f }, { 0, FIT_FAR * dots, high / 2.0f - 0.5f }, { 0, 0, 1 } };

	@autoreleasepool {
		NSDictionary *camera = @{
			word[INSIDE] : @[ three(inside[0]), three(inside[1]), three(inside[2]) ],
			word[OUTSIDE] : @{ word[TURNED] : @[ three(ONE[0]), three(ONE[1]), three(ONE[2]) ], word[MOVED] : three(NOWHERE) },
		};
		NSDictionary *is = @{
			word[POSE] : @{ word[TURNED] : @[ three(turned[0]), three(turned[1]), three(turned[2]) ], word[MOVED] : three(at) },
			word[GEOMETRY] : @{ word[CORNERS] : (NSData *)face->corners, word[NAMED] : [NSData dataWithBytes:names length:sizeof(names)] },
		};

		made = (CFDictionaryRef)[@{ word[FACES] : @[ @{ word[CONFIDENCE] : @1.0f, word[CAMERA] : camera, word[SMOOTH] : is } ] } retain];
	}
	return made;
}
