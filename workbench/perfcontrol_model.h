/*
 * The scheduler's side of a performance controller (osfmk/arm/machine_routines.h, osfmk/kern/kern_types.h), as far as the drivers
 * use it: its types and the callbacks it registers, for the tests of board/cpufreq.c and board/app_load.c.
 */
#ifndef PERFCONTROL_MODEL_H
#define PERFCONTROL_MODEL_H

#include <stdint.h>

typedef enum { PERFCONTROL_CLASS_IDLE = 1, PERFCONTROL_CLASS_KERNEL, PERFCONTROL_CLASS_REALTIME, PERFCONTROL_CLASS_BACKGROUND,
	PERFCONTROL_CLASS_UTILITY, PERFCONTROL_CLASS_NONUI, PERFCONTROL_CLASS_USER_INITIATED, PERFCONTROL_CLASS_UI,
	PERFCONTROL_CLASS_ABOVEUI, PERFCONTROL_CLASS_MAX } perfcontrol_class_t;
typedef enum perfcontrol_event { QUANTUM_EXPIRY = 1, THREAD_GROUP_UPDATE = 2, PERFCONTROL_ATTR_UPDATE = 3, CONTEXT_SWITCH = 10,
	IDLE = 11 } perfcontrol_event;
typedef struct thread_group_data { uint64_t thread_group_id; void *thread_group_data; uint32_t thread_group_size, thread_group_flags; } *thread_group_data_t;
#define SCHED_PERFCONTROL_CALLBACKS_VERSION_10 10
#define SCHED_PERFCONTROL_PREFERRED_CLUSTER_OVERRIDE_NONE UINT32_MAX
#define SCHED_PERFCONTROL_PREFERRED_CLUSTER_MIGRATE_RUNNING 1
#define SCHED_PERFCONTROL_PREFERRED_CLUSTER_MIGRATE_RUNNABLE 2
typedef void *perfcontrol_state_t;
/* a frame's work told */
typedef enum { WORK_INTERVAL_START, WORK_INTERVAL_UPDATE, WORK_INTERVAL_FINISH } work_interval_ctl_t;
typedef struct perfcontrol_work_interval_instance { work_interval_ctl_t ctl; uint32_t create_flags; uint64_t complexity, thread_id,
	work_interval_id, instance_id, start, finish, deadline, thread_group_id; void *thread_group_data; } *perfcontrol_work_interval_instance_t;
/* a switch told */
struct perfcontrol_cpu_counters { uint64_t instructions, cycles; };
struct perfcontrol_thread_data { uint32_t energy_estimate_nj; perfcontrol_class_t perfctl_class; uint64_t thread_id, thread_group_id,
	scheduling_latency_at_same_basepri; void *thread_group_data, *perfctl_state; };
struct sched_perfcontrol_callbacks { unsigned long version; void (*thread_group_init)(thread_group_data_t);
	void (*thread_group_deinit)(thread_group_data_t);
	void (*csw)(perfcontrol_event, uint32_t, uint64_t, uint32_t, struct perfcontrol_thread_data *, struct perfcontrol_thread_data *,
	    struct perfcontrol_cpu_counters *, uint64_t *);
	void (*state_update)(perfcontrol_event, uint32_t, uint64_t, uint32_t, struct perfcontrol_thread_data *, uint64_t *);
	void (*work_interval_ctl)(perfcontrol_state_t, perfcontrol_work_interval_instance_t);
	void (*running_timer_expire)(uint64_t, uint32_t, uint32_t, uint64_t *); };

#endif /* PERFCONTROL_MODEL_H */
