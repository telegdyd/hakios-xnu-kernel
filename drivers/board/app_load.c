/*
 * What each app asks of the processor cores, known at every switch of a thread.
 *
 * XNU keeps every app and daemon's threads in a thread group of its own, and tells a performance controller of each switch of
 * threads, with the groups they are in (sched_perfcontrol_csw_t). On an iPhone that controller is Apple's CLPC: it keeps a load for
 * each group and sets clocks and cores by it. This is ours: the loads (kern.hakios.app_load), and from them what each thread asks
 * of the core it gets (below, "What a thread asks for"), which board/cpufreq.c sets the clocks by with gov_by_app=1.
 *
 *   app_load=0     (boot-arg, sysctl kern.hakios.app_load_on) nothing is kept
 *
 * A thread's load is what it did, over the time it had: a share of the fastest core at its top speed, whatever core and speed it
 * had meanwhile (board/app_load_core.h). An app needs the most that one of its threads does: a thread cannot be shared
 * out over two cores, so that one says how fast a core has to be. How much its threads do together is told as well.
 *
 * The callbacks run with interrupts off, in the middle of a switch: no lock is taken in them, nothing is allocated, and what
 * two processors add to one group at the same time is added atomically.
 */
#include <kern/clock.h>
#include <kern/cpu_number.h>
#include <kern/locks.h>
#include <kern/startup.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <os/atomic_private.h>
#include <pexpert/pexpert.h>
#include <sys/sysctl.h>
#include <sys/systm.h>

#include "app_load.h"
#include "app_load_core.h"
#include "kernel.h"
#include "board.h"
#include "log.h"

#define APP_LOAD_GROUPS         HAKIOS_CPU_GROUPS
#define APP_LOAD_CPUS           16
#define APP_LOAD_APPS           768             /* thread groups: some 400 on a phone in use; those without room are counted together */
#define APP_LOAD_SHOWN          48
#define APP_LOAD_STEPS          8               /* the time an app ran by what it needed then, in eighths of the fastest core */
#define APP_LOAD_NAME           32              /* THREAD_GROUP_MAXNAME (osfmk/kern/thread_group.h) */
#define APP_LOAD_SHARED         6               /* the ids up to THREAD_GROUP_CELLULAR (the same): the kernel's threads', the background daemons' */

struct app_load_app {
	_Atomic uint32_t used;
	uint32_t flags;                         /* THREAD_GROUP_FLAGS_*, when it was made */
	uint32_t apart;                         /* 1: its threads have nothing to do with each other (app_load_wants()) */
	uint64_t id;
	_Atomic uint64_t need;                  /* its heaviest thread's peak, fading: the time in ms << 32 | the load */
	_Atomic uint64_t drew;                  /* when it last told of a frame of its own; 0: never */
	_Atomic uint64_t ran[APP_LOAD_GROUPS];  /* ticks on each group of cores, since the boot */
	_Atomic uint64_t work;                  /* ticks x capacity (of 1024) */
	_Atomic uint64_t needed[APP_LOAD_STEPS];
	_Atomic uint64_t stalled;               /* ticks of RAN its cores stood still for the memory */
	_Atomic uint64_t waited;                /* ticks its threads were ready to run and did not */
	_Atomic uint32_t waited_most;
	_Atomic uint32_t switches;
	char name[APP_LOAD_NAME];
};
static struct app_load_app apps[APP_LOAD_APPS + 1];     /* (the last: the ones there was no room for) */
#define APP_LOAD_OTHERS         (&apps[APP_LOAD_APPS])

/* what runs on each processor; its own alone, interrupts off */
static struct app_load_cpu {
	struct app_load_app *app;
	uint64_t thread;                        /* 0: the idle thread, or not known */
	uint64_t since;
	uint64_t gave;                          /* its group's app_load_speeds[].gave at that time */
	int8_t group;                           /* of cores; -1: not known */
	_Atomic uint32_t heavy;                 /* 1: hakios_app_load_is_heavy(), of what runs there; read by the others, as a hint */
	struct app_load_thread own;             /* the load of all that ran there, one after the other */
	_Atomic uint32_t full;                  /* 1: its mean is a heavy thread's (hakios_app_load_fills()), and it is not idle */
	uint64_t calls, took;                   /* what the callbacks themselves cost */
	uint32_t asks;                          /* what the thread has asked for, as the core's row gives it; 0: nothing */
	int how;                                /* APP_LOAD_ASK_* */
	bool timed;                             /* AGAIN is when a frame is to be done: late, it has the top */
	uint64_t again, timer;                  /* when it asks for more if it still runs, and when the processor's timer goes; 0: not */
	uint32_t cycles, stalls;                /* the core's own counts at SINCE; 32 bits: a run is charged every time slice */
} __attribute__((aligned(128))) app_load_cpus[APP_LOAD_CPUS];

/*
 * What a core of each group gives (of APP_LOAD_FULL) and has given since the start, in capacity x ticks, so that what a thread had
 * is the difference of two readings, however often the speed changed meanwhile. One writer (hakios_app_load_speed()); a
 * reader that finds one at work, or the number changed, reads again.
 */
static struct app_load_speed {
	_Atomic uint32_t number;                /* odd: being written */
	uint32_t capacity, before;              /* now, and until AT */
	uint64_t at, gave;
	uint32_t per_mhz;
} __attribute__((aligned(128))) app_load_speeds[APP_LOAD_GROUPS];

static uint64_t app_load_best, app_load_half, app_load_peak_half, app_load_ms;
static uint32_t app_load_heavy = UINT32_MAX;    /* hakios_app_load_is_heavy() */
static int app_load_small = -1;                 /* the group of small cores: at its top less than half of the fastest */
static bool app_load_started, app_load_asking, app_load_counting;

/*
 * The time a core stands still for the memory, from its own performance monitors (Arm's PMUv3): its cycles, and those of them in which it
 * could do nothing because it waited for memory beyond its own caches (STALL_BACKEND_MEM, in the last event counter; which each core says
 * itself that it counts). They forget everything as the core powers down, so whoever begins on it has them on again.
 * Work is what a faster clock shortens; such waiting is not, and with it counted in, a frame drawn at the top speed seemed to need that.
 *   gov_stalls=0   (sysctl) as if they were not there; 1: a frame's waiting is no work of it; 2: nor is any thread's, in its load
 *
 * (Arm's activity monitors count the same by themselves. The firmware of the SM8450 has them closed: the first look was an undefined
 * instruction. uibench's counters, board/hakios_pmu.c, take these over while they are on: what is told then is wrong, and small.)
 */
#ifndef APP_LOAD_CYCLES
#define APP_LOAD_PMU(reg)       __builtin_arm_rsr64(#reg)
#define APP_LOAD_PMU_SET(reg, value) __builtin_arm_wsr64(#reg, (uint64_t)(value))
#define APP_LOAD_EVENT          0x4005u                 /* STALL_BACKEND_MEM */
#define APP_LOAD_COUNTERS       (1u << 31 | 1u << 5)    /* the cycles, and event counter 5: PMCNTENSET_EL0 */
#define APP_LOAD_CYCLES()       ((uint32_t)APP_LOAD_PMU(PMCCNTR_EL0))
#define APP_LOAD_STALLS()       ((uint32_t)APP_LOAD_PMU(PMEVCNTR5_EL0))

/* (PMCEID0_EL0 has the events from 0x4000 on in its upper half; PMCR_EL0's N is how many counters there are) */
static inline bool
app_load_has_counters(void)
{
	return (APP_LOAD_PMU(PMCEID0_EL0) >> (32 + (APP_LOAD_EVENT & 0x1f)) & 1) != 0 && (APP_LOAD_PMU(PMCR_EL0) >> 11 & 0x1f) >= 6;
}

static inline void
app_load_counters_on(void)
{
	if ((APP_LOAD_PMU(PMCNTENSET_EL0) & APP_LOAD_COUNTERS) == APP_LOAD_COUNTERS && (APP_LOAD_PMU(PMCR_EL0) & 1) != 0) {
		return;
	}
	APP_LOAD_PMU_SET(PMEVTYPER5_EL0, APP_LOAD_EVENT);
	APP_LOAD_PMU_SET(PMCCFILTR_EL0, 0);
	APP_LOAD_PMU_SET(PMINTENCLR_EL1, APP_LOAD_COUNTERS);
	APP_LOAD_PMU_SET(PMCR_EL0, APP_LOAD_PMU(PMCR_EL0) | 1u << 6 | 1u);      /* (LC: the cycles in 64 bits; E: on) */
	APP_LOAD_PMU_SET(PMCNTENSET_EL0, APP_LOAD_COUNTERS);
	__builtin_arm_isb(0xf);
}
#endif
static uint32_t gov_stalls = 1;
static uint32_t app_load_on = 1;
const uint32_t hakios_app_load_state_size = sizeof(struct app_load_thread);

SYSCTL_DECL(_kern_hakios);
SYSCTL_UINT(_kern_hakios, OID_AUTO, app_load_on, CTLFLAG_RW | CTLFLAG_LOCKED, &app_load_on, 0,
    "1: what each app asks of the cores is kept, at every switch of a thread (kern.hakios.app_load); 0: not");

/* what a core of GROUP has given up to NOW, which may be a moment before a change another processor has just made */
static uint64_t
app_load_gave(uint32_t group, uint64_t now)
{
	const struct app_load_speed *s = &app_load_speeds[group];

	for (;;) {
		const uint32_t number = os_atomic_load(&s->number, acquire);
		const uint64_t gave = now >= s->at ? s->gave + (now - s->at) * s->capacity : s->gave - (s->at - now) * s->before;

		os_atomic_thread_fence(acquire);
		if ((number & 1) == 0 && os_atomic_load(&s->number, relaxed) == number) {
			return gave;
		}
	}
}

void
hakios_app_load_speed(uint32_t group, uint32_t khz)
{
	struct app_load_speed *s;
	uint64_t now;
	boolean_t interrupts;

	if (!app_load_started || group >= APP_LOAD_GROUPS) {
		return;
	}
	s = &app_load_speeds[group];
	/* (interrupts off: a switch on this processor in between would wait for the number to be even for ever) */
	interrupts = ml_set_interrupts_enabled(FALSE);
	now = mach_absolute_time();
	os_atomic_inc(&s->number, relaxed);
	os_atomic_thread_fence(release);
	s->gave += (now - s->at) * s->capacity;
	s->at = now;
	s->before = s->capacity;
	s->capacity = app_load_capacity(khz, s->per_mhz, app_load_best);
	os_atomic_inc(&s->number, release);
	ml_set_interrupts_enabled(interrupts);
}

void
hakios_app_load_start(const int8_t *group_of, uint32_t cpus, const uint32_t *khz, const uint32_t *top_khz, const uint16_t *per_mhz,
    uint32_t groups)
{
	const uint64_t now = mach_absolute_time();

	PE_parse_boot_argn("app_load", &app_load_on, sizeof(app_load_on));
	nanoseconds_to_absolutetime(NSEC_PER_MSEC, &app_load_ms);
	nanoseconds_to_absolutetime(APP_LOAD_HALF_MS * NSEC_PER_MSEC, &app_load_half);
	nanoseconds_to_absolutetime(APP_LOAD_PEAK_HALF_MS * NSEC_PER_MSEC, &app_load_peak_half);
	groups = MIN(groups, APP_LOAD_GROUPS);
	for (uint32_t g = 0; g < groups; g++) {
		app_load_speeds[g].per_mhz = per_mhz[g] != 0 ? per_mhz[g] : 1024;
		app_load_best = MAX(app_load_best, (uint64_t)top_khz[g] * app_load_speeds[g].per_mhz);
	}
	for (uint32_t g = 0; g < groups; g++) {
		app_load_speeds[g].at = now;
		app_load_speeds[g].capacity = app_load_capacity(khz[g], app_load_speeds[g].per_mhz, app_load_best);
		app_load_speeds[g].before = app_load_speeds[g].capacity;
		if (top_khz[g] != 0 && app_load_capacity(top_khz[g], app_load_speeds[g].per_mhz, app_load_best) < APP_LOAD_FULL / 2) {
			app_load_small = (int)g;
		}
	}
	for (uint32_t cpu = 0; cpu < APP_LOAD_CPUS; cpu++) {
		app_load_cpus[cpu].group = cpu < cpus && group_of[cpu] < (int)groups ? group_of[cpu] : -1;
	}
	/* (7/8 of the most the next kind of core does: as much as a thread shows there that works all the time, after three half-lives) */
	for (uint32_t g = 0, next = 0; g < groups; g++) {
		const uint32_t most = top_khz[g] != 0 ? app_load_capacity(top_khz[g], app_load_speeds[g].per_mhz, app_load_best) : 0;

		next = most < APP_LOAD_FULL ? MAX(next, most) : next;
		app_load_heavy = next != 0 ? next / 8 * 7 : UINT32_MAX;
	}
	APP_LOAD_OTHERS->apart = 1;
	app_load_counting = hakios_board() != NULL && hakios_board()->cpufreq.performance_monitors && app_load_has_counters();
	app_load_started = true;
}

/* ---- the scheduler's side ------------------------------------------------------------------------ */

/* the app of a thread group, which the group's own data points to (XNU gives each 16 bytes) */
static struct app_load_app *
app_load_of(void *group_data)
{
	return group_data != NULL ? *(struct app_load_app **)group_data : NULL;
}

/* (for every group there is, too, each time callbacks are registered: one that has its place keeps it) */
void
hakios_app_load_group_new(thread_group_data_t group)
{
	struct app_load_app **place = group->thread_group_data;

	if (group->thread_group_size < sizeof(*place) || *place != NULL) {
		return;
	}
	*place = APP_LOAD_OTHERS;
	for (uint32_t i = 0; i < APP_LOAD_APPS; i++) {
		struct app_load_app *a = &apps[i];

		if (os_atomic_load(&a->used, relaxed) == 0 && os_atomic_cmpxchg(&a->used, 0, 1, acquire)) {
			memset((char *)a + offsetof(struct app_load_app, flags), 0, sizeof(*a) - offsetof(struct app_load_app, flags));
			a->id = group->thread_group_id;
			a->flags = group->thread_group_flags;
			a->apart = group->thread_group_id <= APP_LOAD_SHARED;
			*place = a;
			break;
		}
	}
}

void
hakios_app_load_group_gone(thread_group_data_t group)
{
	struct app_load_app **place = group->thread_group_data;

	if (group->thread_group_size >= sizeof(*place) && *place != NULL) {
		if (*place != APP_LOAD_OTHERS) {
			os_atomic_store(&(*place)->used, 0, release);
		}
		*place = NULL;
	}
}

/* the thread that runs on C has run until NOW: to its load, and to its app's */
static void
app_load_charge(struct app_load_cpu *c, struct app_load_thread *t, uint64_t now)
{
	struct app_load_app *a = c->app;
	uint64_t ticks, gave, did, need, ms, stalled = 0;
	uint32_t load;

	if (now <= c->since) {
		return;
	}
	ticks = now - c->since;
	gave = app_load_gave((uint32_t)c->group, now) - c->gave;
	gave = (int64_t)gave > 0 ? gave : 0;    /* (two changes at once, a run of a microsecond between them) */
	c->gave += gave;
	did = gave;
	if (app_load_counting) {
		const uint32_t cycles = APP_LOAD_CYCLES() - c->cycles, stalls = APP_LOAD_STALLS() - c->stalls;

		if (cycles != 0 && stalls <= cycles) {
			const uint64_t part = ((uint64_t)stalls << 10) / cycles;

			stalled = ticks * part >> 10;
			if (gov_stalls != 0) {
				did -= gave / 1024 * part;
				t->stalled += stalled;
			}
		}
		c->cycles += cycles;
		c->stalls += stalls;
	}
	t->did += did;
	app_load_ran(t, c->since, now, (uint32_t)MIN((gov_stalls >= 2 ? did : gave) / ticks, APP_LOAD_FULL), app_load_half, app_load_peak_half);
	os_atomic_store(&c->heavy, t->mean >= app_load_heavy, relaxed);
	app_load_ran(&c->own, c->since, now, (uint32_t)MIN(gave / ticks, APP_LOAD_FULL), app_load_half, app_load_peak_half);
	os_atomic_store(&c->full, c->own.mean >= app_load_heavy, relaxed);
	c->since = now;
	if (a == NULL) {
		return;
	}
	/* (two processors at once: one of two needs told in the same moment may be lost, until its thread's next switch) */
	need = os_atomic_load(&a->need, relaxed);
	ms = now / app_load_ms;
	ms = MAX(ms, need >> 32);
	load = app_load_faded((uint32_t)need, ms - (need >> 32), APP_LOAD_PEAK_HALF_MS);
	load = MAX(load, t->peak);
	os_atomic_store(&a->need, ms << 32 | load, relaxed);
	os_atomic_add(&a->ran[c->group], ticks, relaxed);
	os_atomic_add(&a->work, gave >> 10, relaxed);
	os_atomic_add(&a->stalled, stalled, relaxed);
	os_atomic_add(&a->needed[MIN(load * (uint64_t)APP_LOAD_STEPS >> 20, APP_LOAD_STEPS - 1)], ticks, relaxed);
}

/* THREAD runs on C from NOW on */
static void
app_load_begin(struct app_load_cpu *c, const struct perfcontrol_thread_data *thread, uint64_t now)
{
	struct app_load_app *a = app_load_of(thread->thread_group_data);
	const uint64_t waited = thread->scheduling_latency_at_same_basepri;

	c->thread = thread->thread_id;
	c->app = a;
	os_atomic_store(&c->heavy, hakios_app_load_is_heavy(thread->perfctl_state), relaxed);
	c->since = now;
	c->gave = app_load_gave((uint32_t)c->group, now);
	if (app_load_counting) {
		app_load_counters_on();
		c->cycles = APP_LOAD_CYCLES();
		c->stalls = APP_LOAD_STALLS();
	}
	if (a == NULL) {
		return;
	}
	/* (its name is given after the group is made, and nobody is told; the group is there as long as a thread of it runs) */
	if ((os_atomic_inc_orig(&a->switches, relaxed) & 0xff) == 1 && a != APP_LOAD_OTHERS) {
		memcpy(a->name, sched_perfcontrol_thread_group_get_name(thread->thread_group_data), sizeof(a->name));
	}
	if (waited != 0) {
		os_atomic_add(&a->waited, waited, relaxed);
		if (waited > os_atomic_load(&a->waited_most, relaxed)) {
			os_atomic_store(&a->waited_most, (uint32_t)MIN(waited, UINT32_MAX), relaxed);
		}
	}
}

/*
 * What a thread asks for: the speed its app has needed lately, with a quarter more to spare (GOV_ROOM), from the switch that
 * gives it a core. A core has one speed at a time and an app's work goes from one thread to the next, so a light one of
 * its threads has the speed of its heaviest -- but not on the small cores, where what goes there is not what anyone waits for,
 * nor when the app's threads have nothing to do with each other: the kernel's, and those of the window server, whose drawing
 * thread says itself what its frames need.
 * What an app needed is no promise: a thread that still runs GOV_AGAIN_US later, a frame of the panel's 120 a second, asks for half
 * as much again, and so on up to the top. One whose app draws (it told of a frame of its own in the last GOV_DRAWS_MS) does so after a
 * quarter of that: a frame waits for it, and the home pages lost 1 to 2 frames a second to single heavy ones. The camera's and a
 * film's threads draw nothing and run for 4 ms of 33: asking as early they had the medium cores near their top all the time, and the
 * same work drew 258 mA in place of 210. (To spare: half as much again drew 210 mA, a quarter 192, and not one frame was lost by it.)
 * What a thread asks for that tells its frames is not held for others (APP_LOAD_ASK_LOOSE): the next frame asks for itself.
 */
#define GOV_ROOM                125             /* % */
#define GOV_AGAIN_US            8000
#define GOV_DRAWS_MS            100             /* (an interface that moves tells of some 100 frames a second) */
extern void cpu_set_perfcontrol_timer(uint64_t now, uint64_t timeout_ticks);     /* osfmk/arm/cpu_common.c */
static uint32_t gov_room = GOV_ROOM, gov_again_us = GOV_AGAIN_US;
static uint64_t app_load_again;                 /* gov_again_us in ticks (app_load_ms / 1000 x it) */
static uint32_t app_load_frame_need;
static uint64_t app_load_frame_until;
static _Atomic uint32_t app_load_agains;
SYSCTL_UINT(_kern_hakios, OID_AUTO, gov_room, CTLFLAG_RW | CTLFLAG_LOCKED, &gov_room, 0,
    "with gov_by_app: the speed a thread asks for, in % of what its app has needed lately");
SYSCTL_UINT(_kern_hakios, OID_AUTO, gov_again_us, CTLFLAG_RW | CTLFLAG_LOCKED, &gov_again_us, 0,
    "with gov_by_app: a thread that still runs after so long, or a quarter of it if its app draws, asks for half as much again (0: it does not)");
SYSCTL_UINT(_kern_hakios, OID_AUTO, gov_stalls, CTLFLAG_RW | CTLFLAG_LOCKED, &gov_stalls, 0,
    "the time a core waits for the memory is not taken for work: 1: in the window server's frames, 2: in every thread's load too; 0: it is");

static uint32_t
app_load_need(const struct app_load_app *a, uint64_t now)
{
	const uint64_t need = os_atomic_load(&a->need, relaxed), ms = now / app_load_ms;

	return ms > need >> 32 ? app_load_faded((uint32_t)need, ms - (need >> 32), APP_LOAD_PEAK_HALF_MS) : (uint32_t)need;
}

static uint32_t
app_load_wants(const struct app_load_cpu *c, const struct app_load_thread *t, uint64_t now)
{
	uint32_t need;

	if (t->frame == APP_LOAD_FRAME_OPEN && app_load_frame_need != 0) {
		return app_load_frame_until != 0 && now >= app_load_frame_until ? APP_LOAD_FULL : app_load_frame_need;
	}
	need = t->at != 0 && now > t->at ? app_load_faded(t->peak, now - t->at, app_load_peak_half) : t->peak;
	if (c->app != NULL && !c->app->apart && c->group != app_load_small) {
		need = MAX(need, app_load_need(c->app, now));
	}
	return (uint32_t)MIN(MAX((uint64_t)need * gov_room / 100, 1), APP_LOAD_FULL);
}

/* how long the thread on C runs until it asks for more, in ticks; 0: it does not */
static uint64_t
app_load_again_in(const struct app_load_cpu *c, uint64_t now)
{
	const uint64_t drew = c->app != NULL ? os_atomic_load(&c->app->drew, relaxed) : 0;

	app_load_again = app_load_ms * gov_again_us / 1000;
	return drew != 0 && now < drew + GOV_DRAWS_MS * app_load_ms ? app_load_again / 4 : app_load_again;
}

/*
 * The thread on processor CPU asks for ASKS; how long until it asks again, 0 if the timer is to be left as it is. A frame's work asks again
 * when it was to be done, not before: a camera's takes 4 ms of 33, and is not late after 2. Then it asks for the top at once: what is
 * left of its time is a third of what it has had.
 */
static uint64_t
app_load_ask(struct app_load_cpu *c, uint32_t cpu, uint32_t asks, int how, uint64_t until, uint64_t now)
{
	const uint64_t again = app_load_again_in(c, now);

	c->how = how;
	c->asks = hakios_cpufreq_ask((uint32_t)c->group, cpu, asks, how);
	c->timed = until > now;
	c->again = c->timed ? until : again != 0 ? now + again : 0;
	/* (one timer for many short runs: it finds when the thread that runs then began) */
	if (c->again == 0 || (c->timer > now && c->timer <= c->again)) {
		return 0;
	}
	c->timer = c->again;
	return c->again - now;
}

/* The processor's timer: interrupts off, on the processor */
void
hakios_app_load_timer(uint64_t now, uint32_t flags __unused, uint32_t cpu, uint64_t *timeout)
{
	struct app_load_cpu *c = cpu < APP_LOAD_CPUS ? &app_load_cpus[cpu] : NULL;
	uint64_t again;
	uint32_t had;

	if (c == NULL) {
		return;
	}
	c->timer = 0;
	if (!app_load_asking || c->thread == 0 || c->again == 0) {
		return;
	}
	again = app_load_again_in(c, now);
	if (now + again / 8 < c->again) {
		c->timer = c->again;
		*timeout = c->again - now;
		return;
	}
	had = c->asks;
	c->asks = hakios_cpufreq_ask((uint32_t)c->group, cpu, c->timed ? APP_LOAD_FULL : MIN(had + had / 2, APP_LOAD_FULL),
	    c->how == APP_LOAD_ASK_HELD ? c->how : APP_LOAD_ASK_LOOSE);
	c->again = 0;
	if (c->asks > had && again != 0) {
		os_atomic_inc(&app_load_agains, relaxed);
		c->again = c->timer = now + again;
		*timeout = again;
	}
}

bool
hakios_app_load_ask(bool on)
{
	on = on && app_load_started && app_load_small != -1 && os_atomic_load(&app_load_on, relaxed) != 0;
	os_atomic_store(&app_load_asking, on, release);
	return on;
}

/* the processor's record, or NULL when nothing is kept (and what runs there is not known afterwards) */
static struct app_load_cpu *
app_load_here(uint32_t cpu)
{
	struct app_load_cpu *c = cpu < APP_LOAD_CPUS ? &app_load_cpus[cpu] : NULL;

	if (c == NULL || !app_load_started || c->group < 0) {
		return NULL;
	}
	if (os_atomic_load(&app_load_on, relaxed) == 0) {
		c->thread = 0;
		return NULL;
	}
	return c;
}

void
hakios_app_load_switch(perfcontrol_event event, uint32_t cpu, uint64_t now, uint32_t flags __unused, struct perfcontrol_thread_data *off,
    struct perfcontrol_thread_data *on, struct perfcontrol_cpu_counters *counters __unused, uint64_t *timeout __unused)
{
	const uint64_t from = mach_absolute_time();
	struct app_load_cpu *c = app_load_here(cpu);
	bool drew = false;

	if (c == NULL) {
		return;
	}
	if (c->thread != 0 && c->thread == off->thread_id) {
		app_load_charge(c, (struct app_load_thread *)off->perfctl_state, now);
		drew = ((const struct app_load_thread *)off->perfctl_state)->frame == APP_LOAD_FRAME_TOLD;
	}
	c->thread = 0;
	os_atomic_store(&c->heavy, 0, relaxed);
	if (event != IDLE) {
		app_load_begin(c, on, now);
	} else {
		os_atomic_store(&c->full, 0, relaxed);
	}
	if (app_load_asking) {
		if (event != IDLE) {
			const struct app_load_thread *t = (const struct app_load_thread *)on->perfctl_state;
			const uint64_t again = app_load_ask(c, cpu, app_load_wants(c, t, now),
			    t->frame == APP_LOAD_FRAME_NONE ? APP_LOAD_ASK_HELD : APP_LOAD_ASK_LOOSE,
			    t->frame == APP_LOAD_FRAME_OPEN ? app_load_frame_until : 0, now);

			*timeout = again != 0 ? again : *timeout;
		} else {
			c->asks = hakios_cpufreq_ask((uint32_t)c->group, cpu, 0, APP_LOAD_ASK_LOOSE);
			c->again = 0;
		}
		/* (a frame has its speed for 1 or 2 ms of 8: until the next look the core stood idle at the voltage for it, 7/10 of a film's time) */
		if (drew) {
			hakios_cpufreq_settle((uint32_t)c->group);
		}
	}
	c->calls++;
	c->took += mach_absolute_time() - from;
}

/* A thread goes on where it is: its time slice is over, or it is another group's from now on (work done for another app) */
void
hakios_app_load_update(perfcontrol_event event __unused, uint32_t cpu, uint64_t now, uint32_t flags __unused,
    struct perfcontrol_thread_data *thread, uint64_t *timeout __unused)
{
	struct app_load_cpu *c = app_load_here(cpu);
	uint32_t wants;

	if (c == NULL || c->thread == 0 || c->thread != thread->thread_id) {
		return;
	}
	app_load_charge(c, (struct app_load_thread *)thread->perfctl_state, now);
	c->app = app_load_of(thread->thread_group_data);
	/* (no less than it has: it asked for more because it was not done) */
	if (app_load_asking && (wants = app_load_wants(c, (struct app_load_thread *)thread->perfctl_state, now)) > c->asks) {
		c->asks = hakios_cpufreq_ask((uint32_t)c->group, cpu, wants, c->how == APP_LOAD_ASK_HELD ? c->how : APP_LOAD_ASK_LOOSE);
	}
}

bool
hakios_app_load_is_heavy(const void *state)
{
	const struct app_load_thread *t = (const struct app_load_thread *)state;

	/* (what it was as it last ran: one that has slept since is looked at as it has run again) */
	return app_load_on != 0 && t->mean >= app_load_heavy;
}

bool
hakios_app_load_runs_heavy(uint32_t cpu)
{
	return cpu < APP_LOAD_CPUS && app_load_on != 0 && os_atomic_load(&app_load_cpus[cpu].heavy, relaxed) != 0;
}

bool
hakios_app_load_fills(uint32_t cpu)
{
	return cpu < APP_LOAD_CPUS && app_load_on != 0 && os_atomic_load(&app_load_cpus[cpu].full, relaxed) != 0;
}

struct hakios_app_load_work
hakios_app_load_frame(perfcontrol_state_t state, bool at_it, uint32_t need, uint64_t until)
{
	struct app_load_thread *t = (struct app_load_thread *)state;
	const boolean_t interrupts = ml_set_interrupts_enabled(FALSE);
	const uint32_t cpu = (uint32_t)cpu_number();
	const uint64_t now = mach_absolute_time();
	struct app_load_cpu *c = app_load_here(cpu);

	app_load_frame_need = need;
	app_load_frame_until = until;
	t->frame = at_it ? APP_LOAD_FRAME_OPEN : APP_LOAD_FRAME_TOLD;
	if (c != NULL && c->thread != 0) {
		app_load_charge(c, t, now);
		if (c->app != NULL && c->app != APP_LOAD_OTHERS) {
			c->app->apart = 1;
		}
		if (app_load_asking) {
			const uint64_t again = app_load_ask(c, cpu, app_load_wants(c, t, now),
			    at_it && need != 0 ? APP_LOAD_ASK_FRAME : APP_LOAD_ASK_LOOSE, at_it ? until : 0, now);

			if (again != 0) {
				cpu_set_perfcontrol_timer(now, again);
			}
		}
	}
	ml_set_interrupts_enabled(interrupts);
	return (struct hakios_app_load_work){ t->did, t->stalled };
}

void
hakios_app_load_draws(void)
{
	const boolean_t interrupts = ml_set_interrupts_enabled(FALSE);
	const uint64_t now = mach_absolute_time();
	struct app_load_cpu *c = app_load_here((uint32_t)cpu_number());

	if (c != NULL && c->thread != 0 && c->app != NULL && c->app != APP_LOAD_OTHERS) {
		os_atomic_store(&c->app->drew, now, relaxed);
		/* (its first frame after a while: this thread has a frame's time from its switch on, and now less) */
		if (app_load_asking && !c->timed && c->again > now + app_load_again_in(c, now)) {
			c->again = c->timer = now + app_load_again_in(c, now);
			cpu_set_perfcontrol_timer(now, c->again - now);
		}
	}
	ml_set_interrupts_enabled(interrupts);
}

/* ---- what is shown ------------------------------------------------------------------------------- */

static LCK_GRP_DECLARE(app_load_lck_grp, "hakios-app-load");
static LCK_MTX_DECLARE(app_load_lock, &app_load_lck_grp);

static uint64_t
app_load_us(uint64_t ticks)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(ticks, &ns);
	return ns / NSEC_PER_USEC;
}

/*
 * One line an app, the ones that ran the most first; all of it since the boot, for the difference of two readings:
 *   ID FLAGS NAME ran US on each group of cores, work US (of the fastest core at its top), need N now (thousandths of that core),
 *   by need: US at up to 1/8, 2/8 ... of it, SWITCHES switches, waited US (the most US), stalled US (for the memory, of what it ran)
 */
static int
app_load_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	static char text[14000];                /* (under the lock, as the two below) */
	static uint64_t total[APP_LOAD_APPS + 1];
	static uint16_t order[APP_LOAD_SHOWN];
	uint64_t calls = 0, took = 0, now = mach_absolute_time(), ns;
	uint32_t shown = 0, there = 0;
	size_t at;
	int error;

	if (!app_load_started) {
		return ENOENT;
	}
	lck_mtx_lock(&app_load_lock);
	for (uint32_t i = 0; i <= APP_LOAD_APPS; i++) {
		uint32_t place;

		total[i] = 0;
		if (i < APP_LOAD_APPS && os_atomic_load(&apps[i].used, relaxed) == 0) {
			continue;
		}
		there += i < APP_LOAD_APPS;
		for (uint32_t g = 0; g < APP_LOAD_GROUPS; g++) {
			total[i] += os_atomic_load(&apps[i].ran[g], relaxed);
		}
		if (total[i] == 0) {
			continue;
		}
		for (place = shown; place > 0 && total[order[place - 1]] < total[i]; place--) {
			if (place < APP_LOAD_SHOWN) {
				order[place] = order[place - 1];
			}
		}
		if (place < APP_LOAD_SHOWN) {
			order[place] = (uint16_t)i;
			shown = MIN(shown + 1, APP_LOAD_SHOWN);
		}
	}
	for (uint32_t cpu = 0; cpu < APP_LOAD_CPUS; cpu++) {
		calls += app_load_cpus[cpu].calls;
		took += app_load_cpus[cpu].took;
	}
	absolutetime_to_nanoseconds(took, &ns);
	at = (size_t)snprintf(text, sizeof(text), "%u groups; at %llu us; %llu switches told, %llu ns each; %u times more was asked for; "
	    "stalls %s\n", there, app_load_us(now), calls, ns / MAX(calls, 1), os_atomic_load(&app_load_agains, relaxed),
	    app_load_counting ? "counted" : "not known");
	for (uint32_t k = 0; k < shown && at < sizeof(text) - 320; k++) {
		const struct app_load_app *a = &apps[order[k]];
		const uint32_t load = app_load_need(a, now);
		char name[APP_LOAD_NAME + 1];

		memcpy(name, a->name, APP_LOAD_NAME);
		name[APP_LOAD_NAME] = 0;
		for (char *p = name; *p != 0; p++) {
			*p = *p <= ' ' || *p > '~' ? '_' : *p;
		}
		at += (size_t)snprintf(text + at, sizeof(text) - at, "%llu %#x %s ran", a->id, a->flags,
		    a == APP_LOAD_OTHERS ? "(others)" : name[0] != 0 ? name : "-");
		for (uint32_t g = 0; g < APP_LOAD_GROUPS; g++) {
			at += (size_t)snprintf(text + at, sizeof(text) - at, " %llu", app_load_us(os_atomic_load(&a->ran[g], relaxed)));
		}
		at += (size_t)snprintf(text + at, sizeof(text) - at, " work %llu need %llu by", app_load_us(os_atomic_load(&a->work, relaxed) >> 10),
		    load * 1000ull >> 20);
		for (uint32_t s = 0; s < APP_LOAD_STEPS; s++) {
			at += (size_t)snprintf(text + at, sizeof(text) - at, " %llu", app_load_us(os_atomic_load(&a->needed[s], relaxed)));
		}
		at += (size_t)snprintf(text + at, sizeof(text) - at, " switches %u waited %llu most %llu stalled %llu\n", os_atomic_load(&a->switches, relaxed),
		    app_load_us(os_atomic_load(&a->waited, relaxed)), app_load_us(os_atomic_load(&a->waited_most, relaxed)),
		    app_load_us(os_atomic_load(&a->stalled, relaxed)));
	}
	error = SYSCTL_OUT(req, text, strlen(text) + 1);
	lck_mtx_unlock(&app_load_lock);
	return error;
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, app_load, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0, app_load_sysctl, "A",
    "what each app's threads ran on each group of cores, the work in it and the speed they need, since the boot (app_load.c)");
