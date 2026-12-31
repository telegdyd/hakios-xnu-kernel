/*
 * How near each part of the camera's picture is, for Portrait. An iPhone's ISP finds it from two lenses that see the same
 * thing, or from the dots its front camera throws. Here it is told from what is seen: a person is near, what is behind them is
 * far. Vision's network for that (VNGeneratePersonSegmentationRequest, the fast one: the picture at 192x256) runs on the GPU
 * for some pictures a second, each with the mask of the last to go by, which keeps it steady; to every picture between them
 * the mask is moved along (camera_follow.c). For one picture after the other it had three quarters of the GPU's time, was
 * still a picture's age and more behind, and heated the phone until Portrait stuttered. AppleCVAPhoto then finds the edge
 * itself, hair by hair, by the picture's colours.
 *
 * Where it finds nobody, what else is in front is looked for now and then: an animal or a thing, by what Photos lifts a subject
 * out of a picture with (VNGenerateForegroundInstanceMaskRequest). That takes far longer, and people go first.
 *
 * The network is given a picture of our own, as small as it wants and upright: Vision and what it draws with hold on to each
 * picture they are handed, and the camera's, of 2.5 MB with a copy of 7 for the GPU, filled the memory in a minute.
 *
 * Vision is loaded once Portrait is opened: the camera's daemon has no use for it before.
 *
 * With one of Portrait's lights on, where skin is of the person is looked for as well (camera_skin.m), about once a second, and that
 * mask goes along with theirs. So does the shape of their face, for those that are painted on it (camera_face.m).
 */
#import <Foundation/Foundation.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "camera_depth.h"
#include "camera_face.h"
#include "camera_follow.h"
#include "camera_skin.h"

#define WIDE    256
#define HIGH    256
/*
 * How near things are is 1 over their distance in metres. AppleCVAPhoto takes no number from 8192 on for a depth (4 in
 * HAKIOS_DEPTH_UNIT: 25 cm), and all that is within 0.2 of what is focused on for sharp. The background is as if it were
 * ten times as far off as the person, whatever it is.
 */
#define NEAREST 8000
/*
 * From one look at a picture to the next, in ms: while what is seen moves, or nobody is seen, who may come; and while it
 * stands still. At once when it is no longer what it was (its light by so much another, of 255, where it was found).
 */
#define LOOK_MOVING     250
#define LOOK_STILL      500
/* for things, from the end of one look to the next: each takes a third of a second, and the viewfinder some pictures */
#define LOOK_THINGS     1500
#define LOOK_THINGS_STILL 6000
/* for skin, from the end of one look to the next, while they move and while they do not: each takes a tenth of a second of the GPU */
#define LOOK_SKIN       900
#define LOOK_SKIN_STILL 3000
/* and for a face, some 60 ms each; as seldom, too, for one that is not found: somebody may be seen from behind */
#define LOOK_FACE       400
#define LOOK_FACE_STILL 1000
#define FACE_MISSED     2       /* so many times in a row it is not found before it counts as gone */
#define ASKED           1000    /* either is looked for as long as it was asked for this many ms ago at most */
#define ELSEWHERE       4       /* what is so many dots (of 96 or 128) from where it was is no longer still; the noise of the dark is 2 */
#define UNLIKE          16
/* Dots of a picture along and down each of a small one's, whose mean it is */
#define DOTS            2
#define THINGS_TIMES    2       /* things and faces are looked for in a picture so many times as large as people are */

@interface NSObject (hakios_vision)
- (id)initWithCVPixelBuffer:(CVPixelBufferRef)picture orientation:(uint32_t)orientation options:(NSDictionary *)options;
- (BOOL)performRequests:(NSArray *)requests error:(NSError **)error;
- (void)setQualityLevel:(NSUInteger)level;
- (void)setOutputPixelFormat:(OSType)format;
- (NSArray *)results;
- (CVPixelBufferRef)pixelBuffer;
- (CVPixelBufferRef)instanceMask;
@end

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
/* (under the lock) the network's last mask, the picture it is of, and that of the picture it looks at now */
static uint8_t key[HIGH][WIDE];
static uint32_t key_wide, key_high;
static int key_turn;
static bool key_new, key_somebody;
static bool key_thing;                  /* it is no person's, but of what else is in front */
static bool key_old;                    /* what it has is not where it was, or not as it was */
static bool key_unsure;                 /* it is somebody new's, and things have not been looked for since */
static struct follow_picture key_picture, looked_at;
static uint64_t looked;                 /* when it was given that one */
/* (under the lock) the mask as it is in the newest picture, as it stands upright, and by how much the picture was turned for it */
static uint8_t mask[HIGH][WIDE];
static uint32_t mask_wide, mask_high;
static int mask_turn;
static bool somebody, at_work;
static float subject[4];                /* the focus's window on them, in the mask */
/* (under the lock) where skin is of the person `key' has, in the same picture; and in the newest one; and when it was last asked for */
static uint8_t skin_key[HIGH][WIDE], skin[HIGH][WIDE];
static bool skin_known;
static uint64_t skin_asked;
/*
 * (under the lock) their face, by how much it has moved from the picture it was found in to `key''s, and to the newest one. Only the
 * thread that looks puts another in its place.
 */
static hakios_face face;
static float face_key[2], face_now[2];
static bool face_known, moving;
static uint64_t face_asked;
static unsigned session;                /* one more each time Portrait is over: what was asked for before counts no more */
static unsigned number;                 /* the mask's: one more with each, and when it counts no more */

/* How much of the mask up to each line and column (one more of each than it has), for how much any window of it has */
static uint32_t up_to[HIGH + 1][WIDE + 1];

/* How much of a window is on them, 0 to 1: HALF as wide, of the mask, to each side of X, Y. What of it is outside is not. Under the lock. */
static float
on_them(float x, float y, float half)
{
	const int wide = (int)mask_wide, high = (int)mask_high;
	const int along = MAX(1, (int)lrintf(half * wide)), down = MAX(1, (int)lrintf(half * high)), cx = (int)(x * wide), cy = (int)(y * high);
	const int x0 = MIN(wide, MAX(0, cx - along)), x1 = MIN(wide, MAX(0, cx + along)), y0 = MIN(high, MAX(0, cy - down)), y1 = MIN(high, MAX(0, cy + down));

	return (up_to[y1][x1] - up_to[y0][x1] - up_to[y1][x0] + up_to[y0][x0]) / (255.0f * 4 * along * down);
}

/*
 * Where they are focused on: the middle of their head and shoulders, the upper third of the mask's weight, SUM / 3; of a thing,
 * of all of it. Two people have it between them, a ring in its hole, and with the focus on what is behind them nothing would be
 * out of focus: a window that is not on them goes to the nearest place that is. Under the lock.
 */
static void
find_subject(uint64_t sum, bool afresh)
{
	/* of what it was found for: their middle, how much of the window was on them, and half its width */
	static float middle[2], had, had_half;
	uint64_t above = 0, along = 0, down = 0;
	uint32_t lines = 0;

	sum = key_thing ? sum : sum / 3;
	for (uint32_t y = 0; y < mask_high; y++) {
		uint32_t line = 0;

		lines = above < sum ? y + 1 : lines;
		for (uint32_t x = 0; x < mask_wide; x++) {
			line += mask[y][x];
			up_to[y + 1][x + 1] = up_to[y][x + 1] + line;
			if (lines > y) {
				above += mask[y][x];
				along += (uint64_t)mask[y][x] * x;
				down += (uint64_t)mask[y][x] * y;
			}
		}
	}
	const float x = (along / (float)above + 0.5f) / mask_wide, y = (down / (float)above + 0.5f) / mask_high;
	/* (half as wide as that part would be if it were a square) */
	float half = fminf(0.12f, fmaxf(0.04f, sqrtf(above / 255.0f / (mask_wide * mask_high)) / 4));
	const float was[2] = { (subject[0] + subject[2]) / 2, (subject[1] + subject[3]) / 2 };

	if (!afresh && fabsf(x - middle[0]) <= half / 2 && fabsf(y - middle[1]) <= half / 2 && on_them(was[0], was[1], had_half) >= had * 0.85f) {
		return;
	}
	const float enough = 0.85f;     /* (a head is no square: what is beside it does no harm) */
	float at[2] = { x, y };

	had = on_them(x, y, half);
	/* (they may be narrower than the window: then one half as wide) */
	for (int narrower = 0; narrower < 2 && had < enough; narrower++) {
		float best = -10;

		half = narrower ? half / 2 : half;
		for (uint32_t cy = 0; cy < lines; cy += 2) {
			for (uint32_t cx = 0; cx < mask_wide; cx += 2) {
				const float u = (cx + 0.5f) / mask_wide, v = (cy + 0.5f) / mask_high;
				/* (of two as good the one it was on: it does not go from one to the other as they move) */
				const float good = 2 * on_them(u, v, half) - hypotf(u - x, v - y) -
				    (afresh ? 0 : 0.3f * hypotf(u - was[0], v - was[1]));

				if (good > best) {
					best = good;
					at[0] = u;
					at[1] = v;
				}
			}
		}
		had = on_them(at[0], at[1], half);
	}
	had_half = half;
	middle[0] = x;
	middle[1] = y;
	subject[0] = fmaxf(0, at[0] - half);
	subject[1] = fmaxf(0, at[1] - half);
	subject[2] = fminf(1, at[0] + half);
	subject[3] = fminf(1, at[1] + half);
}

/* How much of the mask OF is where THING has the thing `which', or with 0 any; and into *all how much that thing has */
static uint64_t
lies_on(uint8_t of[HIGH][WIDE], uint8_t thing[HIGH][WIDE], uint8_t which, uint64_t *all)
{
	uint64_t on = 0;

	*all = 0;
	for (uint32_t y = 0; y < HIGH; y++) {
		for (uint32_t x = 0; x < WIDE; x++) {
			if (which != 0 ? thing[y][x] == which : thing[y][x] != 0) {
				on += of[y][x];
				*all += 255;
			}
		}
	}
	return on;
}

/*
 * The network for people takes a fold of cloth or a dark thing for somebody now and then. Are they, SUM in all in the mask
 * PERSON, by THINGS, a number for each thing in front? The lifting finds people as well as things: somebody is on what it has
 * found, if it has found anything, and not a piece of it, less than half as large.
 */
static bool
is_somebody(uint8_t person[HIGH][WIDE], uint64_t sum, uint8_t things[HIGH][WIDE])
{
	uint64_t on[256] = { 0 }, all;
	uint8_t most = 1;

	if (lies_on(person, things, 0, &all) < sum / 2) {
		return all == 0;
	}
	for (uint32_t y = 0; y < HIGH; y++) {
		for (uint32_t x = 0; x < WIDE; x++) {
			on[things[y][x]] += person[y][x];
		}
	}
	for (unsigned i = 2; i < 256; i++) {
		most = on[i] > on[most] ? (uint8_t)i : most;
	}
	return !(lies_on(person, things, most, &all) > sum * 4 / 5 && sum < all / 2);
}

enum { NOBODY, SOMEBODY_NEW, SOMEBODY };
static uint8_t person[HIGH][WIDE], no_person[HIGH][WIDE];       /* the last somebody new, and the last who was none */
static uint64_t person_sum;

/* The face's way from `key''s picture to the other one MOVED is of */
static void
way_of_face(const struct follow_moved *moved, float way[2])
{
	float at[2];

	hakios_face_middle(face, at);
	at[0] += face_key[0];
	at[1] += face_key[1];
	follow_way(moved, at, way);
}

/*
 * MADE, the mask of the picture looked at, and who it has. It is the one to go by from now on, but for this: where a thing is in
 * front, it stays until it is looked for again, and somebody new is taken for one only then. `thing': MADE is one of things, a
 * number for each, 0 for what is behind them; NULL: there are none.
 */
static int
seen(CVPixelBufferRef made, int turn, unsigned asked, bool thing)
{
	static uint8_t is[HIGH][WIDE], things[HIGH][WIDE], skin_there[HIGH][WIDE];
	uint32_t wide = turn % 2 == 0 ? 256 : 192, high = turn % 2 == 0 ? 192 : 256;
	uint64_t sum = 0, all;

	memset(is, 0, sizeof(is));
	memset(things, 0, sizeof(things));
	if (made != NULL) {
		if (CVPixelBufferGetPixelFormatType(made) != kCVPixelFormatType_OneComponent8 ||
		    CVPixelBufferLockBaseAddress(made, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) {
			return SOMEBODY;
		}
		const uint8_t *from = CVPixelBufferGetBaseAddress(made);
		const size_t stride = CVPixelBufferGetBytesPerRow(made), w = CVPixelBufferGetWidth(made), h = CVPixelBufferGetHeight(made);

		if (!thing) {
			wide = (uint32_t)MIN(w, WIDE);
			high = (uint32_t)MIN(h, HIGH);
		}
		for (uint32_t y = 0; y < high; y++) {
			if (!thing) {
				memcpy(is[y], from + y * stride, wide);
			}
			for (uint32_t x = 0; x < wide; x++) {
				if (thing) {
					uint32_t of = 0;

					for (uint32_t k = 0; k < DOTS * DOTS; k++) {
						const uint8_t one = from[(size_t)((y + (k / DOTS + 0.5f) / DOTS) / high * h) * stride +
						    (size_t)((x + (k % DOTS + 0.5f) / DOTS) / wide * w)];

						of += one != 0;
						things[y][x] = one != 0 ? one : things[y][x];
					}
					is[y][x] = (uint8_t)(of * 255 / (DOTS * DOTS));
				}
				sum += is[y][x];
			}
		}
		CVPixelBufferUnlockBaseAddress(made, kCVPixelBufferLock_ReadOnly);
	}
	/* (a hundredth of the picture at least: less is a hand at the edge, or nothing) */
	bool there = sum > (uint64_t)wide * high * 255 / 100;
	int who = there ? SOMEBODY : NOBODY;

	/* (what is read here is written on this thread alone, but for whether either is known, which another may take back) */
	pthread_mutex_lock(&lock);
	const bool same = key_turn == turn && key_wide == wide && key_high == high;
	const bool skin_goes_along = skin_known && same, face_goes_along = face_known && same;
	pthread_mutex_unlock(&lock);
	float face_way[2] = { 0, 0 };
	if (skin_goes_along || face_goes_along) {
		static struct follow_moved since;

		follow_find(&since, &key_picture, &looked_at, skin_goes_along ? skin_key[0] : key[0], WIDE, wide, high);
		if (face_goes_along) {
			way_of_face(&since, face_way);
		}
		if (!skin_goes_along) {
			/* (nothing else to move) */
		} else if (since.most > 0) {
			follow_move(&since, skin_key[0], skin_there[0], WIDE, wide, high);
		} else {
			memcpy(skin_there, skin_key, sizeof(skin_there));
		}
	}
	pthread_mutex_lock(&lock);
	bool take = asked == session, of_thing = thing;

	if (take && !thing) {
		take = !key_thing;
		if (there && (key_thing || !key_somebody || key_unsure)) {
			who = SOMEBODY_NEW;
			memcpy(person, is, sizeof(person));
			person_sum = sum;
			if (key_thing && !key_old && lies_on(is, no_person, 0, &all) > sum * 2 / 3) {
				who = NOBODY;
			}
		}
	} else if (take && person_sum > 0) {
		if (is_somebody(person, person_sum, things)) {
			/* (theirs is the mask of the same picture) */
			memcpy(is, person, sizeof(is));
			there = true;
			of_thing = false;
		} else {
			memcpy(no_person, person, sizeof(no_person));
		}
	}
	person_sum = thing || who != SOMEBODY_NEW ? 0 : person_sum;
	if (take) {
		skin_known = skin_goes_along && skin_known && there && !of_thing;
		if (skin_known) {
			memcpy(skin_key, skin_there, sizeof(skin_key));
		}
		face_known = face_goes_along && face_known && there && !of_thing;
		face_key[0] += face_way[0];
		face_key[1] += face_way[1];
		memcpy(key, is, sizeof(key));
		key_wide = wide;
		key_high = high;
		key_turn = turn;
		key_picture = looked_at;
		key_new = true;
		key_somebody = there;
		key_thing = there && of_thing;
		key_old = false;
		key_unsure = !thing && who == SOMEBODY_NEW;
	}
	pthread_mutex_unlock(&lock);
	return who;
}

/* The last mask, to where who it has is in the picture NOW; how long after one look the next is due, in ms. Under the lock. */
static uint32_t
follow(const struct follow_picture *now, int turn)
{
	static struct follow_moved moved;
	const bool before = somebody;
	const float moved_before = moved.most;

	if (key_wide == 0) {
		return 0;
	}
	if (!key_somebody || key_turn != turn) {
		/* (turned: the last one stays, as it was turned, until there is one of the picture as it is now) */
		if (key_new) {
			number += somebody != key_somebody;
			somebody = key_somebody;
			key_new = false;
		}
		return key_turn != turn ? 0 : LOOK_MOVING;
	}
	follow_find(&moved, &key_picture, now, key[0], WIDE, key_wide, key_high);
	if (key_new || moved.most > 0 || moved_before > 0) {
		uint64_t sum = 0;

		if (moved.most > 0) {
			follow_move(&moved, key[0], mask[0], WIDE, key_wide, key_high);
		} else {
			memcpy(mask, key, sizeof(mask));
		}
		if (skin_known && moved.most > 0) {
			follow_move(&moved, skin_key[0], skin[0], WIDE, key_wide, key_high);
		} else if (skin_known) {
			memcpy(skin, skin_key, sizeof(skin));
		}
		if (face_known) {
			way_of_face(&moved, face_now);
			face_now[0] += face_key[0];
			face_now[1] += face_key[1];
		}
		mask_wide = key_wide;
		mask_high = key_high;
		mask_turn = key_turn;
		for (uint32_t y = 0; y < mask_high; y++) {
			for (uint32_t x = 0; x < mask_wide; x++) {
				sum += mask[y][x];
			}
		}
		/* (moved all but out of the picture, it is still somebody until the network says otherwise) */
		somebody = sum > 0;
		if (somebody) {
			find_subject(sum, !before);
		}
		number++;
		key_new = false;
	}
	key_old = key_old || moved.unlike > UNLIKE || moved.most > ELSEWHERE;
	moving = moved.unlike > UNLIKE || moved.most > 0;
	/* (a thing is not looked for at once: it takes too long for that) */
	return moved.unlike > UNLIKE && !key_thing ? 0 : moved.unlike > UNLIKE || moved.most > 0 ? LOOK_MOVING : LOOK_STILL;
}

/* PICTURE ('420f') turned to stand upright, `times' as large as the network's: 192 along and 256 down, or the other way */
static CVPixelBufferRef
small_upright(CVPixelBufferRef picture, int turn, uint32_t times)
{
	static CVPixelBufferRef sizes[2][2];            /* upright, lying */
	CVPixelBufferRef *made = sizes[times > 1];
	const bool along = turn % 2 == 0;
	const uint32_t wide = (along ? 256 : 192) * times, high = (along ? 192 : 256) * times;
	const float w = CVPixelBufferGetWidth(picture), h = CVPixelBufferGetHeight(picture);

	if (CVPixelBufferGetPixelFormatType(picture) != kCVPixelFormatType_420YpCbCr8BiPlanarFullRange) {
		return NULL;
	}
	if (made[along] == NULL) {
		(void)CVPixelBufferCreate(NULL, wide, high, kCVPixelFormatType_32BGRA,
		    (CFDictionaryRef) @{ (id)kCVPixelBufferIOSurfacePropertiesKey : @{} }, &made[along]);
	}
	if (made[along] == NULL || CVPixelBufferLockBaseAddress(picture, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) {
		return NULL;
	}
	CVPixelBufferLockBaseAddress(made[along], 0);
	const uint8_t *luma = CVPixelBufferGetBaseAddressOfPlane(picture, 0), *chroma = CVPixelBufferGetBaseAddressOfPlane(picture, 1);
	const size_t luma_row = CVPixelBufferGetBytesPerRowOfPlane(picture, 0), chroma_row = CVPixelBufferGetBytesPerRowOfPlane(picture, 1);
	uint8_t *to = CVPixelBufferGetBaseAddress(made[along]);
	const size_t row = CVPixelBufferGetBytesPerRow(made[along]);

	for (uint32_t y = 0; y < high; y++) {
		for (uint32_t x = 0; x < wide; x++) {
			int32_t yy = 0, cb = 0, cr = 0;

			for (int k = 0; k < DOTS * DOTS; k++) {
				const float u = (x + (k % DOTS + 0.5f) / DOTS) / wide, v = (y + (k / DOTS + 0.5f) / DOTS) / high;
				/* (as hakios_depth_subject() turns a place back) */
				const float px = turn == 0 ? u : turn == 1 ? v : turn == 2 ? 1 - u : 1 - v;
				const float py = turn == 0 ? v : turn == 1 ? 1 - u : turn == 2 ? 1 - v : u;
				const uint32_t ix = (uint32_t)(px * (w - 1)), iy = (uint32_t)(py * (h - 1));
				const uint8_t *c = chroma + iy / 2 * chroma_row + ix / 2 * 2;

				yy += luma[iy * luma_row + ix];
				cb += c[0];
				cr += c[1];
			}
			/* (BT.601, full range; in 1/1024 of a DOTS * DOTS-th) */
			cb -= 128 * DOTS * DOTS;
			cr -= 128 * DOTS * DOTS;
			const int32_t of = 1024 * DOTS * DOTS;
			const int32_t blue = (1024 * yy + 1815 * cb) / of, green = (1024 * yy - 352 * cb - 731 * cr) / of,
			    red = (1024 * yy + 1436 * cr) / of;
			uint8_t *dot = to + y * row + 4 * x;

			dot[0] = (uint8_t)(blue < 0 ? 0 : blue > 255 ? 255 : blue);
			dot[1] = (uint8_t)(green < 0 ? 0 : green > 255 ? 255 : green);
			dot[2] = (uint8_t)(red < 0 ? 0 : red > 255 ? 255 : red);
			dot[3] = 255;
		}
	}
	CVPixelBufferUnlockBaseAddress(made[along], 0);
	CVPixelBufferUnlockBaseAddress(picture, kCVPixelBufferLock_ReadOnly);
	return made[along];
}

/* Is there a thing in front in PICTURE? `person_new': somebody has been seen in it who was not there before; is it they? */
static void
look_for_things(Class handler, CVPixelBufferRef picture, int turn, unsigned asked, bool person_new)
{
	static uint64_t last;
	static unsigned last_session, count;
	const uint64_t from = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);

	pthread_mutex_lock(&lock);
	const uint64_t wait = key_thing && !key_old && !person_new ? LOOK_THINGS_STILL : LOOK_THINGS;
	pthread_mutex_unlock(&lock);
	if (last_session == asked && from - last < wait * NSEC_PER_MSEC) {
		return;
	}
	last_session = asked;
	CVPixelBufferRef upright = small_upright(picture, turn, THINGS_TIMES);
	id request = [[NSClassFromString(@"VNGenerateForegroundInstanceMaskRequest") new] autorelease];
	id one = upright != NULL ? [[[handler alloc] initWithCVPixelBuffer:upright orientation:1 options:@{}] autorelease] : nil;
	NSError *error = nil;

	if (request != nil && one != nil && [one performRequests:@[ request ] error:&error]) {
		id result = [[request results] firstObject];
		const bool there = seen(result != nil ? [result instanceMask] : NULL, turn, asked, true) != NOBODY;

		last = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
		if (count++ % 20 == 0) {
			hakios_camera_say("depth: things were looked for, in %.0f ms: %s", (last - from) / 1e6, there ? "there is one" : "none");
		}
	} else {
		last = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
		if (count++ % 20 == 0) {
			hakios_camera_say("depth: things cannot be looked for: %s", error != nil ? error.description.UTF8String : "Vision has no lifting");
		}
	}
}

/* Where skin is in UPRIGHT, the picture that has just been looked at for people, if it is time for that */
static void
look_for_skin(CVPixelBufferRef upright, int turn, unsigned asked)
{
	static uint8_t is[HIGH][WIDE];
	static uint64_t last;
	const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
	const uint32_t wide = (uint32_t)CVPixelBufferGetWidth(upright), high = (uint32_t)CVPixelBufferGetHeight(upright);

	pthread_mutex_lock(&lock);
	const bool due = asked == session && key_somebody && !key_thing && key_turn == turn && key_wide == wide && key_high == high &&
	    now - skin_asked < ASKED * NSEC_PER_MSEC &&
	    (!skin_known || now - last >= (moving ? LOOK_SKIN : LOOK_SKIN_STILL) * NSEC_PER_MSEC);
	pthread_mutex_unlock(&lock);
	if (!due || !hakios_skin_look(upright, is[0], WIDE)) {
		return;
	}
	last = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
	pthread_mutex_lock(&lock);
	/* (nobody else has made a new `key' meanwhile: it is still of this picture) */
	if (asked == session) {
		memcpy(skin_key, is, sizeof(skin_key));
		skin_known = key_new = true;
	}
	pthread_mutex_unlock(&lock);
}

/* And their face in PICTURE, the same one */
static void
look_for_face(CVPixelBufferRef picture, int turn, unsigned asked)
{
	static uint64_t last;
	static unsigned missed;
	const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);

	pthread_mutex_lock(&lock);
	const uint64_t wait = (moving && face_known) || missed < FACE_MISSED ? LOOK_FACE : LOOK_FACE_STILL;
	const bool due = asked == session && key_somebody && !key_thing && key_turn == turn && now - face_asked < ASKED * NSEC_PER_MSEC &&
	    now - last >= (face_known && !moving ? LOOK_FACE_STILL : wait) * NSEC_PER_MSEC;
	const bool before = face_known;
	pthread_mutex_unlock(&lock);
	CVPixelBufferRef upright = due ? small_upright(picture, turn, THINGS_TIMES) : NULL;

	if (upright == NULL) {
		return;
	}
	hakios_face found = hakios_face_look(upright, before ? face : NULL, face_key[0], face_key[1]), old = found;

	last = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
	missed = found != NULL ? 0 : missed + 1;
	pthread_mutex_lock(&lock);
	if (asked == session && found != NULL) {
		/* (what is the newest picture has moved since this one as it had from `key', which is of the same) */
		for (int k = 0; k < 2; k++) {
			face_now[k] = face_known ? face_now[k] - face_key[k] : 0;
			face_key[k] = 0;
		}
		old = face;
		face = found;
		face_known = key_new = true;
	} else if (missed >= FACE_MISSED) {
		face_known = false;
	}
	pthread_mutex_unlock(&lock);
	hakios_face_free(old);
}

static void
look(CVPixelBufferRef picture, int turn, unsigned asked)
{
	static Class handler;

	@autoreleasepool {
		if (handler == Nil) {
			dlopen("/System/Library/Frameworks/Vision.framework/Vision", RTLD_LAZY);
			handler = NSClassFromString(@"VNImageRequestHandler");
		}
		/*
		 * A new one for each look: one that is used again goes by its last mask, which was a quarter of a second ago and not
		 * a picture. With somebody else there since, or the camera turned to them, it saw half of them for as long as they
		 * stood still. A new one takes no longer.
		 */
		id request = [[NSClassFromString(@"VNGeneratePersonSegmentationRequest") new] autorelease];

		[request setQualityLevel:2];
		[request setOutputPixelFormat:kCVPixelFormatType_OneComponent8];
		const uint64_t from = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
		CVPixelBufferRef upright = small_upright(picture, turn, 1);
		id one = upright != NULL ? [[handler alloc] initWithCVPixelBuffer:upright orientation:1 options:@{}] : nil;
		NSError *error = nil;
		const bool done = request != nil && one != nil && [one performRequests:@[ request ] error:&error];

		const int who = done ? seen([[[request results] firstObject] pixelBuffer], turn, asked, false) : SOMEBODY;
		static unsigned count, failed;
		static uint64_t took;
		count++;
		failed += !done;
		took += clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - from;
		if (!done && failed == 1) {
			hakios_camera_say("depth: Vision finds nobody: %s", error != nil ? error.description.UTF8String : "it is not there");
		}
		if (count == 100) {
			hakios_camera_say("depth: 100 pictures looked at, %.1f ms each, %u failed; %s", took / 1e8, failed, somebody ? "somebody is there" :
			    "nobody is there");
			count = failed = 0;
			took = 0;
		}
		[one release];
		if (who != SOMEBODY) {
			look_for_things(handler, picture, turn, asked, who == SOMEBODY_NEW);
		}
		if (done && who != NOBODY) {
			look_for_skin(upright, turn, asked);
			look_for_face(picture, turn, asked);
		}
	}
}

/* What looks, one thing after the other */
static dispatch_queue_t
looks(void)
{
	static dispatch_queue_t queue;
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		queue = dispatch_queue_create("com.hakios.camera.depth", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL,
		    QOS_CLASS_USER_INITIATED, 0));
	});
	return queue;
}

void
hakios_depth_see(CVPixelBufferRef picture, int turn)
{
	if (CVPixelBufferGetPixelFormatType(picture) != kCVPixelFormatType_420YpCbCr8BiPlanarFullRange ||
	    CVPixelBufferLockBaseAddress(picture, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) {
		return;
	}
	const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
	static struct follow_picture small;

	pthread_mutex_lock(&lock);
	follow_see(&small, CVPixelBufferGetBaseAddressOfPlane(picture, 0), CVPixelBufferGetBytesPerRowOfPlane(picture, 0),
	    (uint32_t)CVPixelBufferGetWidth(picture), (uint32_t)CVPixelBufferGetHeight(picture), turn);
	const uint32_t after = follow(&small, turn);
	const unsigned asked = session;
	const bool look_now = !at_work && now - looked >= after * NSEC_PER_MSEC;
	if (look_now) {
		at_work = true;
		looked = now;
		looked_at = small;
	}
	pthread_mutex_unlock(&lock);
	CVPixelBufferUnlockBaseAddress(picture, kCVPixelBufferLock_ReadOnly);
	if (!look_now) {
		return;
	}
	CVPixelBufferRetain(picture);
	dispatch_async(looks(), ^{
		look(picture, turn, asked);
		CVPixelBufferRelease(picture);
		pthread_mutex_lock(&lock);
		at_work = false;
		pthread_mutex_unlock(&lock);
	});
}

/* Where a picture's first dot is in the mask, and what the way to its right edge and down to its last line add (lock held) */
struct lies {
	bool there;
	float x0, y0, right_x, right_y, down_x, down_y;
};

static struct lies
mask_lies(void)
{
	const bool there = somebody && mask_wide > 1 && mask_high > 1;
	const float w = there ? mask_wide - 1.001f : 0, h = there ? mask_high - 1.001f : 0;

	return (struct lies) {
		.there = there,
		.x0 = mask_turn == 1 || mask_turn == 2 ? w : 0, .y0 = mask_turn == 2 || mask_turn == 3 ? h : 0,
		.right_x = mask_turn == 0 ? w : mask_turn == 2 ? -w : 0, .right_y = mask_turn == 1 ? h : mask_turn == 3 ? -h : 0,
		.down_x = mask_turn == 1 ? -w : mask_turn == 3 ? w : 0, .down_y = mask_turn == 0 ? h : mask_turn == 2 ? -h : 0,
	};
}

/* OF, which lies as the mask does, along line Y of a picture of WIDTH by HEIGHT, 0 to 255 (lock held) */
static void
mask_line(uint8_t of[HIGH][WIDE], const struct lies *l, size_t y, size_t width, size_t height, float line[])
{
	const float v = (y + 0.5f) / height;

	for (size_t x = 0; x < width; x++) {
		const float u = (x + 0.5f) / width, mx = l->x0 + l->right_x * u + l->down_x * v, my = l->y0 + l->right_y * u + l->down_y * v;
		const uint32_t ix = (uint32_t)mx, iy = (uint32_t)my;
		const float fx = mx - ix, fy = my - iy;

		line[x] = (of[iy][ix] * (1 - fx) + of[iy][ix + 1] * fx) * (1 - fy) + (of[iy + 1][ix] * (1 - fx) + of[iy + 1][ix + 1] * fx) * fy;
	}
}

bool
hakios_depth_fill(CVPixelBufferRef map, float distance)
{
	const float near = fminf(NEAREST, 1 / fmaxf(0.1f, distance) / (float)HAKIOS_DEPTH_UNIT), far = near / 10;
	const size_t width = CVPixelBufferGetWidth(map), height = CVPixelBufferGetHeight(map);
	float is[width];

	if (CVPixelBufferLockBaseAddress(map, 0) != kCVReturnSuccess) {
		return false;
	}
	uint8_t *to = CVPixelBufferGetBaseAddress(map);
	const size_t stride = CVPixelBufferGetBytesPerRow(map);

	pthread_mutex_lock(&lock);
	const struct lies l = mask_lies();

	memset(is, 0, sizeof(is));
	for (size_t y = 0; y < height; y++) {
		uint16_t *line = (uint16_t *)(void *)(to + y * stride);

		if (l.there) {
			mask_line(mask, &l, y, width, height, is);
		}
		for (size_t x = 0; x < width; x++) {
			line[x] = (uint16_t)(far + (near - far) * is[x] / 255);
		}
	}
	pthread_mutex_unlock(&lock);
	CVPixelBufferUnlockBaseAddress(map, 0);
	return l.there;
}

/* OF, which lies as the mask does, into TO, if it is `there' (lock held, and let go of) */
static bool
fill_mask(uint8_t of[HIGH][WIDE], bool there, CVPixelBufferRef to)
{
	const size_t width = CVPixelBufferGetWidth(to), height = CVPixelBufferGetHeight(to), stride = CVPixelBufferGetBytesPerRow(to);
	float is[width];

	const struct lies l = mask_lies();

	if (!there || !l.there || CVPixelBufferLockBaseAddress(to, 0) != kCVReturnSuccess) {
		pthread_mutex_unlock(&lock);
		return false;
	}
	uint8_t *at = CVPixelBufferGetBaseAddress(to);

	for (size_t y = 0; y < height; y++) {
		mask_line(of, &l, y, width, height, is);
		for (size_t x = 0; x < width; x++) {
			at[y * stride + x] = (uint8_t)(is[x] + 0.5f);
		}
	}
	pthread_mutex_unlock(&lock);
	CVPixelBufferUnlockBaseAddress(to, 0);
	return true;
}

bool
hakios_depth_mask(CVPixelBufferRef to)
{
	pthread_mutex_lock(&lock);
	return fill_mask(mask, true, to);
}

bool
hakios_depth_skin(CVPixelBufferRef to)
{
	pthread_mutex_lock(&lock);
	return fill_mask(skin, skin_known && !key_thing, to);
}

void
hakios_depth_ask_skin(void)
{
	pthread_mutex_lock(&lock);
	skin_asked = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
	pthread_mutex_unlock(&lock);
}

CFDictionaryRef
hakios_depth_face(size_t wide, size_t high)
{
	CFDictionaryRef made = NULL;

	pthread_mutex_lock(&lock);
	if (face_known && somebody && !key_thing && key_turn == mask_turn) {
		made = hakios_face_tracked(face, mask_turn, wide, high, face_now[0], face_now[1]);
	}
	pthread_mutex_unlock(&lock);
	return made;
}

void
hakios_depth_ask_face(void)
{
	pthread_mutex_lock(&lock);
	face_asked = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
	pthread_mutex_unlock(&lock);
}

unsigned
hakios_depth_number(void)
{
	pthread_mutex_lock(&lock);
	const unsigned now = number;
	pthread_mutex_unlock(&lock);
	return now;
}

bool
hakios_depth_subject(float where[4])
{
	pthread_mutex_lock(&lock);
	const bool there = somebody;
	const float *s = subject;
	/* (from the picture as it stands upright to the one it was turned from) */
	const float turned[4][4] = { { s[0], s[1], s[2], s[3] }, { s[1], 1 - s[2], s[3], 1 - s[0] }, { 1 - s[2], 1 - s[3], 1 - s[0], 1 - s[1] },
				     { 1 - s[3], s[0], 1 - s[1], s[2] } };
	memcpy(where, turned[mask_turn & 3], sizeof(turned[0]));
	pthread_mutex_unlock(&lock);
	return there;
}

/*
 * How much of window U of the mask is them, or with `them' false what is behind them, 0 to 1; and where of the mask that part
 * has its middle. Under the lock.
 */
static float
part_of(const float u[4], bool them, float middle[2])
{
	const int x0 = MAX(0, (int)(u[0] * mask_wide)), x1 = MIN((int)mask_wide, (int)ceilf(u[2] * mask_wide));
	const int y0 = MAX(0, (int)(u[1] * mask_high)), y1 = MIN((int)mask_high, (int)ceilf(u[3] * mask_high));
	uint64_t all = 0, along = 0, down = 0;

	for (int y = y0; y < y1; y++) {
		for (int x = x0; x < x1; x++) {
			const uint32_t of = them ? mask[y][x] : 255 - mask[y][x];

			all += of;
			along += (uint64_t)of * x;
			down += (uint64_t)of * y;
		}
	}
	if (all == 0) {
		return 0;
	}
	middle[0] = (along / (float)all + 0.5f) / mask_wide;
	middle[1] = (down / (float)all + 0.5f) / mask_high;
	return all / (255.0f * (x1 - x0) * (y1 - y0));
}

void
hakios_depth_narrow(float window[4])
{
	/* (the picture's upper left to its lower right, in the mask as it stands upright) */
	const float *w = window;

	pthread_mutex_lock(&lock);
	const float upright[4][4] = { { w[0], w[1], w[2], w[3] }, { 1 - w[3], w[0], 1 - w[1], w[2] }, { 1 - w[2], 1 - w[3], 1 - w[0], 1 - w[1] },
				      { w[1], 1 - w[2], w[3], 1 - w[0] } };
	const float *u = upright[mask_turn & 3];
	/* what was tapped is what the window has in its middle */
	float at[2] = { (u[0] + u[2]) / 2, (u[1] + u[3]) / 2 }, middle[2] = { at[0], at[1] };
	const bool them = somebody && mask[MAX(0, MIN((int)mask_high - 1, (int)(at[1] * mask_high)))]
					  [MAX(0, MIN((int)mask_wide - 1, (int)(at[0] * mask_wide)))] >= 128;

	if (somebody && part_of(u, them, middle) < 0.98f) {
		/* a third of the window there; and where their outline goes through that too, half of the third, on the side tapped */
		float wide = (u[2] - u[0]) / 6, high = (u[3] - u[1]) / 6;
		const float third[4] = { at[0] - wide, at[1] - high, at[0] + wide, at[1] + high };

		if (part_of(third, them, middle) < 0.98f) {
			memcpy(at, middle, sizeof(at));
			wide /= 2;
			high /= 2;
		}
		const float s[4] = { fmaxf(0, at[0] - wide), fmaxf(0, at[1] - high), fminf(1, at[0] + wide), fminf(1, at[1] + high) };
		const float turned[4][4] = { { s[0], s[1], s[2], s[3] }, { s[1], 1 - s[2], s[3], 1 - s[0] },
					     { 1 - s[2], 1 - s[3], 1 - s[0], 1 - s[1] }, { 1 - s[3], s[0], 1 - s[1], s[2] } };

		memcpy(window, turned[mask_turn & 3], sizeof(turned[0]));
	}
	pthread_mutex_unlock(&lock);
}

void
hakios_depth_over(void)
{
	pthread_mutex_lock(&lock);
	session++;
	number++;
	somebody = key_somebody = key_thing = key_unsure = key_new = skin_known = face_known = false;
	key_wide = 0;
	pthread_mutex_unlock(&lock);
	dispatch_async(looks(), ^{
		hakios_skin_over();
	});
}
