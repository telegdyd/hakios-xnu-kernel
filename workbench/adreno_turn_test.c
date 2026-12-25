/*
 * gpu_turn_us's decision (drivers/iokit/adreno_turn.h): the window server's pace as it is seen, and who waits for its next frame.
 */
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include "../drivers/iokit/adreno_turn.h"

#define REFRESH 8333u

int
main(void)
{
	struct adreno_turn t = { 0 };
	uint64_t now = 1000000;

	/* nothing seen yet, or one frame: no pace, nobody waits */
	assert(adreno_turn_wait(&t, now, 5000, 1000) == 0);
	adreno_turn_frame(&t, now, REFRESH);
	assert(t.pace == 0 && adreno_turn_wait(&t, now + 8000, 5000, 1000) == 0);

	/* 120 a second, each of three submissions: the frame's first ones make the pace */
	for (unsigned i = 1; i <= 5; i++) {
		now = 1000000 + i * REFRESH;
		adreno_turn_frame(&t, now, REFRESH);
		adreno_turn_frame(&t, now + 700, REFRESH);
		adreno_turn_frame(&t, now + 1500, REFRESH);
		assert(t.pace == REFRESH && t.first == now && t.last == now + 1500);
	}
	/* work that is done before the next frame goes on; work that is not waits, until the frame is a little late at most */
	assert(adreno_turn_wait(&t, now + 2000, 3000, 1000) == 0);
	assert(adreno_turn_wait(&t, now + 6000, 3000, 1000) == now + REFRESH + 1000);
	assert(adreno_turn_wait(&t, now + REFRESH + 999, 100, 1000) == now + REFRESH + 1000);
	assert(adreno_turn_wait(&t, now + REFRESH + 1000, 3000, 1000) == 0);
	/* the longest wait is what the work takes and the frame's lateness */
	for (uint64_t at = now; at < now + 3 * REFRESH; at += 10) {
		uint64_t until = adreno_turn_wait(&t, at, 3000, 1000);

		assert(until == 0 || (until > at && until - at < 4000));
	}

	/* 60 a second is its own pace */
	adreno_turn_frame(&t, now + 2 * REFRESH, REFRESH);
	assert(t.pace == 2 * REFRESH);
	now += 2 * REFRESH;
	assert(adreno_turn_wait(&t, now + 7000, 3000, 1000) == 0 && adreno_turn_wait(&t, now + 15000, 3000, 1000) != 0);

	/* ten a second, or after a pause: no pace */
	adreno_turn_frame(&t, now + 100000, REFRESH);
	assert(t.pace == 0 && adreno_turn_wait(&t, now + 199000, 3000, 1000) == 0);
	printf("adreno_turn: ok\n");
	return 0;
}
