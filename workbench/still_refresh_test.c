/*
 * fb_still's decision (drivers/iokit/still_refresh.h): when a still screen's refresh is divided, that it never stays
 * divided once something moved -- the two sides run here at once, on two threads -- and the divider that comes of it.
 */
#undef NDEBUG
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include "../drivers/iokit/still_refresh.h"

static struct still_refresh both;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t ticks;
static uint64_t decided;        /* the time the last division was decided at */
static uint32_t divider = 1, divisions, taken_back;

/* what stillMoved() does */
static void
moved(void)
{
	const uint64_t now = __atomic_add_fetch(&ticks, 1, __ATOMIC_SEQ_CST);

	if (still_active(&both, now)) {
		pthread_mutex_lock(&lock);
		if (still_back(&both)) {
			divider = 1;
			taken_back++;
		}
		pthread_mutex_unlock(&lock);
	}
	/* divided now: only by a look that knew of this move */
	pthread_mutex_lock(&lock);
	assert(divider == 1 || decided >= now);
	pthread_mutex_unlock(&lock);
	(void) still_arm(&both);
}

/* what stillLook() does, as fast as it can; `quiet` 0, so that every look nothing overtakes divides */
static void *
looker(void *stop)
{
	while (!__atomic_load_n((bool *) stop, __ATOMIC_SEQ_CST)) {
		if (__atomic_load_n(&both.armed, __ATOMIC_SEQ_CST) == 0) {
			continue;
		}
		pthread_mutex_lock(&lock);
		uint64_t now = __atomic_load_n(&ticks, __ATOMIC_SEQ_CST);
		if (still_look(&both, now, 0) == 0) {
			decided = now;
			divider = 10;
			divisions++;
		}
		/* the register and the word agree whenever the lock is free */
		assert((divider == 10) == (__atomic_load_n(&both.on, __ATOMIC_SEQ_CST) != 0));
		pthread_mutex_unlock(&lock);
	}
	return NULL;
}

int
main(void)
{
	struct still_refresh s = { 0 };

	/* nothing has moved: one look is armed at a time, and it waits for `quiet` from the last thing that moved */
	assert(!still_active(&s, 1000));
	assert(still_arm(&s) && !still_arm(&s));
	assert(still_look(&s, 1100, 250) == 1250 && s.armed && !s.on);
	assert(!still_active(&s, 1200));
	assert(still_look(&s, 1250, 250) == 1450 && s.armed && !s.on);
	assert(still_look(&s, 1449, 250) == 1450);
	assert(still_look(&s, 1450, 250) == 0 && s.on && !s.armed);
	/* a look armed while it is divided changes nothing, and does not stay armed */
	assert(still_arm(&s) && still_look(&s, 9000, 250) == UINT64_MAX && s.on && !s.armed);
	/* the next thing that moves takes it back, once, and a new look can be armed */
	assert(still_active(&s, 5000));
	assert(still_back(&s) && !still_back(&s));
	assert(!still_active(&s, 5001) && still_arm(&s));
	/* a time a little ahead of the look's own (another processor's) is not a quiet of ages */
	assert(!still_active(&s, 6000) && still_look(&s, 5990, 250) == 6250 && !s.on);

	/* the divider: set by hand it stays; else the most on a still screen, and none while something moves */
	assert(still_divider(1, false, 10, 10) == 1 && still_divider(1, true, 10, 10) == 10 && still_divider(0, false, 10, 10) == 1);
	assert(still_divider(4, false, 10, 10) == 4 && still_divider(4, true, 10, 0) == 4 && still_divider(99, true, 10, 0) == 10);
	/* ... or nothing sent at all */
	assert(still_divider(1, true, 10, 0) == 0 && still_divider(1, false, 10, 0) == 1);

	/* the panel has the last flip whole: taken, and the second frame after it begun; also over the counter's end */
	assert(!still_sent(true, 100, 105) && !still_sent(false, 100, 100) && !still_sent(false, 100, 101) && still_sent(false, 100, 102));
	assert(!still_sent(false, UINT32_MAX, 0) && still_sent(false, UINT32_MAX, 1));

	/* the panel itself held down: once divided for long enough, at the controller's own rate; let go with the division */
	struct still_refresh h = { .on = 1 };
	uint64_t due;
	assert(still_hold(&h, 1500, 1000, 800, 10, &due) == 0 && due == 1800);
	assert(still_hold(&h, 1800, 1000, 800, 10, &due) == 9 && due == 0);
	assert(still_hold(&h, 1800, 1000, 800, 4, &due) == 3 && still_hold(&h, 1800, 1000, 800, 1, &due) == 0 && due == 0);
	assert(still_hold(&h, 1800, 1000, 0, 10, &due) == 0 && due == 0);
	h.on = 0;
	assert(still_hold(&h, 1800, 1000, 800, 10, &due) == 0 && due == 0);

	/* both sides at once */
	pthread_t thread;
	bool stop = false;

	(void) still_arm(&both);
	assert(pthread_create(&thread, NULL, looker, &stop) == 0);
	for (unsigned i = 0; i < 300000; i++) {
		moved();
	}
	__atomic_store_n(&stop, true, __ATOMIC_SEQ_CST);
	pthread_join(thread, NULL);
	assert(divisions != 0 && taken_back != 0);
	/* at rest: divided exactly if the word says so, and then the next move takes it back */
	assert((divider == 10) == (both.on != 0));
	moved();
	assert(divider == 1 && both.on == 0);
	printf("still_refresh: ok (%u divisions, %u taken back by 300000 moves)\n", divisions, taken_back);
	return 0;
}
