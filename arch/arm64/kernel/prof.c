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
 */
#include <kern/processor.h>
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

static void
prof_sample_cpu(void *arg __unused)
{
	thread_t th = current_thread();
	cpu_data_t *cd = getCpuDatap();
	const arm_saved_state_t *st;

	if (th == THREAD_NULL || get_threadtask(th) != prof_task || (prof_target != THREAD_NULL && th != prof_target) ||
	    (st = (const arm_saved_state_t *)cd->cpu_int_state) == NULL) {
		return;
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

void hakios_prof_start(void);

void
hakios_prof_start(void)
{
	thread_t thread;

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
