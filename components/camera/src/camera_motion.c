/*
 * The phone's motion with each frame, as an iPhone's ISP gives it ("ISPMotionData" in a frame's metadata): what the capture
 * graph steadies a movie by (BWVISNode) and has in the stills of Time-lapse.
 *
 * It is the phone's attitude, sampled: quaternions that turn the phone's axes (x to the right of the screen, y up it, z out of
 * it) into those of a room at rest, whichever it is, for only the turn from one to another counts. The graph knows how each
 * camera sits in the phone, the front one too: measured with made-up turns about each axis while the phone lay still. Here they
 * are the gyroscope's 200 samples a second (kern.hakios.motion_ring, at the times they were taken), added up. No drift is
 * taken out: over the second or so that the graph looks at there is none to speak of.
 *
 * The data are { int32 version 0, int32 count } and for each sample { uint64 host time, 4 bytes, int32 w, x, y, z in 2^-30,
 * int32 gravity x, y, z in 2^-16 }, at most 110.
 */
#include "camera_motion.h"

#include <mach/mach_time.h>
#include <math.h>
#include <pthread.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

#include "../../../include/board/motion.h"

#define KEPT            256     /* samples: more than a second */
#define MOST            110     /* a frame's */

struct isp_motion {
	int32_t version, count;
	struct __attribute__((packed, aligned(4))) {
		uint64_t time;
		uint32_t reserved;
		int32_t q[4];           /* w, x, y, z */
		int32_t gravity[3];
	} sample[MOST];
};
_Static_assert(sizeof(struct isp_motion) == 8 + 40 * MOST, "what FigMotionISPMotionDataFromCFData() reads");

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
	struct {
		uint64_t time;
		double q[4];            /* the device's axes to the room's */
		float gravity[3];
	} kept[KEPT];
	uint64_t count;                 /* samples kept so far: number n is kept[(n - 1) % KEPT] */
	uint32_t seen;                  /* the ring's count of the gyroscope's */
	bool begun;
	uint64_t taken;                 /* the last of the gyroscope's own: its time */
	double q[4];
	float gravity[3];
	struct {
		uint64_t count;         /* the last sample given */
		uint64_t time;          /* ... and the time it was given with */
	} given[MOTION_OUTPUTS];
} m = { .q = { 1, 0, 0, 0 }, .gravity = { 0, 0, -1 } };

static double
seconds(uint64_t ticks)
{
	static mach_timebase_info_data_t base;

	if (base.denom == 0) {
		mach_timebase_info(&base);
	}
	return (double)ticks * base.numer / base.denom / 1e9;
}

static uint64_t
ticks(double s)
{
	return (uint64_t)(s / seconds(1000000) * 1e6);
}

static void
times(const double a[4], const double b[4], double to[4])
{
	const double r[4] = {
		a[0] * b[0] - a[1] * b[1] - a[2] * b[2] - a[3] * b[3],
		a[0] * b[1] + a[1] * b[0] + a[2] * b[3] - a[3] * b[2],
		a[0] * b[2] - a[1] * b[3] + a[2] * b[0] + a[3] * b[1],
		a[0] * b[3] + a[1] * b[2] - a[2] * b[1] + a[3] * b[0],
	};

	memcpy(to, r, sizeof(r));
}

static void
keep(uint64_t time)
{
	const uint64_t at = m.count++ % KEPT;

	m.kept[at].time = time;
	memcpy(m.kept[at].q, m.q, sizeof(m.q));
	memcpy(m.kept[at].gravity, m.gravity, sizeof(m.gravity));
}

static float
float_of(uint32_t bits)
{
	float f;

	memcpy(&f, &bits, sizeof(f));
	return f;
}

/* the kernel's new samples; false without a gyroscope */
static bool
gather(void)
{
	static struct hakios_motion_ring r;
	size_t size = sizeof(r);

	if (sysctlbyname("kern.hakios.motion_ring", &r, &size, NULL, 0) != 0 || size != sizeof(r) ||
	    r.version != HAKIOS_MOTION_VERSION) {
		return false;
	}
	if (r.count[HAKIOS_MOTION_ACCEL] != 0) {
		const uint32_t *v = r.sample[HAKIOS_MOTION_ACCEL][(r.count[HAKIOS_MOTION_ACCEL] - 1) % HAKIOS_MOTION_RING].v;

		for (int i = 0; i < 3; i++) {
			m.gravity[i] = -float_of(v[i]) / 9.80665f;
		}
	}
	const uint32_t count = r.count[HAKIOS_MOTION_GYRO];
	uint32_t from = m.begun && count - m.seen <= HAKIOS_MOTION_RING ? m.seen : count > HAKIOS_MOTION_RING ? count - HAKIOS_MOTION_RING : 0;

	m.begun = true;
	for (; from != count; from++) {
		const uint32_t *v = r.sample[HAKIOS_MOTION_GYRO][from % HAKIOS_MOTION_RING].v;
		const uint64_t time = r.sample[HAKIOS_MOTION_GYRO][from % HAKIOS_MOTION_RING].time;
		const double w[3] = { float_of(v[0]), float_of(v[1]), float_of(v[2]) };
		double dt = m.taken != 0 && time > m.taken ? seconds(time - m.taken) : 0;

		/* (samples of before it was stopped: nothing is known of the time between) */
		dt = dt > 0.1 ? 0 : dt;
		const double speed = sqrt(w[0] * w[0] + w[1] * w[1] + w[2] * w[2]), half = speed * dt / 2;

		m.taken = time;
		if (isfinite(half) && half > 0) {
			const double s = sin(half) / speed, turn[4] = { cos(half), w[0] * s, w[1] * s, w[2] * s };

			times(m.q, turn, m.q);
			const double n = 1 / sqrt(m.q[0] * m.q[0] + m.q[1] * m.q[1] + m.q[2] * m.q[2] + m.q[3] * m.q[3]);
			for (int i = 0; i < 4; i++) {
				m.q[i] *= n;
			}
		}
		if (m.count == 0 || time > m.kept[(m.count - 1) % KEPT].time) {
			keep(time);
		}
	}
	m.seen = count;
	return true;
}

static uint64_t
newest(void)
{
	return m.count != 0 ? m.kept[(m.count - 1) % KEPT].time : 0;
}

CFDataRef
hakios_motion_copy(int output, uint64_t from, uint64_t until, uint64_t later, bool whole)
{
	const uint64_t step = ticks(0.005);
	const bool by_time = output == MOTION_OUTPUTS - 1;
	struct isp_motion d = { 0 };

	pthread_mutex_lock(&lock);
	bool there = gather();

	/* (a sample from after the frame's middle row's exposure is some milliseconds on its way) */
	for (int i = 0; whole && there && i < 8 && newest() < until && newest() + ticks(0.03) > mach_absolute_time(); i++) {
		usleep(1000);
		there = gather();
	}
	/* the gyroscope not running, or not yet: the phone is at rest */
	if (newest() + ticks(0.04) < until) {
		for (uint64_t t = newest() + ticks(0.25) < until ? until - ticks(0.25) : newest() + step; t < until + step; t += step) {
			keep(t);
		}
	}
	uint64_t first = m.count > KEPT ? m.count - KEPT : 0;
	const uint64_t early = from > ticks(0.02) ? from - ticks(0.02) : 0;

	while (first < m.count && m.kept[first % KEPT].time < early) {
		first++;
	}
	if (!by_time && m.given[output].count != 0 && m.count - m.given[output].count < MOST) {
		first = m.given[output].count;
	}
	if (m.count - first > MOST) {
		first = m.count - MOST;
	}
	uint64_t last = by_time || first != m.given[output].count ? 0 : m.given[output].time;

	for (; first < m.count; first++) {
		const uint64_t at = first % KEPT;
		uint64_t time = m.kept[at].time + later;

		if (time <= last) {
			time = last + 1;        /* (another mode's frames are read faster) */
		}
		last = time;
		d.sample[d.count].time = time;
		for (int i = 0; i < 4; i++) {
			d.sample[d.count].q[i] = (int32_t)lrint(m.kept[at].q[i] * (1 << 30));
		}
		for (int i = 0; i < 3; i++) {
			d.sample[d.count].gravity[i] = (int32_t)lrintf(m.kept[at].gravity[i] * 65536);
		}
		d.count++;
	}
	if (!by_time && d.count != 0) {
		m.given[output].count = m.count;
		m.given[output].time = last;
	}
	pthread_mutex_unlock(&lock);
	return CFDataCreate(NULL, (const UInt8 *)&d, 8 + 40 * d.count);
}

int
hakios_motion_turn(bool front)
{
	/* (upright; and lying flat it is as it was before) */
	static int last = 1;            /* 1: upright, 3: upside down, 0: its top to the left, 2: to the right */

	pthread_mutex_lock(&lock);
	const float x = m.gravity[0], y = m.gravity[1];
	pthread_mutex_unlock(&lock);
	if (fmaxf(fabsf(x), fabsf(y)) > 0.35f) {
		last = fabsf(y) >= fabsf(x) ? (y < 0 ? 1 : 3) : (x < 0 ? 0 : 2);
	}
	/* (the front camera looks the other way: what is left for the one is right for the other) */
	return front && last % 2 == 0 ? 2 - last : last;
}
