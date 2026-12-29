/* What each app asks of the cores (board/app_load.c), for the driver that has their clocks (board/cpufreq.c) */
#ifndef HAKIOS_BOARD_APP_LOAD_H
#define HAKIOS_BOARD_APP_LOAD_H

#include <machine/machine_routines.h>
#include <stdint.h>

/*
 * Before the callbacks below are registered: the group of cores each processor is in (GROUP_OF, by cpu number; -1: none known), and of
 * each group the speed it is at, its top speed and what its kind of core does in a MHz (0: nothing known, all alike)
 */
void hakios_app_load_start(const int8_t *group_of, uint32_t cpus, const uint32_t *khz, const uint32_t *top_khz, const uint16_t *per_mhz,
    uint32_t groups);
/* a group of cores is at another speed from now on. One caller at a time. */
void hakios_app_load_speed(uint32_t group, uint32_t khz);

/* the scheduler's callbacks (struct sched_perfcontrol_callbacks), and the bytes of its per-thread state they use */
void hakios_app_load_group_new(thread_group_data_t group);
void hakios_app_load_group_gone(thread_group_data_t group);
void hakios_app_load_switch(perfcontrol_event event, uint32_t cpu, uint64_t now, uint32_t flags, struct perfcontrol_thread_data *off,
    struct perfcontrol_thread_data *on, struct perfcontrol_cpu_counters *counters, uint64_t *timeout);
void hakios_app_load_update(perfcontrol_event event, uint32_t cpu, uint64_t now, uint32_t flags, struct perfcontrol_thread_data *thread,
    uint64_t *timeout);
extern const uint32_t hakios_app_load_state_size;

/*
 * For the scheduler (osfmk/kern/sched_prim.c, prime_share): a thread (STATE: its own) that needs more than any but the fastest core gives,
 * over time: not an app's main thread, with its few ms of each frame. And whether one runs on processor CPU: a hint.
 */
bool hakios_app_load_is_heavy(const void *state);
bool hakios_app_load_runs_heavy(uint32_t cpu);
/* For the memory (cpufreq.c): processor CPU itself has had as much to do over time, whoever ran there */
bool hakios_app_load_fills(uint32_t cpu);

/*
 * The speeds by what runs (cpufreq.c, gov_by_app): from hakios_app_load_ask(true) on each thread that gets a core asks for the
 * speed it needs there. False if nothing is known of the apps (app_load=0).
 */
bool hakios_app_load_ask(bool on);
/*
 * ... which cpufreq.c is told by: ASKS of APP_LOAD_FULL (0: the processor is idle). What the row that has it gives. Interrupts off.
 * HELD: the group keeps the speed over the next two looks, for what comes next. LOOSE: as long as this runs, and until a look.
 * FRAME: that, and when nobody else needs more the group goes down to it now.
 */
enum { APP_LOAD_ASK_HELD, APP_LOAD_ASK_LOOSE, APP_LOAD_ASK_FRAME };
uint32_t hakios_cpufreq_ask(uint32_t group, uint32_t cpu, uint32_t asks, int how);
/* ... and that the thread with the frames has left a core of the group, done with one: down now to what the others need */
void hakios_cpufreq_settle(uint32_t group);
void hakios_app_load_timer(uint64_t now, uint32_t flags, uint32_t cpu, uint64_t *timeout);
/*
 * The running thread (STATE: its own) begins a frame's work (AT_IT), or is done with it. All its work so far, in ticks x capacity, and
 * the ticks it stood still for the memory meanwhile, which are not in it (0 where the cores do not tell).
 * NEED: the speed this frame needs, of APP_LOAD_FULL, which it has while it is at it (0: not known, by its load); UNTIL: when it is to
 * be done with it, and asks for more if it is not (0: as any thread).
 */
struct hakios_app_load_work { uint64_t did, stalled; };
struct hakios_app_load_work hakios_app_load_frame(perfcontrol_state_t state, bool at_it, uint32_t need, uint64_t until);
/* The running thread's app begins or ends a frame of its own (UIKit's work intervals): its threads are waited for */
void hakios_app_load_draws(void);

#endif /* HAKIOS_BOARD_APP_LOAD_H */
