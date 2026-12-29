/*
 * What each app asks of the cores (drivers/board/app_load.c), run as a host program: the scheduler's switches played by the test, with a
 * clock of its own, on a phone of three kinds of core. What is tested: a load is a share of the fastest core at its top whatever
 * core and speed the work had, a speed that changes in the middle of a run counts from there on, an app needs what its heaviest
 * thread does, and its time and work are its own as groups come, go and change under a running thread.
 *
 *   app_load_test SCENARIO     one scenario a process: the driver keeps its state in statics
 */
#include <pthread.h>
#include <unistd.h>

#include "fakekernel.h"

#define KERNEL 1
#include "perfcontrol_model.h"

static boolean_t interrupts = TRUE;
static boolean_t ml_set_interrupts_enabled(boolean_t on) { boolean_t was = interrupts; interrupts = on; return was; }
static int fake_cpu;
static int cpu_number(void) { return fake_cpu; }

/* a thread group as XNU has it, with the 16 bytes it gives a performance controller */
struct group {
	uint64_t id;
	char name[32];                          /* (not ended when it is full) */
	void *data[2];
};
static const char *
sched_perfcontrol_thread_group_get_name(void *data)
{
	return ((struct group *)((char *)data - offsetof(struct group, data)))->name;
}

static uint64_t test_clock = 1000 * NSEC_PER_MSEC;     /* (a tick is a nanosecond here) */
static uint64_t timers[8];                      /* when each processor's timer goes; 0: not set */
static unsigned timers_set;
void
cpu_set_perfcontrol_timer(uint64_t now, uint64_t ticks)
{
	timers[fake_cpu] = now + ticks;
	timers_set++;
}
static uint64_t test_time(void) { return *(volatile uint64_t *)&test_clock; }
/* the cores' own counts: a cycle a nanosecond, and those of them that a core stood still, by the test */
static uint64_t core_stalls;
#define APP_LOAD_CYCLES() ((uint32_t)test_time())
#define APP_LOAD_STALLS() ((uint32_t)core_stalls)
static bool app_load_has_counters(void) { return true; }
static void app_load_counters_on(void) { }
#pragma GCC diagnostic ignored "-Wformat"
#define mach_absolute_time test_time
#include "board/board.c"
#include "board/app_load.c"
#undef mach_absolute_time

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)
#define NEAR(a, b, by) ((a) <= (b) + (by) && (b) <= (a) + (by))
#define US NSEC_PER_USEC
#define MS NSEC_PER_MSEC

/* ---- the phone and its scheduler ---------------------------------------------------------------- */

static const uint32_t tops[4] = { 1785600, 2496000, 2995200, 0 };
static const uint16_t per_mhz[4] = { 1024, 2253, 2386, 0 };

static struct thread {
	struct perfcontrol_thread_data data;
	uint64_t state[8];
} threads[8], nobody = { .data = { .thread_id = 999 } };
static struct group apps_of[4] = { { 11, "com.apple.backboardd", { NULL } }, { 12, "a game", { NULL } },
	{ 13, "a_name_that_fills_all_32_letters", { NULL } }, { 14, "", { NULL } } };
static struct thread *on[8];                    /* what runs on each processor; NULL: idle */

/* the clocks' side (board/cpufreq.c): what each processor asked for last; a row gives as much, the group's top at most */
static struct { uint32_t group, asks; int how; unsigned times; } asked[8];
uint32_t
hakios_cpufreq_ask(uint32_t group, uint32_t cpu, uint32_t asks, int how)
{
	const uint32_t top = group == 0 ? 268000 : group == 1 ? 825000 : APP_LOAD_FULL;

	asked[cpu].group = group;
	asked[cpu].asks = asks;
	asked[cpu].how = how;
	asked[cpu].times++;
	return asks < top ? asks : top;
}

static unsigned settled[3];
void hakios_cpufreq_settle(uint32_t group) { settled[group]++; }

static void
group_told(void (*tell)(thread_group_data_t), struct group *g, uint32_t flags)
{
	struct thread_group_data data = { g->id, g->data, sizeof(g->data), flags };

	tell(&data);
}

static struct thread *
thread(unsigned n, struct group *g)
{
	threads[n].data.thread_id = 100 + n;
	threads[n].data.thread_group_id = g->id;
	threads[n].data.thread_group_data = g->data;
	threads[n].data.perfctl_state = threads[n].state;
	return &threads[n];
}

static void
phone(void)
{
	int8_t group_of[32];

	for (int i = 0; i < 32; i++) {
		group_of[i] = i < 4 ? 0 : i < 7 ? 1 : i < 8 ? 2 : -1;
	}
	hakios_app_load_start(group_of, 32, tops, tops, per_mhz, 4);
	for (unsigned i = 0; i < 4; i++) {
		group_told(hakios_app_load_group_new, &apps_of[i], i == 1 ? 0x100 : 0);
	}
}

/* the processor goes over to T (NULL: idle), T having waited WAITED ns to run */
static void
run(uint32_t cpu, struct thread *t, uint64_t waited)
{
	struct thread *off = on[cpu] != NULL ? on[cpu] : &nobody, *next = t != NULL ? t : &nobody;
	uint64_t timeout = 0;

	next->data.scheduling_latency_at_same_basepri = waited;
	hakios_app_load_switch(t != NULL ? CONTEXT_SWITCH : IDLE, cpu, test_clock, 0, &off->data, &next->data, NULL, &timeout);
	on[cpu] = t;
	if (timeout != 0) {
		timers[cpu] = test_clock + timeout;
		timers_set++;
	}
}

/* the time goes on, and the timers with it */
static void
later(uint64_t by)
{
	const uint64_t until = test_clock + by;

	for (;;) {
		uint32_t next = 8;

		for (uint32_t cpu = 0; cpu < 8; cpu++) {
			if (timers[cpu] != 0 && timers[cpu] <= until && (next == 8 || timers[cpu] < timers[next])) {
				next = cpu;
			}
		}
		if (next == 8) {
			break;
		}
		uint64_t timeout = UINT64_MAX;

		test_clock = timers[next];
		timers[next] = 0;
		hakios_app_load_timer(test_clock, 0, next, &timeout);
		if (timeout != UINT64_MAX) {
			timers[next] = test_clock + timeout;
			timers_set++;
		}
	}
	test_clock = until;
}

static struct app_load_thread *
load_of(struct thread *t)
{
	return (struct app_load_thread *)t->state;
}

static struct app_load_app *
app(struct group *g)
{
	return g->data[0];
}

static const char *
shown(void)
{
	static char text[16000];
	struct sysctl_req req = { NULL, 0, text, sizeof(text), 0 };

	CHECK(app_load_sysctl(NULL, NULL, 0, &req) == 0, "an error");
	return text;
}

/* ---- scenarios ---------------------------------------------------------------------------------- */

/* the fade: a half in every half-life, even in between, and nothing after 32 of them */
static void
fades(void)
{
	const uint64_t one = 1ull << 32, half = 8 * MS;
	uint64_t before = one;

	CHECK(app_load_fade(0, half) == one, "%#llx", (unsigned long long)app_load_fade(0, half));
	CHECK(NEAR(app_load_fade(4 * MS, half), 3037000500ull, one / 10000), "4 ms: 0.7071: %llu", (unsigned long long)app_load_fade(4 * MS, half));
	CHECK(NEAR(app_load_fade(2 * MS, half), 3611622603ull, one / 10000), "2 ms: 0.8409: %llu", (unsigned long long)app_load_fade(2 * MS, half));
	CHECK(app_load_fade(8 * MS, half) == one / 2 && app_load_fade(24 * MS, half) == one / 8, "whole ones");
	CHECK(app_load_fade(32 * half - 1, half) <= 2 && app_load_fade(32 * half, half) == 0 && app_load_fade(UINT64_MAX, half) == 0, "the end");
	for (uint64_t t = 0; t < 40 * MS; t += 7919) {
		const uint64_t now = app_load_fade(t, half);

		CHECK(now <= before && before - now < one / 1000, "even: at %llu ns %llu after %llu", (unsigned long long)t,
		    (unsigned long long)now, (unsigned long long)before);
		before = now;
	}
}

/* what each kind of core gives: the fastest at its top all of it, the others their share, and never more than all */
static void
capacities(void)
{
	const uint64_t best = 2995200ull * 2386;

	CHECK(app_load_capacity(2995200, 2386, best) == APP_LOAD_FULL, "the fastest");
	CHECK(NEAR(app_load_capacity(2496000, 2253, best) * 1000ull >> 20, 786, 1), "a medium one: %llu",
	    app_load_capacity(2496000, 2253, best) * 1000ull >> 20);
	CHECK(NEAR(app_load_capacity(1785600, 1024, best) * 1000ull >> 20, 255, 1), "a small one: %llu",
	    app_load_capacity(1785600, 1024, best) * 1000ull >> 20);
	CHECK(app_load_capacity(3500000, 2386, best) == APP_LOAD_FULL && app_load_capacity(1, 1, 0) == APP_LOAD_FULL, "the bounds");
}

/* a thread that runs all the time has what its core gives: more than half of it after a frame, 7/8 after three */
static void
works_all_the_time(void)
{
	struct thread *t = thread(0, &apps_of[1]);

	phone();
	run(7, t, 0);
	for (int ms = 1; ms <= 200; ms++) {
		uint64_t timeout = 0;

		test_clock += MS;
		hakios_app_load_update(QUANTUM_EXPIRY, 7, test_clock, 0, &t->data, &timeout);
		if (ms == 8 || ms == 24) {
			CHECK(NEAR(load_of(t)->load, ms == 8 ? APP_LOAD_FULL / 2 : APP_LOAD_FULL / 8 * 7, 2000), "after %d ms: %u", ms, load_of(t)->load);
		}
	}
	CHECK(load_of(t)->load > APP_LOAD_FULL - 100 && load_of(t)->peak == load_of(t)->load, "in the end: %u", load_of(t)->load);
	/* the same work on a medium core at a quarter of its speed: what that gives, whatever the thread would like */
	run(7, NULL, 0);
	hakios_app_load_speed(1, 624000);
	test_clock += 2000 * MS;
	run(4, t, 0);
	test_clock += 200 * MS;
	run(4, NULL, 0);
	CHECK(NEAR(load_of(t)->load * 1000ull >> 20, 196, 1), "a slow core's: %llu", load_of(t)->load * 1000ull >> 20);
	CHECK(interrupts == TRUE, "interrupts left off");
}

/* a frame's work: the same load on a slow core that takes twice as long as on a fast one; the peak outlasts the pause */
static void
works_in_frames(void)
{
	struct thread *t = thread(0, &apps_of[1]), *u = thread(1, &apps_of[0]);

	phone();
	hakios_app_load_speed(1, 1248000);
	hakios_app_load_speed(2, 1178278);      /* (gives the same as a medium core at 1248 MHz) */
	for (int frame = 0; frame < 60; frame++) {
		hakios_app_load_speed(2, 2356556);      /* (and this twice as much) */
		run(7, t, 0);
		run(4, u, 0);
		test_clock += 2 * MS;
		run(7, NULL, 0);
		test_clock += 2 * MS;
		run(4, NULL, 0);
		test_clock += 4333 * US;
	}
	CHECK(NEAR(app_load_us(os_atomic_load(&app(&apps_of[1])->work, relaxed) >> 10),
	    app_load_us(os_atomic_load(&app(&apps_of[0])->work, relaxed) >> 10), 200), "the same work: %llu and %llu us",
	    (unsigned long long)app_load_us(app(&apps_of[1])->work >> 10), (unsigned long long)app_load_us(app(&apps_of[0])->work >> 10));
	CHECK(os_atomic_load(&app(&apps_of[1])->ran[2], relaxed) == 120 * MS && os_atomic_load(&app(&apps_of[0])->ran[1], relaxed) == 240 * MS,
	    "their time, each where it ran");
	/* 2 ms of 8.333 at 0.787: 0.189 on average; the peak above it, and not by twice */
	CHECK(load_of(t)->peak * 1000ull >> 20 > 189 && load_of(t)->peak * 1000ull >> 20 < 300, "the need: %llu", load_of(t)->peak * 1000ull >> 20);
	CHECK(NEAR(load_of(t)->peak * 1000ull >> 20, load_of(u)->peak * 1000ull >> 20, 30), "about the same for both: %llu and %llu",
	    load_of(t)->peak * 1000ull >> 20, load_of(u)->peak * 1000ull >> 20);
	/* 33 ms without a frame: the load is all but gone, the peak has 2/3 left */
	const uint32_t peak = load_of(t)->peak;
	test_clock += 25 * MS;
	run(7, t, 0);
	test_clock += 100 * US;
	run(7, NULL, 0);
	CHECK(load_of(t)->load < peak / 8 && load_of(t)->peak > peak / 3 * 2, "after a pause: %u, %u of %u", load_of(t)->load, load_of(t)->peak, peak);
}

/* the speed changes in the middle of a run: each part counts at its own */
static void
speed_in_the_middle(void)
{
	struct thread *t = thread(0, &apps_of[1]);

	phone();
	hakios_app_load_speed(2, 2995200 / 4);
	run(7, t, 0);
	test_clock += 3 * MS;
	hakios_app_load_speed(2, 2995200);
	test_clock += 5 * MS;
	hakios_app_load_speed(2, 2995200 / 2);
	test_clock += 2 * MS;
	run(7, NULL, 0);
	hakios_app_load_speed(2, 2995200);
	test_clock += 5 * MS;
	CHECK(NEAR(app_load_us(app(&apps_of[1])->work >> 10), 750 + 5000 + 1000, 5), "%llu us", (unsigned long long)app_load_us(app(&apps_of[1])->work >> 10));
	hakios_app_load_speed(9, 1000);         /* (no such group: nothing) */
	/* another processor puts the speed up a moment after a switch, which is told of afterwards: that moment had the old one */
	hakios_app_load_speed(2, 2995200 / 4);
	test_clock += MS;
	const uint64_t work = app(&apps_of[1])->work, told = test_clock;
	run(7, t, 0);
	test_clock += 3 * US;
	hakios_app_load_speed(2, 2995200);
	hakios_app_load_switch(IDLE, 7, told + 1 * US, 0, &t->data, &nobody.data, NULL, &(uint64_t){ 0 });
	CHECK(NEAR((app(&apps_of[1])->work - work) >> 10, 250, 2), "a microsecond at a quarter: %llu", (unsigned long long)(app(&apps_of[1])->work - work) >> 10);
}

/* an app needs what its heaviest thread does, not all of them together, and lets go of it when that one rests */
static void
the_heaviest_thread(void)
{
	struct thread *heavy = thread(0, &apps_of[1]), *light = thread(1, &apps_of[1]);
	uint64_t need;

	phone();
	for (int i = 0; i < 100; i++) {
		run(7, heavy, 0);
		run(4, light, 0);
		test_clock += 1 * MS;
		run(4, NULL, 0);
		test_clock += 5 * MS;
		run(7, NULL, 0);
		test_clock += 2 * MS;
	}
	need = (uint32_t)app(&apps_of[1])->need * 1000ull >> 20;
	CHECK(need > 700 && need < 900 && load_of(light)->peak * 1000ull >> 20 < 250, "%llu, the light one %llu", (unsigned long long)need,
	    load_of(light)->peak * 1000ull >> 20);
	for (int i = 0; i < 40; i++) {
		run(4, light, 0);
		test_clock += 1 * MS;
		run(4, NULL, 0);
		test_clock += 7 * MS;
	}
	need = (uint32_t)app(&apps_of[1])->need * 1000ull >> 20;
	CHECK(need < 250 && need > 50, "the light one alone: %llu", (unsigned long long)need);
	/* the time by need: all of it somewhere, some in the upper steps, and the last 40 ms in the lower */
	uint64_t all = 0;
	for (unsigned s = 0; s < APP_LOAD_STEPS; s++) {
		all += app(&apps_of[1])->needed[s];
	}
	CHECK(all == app(&apps_of[1])->ran[1] + app(&apps_of[1])->ran[2] && app(&apps_of[1])->needed[6] > 100 * MS && app(&apps_of[1])->needed[1] > 0,
	    "%llu of %llu", (unsigned long long)all, (unsigned long long)(app(&apps_of[1])->ran[1] + app(&apps_of[1])->ran[2]));
}

/* a thread that works for another app from the middle of its run on: each has its part */
static void
another_group_while_it_runs(void)
{
	struct thread *t = thread(0, &apps_of[0]);
	uint64_t timeout = 0;

	phone();
	run(5, t, 0);
	test_clock += 3 * MS;
	t->data.thread_group_data = apps_of[1].data;
	hakios_app_load_update(THREAD_GROUP_UPDATE, 5, test_clock, 0, &t->data, &timeout);
	test_clock += 4 * MS;
	run(5, NULL, 0);
	CHECK(app(&apps_of[0])->ran[1] == 3 * MS && app(&apps_of[1])->ran[1] == 4 * MS, "%llu and %llu", (unsigned long long)app(&apps_of[0])->ran[1],
	    (unsigned long long)app(&apps_of[1])->ran[1]);
	/* told of a thread that does not run here, or of a time before the last: nothing */
	hakios_app_load_update(QUANTUM_EXPIRY, 5, test_clock + MS, 0, &t->data, &timeout);
	run(5, t, 0);
	hakios_app_load_update(QUANTUM_EXPIRY, 5, test_clock - 1, 0, &t->data, &timeout);
	hakios_app_load_update(QUANTUM_EXPIRY, 40, test_clock + MS, 0, &t->data, &timeout);
	run(5, NULL, 0);
	CHECK(app(&apps_of[1])->ran[1] == 4 * MS, "%llu", (unsigned long long)app(&apps_of[1])->ran[1]);
}

/* groups that go give their place back; one told of again keeps it; when there is no room they are counted together */
static void
groups_come_and_go(void)
{
	static struct group many[APP_LOAD_APPS + 2];
	struct app_load_app *place;
	struct thread *t = thread(0, &apps_of[1]);

	phone();
	run(7, t, 0);
	test_clock += MS;
	run(7, NULL, 0);
	place = app(&apps_of[1]);
	group_told(hakios_app_load_group_new, &apps_of[1], 0x100);
	CHECK(app(&apps_of[1]) == place && place->ran[2] == MS && place->id == 12 && place->flags == 0x100, "the same place, nothing lost");
	group_told(hakios_app_load_group_gone, &apps_of[1], 0);
	CHECK(app(&apps_of[1]) == NULL && place->used == 0, "gone");
	run(7, t, 0);                           /* (a group nobody told of: its thread's load is kept, and no app's) */
	test_clock += MS;
	run(7, NULL, 0);
	group_told(hakios_app_load_group_new, &apps_of[1], 0);
	CHECK(app(&apps_of[1]) == place && place->ran[2] == 0 && place->need == 0, "the place again, empty");
	for (unsigned i = 0; i < APP_LOAD_APPS + 2; i++) {
		many[i].id = 1000 + i;
		group_told(hakios_app_load_group_new, &many[i], 0);
	}
	CHECK(app(&many[APP_LOAD_APPS - 5]) != APP_LOAD_OTHERS && app(&many[APP_LOAD_APPS - 4]) == APP_LOAD_OTHERS &&
	    app(&many[APP_LOAD_APPS + 1]) == APP_LOAD_OTHERS, "the last six together");
	t = thread(1, &many[APP_LOAD_APPS]);
	run(7, t, 0);
	test_clock += 2 * MS;
	run(7, NULL, 0);
	CHECK(APP_LOAD_OTHERS->ran[2] == 2 * MS && strstr(shown(), "(others) ran 0 0 2000 0") != NULL, "%s", shown());
	group_told(hakios_app_load_group_gone, &many[APP_LOAD_APPS], 0);
	CHECK(APP_LOAD_OTHERS->ran[2] == 2 * MS, "the others stay");
	/* a kernel that gives a group less room than a pointer: left alone */
	struct thread_group_data small = { 5, apps_of[3].data, 4, 0 };
	apps_of[3].data[0] = NULL;
	hakios_app_load_group_new(&small);
	hakios_app_load_group_gone(&small);
	CHECK(apps_of[3].data[0] == NULL, "nothing written");
}

/* app_load_on=0: nothing is kept, and what ran when it was put on again is not guessed */
static void
switched_off(void)
{
	struct thread *t = thread(0, &apps_of[1]);

	phone();
	run(7, t, 0);
	test_clock += MS;
	app_load_on = 0;
	run(7, NULL, 0);
	run(7, t, 0);
	test_clock += 5 * MS;
	app_load_on = 1;
	run(7, NULL, 0);
	CHECK(app(&apps_of[1])->ran[2] == 0, "%llu", (unsigned long long)app(&apps_of[1])->ran[2]);
	run(7, t, 0);
	test_clock += MS;
	run(7, NULL, 0);
	CHECK(app(&apps_of[1])->ran[2] == MS, "from then on: %llu", (unsigned long long)app(&apps_of[1])->ran[2]);
}

/* before it is started, and on a processor whose group is not known */
static void
not_started(void)
{
	struct thread *t = thread(0, &apps_of[1]);
	struct sysctl_req req = { NULL, 0, NULL, 0, 0 };

	hakios_app_load_speed(1, 1000000);
	run(4, t, 0);
	run(4, NULL, 0);
	CHECK(app_load_sysctl(NULL, NULL, 0, &req) == ENOENT, "nothing to show");
	phone();
	run(4, t, 0);
	test_clock += MS;
	run(4, NULL, 0);
	app_load_cpus[4].group = -1;
	run(4, t, 0);
	test_clock += MS;
	run(4, NULL, 0);
	CHECK(app(&apps_of[1])->ran[1] == MS, "%llu", (unsigned long long)app(&apps_of[1])->ran[1]);
}

/* what is shown: a line an app, the busiest first, its name once it has one, its waits */
static void
report(void)
{
	struct thread *a = thread(0, &apps_of[0]), *b = thread(1, &apps_of[2]), *c = thread(2, &apps_of[3]);
	const char *text, *first, *second, *third;

	phone();
	for (int i = 0; i < 4; i++) {
		run(7, b, 0);
		run(4, a, i == 2 ? 300 * US : 0);
		run(0, c, 0);
		test_clock += 100 * US;
		run(0, NULL, 0);
		test_clock += 900 * US;
		run(4, NULL, 0);
		test_clock += MS;
		run(7, NULL, 0);
	}
	text = shown();
	first = strstr(text, "13 0 a_name_that_fills_all_32_letters ran 0 0 8000 0 work 8000 need ");
	second = strstr(text, "11 0 com.apple.backboardd ran 0 4000 0 0 work 3147 need ");
	third = strstr(text, "14 0 - ran 400 0 0 0 work 10");
	CHECK(first != NULL && second > first && third > second, "%s", text);
	CHECK(strstr(text, "switches 4 waited 300 most 300 stalled 0\n") != NULL && strstr(text, "a game") == NULL, "%s", text);
	CHECK(strncmp(text, "4 groups; at 1008000 us; 24 switches told, ", 43) == 0, "%s", text);
}

/* the speed told by one processor while others read: what a core gave never goes back, and none waits for ever */
static _Atomic int stop;

static void *
speeds(void *arg)
{
	for (unsigned i = 0; !stop; i++) {
		hakios_app_load_speed(2, i & 1 ? 2995200 : 806400);
		__atomic_add_fetch(&test_clock, 1000, __ATOMIC_SEQ_CST);
	}
	return arg;
}

static void
read_while_written(void)
{
	pthread_t writer;
	uint64_t before = 0;

	phone();
	pthread_create(&writer, NULL, speeds, NULL);
	for (int i = 0; i < 300000; i++) {
		const uint64_t now = test_time(), gave = app_load_gave(2, now);

		if (test_time() > now + 1000) {
			continue;               /* (this thread was held up over more than one change: longer than a switch takes) */
		}
		if (gave < before) {
			CHECK(gave >= before, "back by %llu", (unsigned long long)(before - gave));
			break;
		}
		before = gave;
	}
	stop = 1;
	pthread_join(writer, NULL);
}

/* a thread that works MS_OF of every EVERY milliseconds on CPU, for a while */
static void
works(uint32_t cpu, struct thread *t, uint64_t ms_of, uint64_t every, unsigned times)
{
	while (times-- > 0) {
		run(cpu, t, 0);
		later(ms_of * MS);
		run(cpu, NULL, 0);
		later((every - ms_of) * MS);
	}
}

/* nothing is asked for until the clocks go by it, nor when nothing is known of the apps */
static void
asks_when_asked_to(void)
{
	struct thread *t;

	phone();
	t = thread(0, &apps_of[1]);
	works(5, t, 4, 8, 4);
	CHECK(asked[5].times == 0 && timers_set == 0, "asked %u times, %u timers", asked[5].times, timers_set);
	app_load_on = 0;
	CHECK(!hakios_app_load_ask(true), "without the loads");
	works(5, t, 4, 8, 4);
	CHECK(asked[5].times == 0, "asked without the loads");
	app_load_on = 1;
	CHECK(hakios_app_load_ask(true), "not with them");
	run(5, t, 0);
	CHECK(asked[5].times == 1 && asked[5].group == 1 && asked[5].asks > 0, "asks %u of group %u", asked[5].asks, asked[5].group);
	run(5, NULL, 0);
	CHECK(asked[5].asks == 0, "an idle processor asks for %u", asked[5].asks);
	CHECK(!hakios_app_load_ask(false), "off");
	run(5, t, 0);
	CHECK(asked[5].times == 2, "and off again");
}

/* a light thread has the speed its app's heaviest needs, a quarter more; a small core, that of the thread alone */
static void
asks_for_its_app(void)
{
	struct thread *heavy, *light, *other;
	uint32_t need;

	phone();
	hakios_app_load_ask(true);
	gov_again_us = 0;
	heavy = thread(0, &apps_of[1]);
	light = thread(1, &apps_of[1]);
	other = thread(2, &apps_of[2]);
	works(7, heavy, 2, 8, 30);
	need = load_of(heavy)->peak;
	CHECK(need > APP_LOAD_FULL / 5 && need < APP_LOAD_FULL / 3, "2 ms of 8 on the fastest: %u", need);
	run(5, light, 0);
	CHECK(NEAR(asked[5].asks, need / 1000 * 1125, need / 12), "the light one asks for %u of its app's %u", asked[5].asks, need);
	run(5, other, 0);
	CHECK(asked[5].asks == 1, "another app's, new: %u", asked[5].asks);
	run(1, light, 0);
	CHECK(asked[1].asks < need / 10, "on a small core: its own: %u", asked[1].asks);
	run(1, NULL, 0);
	run(5, heavy, 0);
	CHECK(NEAR(asked[5].asks, need / 1000 * 1125, need / 12), "the heavy one: %u", asked[5].asks);
	run(5, NULL, 0);
	later(640 * MS);
	run(5, light, 0);
	CHECK(asked[5].asks < need / 100, "long after: %u", asked[5].asks);
}

/* the kernel's threads, and the background daemons', have nothing to do with each other */
static void
shared_groups_are_apart(void)
{
	static struct group kernel = { 0, "system", { NULL } };
	struct thread *heavy, *light;

	phone();
	group_told(hakios_app_load_group_new, &kernel, 0);
	hakios_app_load_ask(true);
	heavy = thread(0, &kernel);
	light = thread(1, &kernel);
	works(7, heavy, 4, 8, 20);
	run(5, light, 0);
	CHECK(asked[5].asks == 1, "a light thread of the kernel's asks for %u", asked[5].asks);
	run(5, heavy, 0);
	CHECK(asked[5].asks > APP_LOAD_FULL / 2, "the heavy one for %u", asked[5].asks);
}

/* one that still runs half a frame later asks for half as much again, up to the top, and then no more */
static void
asks_again(void)
{
	struct thread *t;
	uint32_t first;
	unsigned times;

	phone();
	hakios_app_load_ask(true);
	gov_again_us = 4000;
	t = thread(0, &apps_of[1]);
	works(7, t, 1, 8, 20);
	run(7, t, 0);
	first = asked[7].asks;
	times = asked[7].times;
	later(4 * MS - 1);
	CHECK(asked[7].times == times, "asked again before its time");
	later(1);
	CHECK(asked[7].times == times + 1 && NEAR(asked[7].asks, first / 2 * 3, 2), "after 4 ms %u, then %u", first, asked[7].asks);
	later(4 * MS);
	CHECK(NEAR(asked[7].asks, first / 4 * 9, 6), "after 8 ms %u", asked[7].asks);
	later(20 * MS);
	CHECK(asked[7].asks == APP_LOAD_FULL, "and then the top: %u", asked[7].asks);
	times = asked[7].times;
	later(100 * MS);
	CHECK(asked[7].times == times && timers[7] == 0, "%u more at the top, the timer %s", asked[7].times - times, timers[7] ? "on" : "off");
	/* a medium core's top is less than all */
	run(5, thread(1, &apps_of[2]), 0);
	later(200 * MS);
	CHECK(timers[5] == 0, "a timer goes on on a medium core at its top");
}

/* an app that draws is waited for: its threads ask for more after a quarter of the time, for a while after each of its frames */
static void
asks_sooner_if_it_draws(void)
{
	struct thread *draws, *helps, *other;
	unsigned times;

	phone();
	hakios_app_load_ask(true);
	gov_again_us = 8000;
	draws = thread(0, &apps_of[1]);
	helps = thread(1, &apps_of[1]);
	other = thread(2, &apps_of[2]);
	works(7, draws, 1, 8, 20);
	works(5, other, 1, 8, 20);
	fake_cpu = 7;
	run(7, draws, 0);
	times = asked[7].times;
	later(MS);
	hakios_app_load_draws();
	CHECK(interrupts, "interrupts left off");
	later(2 * MS - 1);
	CHECK(asked[7].times == times, "asked again before its time");
	later(1);
	CHECK(asked[7].times == times + 1, "2 ms after its frame's beginning, its first: %u", asked[7].times - times);
	later(2 * MS);
	CHECK(asked[7].times == times + 2, "and 2 ms later: %u", asked[7].times - times);
	run(7, NULL, 0);
	run(5, helps, 0);
	times = asked[5].times;
	later(2 * MS);
	CHECK(asked[5].times == times + 1, "another thread of the app's: %u", asked[5].times - times);
	run(5, other, 0);
	times = asked[5].times;
	later(8 * MS - 1);
	CHECK(asked[5].times == times, "another app's, that draws nothing: %u", asked[5].times - times);
	later(1);
	CHECK(asked[5].times == times + 1, "a frame's time later: %u", asked[5].times - times);
	run(5, NULL, 0);
	later(100 * MS);
	run(5, helps, 0);
	times = asked[5].times;
	later(7 * MS);
	CHECK(asked[5].times == times, "long after its last frame: %u", asked[5].times - times);
	run(5, NULL, 0);
	/* what the window server's thread is to be done by stands */
	run(7, draws, 0);
	(void)hakios_app_load_frame(draws->state, true, APP_LOAD_FULL / 4, test_clock + 6 * MS);
	hakios_app_load_draws();
	times = asked[7].times;
	later(5 * MS);
	CHECK(asked[7].times == times, "a frame with a time of its own: %u", asked[7].times - times);
}

/* threads that take turns on a small core and a medium one: none is heavy by itself, the medium core is full */
static void
fills_a_core(void)
{
	struct thread *t[3];

	phone();
	for (uint32_t i = 0; i < 3; i++) {
		t[i] = thread(i, &apps_of[i]);
	}
	for (uint32_t i = 0; i < 60; i++) {
		run(5, t[i % 3], 0);
		run(1, t[(i + 1) % 3], 0);
		later(10 * MS);
	}
	run(5, t[0], 0);
	CHECK(!hakios_app_load_is_heavy(t[0]->state) && !hakios_app_load_is_heavy(t[1]->state) && !hakios_app_load_is_heavy(t[2]->state),
	    "of the threads: %u %u %u of %u", load_of(t[0])->mean, load_of(t[1])->mean, load_of(t[2])->mean, app_load_heavy);
	CHECK(hakios_app_load_fills(5), "the medium core: %u of %u", app_load_cpus[5].own.mean, app_load_heavy);
	CHECK(!hakios_app_load_fills(1) && !hakios_app_load_fills(7) && !hakios_app_load_fills(99), "the small one, one that is idle, and none");
	app_load_on = 0;
	CHECK(!hakios_app_load_fills(5), "nothing is known without the loads");
	app_load_on = 1;
	run(5, NULL, 0);
	CHECK(!hakios_app_load_fills(5), "it is idle");
	run(5, t[0], 0);
	later(MS);
	run(5, t[1], 0);
	CHECK(hakios_app_load_fills(5), "after a moment of that");
	run(5, NULL, 0);
	for (uint32_t i = 0; i < 40; i++) {
		works(5, t[i % 3], 4, 8, 1);
	}
	run(5, t[0], 0);
	later(MS);
	run(5, t[1], 0);
	CHECK(!hakios_app_load_fills(5), "half of its time: %u of %u", app_load_cpus[5].own.mean, app_load_heavy);
}

/* short runs do not each set a timer, and the one there is goes by when the thread that runs then began */
static void
one_timer_for_many(void)
{
	struct thread *a, *b;
	unsigned times;

	phone();
	hakios_app_load_ask(true);
	gov_again_us = 4000;
	a = thread(0, &apps_of[1]);
	b = thread(1, &apps_of[2]);
	for (int i = 0; i < 100; i++) {
		run(5, i % 2 ? a : b, 0);
		later(MS / 10);
	}
	CHECK(timers_set <= 5, "%u timers set for 100 switches in 10 ms", timers_set);
	CHECK(os_atomic_load(&app_load_agains, relaxed) == 0, "more asked for after 0.1 ms");
	run(5, a, 0);
	times = asked[5].times;
	later(4 * MS + MS / 2);
	CHECK(asked[5].times > times, "but not for one that goes on");
	run(5, NULL, 0);
	times = asked[5].times;
	later(20 * MS);
	CHECK(asked[5].times == times && timers[5] == 0, "nothing for an idle processor");
}

/* a time slice over, a load that has grown: more, never less than it had */
static void
a_slice_asks_no_less(void)
{
	struct thread *t;
	uint64_t timeout = 0;
	uint32_t had;

	phone();
	hakios_app_load_ask(true);
	t = thread(0, &apps_of[1]);
	run(7, t, 0);
	later(13 * MS);
	had = app_load_cpus[7].asks;
	hakios_app_load_update(QUANTUM_EXPIRY, 7, test_clock, 0, &t->data, &timeout);
	CHECK(app_load_cpus[7].asks >= had && app_load_cpus[7].asks > APP_LOAD_FULL / 2, "%u after %u", app_load_cpus[7].asks, had);
	/* what it asked for because it is not done stands, though its load does not say so yet */
	gov_again_us = 1000;
	t = thread(1, &apps_of[2]);
	run(7, NULL, 0);
	hakios_app_load_speed(2, tops[2] / 20);
	works(7, t, 1, 8, 20);
	run(7, t, 0);
	later(5 * MS);
	had = app_load_cpus[7].asks;
	hakios_app_load_update(QUANTUM_EXPIRY, 7, test_clock, 0, &t->data, &timeout);
	CHECK(app_load_cpus[7].asks == had && app_load_wants(&app_load_cpus[7], load_of(t), test_clock) < had, "%u after %u",
	    app_load_cpus[7].asks, had);
}

/* a frame's work: its thread has the speed it is told, the app's others their own; and the work is told whatever speed it had */
static void
frames_have_their_own(void)
{
	struct thread *draws, *other;
	uint64_t before, work;

	phone();
	hakios_app_load_ask(true);
	gov_again_us = 0;
	draws = thread(0, &apps_of[0]);
	other = thread(1, &apps_of[0]);
	works(7, draws, 5, 8, 20);
	fake_cpu = 7;
	run(7, draws, 0);
	later(MS);
	before = hakios_app_load_frame(draws->state, true, APP_LOAD_FULL / 3, 0).did;
	CHECK(asked[7].asks == APP_LOAD_FULL / 3 && asked[7].how == APP_LOAD_ASK_FRAME, "at a frame's work: %u", asked[7].asks);
	later(2 * MS);
	hakios_app_load_speed(2, tops[2] / 2);
	later(2 * MS);
	run(7, NULL, 0);                        /* (it waits, and that is no work) */
	later(3 * MS);
	run(5, other, 0);
	CHECK(asked[5].asks == 1, "another thread of the window server's: %u", asked[5].asks);
	run(5, NULL, 0);
	run(7, draws, 0);
	CHECK(asked[7].asks == APP_LOAD_FULL / 3 && asked[7].how == APP_LOAD_ASK_LOOSE, "back at it: %u", asked[7].asks);
	work = hakios_app_load_frame(draws->state, false, APP_LOAD_FULL / 4, 0).did - before;
	CHECK(NEAR(work, 3ull * MS * APP_LOAD_FULL, 3ull * MS * APP_LOAD_FULL / 1000), "2 ms at the top and 2 at half of it: %llu ms",
	    (unsigned long long)(work / MS >> 20));
	CHECK(asked[7].asks > APP_LOAD_FULL / 3 && asked[7].how == APP_LOAD_ASK_LOOSE, "done: its load's: %u", asked[7].asks);
	run(7, NULL, 0);
	run(7, draws, 0);
	CHECK(asked[7].how == APP_LOAD_ASK_LOOSE, "and nothing of it is held for others");
	gov_again_us = 1000;
	(void)hakios_app_load_frame(draws->state, true, APP_LOAD_FULL / 4, 0);
	later(MS + MS / 2);
	CHECK(asked[7].asks > APP_LOAD_FULL / 4 && asked[7].how == APP_LOAD_ASK_LOOSE, "nor when it takes longer: %u", asked[7].asks);
	(void)hakios_app_load_frame(draws->state, true, 0, 0);
	CHECK(asked[7].asks > APP_LOAD_FULL / 4 && asked[7].how == APP_LOAD_ASK_LOOSE, "a frame of which nothing is known: %u", asked[7].asks);
	run(5, other, 0);
	CHECK(asked[5].how == APP_LOAD_ASK_HELD, "another thread's is");
	CHECK(interrupts, "interrupts left off");
}

/* the thread with the frames leaves its core: its group goes down at once, unless it only waits in the middle of one */
static void
frames_leave_nothing(void)
{
	struct thread *draws, *other;

	phone();
	hakios_app_load_ask(true);
	draws = thread(0, &apps_of[0]);
	other = thread(1, &apps_of[1]);
	fake_cpu = 7;
	settled[2] = 0;
	run(7, draws, 0);
	(void)hakios_app_load_frame(draws->state, true, APP_LOAD_FULL / 4, test_clock + 6 * MS);
	later(MS);
	run(7, NULL, 0);
	run(7, draws, 0);
	CHECK(settled[2] == 0, "it waits for something");
	later(MS);
	(void)hakios_app_load_frame(draws->state, false, 0, 0);
	CHECK(settled[2] == 0, "done, and it still runs");
	run(7, NULL, 0);
	CHECK(settled[2] == 1 && asked[7].asks == 0, "it is idle: %u", settled[2]);
	run(7, draws, 0);
	run(7, other, 0);
	CHECK(settled[2] == 2 && asked[7].asks != 0, "another thread goes on there: %u", settled[2]);
	run(7, NULL, 0);
	CHECK(settled[2] == 2, "that one's going is as ever");
}

/* a frame asks for more once it should have been done, not before; whoever has the core after it does as ever */
static void
frames_have_their_time(void)
{
	struct thread *draws, *other;
	unsigned times;

	phone();
	hakios_app_load_ask(true);
	gov_again_us = 2000;
	draws = thread(0, &apps_of[0]);
	other = thread(1, &apps_of[1]);
	fake_cpu = 7;
	run(7, draws, 0);
	(void)hakios_app_load_frame(draws->state, true, APP_LOAD_FULL / 4, test_clock + 20 * MS);
	times = asked[7].times;
	later(3 * MS);
	run(7, NULL, 0);
	later(MS);
	run(7, draws, 0);                       /* (it waited for something, and goes on) */
	times = asked[7].times;
	later(15 * MS);
	CHECK(asked[7].times == times && asked[7].asks == APP_LOAD_FULL / 4, "more after 19 of its 20 ms: %u", asked[7].asks);
	later(2 * MS);
	CHECK(asked[7].asks == APP_LOAD_FULL, "not the top after 21: %u", asked[7].asks);
	run(7, NULL, 0);
	run(7, draws, 0);
	CHECK(asked[7].asks == APP_LOAD_FULL, "late, it blocks and goes on: %u", asked[7].asks);
	run(7, NULL, 0);
	run(7, draws, 0);
	(void)hakios_app_load_frame(draws->state, true, APP_LOAD_FULL / 4, test_clock + 20 * MS);
	run(7, other, 0);
	times = asked[7].times;
	later(3 * MS);
	CHECK(asked[7].times > times, "the next thread waits for the frame's time");
	run(7, draws, 0);
	(void)hakios_app_load_frame(draws->state, false, 0, 0);
	times = asked[7].times;
	later(3 * MS);
	CHECK(asked[7].times > times, "and so does the thread itself, done with it");
}

/* the time a core stands still for the memory: apart from the work, and from the load where that is wanted */
static void
stalls_are_no_work(void)
{
	struct thread *t[3];
	struct hakios_app_load_work did[3];
	uint32_t peak[3];

	phone();
	for (uint32_t how = 0; how < 3; how++) {
		t[how] = thread((int)how, &apps_of[how]);
		app_load_counting = true;
		gov_stalls = how;
		run(7, t[how], 0);
		later(4 * MS);
		core_stalls += 3 * MS;
		run(7, NULL, 0);
		later(4 * MS);
		core_stalls += 4 * MS;               /* (nobody's) */
		run(7, t[how], 0);
		later(4 * MS);
		core_stalls += 3 * MS;
		run(7, NULL, 0);
		did[how] = (struct hakios_app_load_work){ load_of(t[how])->did, load_of(t[how])->stalled };
		peak[how] = load_of(t[how])->peak;
	}
	CHECK(did[0].stalled == 0 && NEAR(did[0].did >> 20, 8ull * MS, MS / 100), "not looked at: %llu", (unsigned long long)did[0].did >> 20);
	CHECK(NEAR(did[1].stalled, 6ull * MS, MS / 100) && NEAR(did[1].did >> 20, 2ull * MS, MS / 100), "6 of 8 ms: %llu, and %llu of work",
	    (unsigned long long)did[1].stalled, (unsigned long long)did[1].did >> 20);
	CHECK(peak[1] == peak[0], "the load as it was: %u, %u", peak[1], peak[0]);
	CHECK(did[2].did == did[1].did && NEAR(peak[2], peak[0] / 4, peak[0] / 100), "a quarter of the load too: %u of %u", peak[2], peak[0]);
	CHECK(NEAR(os_atomic_load(&app_load_of(apps_of[1].data)->stalled, relaxed), 6ull * MS, MS / 100), "the app's");
}

/* who needs the fastest core: a thread that fills a medium one at its top, over time; not one with some ms in each frame */
static void
heavy_threads(void)
{
	struct thread *t, *u, *v, *w;

	phone();
	t = thread(0, &apps_of[1]);
	CHECK(!hakios_app_load_is_heavy(t->state), "a new one");
	run(5, t, 0);
	later(100 * MS);
	run(5, NULL, 0);
	CHECK(!hakios_app_load_is_heavy(t->state) && load_of(t)->peak >= app_load_heavy, "after 100 ms of work: %u of %u", load_of(t)->mean, app_load_heavy);
	run(5, t, 0);
	CHECK(!hakios_app_load_runs_heavy(5), "nor is it as it runs");
	later(110 * MS);
	run(5, t, 0);
	CHECK(hakios_app_load_is_heavy(t->state) && hakios_app_load_runs_heavy(5), "after 210: %u of %u", load_of(t)->mean, app_load_heavy);
	run(5, NULL, 0);
	CHECK(!hakios_app_load_runs_heavy(5), "nothing runs there");
	run(7, t, 0);
	CHECK(hakios_app_load_runs_heavy(7) && !hakios_app_load_runs_heavy(5) && !hakios_app_load_runs_heavy(99), "there it does");
	later(100 * MS);
	run(7, NULL, 0);
	CHECK(hakios_app_load_is_heavy(t->state), "and on the fastest");
	app_load_on = 0;
	CHECK(!hakios_app_load_is_heavy(t->state), "nothing is known without the loads");
	app_load_on = 1;
	works(7, t, 1, 8, 12);
	CHECK(!hakios_app_load_is_heavy(t->state), "no more, 0.1 s after its work was light: %u of %u", load_of(t)->mean, app_load_heavy);
	u = thread(1, &apps_of[1]);
	works(5, u, 6, 8, 50);
	CHECK(!hakios_app_load_is_heavy(u->state), "three quarters of a medium core: %u of %u", load_of(u)->mean, app_load_heavy);
	v = thread(2, &apps_of[2]);
	run(1, v, 0);
	later(500 * MS);
	run(1, NULL, 0);
	CHECK(!hakios_app_load_is_heavy(v->state), "all of a small one");
	/* an app's main thread at the top of the fastest core: half of each frame, and one of 40 ms now and then */
	w = thread(3, &apps_of[2]);
	for (int i = 0; i < 6; i++) {
		works(7, w, 4, 8, 20);
		CHECK(!hakios_app_load_is_heavy(w->state), "half of each frame: %u of %u", load_of(w)->mean, app_load_heavy);
		works(7, w, 40, 48, 1);
		CHECK(!hakios_app_load_is_heavy(w->state) && load_of(w)->peak >= app_load_heavy, "and one that takes 40: %u, the peak %u",
		    load_of(w)->mean, load_of(w)->peak);
	}
	/* a game's that has the core for 7 ms of each 8 */
	works(7, w, 7, 8, 60);
	CHECK(hakios_app_load_is_heavy(w->state), "nearly all the time: %u of %u", load_of(w)->mean, app_load_heavy);
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "fades", fades }, { "capacities", capacities }, { "works_all_the_time", works_all_the_time }, { "works_in_frames", works_in_frames },
		{ "speed_in_the_middle", speed_in_the_middle }, { "the_heaviest_thread", the_heaviest_thread },
		{ "another_group_while_it_runs", another_group_while_it_runs }, { "groups_come_and_go", groups_come_and_go },
		{ "switched_off", switched_off }, { "not_started", not_started }, { "report", report }, { "read_while_written", read_while_written },
		{ "asks_when_asked_to", asks_when_asked_to }, { "asks_for_its_app", asks_for_its_app },
		{ "shared_groups_are_apart", shared_groups_are_apart }, { "asks_again", asks_again }, { "asks_sooner_if_it_draws", asks_sooner_if_it_draws }, { "fills_a_core", fills_a_core }, { "one_timer_for_many", one_timer_for_many },
		{ "a_slice_asks_no_less", a_slice_asks_no_less }, { "frames_have_their_own", frames_have_their_own }, { "heavy_threads", heavy_threads },
		{ "frames_have_their_time", frames_have_their_time }, { "frames_leave_nothing", frames_leave_nothing }, { "stalls_are_no_work", stalls_are_no_work },
	};

	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			printf("%s\n", scenarios[i].name);
		}
		return 0;
	}
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			if (freopen("/dev/null", "w", stdout) == NULL) {
				return 2;
			}
			scenarios[i].run();
			fprintf(stderr, "%-20s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
