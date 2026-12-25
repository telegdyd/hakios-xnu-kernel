/*
 * What the window server's submissions cost the GPU, and how long they waited behind another program's: added up from
 * the times the core itself writes at both ends of every submission (adreno.c, ring_time()), never from when a
 * processor noticed that one was done. Apart from the driver for its test (workbench/adreno_usage_test.c).
 */
#ifndef _BOARD_ADRENO_USAGE_H_
#define _BOARD_ADRENO_USAGE_H_

#include <stdint.h>

#define ADRENO_SENT_KERNEL              0u      /* the kernel's own: the presenter's copies */
#define ADRENO_SENT_WINDOW_SERVER       1u
#define ADRENO_SENT_PROGRAM             2u
#define ADRENO_WAIT_MOST                (10u * 19200000u)       /* ten seconds: a longer "wait" is two clocks that differ */

/* A submission as it was given: kept by fence % slots, as its times are. */
struct adreno_sent {
	uint64_t        given;          /* the always-on counter just before it went into the ring (19.2 MHz) */
	uint32_t        fence;
	uint32_t        khz;            /* the speed asked for then */
	uint32_t        who;            /* ADRENO_SENT_* */
};

struct adreno_usage {
	uint64_t        ticks;          /* the core's time on the window server's submissions */
	uint64_t        longest;
	uint64_t        khz_ticks;      /* the sum of each one's speed times its ticks: the mean speed is this by `ticks` */
	uint64_t        behind_ticks;   /* the time they stood in the ring while the core worked for another program */
	uint64_t        behind_longest;
	uint32_t        count;
	uint32_t        behind;         /* of them, those that stood so at all */
	uint32_t        untimed;        /* no times of the core's (given up in a recovery): in none of the above */
	uint32_t        clockless;      /* the two counters do not agree: not in behind */
};

/*
 * Submission `fence` is done: added up if it is the window server's. `times` holds each slot's begin and end. The one
 * ring runs in order, so what kept it waiting is the submissions just before it that ended after it was given; a slot
 * used again since (its fence is another) ends the look back.
 */
static inline void
adreno_usage_done(struct adreno_usage *use, const struct adreno_sent *sent, const volatile uint64_t *times,
    uint32_t slots, uint32_t fence)
{
	const struct adreno_sent *own = &sent[fence % slots];
	uint64_t begin = times[2 * (fence % slots)], end = times[2 * (fence % slots) + 1], behind = 0;

	if (own->fence != fence || own->who != ADRENO_SENT_WINDOW_SERVER) {
		return;
	}
	if (begin == 0 || end <= begin) {
		use->untimed++;
		return;
	}
	use->count++;
	use->ticks += end - begin;
	use->khz_ticks += (end - begin) * own->khz;
	if (end - begin > use->longest) {
		use->longest = end - begin;
	}
	if (own->given == 0 || own->given > begin || begin - own->given > ADRENO_WAIT_MOST) {
		use->clockless++;
		return;
	}
	for (uint32_t back = 1; back < slots; back++) {
		uint32_t before = fence - back, slot = before % slots;
		uint64_t from = times[2 * slot], to = times[2 * slot + 1];

		if (before == 0) {
			continue;               /* (no submission has that number) */
		}
		if (sent[slot].fence != before || to <= own->given) {
			break;
		}
		if (sent[slot].who != ADRENO_SENT_PROGRAM || from == 0 || to <= from) {
			continue;
		}
		from = from > own->given ? from : own->given;
		to = to < begin ? to : begin;
		behind += to > from ? to - from : 0;
	}
	if (behind != 0) {
		use->behind++;
		use->behind_ticks += behind;
		if (behind > use->behind_longest) {
			use->behind_longest = behind;
		}
	}
}

#endif
