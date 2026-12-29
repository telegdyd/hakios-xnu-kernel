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

#endif /* HAKIOS_BOARD_APP_LOAD_H */
