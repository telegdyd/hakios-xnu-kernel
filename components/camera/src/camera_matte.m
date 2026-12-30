/*
 * Who or what a Portrait photograph is of, hair by hair: the matte an iPhone's photograph carries beside its depth, which the
 * blur, the stage and high-key lights, and an edit later on in Photos go by. An iPhone 11 has a network of its own for it in
 * CMCapture; its weights are not in the system here. Two of Vision's do the same in two steps:
 *
 *  - VNGenerateForegroundInstanceMaskRequest, what Photos lifts a subject out of a picture with: the outline of each thing in
 *    front, people, animals and objects alike. Those of them are taken that lie on what was seen as near (camera_depth.m).
 *  - learned-matting-1512x2016, with which Vision makes a person's mask fine: from the picture and a small mask with a soft
 *    edge, how much of each dot is the subject. Vision runs it for people alone and as part of more; here Espresso, which
 *    runs Vision's networks, is given it directly.
 *
 * Against a drawn head of hair whose true matte is known, the mean error in the hair is 15 of 255, of the quick mask 19.
 * The network has 200 MB while it works, and is let go of after each photograph.
 */
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "camera_depth.h"
#include "camera_matte.h"

#define WIDE    HAKIOS_MATTE_WIDE
#define HIGH    HAKIOS_MATTE_HIGH
/* the small mask the network takes, and how soft its edge is made: a mean over 2 * SOFT + 1 dots, twice */
#define A_WIDE  504
#define A_HIGH  378
#define SOFT    2
/* how much of a thing is to lie on what is near for it to be the subject, and of what is near on the subject */
#define ON_NEAR         0.3f
#define NEAR_ON         0.6f

@interface NSObject (hakios_matte)
- (id)initWithCVPixelBuffer:(CVPixelBufferRef)picture orientation:(uint32_t)orientation options:(NSDictionary *)options;
- (BOOL)performRequests:(NSArray *)requests error:(NSError **)error;
- (void)setRevision:(NSUInteger)revision;
- (NSArray *)results;
- (CVPixelBufferRef)instanceMask;
- (CVPixelBufferRef)generateScaledMaskForImageForInstances:(NSIndexSet *)instances fromRequestHandler:(id)handler error:(NSError **)error;
@end

/* Espresso's C interface (its headers are not public; these are what its functions read of them) */
struct espresso_network {
	void           *plan;
	int32_t         index;
};
struct espresso_buffer {
	void           *data, *reserved;
	size_t          dim[4], stride[4];
	size_t          width, height, channels, batch, sequence;
	size_t          stride_width, stride_height, stride_channels, stride_batch, stride_sequence;
	int32_t         storage;
};
enum { ENGINE_METAL = 5, HALF_FLOATS = 0x10010, FLOATS = 0x10020, INPUT = 0x10000, OUTPUT = 0x20000, CALLERS_MEMORY = 0x20000, FOR_THE_PROCESSOR = 0x10000 };
static struct {
	void           *(*create_context)(int engine, int device);
	void            (*context_destroy)(void *context);
	void           *(*create_plan)(void *context, int priority);
	int             (*plan_destroy)(void *plan);
	int             (*plan_add_network)(void *plan, const char *path, int storage, struct espresso_network *network);
	int             (*network_declare_output)(struct espresso_network network, const char *name, int is);
	int             (*plan_build)(void *plan);
	int             (*network_bind_buffer)(struct espresso_network network, const char *name, struct espresso_buffer *buffer, int way, int memory, int by);
	int             (*network_bind_input_cvpixelbuffer)(struct espresso_network network, const char *name, int queue, CVPixelBufferRef picture, void *options,
			    void *transform);
	int             (*plan_execute_sync)(void *plan);
} espresso;
static int (*transfer_create)(CFAllocatorRef, CFTypeRef *);
static int (*transfer_image)(CFTypeRef, CVPixelBufferRef, CVPixelBufferRef);
static void (*transfer_invalidate)(CFTypeRef);

static bool
load(void)
{
	static bool there;
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		void *e = dlopen("/System/Library/PrivateFrameworks/Espresso.framework/Espresso", RTLD_LAZY);
		void *v = dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", RTLD_LAZY);

		if (e == NULL || v == NULL || dlopen("/System/Library/Frameworks/Vision.framework/Vision", RTLD_LAZY) == NULL) {
			return;
		}
#define FIND(name) ((espresso.name = (__typeof__(espresso.name))dlsym(e, "espresso_" #name)) != NULL)
		there = FIND(create_context) & FIND(context_destroy) & FIND(create_plan) & FIND(plan_destroy) & FIND(plan_add_network) &
		    FIND(network_declare_output) & FIND(plan_build) & FIND(network_bind_buffer) & FIND(network_bind_input_cvpixelbuffer) &
		    FIND(plan_execute_sync);
#undef FIND
		transfer_create = (__typeof__(transfer_create))dlsym(v, "VTPixelTransferSessionCreate");
		transfer_image = (__typeof__(transfer_image))dlsym(v, "VTPixelTransferSessionTransferImage");
		transfer_invalidate = (__typeof__(transfer_invalidate))dlsym(v, "VTPixelTransferSessionInvalidate");
		there = there && transfer_create != NULL && transfer_image != NULL && transfer_invalidate != NULL;
	});
	return there;
}

static CVPixelBufferRef
picture_new(size_t wide, size_t high, OSType format)
{
	CVPixelBufferRef made = NULL;

	(void)CVPixelBufferCreate(NULL, wide, high, format, (CFDictionaryRef) @{ (id)kCVPixelBufferIOSurfacePropertiesKey : @{},
	    (id)kCVPixelBufferMetalCompatibilityKey : @YES }, &made);
	return made;
}

/* a place of the picture as it lies (0 to 1 along and down) in it as it stands upright, turned clockwise by so many quarters */
static void
upright(int turn, float x, float y, float *u, float *v)
{
	*u = turn == 0 ? x : turn == 1 ? 1 - y : turn == 2 ? 1 - x : y;
	*v = turn == 0 ? y : turn == 1 ? x : turn == 2 ? 1 - y : 1 - x;
}

/* the dots about a place of a picture of so many (0 to 1), and how much of each */
struct four {
	size_t          x, y;
	float           fx, fy;
};
static struct four
about(size_t wide, size_t high, float u, float v)
{
	const float x = fmaxf(0, fminf(wide - 1.001f, u * wide - 0.5f)), y = fmaxf(0, fminf(high - 1.001f, v * high - 0.5f));

	return (struct four){ (size_t)x, (size_t)y, x - (size_t)x, y - (size_t)y };
}
#define MEAN(p, row, at) (((p)[(at).y * (row) + (at).x] * (1 - (at).fx) + (p)[(at).y * (row) + (at).x + 1] * (at).fx) * (1 - (at).fy) + \
    ((p)[((at).y + 1) * (row) + (at).x] * (1 - (at).fx) + (p)[((at).y + 1) * (row) + (at).x + 1] * (at).fx) * (at).fy)

/* MASK (A_WIDE by A_HIGH, 0 to 1): 1 where NEAR has what is the nearest, 0 where what is the farthest; false: it is all one */
static bool
from_near(CVPixelBufferRef near, float *mask)
{
	if (CVPixelBufferLockBaseAddress(near, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) {
		return false;
	}
	const uint16_t *p = CVPixelBufferGetBaseAddress(near);
	const size_t w = CVPixelBufferGetWidth(near), h = CVPixelBufferGetHeight(near), row = CVPixelBufferGetBytesPerRow(near) / 2;
	uint16_t least = UINT16_MAX, most = 0;

	for (size_t y = 0; y < h; y++) {
		for (size_t x = 0; x < w; x++) {
			least = MIN(least, p[y * row + x]);
			most = MAX(most, p[y * row + x]);
		}
	}
	for (size_t y = 0; most > least && y < A_HIGH; y++) {
		for (size_t x = 0; x < A_WIDE; x++) {
			const struct four at = about(w, h, (x + 0.5f) / A_WIDE, (y + 0.5f) / A_HIGH);

			mask[y * A_WIDE + x] = (MEAN(p, row, at) - least) / (most - least);
		}
	}
	CVPixelBufferUnlockBaseAddress(near, kCVPixelBufferLock_ReadOnly);
	return most > least;
}

/* MASK made the outline of the things in HANDLER's picture that lie on what it has; as it was, when there are none or they leave much of it out */
static const char *
lift(id handler, int turn, float *mask)
{
	id request = [[NSClassFromString(@"VNGenerateForegroundInstanceMaskRequest") new] autorelease];
	NSError *error = nil;

	if (request == nil || handler == nil || ![handler performRequests:@[ request ] error:&error]) {
		return error != nil ? error.description.UTF8String : "Vision has no lifting";
	}
	id result = [[request results] firstObject];
	CVPixelBufferRef which = result != nil ? [result instanceMask] : NULL;

	if (which == NULL || CVPixelBufferGetPixelFormatType(which) != kCVPixelFormatType_OneComponent8 ||
	    CVPixelBufferLockBaseAddress(which, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) {
		return "nothing in front";
	}
	const uint8_t *p = CVPixelBufferGetBaseAddress(which);
	const size_t w = CVPixelBufferGetWidth(which), h = CVPixelBufferGetHeight(which), row = CVPixelBufferGetBytesPerRow(which);
	float size[256] = { 0 }, on[256] = { 0 }, all = 0, got = 0;

	for (size_t y = 0; y < A_HIGH; y++) {
		for (size_t x = 0; x < A_WIDE; x++) {
			float u, v;

			upright(turn, (x + 0.5f) / A_WIDE, (y + 0.5f) / A_HIGH, &u, &v);
			const uint8_t one = p[(size_t)(v * h) * row + (size_t)(u * w)];

			size[one]++;
			on[one] += mask[y * A_WIDE + x];
			all += mask[y * A_WIDE + x];
		}
	}
	CVPixelBufferUnlockBaseAddress(which, kCVPixelBufferLock_ReadOnly);
	NSMutableIndexSet *taken = [NSMutableIndexSet indexSet];

	/* (0 is what is behind them all) */
	for (unsigned i = 1; i < 256; i++) {
		if (size[i] > 0 && on[i] > ON_NEAR * size[i]) {
			[taken addIndex:i];
			got += on[i];
		}
	}
	if (got < NEAR_ON * all) {
		return "what is in front is not what was seen as near";
	}
	/* (the caller's to release, its name notwithstanding) */
	CVPixelBufferRef lifted = [result generateScaledMaskForImageForInstances:taken fromRequestHandler:handler error:&error];

	if (lifted == NULL || CVPixelBufferGetPixelFormatType(lifted) != kCVPixelFormatType_OneComponent32Float ||
	    CVPixelBufferLockBaseAddress(lifted, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) {
		CVPixelBufferRelease(lifted);
		return "no mask of what is in front";
	}
	const float *l = CVPixelBufferGetBaseAddress(lifted);
	const size_t lw = CVPixelBufferGetWidth(lifted), lh = CVPixelBufferGetHeight(lifted), lrow = CVPixelBufferGetBytesPerRow(lifted) / 4;

	for (size_t y = 0; y < A_HIGH; y++) {
		for (size_t x = 0; x < A_WIDE; x++) {
			float u, v;

			upright(turn, (x + 0.5f) / A_WIDE, (y + 0.5f) / A_HIGH, &u, &v);
			const struct four at = about(lw, lh, u, v);
			mask[y * A_WIDE + x] = MEAN(l, lrow, at);
		}
	}
	CVPixelBufferUnlockBaseAddress(lifted, kCVPixelBufferLock_ReadOnly);
	CVPixelBufferRelease(lifted);
	return NULL;
}

/*
 * The faces in HANDLER's picture. The lights are placed by them (inject_capture.c, hang_faces()). By the second of Vision's
 * three ways: the third's network has no weights in the system here.
 */
static NSArray *
faces_of(id handler)
{
	id request = [[NSClassFromString(@"VNDetectFaceLandmarksRequest") new] autorelease];
	NSError *error = nil;

	[request setRevision:2];
	if (request == nil || handler == nil || ![handler performRequests:@[ request ] error:&error]) {
		hakios_camera_say("matte: no faces: %s", error != nil ? error.description.UTF8String : "Vision has no landmarks");
		return nil;
	}
	return [request results];
}

static void
soften(float *mask)
{
	float line[A_WIDE];

	for (int pass = 0; pass < 4; pass++) {
		const bool down = pass & 1;
		const int n = down ? A_HIGH : A_WIDE, lines = down ? A_WIDE : A_HIGH, step = down ? A_WIDE : 1, next = down ? 1 : A_WIDE;

		for (int j = 0; j < lines; j++) {
			float *q = mask + j * next, sum = 0;

			for (int i = 0; i < n; i++) {
				line[i] = q[i * step];
			}
			for (int i = -SOFT; i <= SOFT; i++) {
				sum += line[MAX(0, i)];
			}
			for (int i = 0; i < n; i++) {
				q[i * step] = sum / (2 * SOFT + 1);
				sum += line[MIN(n - 1, i + SOFT + 1)] - line[MAX(0, i - SOFT)];
			}
		}
	}
}

static struct espresso_buffer
floats(float *data, size_t wide, size_t high)
{
	return (struct espresso_buffer){ .data = data, .width = wide, .height = high, .channels = 1, .batch = 1, .sequence = 1, .stride_width = 1,
		.stride_height = wide, .stride_channels = wide * high, .stride_batch = wide * high, .stride_sequence = wide * high, .storage = FLOATS };
}

/* FINE (WIDE by HIGH): MASK along the edges the picture ('BGRA', as large) has; the step it did not get past, 0 for none */
static int
refine(CVPixelBufferRef picture, float *mask, float *fine)
{
	void *context = espresso.create_context(ENGINE_METAL, -1), *plan = context != NULL ? espresso.create_plan(context, 0) : NULL;
	struct espresso_network network = { 0 };
	struct espresso_buffer in = floats(mask, A_WIDE, A_HIGH), out = floats(fine, WIDE, HIGH);
	int step = 0;

	/* (the picture's memory is read as the network runs) */
	CVPixelBufferLockBaseAddress(picture, kCVPixelBufferLock_ReadOnly);
	if (plan == NULL) {
		step = 1;
	} else if (espresso.plan_add_network(plan, "/System/Library/Frameworks/Vision.framework/learned-matting-1512x2016.espresso.net",
	    HALF_FLOATS, &network) != 0) {
		step = 2;
	} else if (espresso.network_declare_output(network, "alpha_refined", 1) != 0 || espresso.plan_build(plan) != 0) {
		step = 3;
	} else if (espresso.network_bind_input_cvpixelbuffer(network, "image", 0, picture, NULL, NULL) != 0 ||
	    espresso.network_bind_buffer(network, "alpha", &in, INPUT, CALLERS_MEMORY, FOR_THE_PROCESSOR) != 0 ||
	    espresso.network_bind_buffer(network, "alpha_refined", &out, OUTPUT, CALLERS_MEMORY, FOR_THE_PROCESSOR) != 0) {
		step = 4;
	} else if (espresso.plan_execute_sync(plan) != 0) {
		step = 5;
	}
	CVPixelBufferUnlockBaseAddress(picture, kCVPixelBufferLock_ReadOnly);
	if (plan != NULL) {
		espresso.plan_destroy(plan);
	}
	if (context != NULL) {
		espresso.context_destroy(context);
	}
	return step;
}

static double
milliseconds(void)
{
	return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e6;
}

CVPixelBufferRef
hakios_matte_make(CVPixelBufferRef photograph, CVPixelBufferRef near, int turn, CFArrayRef *faces)
{
	static const uint32_t orientation[4] = { 1, 6, 3, 8 };
	float *mask = malloc(A_WIDE * A_HIGH * sizeof(float)), *fine = malloc((size_t)WIDE * HIGH * sizeof(float));
	CVPixelBufferRef matte = NULL, picture = NULL;
	CFTypeRef transfer = NULL;

	*faces = NULL;
	@autoreleasepool {
		const double began = milliseconds();
		int step = -1;

		if (mask != NULL && fine != NULL && from_near(near, mask) && load() && (picture = picture_new(WIDE, HIGH, kCVPixelFormatType_32BGRA)) != NULL &&
		    transfer_create(NULL, &transfer) == 0 && transfer_image(transfer, photograph, picture) == 0) {
			const double small = milliseconds();
			id handler = [[[NSClassFromString(@"VNImageRequestHandler") alloc] initWithCVPixelBuffer:picture
			    orientation:orientation[turn & 3] options:@{}] autorelease];
			const char *unlifted = lift(handler, turn, mask);
			const double lifted = milliseconds();
			NSArray *seen = faces_of(handler);
			const double looked = milliseconds();

			if (seen.count > 0) {
				*faces = (CFArrayRef)[seen copy];
			}
			soften(mask);
			step = refine(picture, mask, fine);
			if (step == 0 && (matte = picture_new(WIDE, HIGH, kCVPixelFormatType_OneComponent8)) != NULL &&
			    CVPixelBufferLockBaseAddress(matte, 0) == kCVReturnSuccess) {
				uint8_t *to = CVPixelBufferGetBaseAddress(matte);
				const size_t row = CVPixelBufferGetBytesPerRow(matte);

				for (size_t y = 0; y < HIGH; y++) {
					for (size_t x = 0; x < WIDE; x++) {
						to[y * row + x] = (uint8_t)(fmaxf(0, fminf(1, fine[y * WIDE + x])) * 255 + 0.5f);
					}
				}
				CVPixelBufferUnlockBaseAddress(matte, 0);
			}
			hakios_camera_say("matte: made smaller in %.0f ms, lifted in %.0f (%s), %lu faces in %.0f, made fine in %.0f", small - began,
			    lifted - small, unlifted != NULL ? unlifted : "found", (unsigned long)seen.count, looked - lifted, milliseconds() - looked);
		}
		if (matte == NULL && step != -1) {
			hakios_camera_say("matte: the network did not run (step %d)", step);
		}
	}
	if (transfer != NULL) {
		transfer_invalidate(transfer);
		CFRelease(transfer);
	}
	CVPixelBufferRelease(picture);
	free(mask);
	free(fine);
	return matte;
}
