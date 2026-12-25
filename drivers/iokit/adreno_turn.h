/*
 * Whose turn it is on the GPU (gpu_turn_us; iokit's BoardGPU.cpp): the pure part, shared with the host test
 * (workbench/adreno_turn_test.c). The core has one ring and nothing that is in it can be overtaken. The window server's
 * frames come at a pace; a program's work given just before the next one, and still being worked on when it comes, makes
 * that frame late. So such work waits until the frame is in the ring, for as long as a frame may be a little late, and
 * then goes on. Times are of one monotonic clock, in its own ticks.
 */
#ifndef _HAKIOS_ADRENO_TURN_H
#define _HAKIOS_ADRENO_TURN_H

#include <stdint.h>

struct adreno_turn {
	uint64_t first;         /* the first submission of the window server's latest frame */
	uint64_t last;          /* ... its latest submission */
	uint64_t pace;          /* from the frame before to that one; 0: no pace (the first after a pause) */
};

/* The window server has given a submission at NOW; REFRESH: one of the display's. */
static inline void
adreno_turn_frame(struct adreno_turn *t, uint64_t now, uint64_t refresh)
{
	if (t->last == 0 || now - t->last > refresh / 2) {
		const uint64_t since = now - t->first;

		/* (three refreshes and more: something that moves now and then, not a pace) */
		t->pace = t->first != 0 && since < refresh * 5 / 2 ? since : 0;
		t->first = now;
	}
	t->last = now;
}

/*
 * A program is about to give work at NOW that takes some TAKES: until when it is to wait for the window server's next
 * frame, 0: not at all. LATE: how long after its time a frame is still waited for.
 */
static inline uint64_t
adreno_turn_wait(const struct adreno_turn *t, uint64_t now, uint64_t takes, uint64_t late)
{
	const uint64_t next = t->first + t->pace;

	if (t->pace == 0 || now + takes <= next || now >= next + late) {
		return 0;
	}
	return next + late;
}

#endif
