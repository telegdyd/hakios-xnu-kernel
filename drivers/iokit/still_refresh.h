/*
 * When a still screen is sent to the panel less often (fb_still, MiniIOMobileFramebuffer.cpp): the pure part, shared with
 * the host test (workbench/still_refresh_test.c). Times are of one monotonic clock, in its own ticks.
 *
 * What moves -- a swap, a flip, a touch, the window server asking for refreshes -- calls still_active(). A look, due
 * `quiet` after the last of them, divides the refresh; the next thing that moves takes the division back at once. The two
 * run on different processors with no lock between them on the way that is always taken (a frame with nothing divided), so
 * each writes its own word first and reads the other's after: one of them always sees the other.
 */
#ifndef _HAKIOS_STILL_REFRESH_H
#define _HAKIOS_STILL_REFRESH_H

#include <stdbool.h>
#include <stdint.h>

struct still_refresh {
	uint64_t last;          /* when something last moved */
	uint32_t on;            /* the refresh divided, or being divided */
	uint32_t armed;         /* a look is due */
};

/* Something moved at NOW: says whether the division has to be taken back (still_back(), with the caller's lock). */
static inline bool
still_active(struct still_refresh *s, uint64_t now)
{
	__atomic_store_n(&s->last, now, __ATOMIC_SEQ_CST);
	return __atomic_load_n(&s->on, __ATOMIC_SEQ_CST) != 0;
}

/* Whether the caller is the one to have a look made, `quiet` from now (one is due at a time). */
static inline bool
still_arm(struct still_refresh *s)
{
	uint32_t none = 0;

	return __atomic_load_n(&s->armed, __ATOMIC_SEQ_CST) == 0 &&
	       __atomic_compare_exchange_n(&s->armed, &none, 1, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}

/*
 * The look, with the caller's lock: 0, the refresh is to be divided now; UINT64_MAX, nothing to do and no look of this
 * caller's due any more; otherwise when to look again (the look stays armed). Once `on` is set, whatever moves finds it
 * and waits for the lock to take the division back.
 */
static inline uint64_t
still_look(struct still_refresh *s, uint64_t now, uint64_t quiet)
{
	uint64_t last = __atomic_load_n(&s->last, __ATOMIC_SEQ_CST);

	if (__atomic_load_n(&s->on, __ATOMIC_SEQ_CST) != 0) {
		/* (divided already, the look armed by a move that did not see it yet: whoever takes it back arms the next) */
		__atomic_store_n(&s->armed, 0, __ATOMIC_SEQ_CST);
		return UINT64_MAX;
	}
	if (now < last + quiet) {
		return last + quiet;
	}
	__atomic_store_n(&s->armed, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n(&s->on, 1, __ATOMIC_SEQ_CST);
	if (__atomic_load_n(&s->last, __ATOMIC_SEQ_CST) != last) {
		/* (moved meanwhile, and perhaps before it could see `on`: not still after all) */
		__atomic_store_n(&s->on, 0, __ATOMIC_SEQ_CST);
		last = __atomic_load_n(&s->last, __ATOMIC_SEQ_CST);
		return still_arm(s) ? last + quiet : UINT64_MAX;       /* (another has armed one) */
	}
	return 0;
}

/* The division taken back, with the caller's lock: whether there was one. */
static inline bool
still_back(struct still_refresh *s)
{
	return __atomic_exchange_n(&s->on, 0, __ATOMIC_SEQ_CST) != 0;
}

/* The divider the controller is to have: the one set by hand if there is one, else AT_REST on a still screen (0: none sent). */
static inline uint32_t
still_divider(uint32_t by_hand, bool still, uint32_t most, uint32_t at_rest)
{
	if (by_hand > 1) {
		return by_hand < most ? by_hand : most;
	}
	return still ? at_rest : 1;
}

/*
 * Whether the panel has all of the last flip, so that the sending may stop at any point: its flush taken, and two frames
 * begun since it was written with the counter at FROM. The first of them may have been on its way then; the second one's
 * beginning (or end: whichever the counter counts) is after the end of the first that shows the flip.
 */
static inline bool
still_sent(bool flush_pending, uint32_t from, uint32_t frames)
{
	return !flush_pending && frames - from >= 2;
}

/*
 * How many of its refreshes the panel itself is to leave out after each it shows (fb_panel_hold), with the caller's lock:
 * as many as the controller leaves out, once the screen has been divided since SINCE for QUIET; 0, every one shown.
 * *DUE: when to ask again, 0 if nothing is to come by itself.
 */
static inline uint32_t
still_hold(const struct still_refresh *s, uint64_t now, uint64_t since, uint64_t quiet, uint32_t divider, uint64_t *due)
{
	*due = 0;
	if (__atomic_load_n(&s->on, __ATOMIC_SEQ_CST) == 0 || quiet == 0 || divider < 2) {
		return 0;
	}
	if (now < since + quiet) {
		*due = since + quiet;
		return 0;
	}
	return divider - 1;
}

#endif
