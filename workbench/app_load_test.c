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
static uint64_t test_time(void) { return *(volatile uint64_t *)&test_clock; }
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
	CHECK(strstr(text, "switches 4 waited 300 most 300\n") != NULL && strstr(text, "a game") == NULL, "%s", text);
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

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "fades", fades }, { "capacities", capacities }, { "works_all_the_time", works_all_the_time }, { "works_in_frames", works_in_frames },
		{ "speed_in_the_middle", speed_in_the_middle }, { "the_heaviest_thread", the_heaviest_thread },
		{ "another_group_while_it_runs", another_group_while_it_runs }, { "groups_come_and_go", groups_come_and_go },
		{ "switched_off", switched_off }, { "not_started", not_started }, { "report", report }, { "read_while_written", read_while_written },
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
