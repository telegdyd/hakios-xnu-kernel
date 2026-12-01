#ifndef _ARM64_HAKIOS_PMU_H_
#define _ARM64_HAKIOS_PMU_H_

#include <kern/thread.h>

extern int hakios_pmu_enabled;
void hakios_pmu_switch(thread_t old, thread_t next);
void hakios_pmu_user_fault(void);

#endif
