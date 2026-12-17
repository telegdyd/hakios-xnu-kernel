/*
 * A sampling profiler for one process (boot-arg hakios_prof=NAME, e.g. backboardd): about 1000 times a second each other
 * CPU running a thread of that process is interrupted (cpu_xcall) and the PC it was at is counted -- the user PC, or
 * the kernel PC when the thread was in the kernel. Every hakios_prof_secs (default 10) the log gets the 60 commonest PCs
 * ("dprof: PC count", user ones first marked u, kernel ones k) and the process's images outside the shared cache with
 * their load addresses and the cache's slide, so the PCs can be named on the host (ipsw dyld a2s for the cache, nm
 * for our own libraries). After Data A Live's pandora_prof.c (ShueiTsuki/data-a-live).
 *
 * hakios_prof_thread=NAME keeps the samples to the process's thread of that name (backboardd's render thread is
 * com.apple.coreanimation.display.primary). A sample in the kernel also counts, each in its own list:
 *   c  every return address up the kernel stack (inclusive: how much of the time is under that function),
 *   e  how the thread came in from user mode, from the exception it last took there (upcb's ESR): a system call
 *      ("ec<<32 | x16": a BSD number, negative for a Mach trap), or an EL0 data/instruction abort with its fault
 *      status code,
 *   s  the user code that came in: the caller of the system call stub (LR), or the instruction that faulted (PC),
 *   i  a sample that landed where interrupts were let in again (ml_set_interrupts_enabled_with_debug): the four
 *      return addresses above it, which say whose time with interrupts masked it was (DRAW-STATE-PLAN.md 12.2).
 * Interrupt handlers are not seen (the sample is itself an interrupt); time with interrupts masked lands just after.
 *
 * Also here, on every boot: the hang dump (hakios_hang_dump_request(), further down), a picture of every thread for a
 * phone whose user space is stuck while the kernel still runs.
 */
#include <kern/processor.h>
#include <kern/recount.h>
#include <kern/sched_prim.h>
#include <vm/vm_shared_region_xnu.h>
#include <kern/thread.h>
#include <kern/task.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/misc_protos.h>
#include <kern/kalloc.h>
#include <arm/cpu_data_internal.h>
#include <arm/machine_routines.h>
#include <mach/arm/thread_status.h>
#include <mach/thread_info.h>
#include <arm64/proc_reg.h>
#include <kdp/kdp_dyld.h>
#include <vm/vm_map.h>
#include <vm/vm_map_xnu.h>
#include <pexpert/pexpert.h>
#include <string.h>

extern char *proc_name_address(void *p);
extern lck_mtx_t tasks_threads_lock;
extern void hakios_tl(const char *format, ...) __printflike(1, 2);
extern kern_return_t cpu_xcall(int cpu_number, broadcastFunc func, void *param);

#define PROF_CPUS       8
#define PROF_SLOTS      8192u           /* distinct PCs a period */

/* kinds of counted value, and the letter the report shows for each */
enum { K_USER, K_USER_LR, K_KERNEL, K_CALLER, K_ENTRY, K_SOURCE, K_IRQ, K_KINDS };
static const char prof_kind_letter[K_KINDS] = { 'u', 'l', 'k', 'c', 'e', 's', 'i' };
static const unsigned prof_kind_shown[K_KINDS] = { 40, 20, 40, 60, 40, 40, 40 };
#define PROF_SHOWN_MAX  60

struct prof_slot {
	uint64_t pc;
	uint32_t count;
	uint32_t kind;  /* K_* + 1 (0: a free slot) */
};
static struct prof_slot *prof_pcs;
static uint64_t prof_samples, prof_user, prof_lost;
static task_t prof_task;
static thread_t prof_target;   /* hakios_prof_thread's thread, or none: all of prof_task's */
/* boot-arg hakios_prof_main=1: the process's main thread alone (its first: the task's oldest thread) -- SpringBoard's
 * turn of 200 ms when an application opens, without its other threads' samples beside it */
static uint32_t prof_main_only;
static thread_t prof_main;
static char prof_name[17];
static char prof_thread_name[MAXTHREADNAMESIZE];
static int prof_param = 1;
static LCK_GRP_DECLARE(prof_grp, "hakios_prof");
static LCK_SPIN_DECLARE(prof_lock, &prof_grp);

/* (with prof_lock held) */
static void
prof_count(unsigned kind, uint64_t pc)
{
	uint32_t h = (uint32_t)(((pc >> 2) ^ ((uint64_t)kind << 29)) * 2654435761u);

	for (uint32_t i = 0; i < 16; i++) {
		struct prof_slot *slot = &prof_pcs[(h + i) % PROF_SLOTS];

		if (slot->kind == 0 || (slot->pc == pc && slot->kind == kind + 1)) {
			slot->pc = pc;
			slot->kind = kind + 1;
			slot->count++;
			return;
		}
	}
	prof_lost++;
}

/* A kernel sample: up the kernel stack by its frame records, and how the thread came in from user mode. */
static void
prof_kernel(thread_t th, const arm_saved_state_t *st)
{
	vm_offset_t lo = th->kernel_stack, hi = lo + kernel_stack_size;
	uint64_t fp = get_saved_state_fp(st);
	const arm_saved_state_t *up = th->machine.upcb;

	const uint64_t pc = get_saved_state_pc(st);
	const bool irq = pc - (uint64_t)(uintptr_t)&ml_set_interrupts_enabled_with_debug < 0x180;

	prof_count(K_KERNEL, pc);
	if (lo != 0) {
		for (unsigned depth = 0; depth < 24 && fp >= lo && fp + 16 <= hi && (fp & 7) == 0; depth++) {
			uint64_t next = ((const uint64_t *)fp)[0], ret = ((const uint64_t *)fp)[1];

			if (ret == 0) {
				break;
			}
			prof_count(K_CALLER, ret);
			if (irq && depth < 4) {
				prof_count(K_IRQ, ret);
			}
			if (next <= fp) {
				break;
			}
			fp = next;
		}
	}
	if (up != NULL && is_saved_state64(up)) {
		uint64_t esr = get_saved_state_esr(up);
		uint64_t ec = ESR_EC(esr);

		if (ec == ESR_EC_SVC_64) {
			prof_count(K_ENTRY, (ec << 32) | (uint32_t)get_saved_state_reg(up, 16));
			prof_count(K_SOURCE, get_saved_state_lr(up) & 0x0000fffffffffffcull);
		} else {
			prof_count(K_ENTRY, (ec << 32) |
			    (ec == ESR_EC_DABORT_EL0 || ec == ESR_EC_IABORT_EL0 ? (esr & 0x3f) : 0));
			prof_count(K_SOURCE, get_saved_state_pc(up) & 0x0000ffffffffffffull);
		}
	}
}

/*
 * Boot-arg hakios_pmu=1 (or 2) beside hakios_prof=NAME: the core's own counters (the ARMv8 PMU, as Linux's perf reads
 * them) read at each sample as well, and what they counted since the last sample of the same CPU added to the thread
 * found there both times -- when it has not been switched out between them (its c_switch the same) and the samples are
 * at most 3 ms apart: what that thread did in that time. Each report then has a line a thread: its cycles (on the big
 * cores and on the small ones), instructions, and per thousand instructions the events of the set -- 1: L1D refills,
 * L2 refills, last-level misses (reads), and the cycles the back end and the front end stalled; 2: L1I refills, data
 * and instruction TLB walks, mispredicted branches, L3 refills, memory accesses. Why the window server's or
 * SpringBoard's main thread takes 250 ms to open an application on a 2.4 GHz Cortex-A78: few instructions a cycle
 * (waiting on memory) or many instructions (work done that need not be).
 */
#define PMU_THREADS     48
static uint32_t pmu_set;
static uint32_t pmu_ready[PROF_CPUS];
static struct {
	thread_t thread;
	uint32_t c_switch;
	uint64_t at, cyc, ev[6];
} pmu_last[PROF_CPUS];
static struct {
	uint64_t tid, cycBig, cycSmall, ev[6], samples;
} pmu_threads[PMU_THREADS];

static void
pmu_program(void)
{
	static const uint32_t sets[2][6] = {
		{ 0x08, 0x03, 0x17, 0x37, 0x24, 0x23 },      /* INST_RETIRED, L1D_CACHE_REFILL, L2D_CACHE_REFILL, LL_CACHE_MISS_RD, STALL_BACKEND, STALL_FRONTEND */
		{ 0x08, 0x01, 0x34, 0x35, 0x10, 0x2a },      /* INST_RETIRED, L1I_CACHE_REFILL, DTLB_WALK, ITLB_WALK, BR_MIS_PRED, L3D_CACHE_REFILL */
	};
	const uint32_t *e = sets[pmu_set == 2 ? 1 : 0];

	__builtin_arm_wsr64("PMCNTENCLR_EL0", 0xffffffffull);
	__builtin_arm_wsr64("PMINTENCLR_EL1", 0xffffffffull);
	__builtin_arm_wsr64("PMEVTYPER0_EL0", e[0]);
	__builtin_arm_wsr64("PMEVTYPER1_EL0", e[1]);
	__builtin_arm_wsr64("PMEVTYPER2_EL0", e[2]);
	__builtin_arm_wsr64("PMEVTYPER3_EL0", e[3]);
	__builtin_arm_wsr64("PMEVTYPER4_EL0", e[4]);
	__builtin_arm_wsr64("PMEVTYPER5_EL0", e[5]);
	__builtin_arm_wsr64("PMCCFILTR_EL0", 0);
	/* E (enable), LC (a 64-bit cycle counter) */
	__builtin_arm_wsr64("PMCR_EL0", (__builtin_arm_rsr64("PMCR_EL0") & ~0xffull) | 1u | (1u << 6));
	__builtin_arm_wsr64("PMCNTENSET_EL0", 0x8000003full);
	__builtin_arm_isb(15);
}

static void
pmu_sample(thread_t th, int cpu, bool big)
{
	uint64_t cyc, ev[6], now = mach_absolute_time();

	if (cpu < 0 || cpu >= PROF_CPUS) {
		return;
	}
	if (!pmu_ready[cpu]) {
		pmu_program();
		pmu_ready[cpu] = 1;
		pmu_last[cpu].thread = THREAD_NULL;
	}
	cyc = __builtin_arm_rsr64("PMCCNTR_EL0");
	ev[0] = __builtin_arm_rsr64("PMEVCNTR0_EL0");
	ev[1] = __builtin_arm_rsr64("PMEVCNTR1_EL0");
	ev[2] = __builtin_arm_rsr64("PMEVCNTR2_EL0");
	ev[3] = __builtin_arm_rsr64("PMEVCNTR3_EL0");
	ev[4] = __builtin_arm_rsr64("PMEVCNTR4_EL0");
	ev[5] = __builtin_arm_rsr64("PMEVCNTR5_EL0");
	static uint64_t within;
	if (within == 0) {
		nanoseconds_to_absolutetime(3 * NSEC_PER_MSEC, &within);
	}
	if (pmu_last[cpu].thread == th && pmu_last[cpu].c_switch == th->c_switch && now - pmu_last[cpu].at < within) {
		uint64_t tid = thread_tid(th);

		lck_spin_lock(&prof_lock);
		for (unsigned i = 0; i < PMU_THREADS; i++) {
			if (pmu_threads[i].tid == tid || pmu_threads[i].tid == 0) {
				pmu_threads[i].tid = tid;
				if (big) {
					pmu_threads[i].cycBig += cyc - pmu_last[cpu].cyc;
				} else {
					pmu_threads[i].cycSmall += cyc - pmu_last[cpu].cyc;
				}
				for (unsigned k = 0; k < 6; k++) {
					pmu_threads[i].ev[k] += (uint32_t)(ev[k] - pmu_last[cpu].ev[k]);   /* (32-bit counters) */
				}
				pmu_threads[i].samples++;
				break;
			}
		}
		lck_spin_unlock(&prof_lock);
	}
	pmu_last[cpu].thread = th;
	pmu_last[cpu].c_switch = th->c_switch;
	pmu_last[cpu].at = now;
	pmu_last[cpu].cyc = cyc;
	for (unsigned k = 0; k < 6; k++) {
		pmu_last[cpu].ev[k] = ev[k];
	}
}

static void
pmu_report(void)
{
	static const char *names[2][6] = {
		{ "inst", "L1D", "L2", "LLC", "stallBE", "stallFE" },
		{ "inst", "L1I", "dTLBwalk", "iTLBwalk", "brMiss", "L3" },
	};
	const unsigned set = pmu_set == 2 ? 1 : 0;

	lck_spin_lock(&prof_lock);
	for (unsigned i = 0; i < PMU_THREADS && pmu_threads[i].tid != 0; i++) {
		const uint64_t cyc = pmu_threads[i].cycBig + pmu_threads[i].cycSmall, inst = pmu_threads[i].ev[0] ? pmu_threads[i].ev[0] : 1;

		if (cyc < 20000000) {                  /* (under ~10 ms of a big core: not worth a line) */
			continue;
		}
		/* per thousand instructions, and the stalls in tenths of a per cent of the cycles (set 1) */
		hakios_tl("dpmu: tid %llu: %llu Mcycles (%llu on small cores), %llu Minst, IPC %llu.%02llu; per 1000 inst %s %llu, %s %llu, %s %llu; "
		    "%s %llu, %s %llu%s (%llu samples)\n", pmu_threads[i].tid, cyc / 1000000, pmu_threads[i].cycSmall / 1000000,
		    pmu_threads[i].ev[0] / 1000000, inst * 100 / (cyc ? cyc : 1) / 100, inst * 100 / (cyc ? cyc : 1) % 100,
		    names[set][1], pmu_threads[i].ev[1] * 1000 / inst, names[set][2], pmu_threads[i].ev[2] * 1000 / inst,
		    names[set][3], pmu_threads[i].ev[3] * 1000 / inst,
		    names[set][4], set == 0 ? pmu_threads[i].ev[4] * 1000 / (cyc ? cyc : 1) : pmu_threads[i].ev[4] * 1000 / inst,
		    names[set][5], set == 0 ? pmu_threads[i].ev[5] * 1000 / (cyc ? cyc : 1) : pmu_threads[i].ev[5] * 1000 / inst,
		    set == 0 ? " (stalls per 1000 cycles)" : "", pmu_threads[i].samples);
	}
	bzero(pmu_threads, sizeof(pmu_threads));
	lck_spin_unlock(&prof_lock);
}

static void
prof_sample_cpu(void *arg __unused)
{
	thread_t th = current_thread();
	cpu_data_t *cd = getCpuDatap();
	const arm_saved_state_t *st;

	if (th == THREAD_NULL || get_threadtask(th) != prof_task || (prof_target != THREAD_NULL && th != prof_target) ||
	    (prof_main_only && th != prof_main) || (st = (const arm_saved_state_t *)cd->cpu_int_state) == NULL) {
		return;
	}
	if (pmu_set != 0) {
		pmu_sample(th, cpu_number(), cd->cpu_cluster_type != CLUSTER_TYPE_E);
	}
	lck_spin_lock(&prof_lock);
	if (PSR64_IS_USER(get_saved_state_cpsr(st))) {
		prof_count(K_USER, get_saved_state_pc(st) & 0x0000ffffffffffffull);    /* (the PAC bits off) */
		/* ... and who called the leaf it is in (its return address, LR) */
		prof_count(K_USER_LR, get_saved_state_lr(st) & 0x0000fffffffffffcull);
		prof_user++;
	} else {
		prof_kernel(th, st);
	}
	prof_samples++;
	lck_spin_unlock(&prof_lock);
}

static void
prof_images(task_t task)
{
	struct user64_dyld_all_image_infos infos;
	vm_map_t map = get_task_map_reference(task);

	if (map == VM_MAP_NULL) {
		return;
	}
	if (task->all_image_info_addr != 0 &&
	    vm_map_read_user(map, task->all_image_info_addr, &infos, sizeof(infos)) == KERN_SUCCESS && infos.infoArray != 0) {
		hakios_tl("dprof: images %u, shared cache at %#llx slide %#llx, kernel slide %#lx\n", infos.infoArrayCount,
		    infos.sharedCacheBaseAddress, infos.sharedCacheSlide, (unsigned long)vm_kernel_slide);
		for (uint32_t i = 0; i < infos.infoArrayCount && i < 1024; i++) {
			struct user64_dyld_image_info img;
			char path[160];

			if (vm_map_read_user(map, infos.infoArray + i * sizeof(img), &img, sizeof(img)) != KERN_SUCCESS) {
				break;
			}
			if (infos.sharedCacheBaseAddress && img.imageLoadAddress >= infos.sharedCacheBaseAddress &&
			    img.imageLoadAddress < infos.sharedCacheBaseAddress + (8ULL << 30)) {
				continue;
			}
			bzero(path, sizeof(path));
			(void)vm_map_read_user(map, img.imageFilePath, path, sizeof(path) - 1);
			hakios_tl("dprof: image %#llx %s\n", img.imageLoadAddress, path);
		}
	}
	vm_map_deallocate(map);
}

static void
prof_report(void)
{
	static struct {
		uint64_t pc;
		uint32_t count;
	} top[K_KINDS][PROF_SHOWN_MAX];
	uint64_t samples, user, lost;
	boolean_t istate;

	bzero(top, sizeof(top));
	/*
	 * (prof_count() takes the lock in a cross-call's interrupt: one that reached this processor while
	 * this thread held it with interrupts on -- sent before the thread moved here -- would spin on it for
	 * good)
	 */
	istate = ml_set_interrupts_enabled(FALSE);
	lck_spin_lock(&prof_lock);
	for (uint32_t k = 0; k < PROF_SLOTS; k++) {
		uint32_t c = prof_pcs[k].count;
		unsigned kind = prof_pcs[k].kind - 1, shown;

		if (prof_pcs[k].kind == 0 || kind >= K_KINDS) {
			continue;
		}
		shown = prof_kind_shown[kind];
		for (unsigned t = 0; t < shown; t++) {
			if (c > top[kind][t].count) {
				memmove(&top[kind][t + 1], &top[kind][t], (shown - 1 - t) * sizeof(top[0][0]));
				top[kind][t].pc = prof_pcs[k].pc;
				top[kind][t].count = c;
				break;
			}
		}
	}
	bzero(prof_pcs, PROF_SLOTS * sizeof(prof_pcs[0]));
	samples = prof_samples;
	user = prof_user;
	lost = prof_lost;
	prof_samples = prof_user = prof_lost = 0;
	lck_spin_unlock(&prof_lock);
	ml_set_interrupts_enabled(istate);
	hakios_tl("dprof: %s%s%s: %llu samples (%llu in user code), %llu lost\n", prof_name,
	    prof_thread_name[0] ? " " : "", prof_thread_name, samples, user, lost);
	for (unsigned kind = 0; kind < K_KINDS; kind++) {
		for (unsigned t = 0; t < prof_kind_shown[kind] && top[kind][t].count; t++) {
			hakios_tl("dprof: %c %#llx %u\n", prof_kind_letter[kind], top[kind][t].pc, top[kind][t].count);
		}
	}
}

static task_t
prof_find(void)
{
	task_t found = TASK_NULL, task;

	lck_mtx_lock(&tasks_threads_lock);
	queue_iterate(&tasks, task, task_t, tasks) {
		void *p = get_bsdtask_info(task);

		if (p != NULL && strncmp(proc_name_address(p), prof_name, 16) == 0) {
			task_reference(task);
			found = task;
			task_lock(task);
			prof_main = queue_empty(&task->threads) ? THREAD_NULL : (thread_t)queue_first(&task->threads);
			task_unlock(task);
			break;
		}
	}
	lck_mtx_unlock(&tasks_threads_lock);
	return found;
}

/* hakios_prof_thread's thread in prof_task, referenced, or none */
static thread_t
prof_find_thread(void)
{
	thread_t found = THREAD_NULL, th;

	task_lock(prof_task);
	queue_iterate(&prof_task->threads, th, thread_t, task_threads) {
		char name[MAXTHREADNAMESIZE];

		thread_get_thread_name(th, name);
		if (strncmp(name, prof_thread_name, sizeof(name)) == 0) {
			thread_reference(th);
			found = th;
			break;
		}
	}
	task_unlock(prof_task);
	return found;
}

static void
prof_forget_thread(void)
{
	thread_t was = prof_target;

	if (was != THREAD_NULL) {
		prof_target = THREAD_NULL;
		thread_deallocate(was);
	}
}

static void
prof_thread(__unused void *arg, __unused wait_result_t wr)
{
	uint32_t secs = 10;

	PE_parse_boot_argn("hakios_prof_secs", &secs, sizeof(secs));
	secs = MAX(secs, 1);    /* (0 would be a division by zero below, as a product that wrapped to 0 in 32 bits) */
	PE_parse_boot_argn("hakios_pmu", &pmu_set, sizeof(pmu_set));
	PE_parse_boot_argn("hakios_prof_main", &prof_main_only, sizeof(prof_main_only));
	for (uint64_t tick = 1;; tick++) {
		delay(1000);
		if (prof_task == TASK_NULL || !prof_task->active) {
			if (tick % 1000 == 0) {
				prof_forget_thread();
				if (prof_task != TASK_NULL) {
					task_deallocate(prof_task);
				}
				prof_task = prof_find();
			}
			continue;
		}
		if (prof_thread_name[0] != 0) {
			/* (once a second: a thread that ended let go, and the name looked for while there is none) */
			if (tick % 1000 == 0 && prof_target != THREAD_NULL && !prof_target->active) {
				prof_forget_thread();
			}
			if (prof_target == THREAD_NULL) {
				if (tick % 1000 == 0 && (prof_target = prof_find_thread()) != THREAD_NULL) {
					hakios_tl("dprof: %s's thread %s found (id %llu)\n", prof_name, prof_thread_name,
					    thread_tid(prof_target));
				}
				continue;
			}
		}
		for (int cpu = 0; cpu < PROF_CPUS && cpu <= ml_get_max_cpu_number(); cpu++) {
			cpu_data_t *cd = cpu_datap(cpu);
			thread_t t = cd != NULL ? cd->cpu_active_thread : THREAD_NULL;

			if (cpu == cpu_number() || t == THREAD_NULL || get_threadtask(t) != prof_task ||
			    (prof_target != THREAD_NULL && t != prof_target)) {
				continue;
			}
			(void)cpu_xcall(cpu, prof_sample_cpu, &prof_param);
		}
		if (tick % (secs * 1000ull) == 0) {
			prof_images(prof_task);
			prof_report();
			if (pmu_set != 0) {
				pmu_report();
			}
		}
	}
}

/*
 * hakios_prof=all: no PCs, only who is on each CPU, a thousand times a second -- the process each CPU's active thread
 * belongs to (the idle thread counted as "idle") -- and every hakios_prof_secs the processes that had the most of them:
 * which process keeps the cores busy, before asking what in it does.
 */
#define ALL_SLOTS       64

static void
prof_all_thread(__unused void *arg, __unused wait_result_t wr)
{
	static struct {
		char name[17];
		uint32_t count;
	} seen[ALL_SLOTS];
	uint32_t secs = 10, total = 0;

	PE_parse_boot_argn("hakios_prof_secs", &secs, sizeof(secs));
	secs = MAX(secs, 1);    /* (0 would be a division by zero below, as a product that wrapped to 0 in 32 bits) */
	for (uint64_t tick = 1;; tick++) {
		delay(1000);
		for (int cpu = 0; cpu < PROF_CPUS && cpu <= ml_get_max_cpu_number(); cpu++) {
			cpu_data_t *cd = cpu_datap(cpu);
			thread_t t = cd != NULL ? cd->cpu_active_thread : THREAD_NULL;
			const char *name = "?";
			char own[17];

			if (cpu == cpu_number() || t == THREAD_NULL) {
				continue;
			}
			if (cpu_to_processor(cpu) != PROCESSOR_NULL && t == cpu_to_processor(cpu)->idle_thread) {
				name = "idle";
			} else {
				task_t task = get_threadtask(t);
				void *p = task != TASK_NULL ? get_bsdtask_info(task) : NULL;

				if (task == kernel_task) {
					name = "kernel_task";
				} else if (p != NULL) {
					strlcpy(own, proc_name_address(p), sizeof(own));
					name = own;
				}
			}
			total++;
			for (unsigned i = 0; i < ALL_SLOTS; i++) {
				if (seen[i].count == 0 || strncmp(seen[i].name, name, 16) == 0) {
					if (seen[i].count == 0) {
						strlcpy(seen[i].name, name, sizeof(seen[i].name));
					}
					seen[i].count++;
					break;
				}
			}
		}
		if (tick % (secs * 1000ull) == 0 && total != 0) {
			char line[400];
			int at = 0;

			for (unsigned n = 0; n < 12; n++) {
				unsigned best = ALL_SLOTS;

				for (unsigned i = 0; i < ALL_SLOTS; i++) {
					if (seen[i].count != 0 && (best == ALL_SLOTS || seen[i].count > seen[best].count)) {
						best = i;
					}
				}
				if (best == ALL_SLOTS) {
					break;
				}
				at += snprintf(line + at, sizeof(line) - (size_t)at, " %s %u%%", seen[best].name,
				    seen[best].count * 100 / total);
				seen[best].count = 0;
			}
			hakios_tl("dprof: who is on the CPUs (%u samples):%s\n", total, line);
			bzero(seen, sizeof(seen));
			total = 0;
		}
	}
}

/*
 * The hang dump: what every thread is doing, into the loader's log (the PC's live log) as it is found -- for a phone
 * whose user space has stopped (no frames, sweetd silent, the power key not answered) while the kernel still runs and
 * logs. iOS's own log is lost then: logd had not written its last minutes when the phone is forced to restart.
 * Asked for by holding both volume keys for 2 s (buttons.c) or by sysctl kern.hakios.hang_dump=1; its own thread,
 * at the kernel's highest priority, does it. All lines start "hang:", in this order:
 *
 *   hang: dump (WHY) ...           when, the kernel's slide, the shared cache's base and slide (launchd's)
 *   hang: cpu N ...                each processor: off, or the thread on it and where it was (3 looks, 300 ms apart)
 *   hang: busiest ...              the threads that took the most CPU time in the second between two counts: on one
 *                                  processor (the others off while the display is) whoever starves the rest is here
 *   hang: t PID NAME TID TNAME ST pPRI/BASE CPUms hHINT eEVENT k K... u PC,LR    every thread, not the idle ones
 *        ST: R runnable (on a processor or waiting for one), W waiting, U uninterruptibly, S suspended, T ending;
 *        HINT the block_hint (kern/block_hint.h: what kind of wait); EVENT what it waits for (an address, the low 40
 *        bits); K the kernel stack, return addresses as offsets from 0xfffffff000000000 (unslid: they are the
 *        kernel binary's own), or "c" and its continuation for a thread without a stack; PC,LR its user registers as
 *        it last came into the kernel (shared cache addresses: less the slide above).
 *   hang: u PID TID N: A B ...     with kern.hakios.hang_dump=PID: that process's threads' user stacks, frame pointer by
 *                                  frame pointer from the registers it last came into the kernel with (32 frames at
 *                                  most, 8 a line, N the first's number); shared cache addresses less the slide above.
 *                                  Read after the walk, the locks let go: a stack page may need to be brought in.
 *   hang: s PID TID N: A B ...     a chain that ends before 6 frames (code built without frame pointers is under
 *                                  it): the words of its stack, from SP up 4 KB, that point into the shared cache's
 *                                  text or an image below, in order: a scan, so stale words show too.
 *   hang: image PID ADDR PATH      that process's images outside the shared cache, where they were loaded.
 *   hang: end ...
 * Nothing waits for a lock it cannot have: the task list and each task's threads are taken with a try, and walked
 * without the lock when it stays held (read only; a thread that ends meanwhile could make it read freed memory, so
 * that is said).
 */
#define HANG_THREADS    4096
#define HANG_LOOKS      3

static struct {
	uint64_t tid;
	uint64_t cpu;
	int pid;
	char name[17];
	char tname[17];
	int16_t pri;
} hang_was[HANG_THREADS], hang_now[HANG_THREADS];
static uint32_t hang_was_count, hang_now_count;
#define HANG_USER_THREADS       256
#define HANG_USER_FRAMES        32
static volatile int hang_user_pid;      /* (kern.hakios.hang_dump=PID: this process's user stacks too) */
static task_t hang_user_task;
static uint32_t hang_user_count;
static struct {
	uint64_t tid, pc, lr, fp, sp;
} hang_user[HANG_USER_THREADS];
#define HANG_IMAGES     64
static struct {
	uint64_t at;
	char path[72];
} hang_image[HANG_IMAGES];
static uint32_t hang_image_count;
static const char *volatile hang_why;
static volatile uint32_t hang_asked;
static bool hang_started;
static struct {
	volatile uint32_t seq;
	uint64_t tid, pc, lr;
	bool user;
	char name[17];
} hang_cpu[PROF_CPUS];

static uint64_t
hang_unslid(uint64_t a)
{
	a = (uint64_t)VM_KERNEL_STRIP_PTR(a);
	if (VM_KERNEL_IS_SLID(a)) {
		a -= vm_kernel_slide;
	}
	return a;
}

static void
hang_proc_name(task_t task, char out[17], int *pid)
{
	void *p = task != TASK_NULL ? get_bsdtask_info(task) : NULL;

	*pid = task != TASK_NULL ? task_pid(task) : -1;
	if (task == kernel_task) {
		strlcpy(out, "kernel_task", 17);
	} else if (p != NULL) {
		strlcpy(out, proc_name_address(p), 17);
	} else {
		strlcpy(out, "?", 17);
	}
}

/* (in a cross-call's interrupt on the processor looked at) */
static void
hang_sample_cpu(void *arg __unused)
{
	cpu_data_t *cd = getCpuDatap();
	const arm_saved_state_t *st = (const arm_saved_state_t *)cd->cpu_int_state;
	thread_t th = current_thread();
	int cpu = cpu_number(), pid;

	if (cpu < 0 || cpu >= PROF_CPUS) {
		return;
	}
	hang_cpu[cpu].tid = th != THREAD_NULL ? thread_tid(th) : 0;
	hang_proc_name(th != THREAD_NULL ? get_threadtask(th) : TASK_NULL, hang_cpu[cpu].name, &pid);
	if (st != NULL) {
		hang_cpu[cpu].user = PSR64_IS_USER(get_saved_state_cpsr(st));
		hang_cpu[cpu].pc = get_saved_state_pc(st);
		hang_cpu[cpu].lr = get_saved_state_lr(st);
	} else {
		hang_cpu[cpu].pc = hang_cpu[cpu].lr = 0;
	}
	__atomic_fetch_add(&hang_cpu[cpu].seq, 1, __ATOMIC_RELEASE);
}

static void
hang_cpus(unsigned look)
{
	for (int cpu = 0; cpu < PROF_CPUS && cpu <= ml_get_max_cpu_number(); cpu++) {
		processor_t pr = cpu_to_processor(cpu);
		cpu_data_t *cd = cpu_datap(cpu);
		uint32_t seq;

		if (pr == PROCESSOR_NULL || cd == NULL || pr->state == PROCESSOR_OFF_LINE) {
			if (look == 0) {
				hakios_tl("hang: cpu %d off\n", cpu);
			}
			continue;
		}
		if (cpu == cpu_number()) {
			hakios_tl("hang: cpu %d look %u: this dump (state %d)\n", cpu, look, pr->state);
			continue;
		}
		if (cd->cpu_active_thread != THREAD_NULL && cd->cpu_active_thread == pr->idle_thread) {
			hakios_tl("hang: cpu %d look %u: idle\n", cpu, look);
			continue;
		}
		seq = __atomic_load_n(&hang_cpu[cpu].seq, __ATOMIC_ACQUIRE);
		(void)cpu_xcall(cpu, hang_sample_cpu, &prof_param);
		for (unsigned w = 0; w < 50 && __atomic_load_n(&hang_cpu[cpu].seq, __ATOMIC_ACQUIRE) == seq; w++) {
			delay(100);
		}
		if (__atomic_load_n(&hang_cpu[cpu].seq, __ATOMIC_ACQUIRE) == seq) {
			hakios_tl("hang: cpu %d look %u: state %d, no answer to a cross-call in 5 ms (interrupts off there?)\n", cpu,
			    look, pr->state);
			continue;
		}
		hakios_tl("hang: cpu %d look %u: %s tid %llu, %s pc %#llx lr %#llx\n", cpu, look, hang_cpu[cpu].name,
		    hang_cpu[cpu].tid, hang_cpu[cpu].user ? "user" : "kernel",
		    hang_cpu[cpu].user ? hang_cpu[cpu].pc & 0x0000ffffffffffffull : hang_unslid(hang_cpu[cpu].pc),
		    hang_cpu[cpu].user ? hang_cpu[cpu].lr & 0x0000ffffffffffffull : hang_unslid(hang_cpu[cpu].lr));
	}
}

static bool
hang_lock_tasks(void)
{
	for (unsigned i = 0; i < 500; i++) {
		if (lck_mtx_try_lock(&tasks_threads_lock)) {
			return true;
		}
		delay(1000);
	}
	return false;
}

/* one thread's line: what it is, what it waits for, its kernel stack and where it came in from user mode */
static void
hang_thread_line(thread_t th, int pid, const char *name)
{
	char line[192], tname[MAXTHREADNAMESIZE] = "";
	struct recount_times_mach times = recount_thread_times(th);
	int st = th->state, at;
	uint64_t ns;
	const arm_saved_state_t *up = th->machine.upcb;

	thread_get_thread_name(th, tname);
	absolutetime_to_nanoseconds(times.rtm_user + times.rtm_system, &ns);
	at = snprintf(line, sizeof(line), "hang: t %d %.15s %llu %.16s %s%s%s%s%s p%d/%d %llums h%u e%llx k", pid, name,
	    thread_tid(th), tname[0] ? tname : "-", (st & TH_RUN) ? "R" : "", (st & TH_WAIT) ? ((st & TH_UNINT) ? "U" : "W") : "",
	    (st & TH_SUSP) ? "S" : "", (st & TH_TERMINATE) ? "T" : "", (st & (TH_RUN | TH_WAIT | TH_SUSP | TH_TERMINATE)) ? "" : "?",
	    th->sched_pri, th->base_pri, ns / NSEC_PER_MSEC, (unsigned)th->block_hint,
	    (unsigned long long)(th->wait_event & 0xffffffffffull));
	if (th->kernel_stack == 0) {
		at += snprintf(line + at, sizeof(line) - (size_t)at, " c%llx",
		    hang_unslid((uint64_t)(uintptr_t)th->continuation) & 0xfffffffffull);
	} else if ((st & TH_RUN) && th->last_processor != PROCESSOR_NULL && th->last_processor->active_thread == th) {
		at += snprintf(line + at, sizeof(line) - (size_t)at, " on-cpu%d", th->last_processor->cpu_id);
	} else {
		vm_offset_t lo = th->kernel_stack, hi = lo + kernel_stack_size;
		uint64_t fp, lr;

		if (th->machine.kpcb != NULL) {
			fp = th->machine.kpcb->ss_64.fp;
			lr = th->machine.kpcb->ss_64.pc;
		} else {
			/* (kstackptr: the thread's struct thread_kernel_state, whose first member is this context) */
			const arm_kernel_context_t *kc = (const arm_kernel_context_t *)th->machine.kstackptr;

			fp = kc != NULL ? kc->ss.fp : 0;
			lr = kc != NULL ? kc->ss.lr : 0;
		}
		for (unsigned depth = 0; depth < 8 && lr != 0 && at < (int)sizeof(line) - 40; depth++) {
			at += snprintf(line + at, sizeof(line) - (size_t)at, " %llx", hang_unslid(lr) & 0xfffffffffull);
			if (fp < lo || fp + 16 > hi || (fp & 7) != 0) {
				break;
			}
			lr = ((const uint64_t *)fp)[1];
			fp = ((const uint64_t *)fp)[0];
		}
	}
	if (up != NULL && is_saved_state64(up) && at < (int)sizeof(line) - 30) {
		(void)snprintf(line + at, sizeof(line) - (size_t)at, " u %llx,%llx", get_saved_state_pc(up) & 0x0000ffffffffffffull,
		    get_saved_state_lr(up) & 0x0000ffffffffffffull);
	}
	hakios_tl("%s\n", line);
	delay(2000);    /* (the loader's log goes out over USB at its own pace: not faster than it drains) */
}

/* Every thread's CPU time into hang_now (lines: also a line for each thread) */
static void
hang_walk(bool lines)
{
	task_t task;
	bool locked = hang_lock_tasks();

	if (!locked && lines) {
		hakios_tl("hang: the task list's lock is held for 500 ms: walked without it\n");
	}
	hang_now_count = 0;
	queue_iterate(&tasks, task, task_t, tasks) {
		char name[17];
		int pid;
		thread_t th;
		bool tlocked = task_lock_try(task);

		hang_proc_name(task, name, &pid);
		if (!tlocked && lines) {
			hakios_tl("hang: %d %s: its lock is held: its threads walked without it\n", pid, name);
		}
		queue_iterate(&task->threads, th, thread_t, task_threads) {
			struct recount_times_mach times;

			if (th->state & TH_IDLE) {
				continue;
			}
			if (hang_now_count < HANG_THREADS) {
				times = recount_thread_times(th);
				hang_now[hang_now_count].tid = thread_tid(th);
				hang_now[hang_now_count].cpu = times.rtm_user + times.rtm_system;
				hang_now[hang_now_count].pid = pid;
				hang_now[hang_now_count].pri = th->sched_pri;
				strlcpy(hang_now[hang_now_count].name, name, sizeof(hang_now[0].name));
				if (lines) {
					hang_now[hang_now_count].tname[0] = 0;
				} else {
					char tn[MAXTHREADNAMESIZE] = "";

					thread_get_thread_name(th, tn);
					strlcpy(hang_now[hang_now_count].tname, tn, sizeof(hang_now[0].tname));
				}
				hang_now_count++;
			}
			if (lines) {
				hang_thread_line(th, pid, name);
				if (pid == hang_user_pid && pid > 0 && hang_user_count < HANG_USER_THREADS) {
					const arm_saved_state_t *up = th->machine.upcb;

					if (hang_user_task == TASK_NULL) {
						task_reference(task);
						hang_user_task = task;
					}
					if (up != NULL && is_saved_state64(up)) {
						hang_user[hang_user_count].tid = thread_tid(th);
						hang_user[hang_user_count].pc = get_saved_state_pc(up);
						hang_user[hang_user_count].lr = get_saved_state_lr(up);
						hang_user[hang_user_count].fp = get_saved_state_fp(up);
						hang_user[hang_user_count].sp = get_saved_state_sp(up);
						hang_user_count++;
					}
				}
			}
		}
		if (tlocked) {
			task_unlock(task);
		}
	}
	if (locked) {
		lck_mtx_unlock(&tasks_threads_lock);
	}
}

/* Whether a user address is code's: the shared cache's (its slide is the task's) or within 16 MB above an image */
static bool
hang_user_code(uint64_t a)
{
	uint64_t slide = hang_user_task->task_shared_region_slide;

	if (a - slide >= 0x180000000ull && a - slide < 0x260000000ull) {
		return true;
	}
	for (uint32_t k = 0; k < hang_image_count; k++) {
		if (a > hang_image[k].at && a - hang_image[k].at < (16ull << 20)) {
			return true;
		}
	}
	return false;
}

/* A stack scan of hang_user[i]: the words from its SP up 4 KB that point at code, 8 a line */
static void
hang_user_scan(uint32_t i)
{
	const uint64_t va = 0x0000007fffffffffull;
	static uint64_t words[512];
	char line[192];
	int len = 0;
	unsigned found = 0;
	uint64_t sp = hang_user[i].sp & va;

	if (sp == 0 || vm_map_read_user(hang_user_task->map, (vm_map_address_t)sp, words, sizeof(words)) != KERN_SUCCESS) {
		return;
	}
	for (unsigned w = 0; w < 512 && found < 48; w++) {
		uint64_t a = words[w] & va;

		if ((a & 3) != 0 || !hang_user_code(a)) {
			continue;
		}
		if (found % 8 == 0) {
			if (len != 0) {
				hakios_tl("%s\n", line);
				delay(2000);
			}
			len = snprintf(line, sizeof(line), "hang: s %d %llu %u:", hang_user_pid, hang_user[i].tid, found);
		}
		len += snprintf(line + len, sizeof(line) - (size_t)len, " %llx", a);
		found++;
	}
	if (len != 0) {
		hakios_tl("%s\n", line);
		delay(2000);
	}
}

/* The user stacks hang_walk kept the registers of (hang_user_pid's threads), read now that no lock is held */
static void
hang_user_stacks(void)
{
	const uint64_t va = 0x0000007fffffffffull;     /* (the PAC bits off) */

	if (hang_user_task == TASK_NULL) {
		return;
	}
	/* the images outside the shared cache: dyld's all_image_infos (version, count, then the array of
	 * { load address, path, mod date }) */
	hang_image_count = 0;
	if (hang_user_task->all_image_info_addr != 0) {
		uint32_t head[2];
		uint64_t array = 0;

		if (vm_map_read_user(hang_user_task->map, hang_user_task->all_image_info_addr, head, sizeof(head)) == KERN_SUCCESS &&
		    vm_map_read_user(hang_user_task->map, hang_user_task->all_image_info_addr + 8, &array, sizeof(array)) ==
		    KERN_SUCCESS) {
			for (uint32_t k = 0; k < head[1] && k < 2048 && hang_image_count < HANG_IMAGES; k++) {
				uint64_t info[3];

				if (vm_map_read_user(hang_user_task->map, array + 24 * k, info, sizeof(info)) != KERN_SUCCESS) {
					break;
				}
				if (info[0] >= 0x180000000ull && info[0] < 0x300000000ull) {
					continue;
				}
				hang_image[hang_image_count].at = info[0];
				hang_image[hang_image_count].path[0] = 0;
				(void)vm_map_read_user(hang_user_task->map, info[1], hang_image[hang_image_count].path,
				    sizeof(hang_image[0].path) - 1);
				hang_image[hang_image_count].path[sizeof(hang_image[0].path) - 1] = 0;
				hakios_tl("hang: image %d %llx %s\n", hang_user_pid, info[0], hang_image[hang_image_count].path);
				delay(2000);
				hang_image_count++;
			}
		}
	}
	for (uint32_t i = 0; i < hang_user_count; i++) {
		uint64_t chain[HANG_USER_FRAMES], fp = hang_user[i].fp & va;
		unsigned n = 0;

		chain[n++] = hang_user[i].pc & va;
		chain[n++] = hang_user[i].lr & va;
		while (n < HANG_USER_FRAMES && fp != 0 && (fp & 7) == 0) {
			uint64_t frame[2];

			if (vm_map_read_user(hang_user_task->map, (vm_map_address_t)fp, frame, sizeof(frame)) != KERN_SUCCESS ||
			    (frame[1] & va) == 0) {
				break;
			}
			chain[n++] = frame[1] & va;
			if ((frame[0] & va) <= fp) {
				break;
			}
			fp = frame[0] & va;
		}
		for (unsigned at = 0; at < n; at += 8) {
			char line[192];
			int len = snprintf(line, sizeof(line), "hang: u %d %llu %u:", hang_user_pid, hang_user[i].tid, at);

			for (unsigned k = at; k < n && k < at + 8; k++) {
				len += snprintf(line + len, sizeof(line) - (size_t)len, " %llx", chain[k]);
			}
			hakios_tl("%s\n", line);
			delay(2000);
		}
		if (n < 6) {
			hang_user_scan(i);
		}
	}
	task_deallocate(hang_user_task);
	hang_user_task = TASK_NULL;
}

static void
hang_dump(const char *why)
{
	uint64_t now, ns;
	clock_sec_t sec;
	clock_usec_t usec;
	task_t launchd = TASK_NULL, task;
	char line[192] = "";
	int at = 0;

	now = mach_absolute_time();
	absolutetime_to_nanoseconds(now, &ns);
	clock_get_calendar_microtime(&sec, &usec);
	if (hang_lock_tasks()) {
		queue_iterate(&tasks, task, task_t, tasks) {
			if (task_pid(task) == 1) {
				launchd = task;
				break;
			}
		}
		lck_mtx_unlock(&tasks_threads_lock);
	}
	hakios_tl("hang: dump (%s) at %llu.%03llu s (%02u:%02u:%02u UTC); kernel slide %#lx; shared cache %#llx slide %#x\n",
	    why, ns / NSEC_PER_SEC, ns / NSEC_PER_MSEC % 1000, (unsigned)(sec / 3600 % 24), (unsigned)(sec / 60 % 60),
	    (unsigned)(sec % 60), (unsigned long)vm_kernel_slide,
	    launchd != TASK_NULL && launchd->shared_region != NULL ? (unsigned long long)launchd->shared_region->sr_base_address : 0ull,
	    launchd != TASK_NULL && launchd->shared_region != NULL ? launchd->shared_region->sr_slide : 0u);

	/* who is on the processors, and who took the time in one second */
	hang_walk(false);
	bcopy(hang_now, hang_was, sizeof(hang_now[0]) * hang_now_count);
	hang_was_count = hang_now_count;
	for (unsigned look = 0; look < HANG_LOOKS; look++) {
		hang_cpus(look);
		delay(300 * 1000);
	}
	delay(100 * 1000);
	hang_walk(false);
	for (unsigned shown = 0; shown < 12; shown++) {
		uint64_t best_took = 0;
		uint32_t best = HANG_THREADS;

		for (uint32_t i = 0; i < hang_now_count; i++) {
			for (uint32_t j = 0; j < hang_was_count; j++) {
				if (hang_was[j].tid == hang_now[i].tid) {
					uint64_t took = hang_now[i].cpu > hang_was[j].cpu ? hang_now[i].cpu - hang_was[j].cpu : 0;

					if (took > best_took) {
						best_took = took;
						best = i;
					}
					break;
				}
			}
		}
		if (best == HANG_THREADS) {
			break;
		}
		absolutetime_to_nanoseconds(best_took, &ns);
		at += snprintf(line + at, sizeof(line) - (size_t)at, " %d %s %llu %s p%d %llums;", hang_now[best].pid,
		    hang_now[best].name, hang_now[best].tid, hang_now[best].tname[0] ? hang_now[best].tname : "-",
		    hang_now[best].pri, ns / NSEC_PER_MSEC);
		for (uint32_t j = 0; j < hang_was_count; j++) {
			if (hang_was[j].tid == hang_now[best].tid) {
				hang_was[j].cpu = hang_now[best].cpu;   /* (not chosen again) */
			}
		}
		if (at > 120 || shown == 11) {
			hakios_tl("hang: busiest in 1.0 s:%s\n", line);
			at = 0;
			line[0] = 0;
		}
	}
	if (at > 0) {
		hakios_tl("hang: busiest in 1.0 s:%s\n", line);
	}

	/* every thread */
	hang_user_task = TASK_NULL;
	hang_user_count = 0;
	hang_walk(true);
	hang_user_stacks();
	absolutetime_to_nanoseconds(mach_absolute_time() - now, &ns);
	hakios_tl("hang: end: %u threads, %llu ms\n", hang_now_count, ns / NSEC_PER_MSEC);
}

static void
hang_thread(__unused void *arg, __unused wait_result_t wr)
{
	for (;;) {
		assert_wait((event_t)&hang_asked, THREAD_UNINT);
		if (__atomic_exchange_n(&hang_asked, 0, __ATOMIC_ACQ_REL) != 0) {
			clear_wait(current_thread(), THREAD_AWAKENED);
		} else {
			(void)thread_block(THREAD_CONTINUE_NULL);
			(void)__atomic_exchange_n(&hang_asked, 0, __ATOMIC_ACQ_REL);
		}
		hang_dump(hang_why != NULL ? hang_why : "asked");
	}
}

void hakios_hang_dump_request(const char *why);
void hakios_hang_dump_user(int pid);

/* (kern.hakios.hang_dump=PID: the next dump also walks that process's user stacks; 1 or 0: none) */
void
hakios_hang_dump_user(int pid)
{
	hang_user_pid = pid > 1 ? pid : 0;
}

/* (any context that may wake a thread: the buttons' thread, a sysctl) */
void
hakios_hang_dump_request(const char *why)
{
	if (!hang_started) {
		return;
	}
	hang_why = why;
	__atomic_store_n(&hang_asked, 1, __ATOMIC_RELEASE);
	thread_wakeup((event_t)&hang_asked);
}

void hakios_prof_start(void);

void
hakios_prof_start(void)
{
	thread_t thread;

	if (kernel_thread_start_priority(hang_thread, NULL, MAXPRI_KERNEL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
		hang_started = true;
	}
	if (!PE_parse_boot_arg_str("hakios_prof", prof_name, sizeof(prof_name)) || prof_name[0] == 0) {
		return;
	}
	if (strcmp(prof_name, "all") == 0) {
		if (kernel_thread_start_priority(prof_all_thread, NULL, BASEPRI_KERNEL, &thread) == KERN_SUCCESS) {
			thread_deallocate(thread);
		}
		return;
	}
	(void)PE_parse_boot_arg_str("hakios_prof_thread", prof_thread_name, sizeof(prof_thread_name));
	prof_pcs = kalloc_data(PROF_SLOTS * sizeof(prof_pcs[0]), Z_WAITOK | Z_ZERO);
	if (prof_pcs != NULL && kernel_thread_start_priority(prof_thread, NULL, BASEPRI_KERNEL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

/*
 * A panic with processors that do not answer (psci_smp_stop_others(): "did not stop"): what each was running, and for a
 * spinlock that timed out, the return addresses on its owner's kernel stack and on its processor's interrupt stack, unslid,
 * deepest first -- a scan, not a walk (the owner's frame pointer is in a processor that does not answer), so stale words
 * below the live frames show too. Into the loader's log: printf has stopped reaching it by then.
 */
extern void loader_log_line(const char *line);

static void
panic_scan_stack(const char *what, vm_offset_t lo, vm_offset_t hi)
{
	char line[256];
	int at;
	unsigned n = 0;

	if (lo == 0 || hi <= lo) {
		return;
	}
	at = snprintf(line, sizeof(line), "hakios: panic: %s:", what);
	for (vm_offset_t p = lo; p + 8 <= hi && n < 96; p += 8) {
		const uint64_t raw = (uint64_t)VM_KERNEL_STRIP_PTR(*(const uint64_t *)p);

		if (raw < vm_kernel_stext || raw >= vm_kernel_etext) {
			continue;
		}
		n++;
		at += snprintf(line + at, sizeof(line) - (size_t)at, " +%lx:%llx", (unsigned long)(p - lo), hang_unslid(raw) & 0xfffffffffull);
		if (at > (int)sizeof(line) - 32) {
			(void)snprintf(line + at, sizeof(line) - (size_t)at, "\n");
			loader_log_line(line);
			at = snprintf(line, sizeof(line), "hakios: panic: ...");
		}
	}
	(void)snprintf(line + at, sizeof(line) - (size_t)at, "%s\n", n == 0 ? " none" : "");
	loader_log_line(line);
}

void hakios_panic_cpus(void);

void
hakios_panic_cpus(void)
{
	const lck_spinlock_to_info_t lsti = lck_spinlock_timeout_in_progress;
	char line[200], name[17];
	int pid;

	for (int cpu = 0; cpu <= ml_get_max_cpu_number(); cpu++) {
		const cpu_data_t *cdp = cpu_datap(cpu);
		thread_t th = cdp != NULL ? cdp->cpu_active_thread : THREAD_NULL;

		if (cdp == NULL) {
			continue;
		}
		hang_proc_name(th != THREAD_NULL ? get_threadtask(th) : TASK_NULL, name, &pid);
		(void)snprintf(line, sizeof(line), "hakios: panic: cpu %d runs %s[%d] tid %llu%s, pri %d, state %#x\n", cpu, name, pid,
		    th != THREAD_NULL ? thread_tid(th) : 0, th != THREAD_NULL && (th->state & TH_IDLE) ? " (idle)" : "",
		    th != THREAD_NULL ? th->sched_pri : -1, th != THREAD_NULL ? (unsigned)th->state : 0);
		loader_log_line(line);
	}
	if (lsti == NULL || lsti->owner_thread_cur == 0) {
		return;
	}
	thread_t owner = (thread_t)lsti->owner_thread_cur;

	hang_proc_name(get_threadtask(owner), name, &pid);
	(void)snprintf(line, sizeof(line), "hakios: panic: the lock %p's owner: %s[%d] tid %llu, on cpu %d, pri %d, state %#x\n",
	    lsti->lock, name, pid, thread_tid(owner), (int)lsti->owner_cpu, owner->sched_pri, (unsigned)owner->state);
	loader_log_line(line);
	panic_scan_stack("its kernel stack", owner->kernel_stack, owner->kernel_stack + kernel_stack_size);
	if (lsti->owner_cpu <= (uint32_t)ml_get_max_cpu_number() && cpu_datap((int)lsti->owner_cpu) != NULL) {
		const vm_offset_t top = cpu_datap((int)lsti->owner_cpu)->intstack_top;

		panic_scan_stack("its processor's interrupt stack", top - INTSTACK_SIZE, top);
	}
}
