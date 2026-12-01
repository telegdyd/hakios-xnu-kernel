/* Arm PMUv3 diagnostic for the two UI threads measured by uibench. */
#include <sys/param.h>
#include <arm64/hakios_pmu.h>
#include <kern/cpu_data.h>
#include <kern/cpu_number.h>
#include <kern/startup.h>
#include <libkern/libkern.h>
#include <os/atomic_private.h>
#include <sys/kauth.h>
#include <sys/proc.h>
#include <sys/proc_info.h>
#include <sys/sysctl.h>

#define READ(reg) __builtin_arm_rsr64(#reg)
#define WRITE(reg, value) __builtin_arm_wsr64(#reg, (uint64_t)(value))
#define PMCR_ENABLE (1u << 0)
#define PMCR_RESET_EVENTS (1u << 1)
#define PMCR_RESET_CYCLES (1u << 2)
#define PMCR_LONG_CYCLES (1u << 6)
#define PMU_CYCLES (1u << 31)
#define PMU_EXCLUDE_EL1 (1u << 31)

enum { RENDER, SPRINGBOARD, TARGETS };
static const char *const target_names[TARGETS] = { "render", "springboard" };

/* INST_RETIRED, L1I_CACHE_REFILL, L1D_CACHE_REFILL, L2D_CACHE_REFILL,
 * DTLB_WALK and ITLB_WALK. Use PMCEID to check each event on each CPU. */
static const unsigned events[] = { 0x08, 0x01, 0x03, 0x17, 0x34, 0x35 };
#define EVENT_COUNT (sizeof(events) / sizeof(events[0]))

struct pmu_total {
	uint64_t slices, cycles, count[EVENT_COUNT], faults;
	uint32_t midr, mask, overflow;
};

struct pmu_cpu {
	uint32_t sequence;
	unsigned active;       /* one-based target, zero while disarmed */
	uint32_t mask;
	uint64_t faults;
	struct pmu_total total[TARGETS];
};

static struct pmu_cpu pmu_cpus[MAX_CPUS];
static uint64_t target_tids[TARGETS];
/* Boot-arg ui_pmu=1 enables user-mode CPU counters for the UI threads through kern.hakios.pmu. */
TUNABLE(int, hakios_pmu_enabled, "ui_pmu", 0);

static void
pmu_discover(thread_t current, uint64_t tid)
{
	char proc[32];

	if (os_atomic_load(&target_tids[SPRINGBOARD], relaxed) == 0 &&
	    (thread_get_tag(current) & THREAD_TAG_MAINTHREAD)) {
		proc_selfname(proc, sizeof(proc));
		if (strcmp(proc, "SpringBoard") == 0) {
			os_atomic_cmpxchg(&target_tids[SPRINGBOARD], 0, tid, relaxed);
		}
	}
	if (os_atomic_load(&target_tids[RENDER], relaxed) == 0) {
		proc_selfname(proc, sizeof(proc));
		if (strcmp(proc, "backboardd") == 0) {
			char name[MAXTHREADNAMESIZE];
			thread_get_thread_name(current, name);
			if (strcmp(name, "com.apple.coreanimation.display.primary") == 0) {
				os_atomic_cmpxchg(&target_tids[RENDER], 0, tid, relaxed);
			}
		}
	}
}

static void
pmu_stop(struct pmu_cpu *cpu)
{
	struct pmu_total *total = &cpu->total[cpu->active - 1];
	uint32_t mask = cpu->mask;

	WRITE(PMCNTENCLR_EL0, mask);
	__asm__ volatile("isb" ::: "memory");
	os_atomic_inc(&cpu->sequence, relaxed);
	os_atomic_thread_fence(seq_cst);
	os_atomic_store(&total->midr, (uint32_t)READ(MIDR_EL1), relaxed);
	os_atomic_store(&total->mask, mask, relaxed);
	os_atomic_or(&total->overflow, (uint32_t)READ(PMOVSCLR_EL0) & mask, relaxed);
	os_atomic_inc(&total->slices, relaxed);
	os_atomic_add(&total->cycles, READ(PMCCNTR_EL0), relaxed);
	os_atomic_add(&total->faults, cpu->faults, relaxed);
	for (unsigned i = 0; i < EVENT_COUNT; ++i) {
		if (mask & (1u << i)) {
			WRITE(PMSELR_EL0, i);
			__asm__ volatile("isb" ::: "memory");
			os_atomic_add(&total->count[i], (uint32_t)READ(PMXEVCNTR_EL0), relaxed);
		}
	}
	os_atomic_inc(&cpu->sequence, release);
	cpu->active = 0;
}

static void
pmu_start(struct pmu_cpu *cpu, unsigned target)
{
	unsigned version = (READ(ID_AA64DFR0_EL1) >> 8) & 0xf;
	if (version == 0 || version == 0xf) {
		return;
	}
	uint64_t pmcr = READ(PMCR_EL0);
	unsigned counters = (pmcr >> 11) & 0x1f;
	uint64_t supported = (uint32_t)READ(PMCEID0_EL0) | (READ(PMCEID1_EL0) << 32);
	uint32_t mask = PMU_CYCLES;

	/* Program each measured slice. A previous idle state may have lost the PMU. */
	WRITE(PMUSERENR_EL0, 0);
	WRITE(PMCNTENCLR_EL0, UINT32_MAX);
	WRITE(PMINTENCLR_EL1, UINT32_MAX);
	WRITE(PMOVSCLR_EL0, UINT32_MAX);
	for (unsigned i = 0; i < EVENT_COUNT && i < counters; ++i) {
		if (supported & (UINT64_C(1) << events[i])) {
			WRITE(PMSELR_EL0, i);
			__asm__ volatile("isb" ::: "memory");
			WRITE(PMXEVTYPER_EL0, PMU_EXCLUDE_EL1 | events[i]);
			mask |= 1u << i;
		}
	}
	WRITE(PMCCFILTR_EL0, PMU_EXCLUDE_EL1);
	WRITE(PMCR_EL0, PMCR_ENABLE | PMCR_RESET_CYCLES | PMCR_RESET_EVENTS | PMCR_LONG_CYCLES);
	WRITE(PMCNTENSET_EL0, mask);
	__asm__ volatile("isb" ::: "memory");
	cpu->mask = mask;
	cpu->faults = 0;
	cpu->active = target + 1;
}

void
hakios_pmu_switch(thread_t old, thread_t next)
{
	struct pmu_cpu *cpu = &pmu_cpus[cpu_number()];
	if (cpu->active) {
		pmu_stop(cpu);
	}
	if (os_atomic_load(&target_tids[RENDER], relaxed) == 0 ||
	    os_atomic_load(&target_tids[SPRINGBOARD], relaxed) == 0) {
		pmu_discover(old, thread_tid(old));
	}
	uint64_t tid = thread_tid(next);
	for (unsigned target = 0; target < TARGETS; ++target) {
		if (tid != 0 && tid == os_atomic_load(&target_tids[target], relaxed)) {
			pmu_start(cpu, target);
			break;
		}
	}
}

void
hakios_pmu_user_fault(void)
{
	disable_preemption();
	struct pmu_cpu *cpu = &pmu_cpus[cpu_number()];
	if (cpu->active) {
		cpu->faults++;
	}
	enable_preemption();
}

/* A reader may run on another core. Read only completed slices, and retry
 * when a context switch updates this CPU's row during the snapshot. */
static struct pmu_total
pmu_snapshot(const struct pmu_cpu *cpu, unsigned target)
{
	const struct pmu_total *total = &cpu->total[target];
	struct pmu_total row;
	uint32_t before;
	do {
		before = os_atomic_load(&cpu->sequence, acquire);
		row.midr = os_atomic_load(&total->midr, relaxed);
		row.mask = os_atomic_load(&total->mask, relaxed);
		row.overflow = os_atomic_load(&total->overflow, relaxed);
		row.slices = os_atomic_load(&total->slices, relaxed);
		row.cycles = os_atomic_load(&total->cycles, relaxed);
		row.faults = os_atomic_load(&total->faults, relaxed);
		for (unsigned i = 0; i < EVENT_COUNT; ++i) {
			row.count[i] = os_atomic_load(&total->count[i], relaxed);
		}
		os_atomic_thread_fence(seq_cst);
	} while ((before & 1) || before != os_atomic_load(&cpu->sequence, relaxed));
	return row;
}

SYSCTL_DECL(_kern_hakios);

static int
pmu_sysctl SYSCTL_HANDLER_ARGS
{
	if (!hakios_pmu_enabled) {
		return ENXIO;
	}
	if (!kauth_cred_issuser(kauth_cred_get())) {
		return EPERM;
	}
	for (unsigned target = 0; target < TARGETS; ++target) {
		uint64_t tid = os_atomic_load(&target_tids[target], relaxed);
		for (unsigned cpu = 0; cpu < MAX_CPUS; ++cpu) {
			struct pmu_total row = pmu_snapshot(&pmu_cpus[cpu], target);
			if (row.slices == 0) {
				continue;
			}
			char line[256];
			int n = snprintf(line, sizeof(line),
			    "%s %llu %u %08x %08x %08x %llu %llu %llu %llu %llu %llu %llu %llu %llu\n",
			    target_names[target], tid, cpu, row.midr, row.mask, row.overflow,
			    row.slices, row.cycles, row.count[0], row.count[1], row.count[2],
			    row.count[3], row.count[4], row.count[5], row.faults);
			int error = SYSCTL_OUT(req, line, n);
			if (error) {
				return error;
			}
		}
	}
	return SYSCTL_OUT(req, "", 1);
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, pmu, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, pmu_sysctl, "A", "UI-thread PMU totals by CPU (ui_pmu=1)");
