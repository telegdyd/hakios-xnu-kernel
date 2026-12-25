/*
 * The window server's GPU time and its waits behind other programs (drivers/board/adreno_usage.h), from made-up times
 * of the core's: 19.2 ticks a microsecond, a ring of 64 slots as the driver's.
 *   cc -Wall -Wextra -o /tmp/t workbench/adreno_usage_test.c && /tmp/t
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "../drivers/board/adreno_usage.h"

#define SLOTS   64u
#define MS      19200ull

static struct adreno_sent sent[SLOTS];
static uint64_t times[2 * SLOTS];
static struct adreno_usage use;

static void
put(uint32_t fence, uint32_t who, uint64_t given, uint64_t begin, uint64_t end, uint32_t khz)
{
	sent[fence % SLOTS] = (struct adreno_sent){ .given = given, .fence = fence, .khz = khz, .who = who };
	times[2 * (fence % SLOTS)] = begin;
	times[2 * (fence % SLOTS) + 1] = end;
}

static void
done(uint32_t fence)
{
	adreno_usage_done(&use, sent, times, SLOTS, fence);
}

static void
fresh(void)
{
	memset(sent, 0, sizeof(sent));
	memset(times, 0, sizeof(times));
	memset(&use, 0, sizeof(use));
}

int
main(void)
{
	const uint64_t t = 1000 * MS;

	/* a wallpaper's frame of 1.5 ms every 100 ms: 1.5 ms each, whenever anybody notices it done */
	fresh();
	for (uint32_t f = 1; f <= 10; f++) {
		put(f, ADRENO_SENT_WINDOW_SERVER, t + f * 100 * MS, t + f * 100 * MS + 100, t + f * 100 * MS + 100 + 3 * MS / 2, 220000);
	}
	for (uint32_t f = 1; f <= 10; f++) {
		done(f);
	}
	assert(use.count == 10 && use.ticks == 15 * MS && use.longest == 3 * MS / 2 && use.behind == 0);
	assert(use.khz_ticks / use.ticks == 220000);

	/* two of the window server's in the ring at once are both counted; the second's wait is for its own first */
	fresh();
	put(1, ADRENO_SENT_WINDOW_SERVER, t, t + 10, t + 10 + 4 * MS, 640000);
	put(2, ADRENO_SENT_WINDOW_SERVER, t + MS, t + 10 + 4 * MS, t + 10 + 6 * MS, 320000);
	done(1), done(2);
	assert(use.count == 2 && use.ticks == 6 * MS && use.behind == 0);
	assert(use.khz_ticks / use.ticks == (640000ull * 4 + 320000ull * 2) / 6);

	/* given 1 ms into a program's 10 ms: 9 ms behind it; the presenter's copy between them is nobody's fault */
	fresh();
	put(1, ADRENO_SENT_PROGRAM, t, t, t + 10 * MS, 492000);
	put(2, ADRENO_SENT_KERNEL, t, t + 10 * MS, t + 11 * MS, 492000);
	put(3, ADRENO_SENT_WINDOW_SERVER, t + MS, t + 11 * MS, t + 14 * MS, 492000);
	done(1), done(2), done(3);
	assert(use.count == 1 && use.ticks == 3 * MS);
	assert(use.behind == 1 && use.behind_ticks == 9 * MS && use.behind_longest == 9 * MS);

	/* two programs' work ahead adds up; work that ended before it was given does not count */
	fresh();
	put(1, ADRENO_SENT_PROGRAM, t, t, t + 5 * MS, 492000);
	put(2, ADRENO_SENT_PROGRAM, t, t + 5 * MS, t + 8 * MS, 492000);
	put(3, ADRENO_SENT_PROGRAM, t, t + 8 * MS, t + 10 * MS, 492000);
	put(4, ADRENO_SENT_WINDOW_SERVER, t + 6 * MS, t + 10 * MS, t + 11 * MS, 492000);
	done(4);
	assert(use.behind == 1 && use.behind_ticks == 4 * MS);

	/* no times (given up in a recovery), and counters that do not agree */
	fresh();
	put(1, ADRENO_SENT_WINDOW_SERVER, t, 0, 0, 492000);
	put(2, ADRENO_SENT_WINDOW_SERVER, t + 9, t, t + MS, 492000);
	put(3, ADRENO_SENT_WINDOW_SERVER, t, t + 11000 * MS, t + 11001 * MS, 492000);
	done(1), done(2), done(3);
	assert(use.untimed == 1 && use.count == 2 && use.clockless == 2 && use.behind == 0);

	/* others' are not counted, nor one whose slot another has taken since; the look back stops at such a slot */
	fresh();
	put(1, ADRENO_SENT_PROGRAM, t, t, t + MS, 492000);
	put(70, ADRENO_SENT_WINDOW_SERVER, t, t, t + MS, 492000);
	done(1), done(6);
	assert(use.count == 0 && use.untimed == 0);
	put(71, ADRENO_SENT_WINDOW_SERVER, t, t + MS, t + 2 * MS, 492000);
	done(71);
	assert(use.count == 1 && use.behind == 0);

	/* the numbers going round, over 0 (never given) */
	fresh();
	put(UINT32_MAX, ADRENO_SENT_PROGRAM, t, t, t + 2 * MS, 492000);
	put(1, ADRENO_SENT_WINDOW_SERVER, t, t + 2 * MS, t + 3 * MS, 492000);
	done(1);
	assert(use.count == 1 && use.behind == 1 && use.behind_ticks == 2 * MS);

	puts("adreno_usage_test: ok");
	return 0;
}
