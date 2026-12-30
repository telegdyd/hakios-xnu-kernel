/*
 * The clock speed of the processor cores the kernel runs on: the feature "cpufreq-epss", on every Snapdragon since
 * the SDM845.
 *
 *   cpufreq=1      every group of cores that has a core of ours is asked for the top row of its table
 *
 * The boot loader leaves each group of cores at a modest frequency and expects the operating
 * system to ask for more. That is one register write: the hardware (EPSS on the SM8350 and every
 * chip after it, the OSM's firmware on the SDM845 to the SM8250) has a table of frequencies per
 * group and switches the clock source and the supply voltage by itself when told which row is
 * wanted. There is no reason for us ever to want less than the
 * top row, for every group that has a core of ours in it (one core, unless boot-arg cpus=N
 * says more).
 *
 * Register layouts: board/cpufreq_hw.h (Linux drivers/cpufreq/qcom-cpufreq-hw.c, both of its variants). A group
 * whose hardware is not in charge of its clock (the block's enable bit clear) is left alone, as Linux leaves it.
 */
#include <kern/clock.h>
#include <kern/cpu_number.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <sys/board/input.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <sys/work_interval.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>  /* xnu-12377: the KMA flags and kmem_alloc moved to the internal header */

#include "kernel.h"
#include "app_load.h"
#include "app_load_core.h"
#include "board.h"
#include "cpufreq_hw.h"
#include "kconfig.h"
#include "log.h"
#include "mmio.h"
#include "time.h"

extern void hakios_tl(const char *format, ...) __printflike(1, 2);   /* the kernel's log beside the console (input.c) */

/* (the loader's log as well: this runs early, and the kernel's own log of a run keeps only its end) */
#define tell hakios_say

/*
 * Where the block is, which layout it has and which cores each of its groups ("domains") has is the board's
 * data (board/board.h; soc.dtsi, cpufreq { }): on the two phones this was written for, three EPSS groups of
 * 0x1000 at 0x18591000 -- four small cores, three big, one biggest.
 */
#define CPUFREQ_GROUPS          HAKIOS_CPU_GROUPS

static const struct cpufreq_hw_layout *layout = &cpufreq_hw_layouts[HAKIOS_CPUFREQ_EPSS];  /* (the board's, at the start) */

/* a group's block mapped, or 0 when the hardware is not in charge of the group's clock (Linux refuses such a group too) */
static vm_offset_t
domain_map(uint32_t domain)
{
	const struct hakios_board *board = hakios_board();
	vm_offset_t base = ml_io_map(cpufreq_hw_domain(board, domain), cpufreq_hw_map_size(board));

	return (rd(base + layout->enable) & 1) ? base : 0;
}

/*
 * the top row of a group's table (it ends by repeating its last row), and its frequency; and, for the log, each row's core
 * count as one digit (CPUFREQ_HW_CORE_COUNT: rows of count 1 are the ones Linux keeps out as turbo), "4441" for four rows
 */
static uint32_t
table_top(vm_offset_t base, uint32_t *top_khz, char counts[CPUFREQ_HW_ROWS + 1])
{
	uint32_t top = 0;

	*top_khz = 0;
	counts[0] = 0;
	for (uint32_t row = 0; row < CPUFREQ_HW_ROWS; row++) {
		uint32_t entry = rd(base + cpufreq_hw_row(layout, row));
		uint32_t khz = cpufreq_hw_khz(entry);

		if (row > 0 && khz <= *top_khz) {
			break;
		}
		top = row;
		*top_khz = khz;
		counts[row] = (char)('0' + CPUFREQ_HW_CORE_COUNT(entry));
		counts[row + 1] = 0;
	}
	return top;
}

/* How fast a simple loop runs, in thousands of iterations per millisecond. */
static uint32_t
loop_speed(void)
{
	volatile uint64_t sink = 0;
	uint64_t start = mach_absolute_time(), nanos;

	for (uint32_t i = 0; i < 2000000; i++) {
		sink += i;
	}
	absolutetime_to_nanoseconds(mach_absolute_time() - start, &nanos);
	return nanos ? (uint32_t)(2000000ULL * 1000 / nanos) : 0;
}

/*
 * The group of the core with that number in its MPIDR (the device tree's "reg": the number is the second
 * field), by the board's data; -1 for a core the board's groups do not reach.
 */
static int
domain_of(uint32_t phys_id)
{
	return hakios_board_cpu_group_of((phys_id >> 8) & 0xff);
}

/* (the group's top clock in kHz, 0 when the hardware is not in charge of it) */
static uint32_t
raise_domain(uint32_t domain, uint32_t cores)
{
	uint32_t top = 0, top_khz = 0, was;
	char counts[CPUFREQ_HW_ROWS + 1];
	bool turbo = false;
	vm_offset_t base;

	base = domain_map(domain);
	if (base == 0) {
		tell("cpufreq: group %u (%u of our cores): the hardware is not in charge of its clock: left alone\n", domain, cores);
		return 0;
	}
	top = table_top(base, &top_khz, counts);
	was = rd(base + layout->perf_state);
	wr(base + layout->perf_state, top);
	sleep_ms(20);
	tell("cpufreq: group %u (%u of our cores): row %u -> %u of the frequency table, %u MHz\n", domain, cores, was, top,
	    top_khz / 1000);
	/* (only looked at: whether the top rows are ones Linux would leave out, which a phone's log is to tell) */
	for (unsigned i = 0; counts[i] != 0; i++) {
		turbo |= counts[i] == '0' + CPUFREQ_HW_TURBO;
	}
	tell("cpufreq: group %u: the rows' core counts %s%s\n", domain, counts, turbo ? " (1: a row Linux leaves out as turbo)" : "");
	return top_khz;
}

/*
 * The fastest core for the scheduler (osfmk/kern/sched_prim.c, sched_prime_core_wanted(): the window server's render
 * threads there first): the cores of the one group whose top clock is above every other's -- an SM8450's X2, 2995 MHz
 * beside the A710s' 2496. None when two groups share the highest, or when that group is every core.
 */
extern uint64_t sched_prime_cpu_map;

static void
mark_prime(const uint32_t *top_khz)
{
	const ml_topology_info_t *topology = ml_get_topology_info();
	uint32_t best = 0, ties = 0, groups = 0;
	uint64_t map = 0;

	for (uint32_t d = 0; d < CPUFREQ_GROUPS; d++) {
		if (top_khz[d] == 0) {
			continue;
		}
		groups++;
		if (top_khz[d] > top_khz[best] || top_khz[best] == 0) {
			best = d;
			ties = 0;
		} else if (top_khz[d] == top_khz[best] && d != best) {
			ties++;
		}
	}
	if (groups < 2 || ties != 0) {
		return;
	}
	for (unsigned int i = 0; i < topology->num_cpus && i < 64; i++) {
		if (domain_of(topology->cpus[i].phys_id) == (int)best) {
			map |= 1ULL << topology->cpus[i].cpu_id;
		}
	}
	if (map != 0 && (unsigned)__builtin_popcountll(map) < topology->num_cpus) {
		sched_prime_cpu_map = map;
		tell("cpufreq: the fastest core%s for the window server's render threads: %#llx (group %u, %u MHz)\n",
		    __builtin_popcountll(map) > 1 ? "s" : "", map, best, top_khz[best] / 1000);
	}
}

/*
 * The L3 cache's clock, for a look (boot-arg l3=1: raised to its top row; l3_probe=1: its table, the block's words that
 * are not 0, and a load chasing through 2 MB -- past L2, inside L3 -- before and after). Its EPSS block, the device
 * tree's epss_l3_cpu ("qcom,lahaina-epss-l3-cpu", reg 0x18590000 0x4000), sits just before the cores' groups and has
 * their layout: the table at +0x100 (300-1516 MHz here), the row wanted at +0x320 (upstream Linux's sc7280/sm8250
 * epss-l3), which the boot loader leaves at row 0. Raising it changed nothing measured: the chase 7.28 ns against 7.21
 * after, SpringBoard's turn after a tap on an icon 188-193 ms against 190-230 (logs/182753-run.log in hakios-sm7325;
 * a first look, 8.11 against 6.83, did not come again). So it is left where the boot loader put it.
 * On the SM8450 (soc cpufreq { l3 }) the boot loader leaves the vote at row 13 of 0-14, 1555 of 307-1651 MHz
 * (run-20261129-194305); l3=1 there hung the boot before USB came up. Use l3_probe=1 only.
 */
#define L3_EPSS                 0x18590000
#define L3_CHASE_BYTES          (2u << 20)
#define L3_CHASE_STEPS          (1u << 20)

static uint64_t
l3_chase_ns(vm_offset_t buffer)
{
	uint64_t began, t = 0;
	volatile uint64_t *at = (volatile uint64_t *)buffer;

	for (uint32_t i = 0; i < L3_CHASE_STEPS / 8; i++) {
		at = (volatile uint64_t *)(uintptr_t)*at;       /* (warm) */
	}
	began = mach_absolute_time();
	for (uint32_t i = 0; i < L3_CHASE_STEPS; i++) {
		at = (volatile uint64_t *)(uintptr_t)*at;
	}
	absolutetime_to_nanoseconds(mach_absolute_time() - began, &t);
	(void)at;
	return t * 100 / L3_CHASE_STEPS;        /* hundredths of a ns a load */
}

static void
l3_raise(void)
{
	const struct cpufreq_hw_layout *l3 = &cpufreq_hw_layouts[HAKIOS_CPUFREQ_EPSS];  /* (EPSS's, on either kind of chip) */
	uint32_t enabled = 0, probe = 0, top = 0, top_khz = 0, was, lines = L3_CHASE_BYTES / 64, seed = 12345;
	vm_offset_t base, buffer = 0;
	char line[600];
	int used = 0;

	PE_parse_boot_argn("l3", &enabled, sizeof(enabled));
	PE_parse_boot_argn("l3_probe", &probe, sizeof(probe));
	if (enabled == 0 && probe == 0) {
		return;
	}
	/* the board's block (soc: cpufreq { l3, l3-vote }), or the SM7325's where it sits before the cores' groups */
	uint32_t l3_base = hakios_board()->cpufreq.l3, vote = hakios_board()->cpufreq.l3_vote;

	if (l3_base == 0 && hakios_board()->cpufreq.epss == L3_EPSS + 0x1000) {
		l3_base = L3_EPSS;
		vote = l3->perf_state;
	}
	if (l3_base == 0 || vote == 0 || vote >= 0x1000) {
		tell("l3: the board names no L3 clock block (soc cpufreq { l3 }): left alone\n");
		return;
	}
	base = ml_io_map(l3_base, 0x1000);
	for (uint32_t row = 0; row < CPUFREQ_HW_ROWS; row++) {
		uint32_t khz = cpufreq_hw_khz(*(volatile uint32_t *)(base + cpufreq_hw_row(l3, row)));

		if (row > 0 && khz <= top_khz) {
			break;
		}
		top = row;
		top_khz = khz;
		used += snprintf(line + used, sizeof(line) - (size_t)used, " %u:%u", row, khz / 1000);
	}
	if (probe) {
		tell("l3: frequency table (row:MHz)%s; the vote at +%#x reads %u\n", line, vote, *(volatile uint32_t *)(base + vote));
		used = 0;
		/* (only the SM7325's block is read word by word: an SM8450's is its RIMPS firmware's too, and a boot with the dump and the raise hung before USB) */
		for (uint32_t off = 0; hakios_board()->cpufreq.l3 == 0 && off < 0x400 && used < (int)sizeof(line) - 24; off += 4) {
			uint32_t w;

			if (off >= 0x100 && off < 0x300) {
				continue;
			}
			w = *(volatile uint32_t *)(base + off);
			if (w != 0) {
				used += snprintf(line + used, sizeof(line) - (size_t)used, " %x=%x", off, w);
			}
		}
		tell("l3: words not 0:%s\n", line);
		if (kmem_alloc(kernel_map, &buffer, L3_CHASE_BYTES, KMA_KOBJECT | KMA_DATA, VM_KERN_MEMORY_DIAG) == KERN_SUCCESS) {
			/* a random cycle through every 64-byte line: each load waits for the one before */
			static uint32_t perm[L3_CHASE_BYTES / 64];

			for (uint32_t i = 0; i < lines; i++) perm[i] = i;
			for (uint32_t i = lines - 1; i > 0; i--) {
				uint32_t j, t;

				seed = seed * 1103515245u + 12345u;
				j = (seed >> 8) % (i + 1);
				t = perm[i]; perm[i] = perm[j]; perm[j] = t;
			}
			for (uint32_t i = 0; i < lines; i++) {
				*(uint64_t *)(buffer + 64ull * perm[i]) = buffer + 64ull * perm[(i + 1) % lines];
			}
			tell("l3: a load through 2 MB: %llu/100 ns\n", l3_chase_ns(buffer));
		}
	}
	was = *(volatile uint32_t *)(base + vote);
	if (enabled != 0) {
		*(volatile uint32_t *)(base + vote) = top;
		delay_for_interval(20, NSEC_PER_MSEC);
		tell("l3: row %u -> %u of its frequency table (at %#x + %#x), %u MHz\n", was, top, l3_base, vote, top_khz / 1000);
	}
	if (buffer != 0) {
		if (enabled != 0) {
			tell("l3: a load through 2 MB now: %llu/100 ns\n", l3_chase_ns(buffer));
		}
		kmem_free(kernel_map, buffer, L3_CHASE_BYTES);
	}
}

/*
 * The system cache (LLCC: between the cores' L3 and the memory, shared with the GPU and the rest; Linux
 * drivers/soc/qcom/llcc-qcom.c with sc7280's table, the device tree's "qcom,sc7280-llcc" at 0x9200000, 0x9280000
 * and the broadcast block at 0x9600000). Nothing here programmed it: whether the processors' slice is in use is
 * whatever the boot loader left. Boot-arg llcc=1: a look (the block's version, its banks, each slice's attributes
 * and state); llcc=2: the processors' slice (1) and the one of the SMMU's table walks (13) programmed as Linux does
 * and activated, the GPU's two (11, 12) programmed only (activating those is the GPU's own business), and a load
 * chasing through 1-6 MB before and after. The slices activated here are taken back on the way to the loader.
 * What it found here (logs/194716-run.log in hakios-sm7325): version 2.0, two banks, no slice programmed or active.
 * With the processors' slice on, the kernel's chase through 3 MB took 20.7 ns a load against 25.8 (1-2 MB and 4-6 MB
 * the same), but nothing else measured moved: SpringBoard's turn after a tap on an icon 180-190 ms against 196-197,
 * the gap before the opening animation 225-233 ms against 192-242. So it is left off, as the L3's clock is.
 */
#define LLCC_BANK0              0x09200000
#define LLCC_BCAST              0x09600000
#define LLCC_SIZE               0x58000
#define LLCC_HW_INFO            0x30000         /* (broadcast) the version: 0xMMmmpp00 */
#define LLCC_STATUS0            0x3000c         /* (a bank) [31:28] the number of banks */
#define LLCC_ACT_CTRL(n)        ((n) * 0x1000)  /* [0] trigger, [2:1] opcode: 1 activate, 2 deactivate */
#define LLCC_ACT_STATUS(n)      (4 + (n) * 0x1000)      /* [0] active, [1] inactive */
#define LLCC_ATTR0(n)           (0x21000 + 8 * (n))     /* [15:0] reserved ways, [31:16] bonus ways */
#define LLCC_ATTR1(n)           (0x21004 + 8 * (n))     /* [1:0] mode, [2] probe target, [3] fixed, [6:4] priority, [31:16] lines a bank */
#define LLCC_DIS_CAP_ALLOC      0x21f00
#define LLCC_PCB_ACT            0x21f04         /* a bit a slice: kept through a power collapse */
#define LLCC_WRSC_EN            0x21f20
#define LLCC_WRSC_CACHEABLE_EN  0x21f2c
#define LLCC_CHASE_MAX          (6u << 20)

static const struct llcc_slice {
	uint8_t id, priority, fixed, retain, activate;
	uint16_t kb;
} llcc_slices[] = {
	{ 1, 1, 0, 1, 1, 768 },         /* CPUSS: the processors */
	{ 11, 1, 1, 1, 0, 256 },        /* GPUHTW: the GPU's SMMU table walks */
	{ 12, 1, 0, 1, 0, 512 },        /* GPU */
	{ 13, 1, 1, 0, 1, 256 },        /* MMUHWT: the system SMMU's table walks */
};
extern void hakios_llcc_start(void) __attribute__((weak));     /* board/llcc.c: the SM8450's */
extern void hakios_llcc_quiesce(void) __attribute__((weak));
static vm_offset_t llcc_bcast;
static bool llcc_activated;

static void
llcc_chain(vm_offset_t buffer, uint32_t *perm, uint32_t bytes)
{
	uint32_t lines = bytes / 64, seed = 12345;

	for (uint32_t i = 0; i < lines; i++) perm[i] = i;
	for (uint32_t i = lines - 1; i > 0; i--) {
		uint32_t j, t;

		seed = seed * 1103515245u + 12345u;
		j = (seed >> 8) % (i + 1);
		t = perm[i]; perm[i] = perm[j]; perm[j] = t;
	}
	for (uint32_t i = 0; i < lines; i++) {
		*(uint64_t *)(buffer + 64ull * perm[i]) = buffer + 64ull * perm[(i + 1) % lines];
	}
}

static void
llcc_chase_all(vm_offset_t buffer, uint32_t *perm, const char *when)
{
	static const uint32_t sizes[] = { 1u << 20, 2u << 20, 3u << 20, 4u << 20, 6u << 20 };
	char line[200];
	int used = 0;

	for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
		llcc_chain(buffer, perm, sizes[i]);
		used += snprintf(line + used, sizeof(line) - (size_t)used, " %u KB %llu/100 ns,", sizes[i] >> 10,
		    l3_chase_ns(buffer));
	}
	tell("llcc: a load chasing through%s %s\n", line, when);
}

static bool
llcc_act(uint32_t id, bool activate)
{
	volatile uint32_t *ctrl = (volatile uint32_t *)(llcc_bcast + LLCC_ACT_CTRL(id));
	volatile uint32_t *status = (volatile uint32_t *)(llcc_bcast + LLCC_ACT_STATUS(id));
	uint32_t opcode = activate ? 1u << 1 : 2u << 1, waiting_for = activate ? 2u : 1u;

	*ctrl = opcode | 1;             /* the trigger up, then down (Linux: llcc_update_act_ctrl()) */
	*ctrl = opcode;
	for (int i = 0; i < 2000; i++) {        /* (reads only, no delay: this runs with interrupts off as well) */
		if ((*status & waiting_for) == 0) {
			return true;
		}
	}
	return false;
}

static void
llcc_setup(void)
{
	uint32_t mode = 0, version, banks;
	vm_offset_t bank0, buffer = 0;
	uint32_t *perm = NULL;

	PE_parse_boot_argn("llcc", &mode, sizeof(mode));
	if (mode == 0) {
		return;
	}
	/* (an SM8250's OSM is where an SM7325's EPSS is, and its slices are not these) */
	if (hakios_board()->cpufreq.epss != L3_EPSS + 0x1000 || hakios_board()->cpufreq.block != HAKIOS_CPUFREQ_EPSS) {
		tell("llcc: not this SoC (the cores' %s at %#x): left alone\n", layout->name, hakios_board()->cpufreq.epss);
		return;
	}
	llcc_bcast = ml_io_map(LLCC_BCAST, LLCC_SIZE);
	bank0 = ml_io_map(LLCC_BANK0, LLCC_SIZE);
	version = *(volatile uint32_t *)(llcc_bcast + LLCC_HW_INFO);
	banks = *(volatile uint32_t *)(bank0 + LLCC_STATUS0) >> 28;
	tell("llcc: version %#x, %u banks; kept through power collapse %#x, writes' slices %#x/%#x, no capacity %#x\n",
	    version, banks, *(volatile uint32_t *)(llcc_bcast + LLCC_PCB_ACT), *(volatile uint32_t *)(llcc_bcast + LLCC_WRSC_EN),
	    *(volatile uint32_t *)(llcc_bcast + LLCC_WRSC_CACHEABLE_EN), *(volatile uint32_t *)(llcc_bcast + LLCC_DIS_CAP_ALLOC));
	for (uint32_t id = 0; id < 32; id++) {
		uint32_t a0 = *(volatile uint32_t *)(llcc_bcast + LLCC_ATTR0(id)), a1 = *(volatile uint32_t *)(llcc_bcast + LLCC_ATTR1(id));
		uint32_t st = *(volatile uint32_t *)(llcc_bcast + LLCC_ACT_STATUS(id));

		if (a0 != 0 || a1 != 0 || (st & 1) != 0) {
			tell("llcc: slice %2u: %s, ways %#x+%#x, priority %u%s, %u KB\n", id, st & 1 ? "ACTIVE" : st & 2 ? "inactive" : "state 0",
			    a0 & 0xffff, a0 >> 16, (a1 >> 4) & 7, a1 & 8 ? " fixed" : "", (a1 >> 16) * 64 * (banks ? banks : 1) / 1024);
		}
	}
	if (mode != 2) {
		return;
	}
	if (version >= 0x04010000 || banks == 0 || banks > 4) {
		tell("llcc: not the block this was written for: left alone\n");
		return;
	}
	if (kmem_alloc(kernel_map, &buffer, LLCC_CHASE_MAX, KMA_KOBJECT | KMA_DATA, VM_KERN_MEMORY_DIAG) != KERN_SUCCESS ||
	    kmem_alloc(kernel_map, (vm_offset_t *)&perm, LLCC_CHASE_MAX / 64 * sizeof(uint32_t), KMA_KOBJECT | KMA_DATA,
	    VM_KERN_MEMORY_DIAG) != KERN_SUCCESS) {
		if (buffer != 0) {
			kmem_free(kernel_map, buffer, LLCC_CHASE_MAX);
		}
		buffer = 0;
	}
	if (buffer != 0) {
		llcc_chase_all(buffer, perm, "before");
	}
	for (unsigned i = 0; i < sizeof(llcc_slices) / sizeof(llcc_slices[0]); i++) {
		const struct llcc_slice *s = &llcc_slices[i];
		uint32_t lines = s->kb * 1024u / banks / 64, bit = 1u << s->id;

		*(volatile uint32_t *)(llcc_bcast + LLCC_ATTR1(s->id)) = (uint32_t)s->fixed << 3 | (uint32_t)s->priority << 4 | lines << 16;
		*(volatile uint32_t *)(llcc_bcast + LLCC_ATTR0(s->id)) = 0x3fu << 16;
		*(volatile uint32_t *)(llcc_bcast + LLCC_DIS_CAP_ALLOC) &= ~bit;
		*(volatile uint32_t *)(llcc_bcast + LLCC_PCB_ACT) = (*(volatile uint32_t *)(llcc_bcast + LLCC_PCB_ACT) & ~bit) |
		    (s->retain ? bit : 0);
		if (version >= 0x02000000) {
			*(volatile uint32_t *)(llcc_bcast + LLCC_WRSC_EN) &= ~bit;
		}
		if (version >= 0x02010000) {
			*(volatile uint32_t *)(llcc_bcast + LLCC_WRSC_CACHEABLE_EN) &= ~bit;
		}
		if (s->activate) {
			bool done = llcc_act(s->id, true);

			llcc_activated = llcc_activated || done;
			tell("llcc: slice %u (%u KB) activated: %s, state %#x\n", s->id, s->kb, done ? "yes" : "NO",
			    *(volatile uint32_t *)(llcc_bcast + LLCC_ACT_STATUS(s->id)));
		}
	}
	if (buffer != 0) {
		llcc_chase_all(buffer, perm, "after");
		kmem_free(kernel_map, buffer, LLCC_CHASE_MAX);
		kmem_free(kernel_map, (vm_offset_t)perm, LLCC_CHASE_MAX / 64 * sizeof(uint32_t));
	}
}

/* On the way back to the loader (interrupts off): the slices activated above, deactivated. */
static void
llcc_quiesce(void)
{
	if (!llcc_activated) {
		return;
	}
	llcc_activated = false;
	for (unsigned i = 0; i < sizeof(llcc_slices) / sizeof(llcc_slices[0]); i++) {
		if (llcc_slices[i].activate) {
			(void)llcc_act(llcc_slices[i].id, false);
		}
	}
	tell("llcc: the slices activated at boot deactivated for the loader\n");
}

/*
 * Which cores a thread is for (boot-arg qos_place=N, sysctl kern.hakios.qos_place). XNU's Edge scheduler keeps, for each
 * thread group and class of thread, the cluster it prefers: a thread goes there, spills from the fast cores to the small
 * ones when those are overloaded, and an idle fast core takes it back; from the small cores to the fast ones nothing
 * spills. Apple's performance controller sets the preference. Without one it is the boot processor's cluster for
 * everything, and that is a small core: the interface's and the daemons' threads waited in the small cores' queue with
 * fast cores idle, until the small cores were parked (below) and the queue was emptied onto the fast ones, some 100 ms
 * later, ten times a second (20 December: 1900 waits of 60 ms and more, ready to run, in 23 s of a boot). Set here as a
 * performance controller does:
 *   0  nothing set: everything prefers the boot processor's cluster
 *   1  utility and background the small cores, everything else the fast ones
 *   2  background alone the small cores
 * With the display off it is 0 whatever is asked: the cores that are up then are the small ones.
 */
static uint32_t qos_place = 1;
static uint32_t qos_placed, qos_fast_cluster, qos_small_cluster;

static void
qos_place_group(thread_group_data_t data)
{
	const uint32_t how = os_atomic_load(&qos_placed, relaxed);
	uint32_t of_class[PERFCONTROL_CLASS_MAX];

	for (int i = 0; i < PERFCONTROL_CLASS_MAX; i++) {
		of_class[i] = SCHED_PERFCONTROL_PREFERRED_CLUSTER_OVERRIDE_NONE;
	}
	if (how != 0) {
		of_class[PERFCONTROL_CLASS_BACKGROUND] = qos_small_cluster;
	}
	if (how == 1) {
		of_class[PERFCONTROL_CLASS_UTILITY] = qos_small_cluster;
	}
	sched_perfcontrol_thread_group_preferred_clusters_set(data->thread_group_data, how != 0 ? qos_fast_cluster : qos_small_cluster, of_class,
	    SCHED_PERFCONTROL_PREFERRED_CLUSTER_MIGRATE_RUNNING | SCHED_PERFCONTROL_PREFERRED_CLUSTER_MIGRATE_RUNNABLE);
}

/* a thread group there is, or a new one: its app's load kept (board/app_load.c), and its cores set once there is a choice */
static bool qos_placing;
static void
perf_group_new(thread_group_data_t data)
{
	hakios_app_load_group_new(data);
	if (qos_placing) {
		qos_place_group(data);
	}
}

static void gov_frame_work(perfcontrol_state_t state, perfcontrol_work_interval_instance_t frame);
static struct sched_perfcontrol_callbacks perf_callbacks = {
	.version = SCHED_PERFCONTROL_CALLBACKS_VERSION_10,
	.work_interval_ctl = gov_frame_work,
	.thread_group_init = perf_group_new,
	.thread_group_deinit = hakios_app_load_group_gone,
	.csw = hakios_app_load_switch,
	.state_update = hakios_app_load_update,
	.running_timer_expire = hakios_app_load_timer,
};

/* Every thread group there is, and each made from now on (the registration goes over the ones there are) */
static void
qos_place_set(uint32_t how)
{
	os_atomic_store(&qos_placed, how, relaxed);
	qos_placing = true;
	sched_perfcontrol_register_callbacks(&perf_callbacks, hakios_app_load_state_size);
}

/*
 * The small cores parked while the big ones have room (boot-arg park_small=0, sysctl kern.hakios.park_small: not). With
 * qos_place they are taken for what the fast cores have no room for, and nothing of the interface's waits on them. Edge
 * alone would use them too early: with any work at all on the fast cores it puts the next thread on an idle small one,
 * fast cores idle or not (sched_edge_migration_check()), and Control Center opened with 55 frames missed for 30. What
 * follows is of the scheduler before Edge. The scheduler of this kernel
 * (Clutch, on a configuration without SMT) treats every core alike, so the window server's and SpringBoard's threads
 * landed on the Cortex-A55s as often as anywhere, some two and a half times slower than on a Cortex-A78 -- the 16.5
 * kernel made each small core the SMT sibling of a big one, which Clutch refuses ("The clutch scheduler does not
 * support CONFIG_SCHED_SMT"). Measured on the phone (rc.jobs.fps, the 0.7 s after each gesture): with the three small
 * cores, 47.8 frames a second on the home screen's pages and 19 gaps of 50 ms or more; with cpus=4, the big ones alone,
 * 51.5 and 6 (logs/110921-run.log, logs/112454-run.log). The small cores are not taken away, though: they are left out
 * of the scheduler's recommended cores (as Apple's performance controller does with cores it wants idle) while the big
 * ones have time to spare, and recommended again as soon as every big core was busy for most of PARK_MS -- a build or
 * a burst of compiles gets all seven, a gesture the four. The scheduler's own failsafe gives every core back to a
 * real-time thread that would otherwise wait.
 */
#define PARK_MS                 8               /* how often the big cores' load is looked at */
#define PARK_BUSY               85              /* % busy of the least busy big core: every big core is taken */
#define PARK_CALM               60              /* % busy of the least busy big core under which the small ones go again */
#define PARK_CALM_TIMES         8               /* ... that many looks in a row (64 ms) */
extern void sched_perfcontrol_update_recommended_cores(uint32_t recommended_cores);
extern bool ml_cpu_idle_time(int cpu_id, uint64_t *idle);    /* osfmk/arm64/machine_routines.c (patches/0002) */
extern void psci_smp_check_backlog(uint32_t avg_busy_pct) __attribute__((weak));    /* the same */
extern uint32_t psci_smp_screen_off_level(void) __attribute__((weak));
extern uint64_t psci_smp_screen_off_mask(void) __attribute__((weak));
extern void psci_smp_screen_off_stats(uint64_t abs_out[4], uint32_t *levels_out, uint32_t *changes_out) __attribute__((weak));
extern bool hakios_audio_active(void) __attribute__((weak));
extern uint32_t hakios_bcl_paused_cores(void) __attribute__((weak));   /* board/bcl.c: not to be used, by the chip's numbers */
extern bool hakios_screen_off(void);                          /* arch/arm64/kernel/psci_smp.c */
extern void hakios_screen_pause_leeway(uint32_t on_ms, uint32_t off_ms, uint32_t leeway_ms);

static struct {
	uint32_t looks, unparked, parks;        /* since the last line in the log */
} park_stat;
static uint32_t park_wanted = 1;
SYSCTL_DECL(_kern_hakios);
SYSCTL_UINT(_kern_hakios, OID_AUTO, park_small, CTLFLAG_RW | CTLFLAG_LOCKED, &park_wanted, 0,
    "1: the small cores out of the scheduler's hands while the fast ones have room");
SYSCTL_UINT(_kern_hakios, OID_AUTO, qos_place, CTLFLAG_RW | CTLFLAG_LOCKED, &qos_place, 0,
    "0: every thread prefers the boot processor's cluster; 1: utility and background the small cores, the rest the fast; "
    "2: background alone the small");

/*
 * The speed of each group of cores by its load (boot-arg cpu_gov=0: every group at its top row all along, as
 * before). With cpufreq=1 every group was raised to its top row and kept there: idle cores too stood at the top
 * row's voltage, and the SoC ran at 81-86 C on rc.jobs.fps (its thermal lines, logs/140658-run.log), where its
 * own limits hardware held the big cores to 2131 of 2400 MHz and the prime to 2208. Now, at every look (PARK_MS),
 * each group the kernel has all of is set to the lowest row of its table that covers what its busiest core did
 * at the speed it had, with GOV_HEADROOM_PCT to spare: up at once, by half as much again from GOV_UP_BUSY, and down
 * only after GOV_DOWN_LOOKS looks wanted it, to the most any of them wanted. A group with a core the kernel has
 * not got -- the small one, whose core 0 is the loader's, serving the flash while the kernel runs -- stays at
 * its top row. Not with thermal=2, which holds the rows back itself. At the run's end every group is put back
 * at its top row (hakios_ddr_quiesce, on every way back).
 */
#define GOV_HEADROOM_PCT        125
#define GOV_UP_BUSY             90
#define GOV_DOWN_LOOKS          4
#define GOV_FULL_LOOKS          4       /* with the display off: so many full looks in a row are work that lasts (2 to 4 s) */
#define GOV_LOOKS_KEPT          64
#define GOV_ROWS                40
/*
 * And while the interface moves -- a finger on the screen, or a frame shown (the touch driver's
 * samples, the display's swaps) in the last GOV_HINT_MS -- no governed group below GOV_HINT_PCT of its top speed. By
 * load alone a frame's work came in bursts of a few milliseconds every 8.3, half the look busy or less, and the governor
 * held the big cores at 691-806 MHz between gestures and well into each: on the home screen's pages a frame in six
 * came 26 ms or more after the one before, the cores' rows at the bottom in the thermal lines of those seconds
 * (tour warm2, 25.11). Up at the next look (PARK_MS) after the hint, down as before once the hints stop.
 */
#define GOV_HINT_MS             200
/*
 * The top speed itself: the Control Center opened and closed for 120 s, the floor changed every 10 s in the same boot
 * (sysctl, tour govab, 27.11): at 100 % 62.1 frames a second and 11 seconds of 41 under 55; at 80 % 59.9 and 19 of 52 --
 * SpringBoard's main thread works the whole of each frame of the opening (19-20 ms of every 20) and goes as fast as its
 * core. The panel's thermal limits (LMh) still have the last word on a hot phone.
 */
#define GOV_HINT_PCT            100
/* (boot-arg gov_hint_pct=N and sysctl kern.hakios.gov_hint_pct: another floor while the interface moves, 0 to 100 -- for
 * an A/B in one boot, the governor taking a change at its next look) */
static uint32_t gov_hint_pct = GOV_HINT_PCT;
/* gov_split=0: the fast cores at gov_hint_pct while any frame is shown, not at the speed a frame's work needs while it is done */
static uint32_t gov_split = 1;
static uint32_t screen_off_cap = 1;
SYSCTL_DECL(_kern_hakios);
SYSCTL_UINT(_kern_hakios, OID_AUTO, gov_hint_pct, CTLFLAG_RW | CTLFLAG_LOCKED, &gov_hint_pct, 0,
    "the governed groups' floor while the interface moves, in % of their top speed");
SYSCTL_UINT(_kern_hakios, OID_AUTO, gov_split, CTLFLAG_RW | CTLFLAG_LOCKED, &gov_split, 0,
    "1: the fast groups at gov_hint_pct for a finger or an interface in motion, else at the speed a frame's work needs while "
    "it is done, the small one by its load alone; 0: all of them at gov_hint_pct while any frame is shown");
SYSCTL_UINT(_kern_hakios, OID_AUTO, screen_off_cap, CTLFLAG_RW | CTLFLAG_LOCKED, &screen_off_cap, 0,
    "1: cap small group below its efficiency knee while screen is off (lifted on audio or big-core wake); 0: uncapped");
static uint64_t gov_hint_at;            /* mach_absolute_time() of the last hint (touch or frame) */
static uint64_t gov_touch_at;           /* mach_absolute_time() of the last touch hint */
static uint64_t gov_hint_span;          /* GOV_HINT_MS in absolute time */
static uint32_t gov_hinted;             /* looks under a hint since the last line in the log */
static uint64_t gov_motion_at;          /* ... of the last frame of an interface in motion (hakios_cpufreq_frame_shown()) */
static int gov_small_group = -1;
#define GOV_STEPS               64      /* (gov_by_app: speeds are asked for this finely) */
static struct gov_group {
	vm_offset_t base;               /* 0: not governed */
	uint32_t rows, khz[GOV_ROWS], top, cap_row, eff_row, row, down_looks, down_most, full_looks;
	uint32_t load_row;              /* the row its load asks for, and between two frames' work the one it has */
	uint32_t cores;                 /* the kernel's cores in it, by cpu number */
	uint32_t hint_row;              /* the lowest row while the interface moves (gov_hint_pct) */
	uint32_t hint_pct;              /* ...for that floor */
	uint64_t looks_at[GOV_ROWS];    /* (for the log: how many looks at each row) */
	uint32_t mv[GOV_ROWS];          /* each row's voltage, from the table's voltage words (0: not read) */
	uint64_t at[2][GOV_ROWS];       /* time at each row, mach_absolute_time() units: [0] screen on, [1] off */
	uint64_t row_since;             /* ... counted up to here */
	_Atomic uint32_t held;          /* 1: its row is being set (gov_hold()) */
	uint32_t memory_khz, memory_most, memory_downs; /* gov_memory_look() */
	uint32_t held_row;              /* what threads that are no frame's asked for in the last two looks */
	/* gov_by_app (below) */
	uint32_t gives[GOV_ROWS];       /* what a core gives at each row, of APP_LOAD_FULL */
	uint8_t row_of[GOV_STEPS + 1];  /* the lowest row that gives so many GOV_STEPS'ths of it */
	_Atomic uint32_t asked;         /* the highest row asked for since the last look, and one; 0: none */
	uint32_t asked_before;          /* ... in the look before that */
} gov[CPUFREQ_GROUPS];
static bool gov_on;
static LCK_GRP_DECLARE(cpufreq_lck_grp, "hakios-cpufreq");
static LCK_MTX_DECLARE(cpufreq_lock, &cpufreq_lck_grp);
/* kern.hakios.cpupower: time with the screen on and off, under the interface's floor (all since the boot) */
static uint64_t cpw_on, cpw_off, cpw_moving;
static uint32_t cpw_touch_boosts;
/*
 * EPSS's voltage table beside the frequency one (Linux qcom-cpufreq-hw.c: reg_volt_lut 0x200, bits 11:0 in mV). A
 * cycle's dynamic energy goes as the square of the voltage: the log gives each row's against the group's lowest, what
 * the screen-off cap (IOS27-CORE-POWER-PLAN.md, round 2) chooses by.
 */
#define EPSS_VOLT_TABLE         0x200u

extern void hakios_soc_sleep_init(void) __attribute__((weak));
extern void hakios_soc_sleep_follow(const uint32_t *khz, uint32_t groups) __attribute__((weak));

/* the lowest row of G at gov_hint_pct of its top speed or more */
static void
gov_hint_row(struct gov_group *g)
{
	const uint32_t pct = MIN(gov_hint_pct, 100u);

	for (g->hint_row = 0; g->hint_row < g->top && g->khz[g->hint_row] < g->khz[g->top] / 100 * pct; g->hint_row++) {
	}
	g->hint_pct = pct;
}

/* G's row is one processor's to set at a time, some of them in the middle of a switch of threads: interrupts off, and no wait but for that */
static boolean_t
gov_hold(struct gov_group *g)
{
	const boolean_t interrupts = ml_set_interrupts_enabled(FALSE);

	while (os_atomic_xchg(&g->held, 1, acquire) != 0) {
	}
	return interrupts;
}

static void
gov_let_go(struct gov_group *g, boolean_t interrupts)
{
	os_atomic_store(&g->held, 0, release);
	ml_set_interrupts_enabled(interrupts);
}

static bool gov_count_off;              /* the display was off at the last look: whose time it is */

/* (held) the time since the last count, at the row G has had */
static void
gov_count(struct gov_group *g)
{
	const uint64_t now = mach_absolute_time();

	g->at[gov_count_off][g->row] += now - g->row_since;
	g->row_since = now;
}

/* (held) */
static void
gov_set_held(struct gov_group *g, uint32_t row)
{
	row = MIN(row, g->cap_row);
	if (row != g->row) {
		gov_count(g);
		wr(g->base + layout->perf_state, row);
		os_atomic_store(&g->row, row, relaxed);
		hakios_app_load_speed((uint32_t)(g - gov), g->khz[row]);
	}
}

static void
gov_set(struct gov_group *g, uint32_t row)
{
	const boolean_t interrupts = gov_hold(g);

	gov_set_held(g, row);
	gov_let_go(g, interrupts);
}

/*
 * The clocks by what runs (gov_by_app=0, boot-arg and sysctl kern.hakios.gov_by_app: not), in place of the rules above that go by what
 * the screen does, on every board that says what its cores give in a MHz. Each thread that gets a core asks for the speed it needs there (board/app_load.c, "What a thread asks for"), and
 * its group of cores has it from that switch on. Down it goes at the looks, to the most that was asked for in the last one or two of
 * them or is asked for by what runs now. The window server's drawing thread tells its frames: each has the speed that its own time
 * left asks for, from its beginning on, and down it goes there as well (gov_app_settle()). A film's frames begin 8 ms before their
 * time is up and 3 ms before it by turns: with the most of them kept for all, the fastest core stood at its top.
 *
 * What nobody has asked for yet is the work a finger starts: for the first GOV_ONSET_MS of a touch the fast cores have
 * gov_hint_pct of their top speed, as before; after that the apps have been seen at it. With the display off it is the old rule.
 */
#define GOV_ONSET_MS            100
static uint32_t gov_by_app = 1;
static bool gov_app_live;
static _Atomic uint32_t gov_cpu_asks[32];       /* the row that what runs there has asked for, and one; 0: idle */
static uint64_t gov_touch_began, gov_onset_span;
static uint64_t gov_app_raises, gov_app_lowers;
SYSCTL_UINT(_kern_hakios, OID_AUTO, gov_by_app, CTLFLAG_RW | CTLFLAG_LOCKED, &gov_by_app, 0,
    "1: each group of cores at the speed that the apps whose threads run on it need, from the switch of threads on; 0: by the "
    "load at every look, and by what the screen does");

static uint32_t
gov_app_row(const struct gov_group *g, uint32_t asks)
{
	return g->row_of[(MIN(asks, APP_LOAD_FULL) + APP_LOAD_FULL / GOV_STEPS - 1) / (APP_LOAD_FULL / GOV_STEPS)];
}

static void
gov_app_table(struct gov_group *g, uint32_t per_mhz, uint64_t best)
{
	uint32_t row = 0;

	for (uint32_t r = 0; r < g->rows; r++) {
		g->gives[r] = app_load_capacity(g->khz[r], per_mhz, best);
	}
	for (uint32_t s = 0; s <= GOV_STEPS; s++) {
		for (; row < g->top && g->gives[row] < s * (APP_LOAD_FULL / GOV_STEPS); row++) {
		}
		g->row_of[s] = (uint8_t)row;
	}
}

/* the highest row what runs on G now has asked for, and one */
static uint32_t
gov_app_running(const struct gov_group *g)
{
	uint32_t most = 0;

	for (uint32_t cpus = g->cores; cpus != 0; cpus &= cpus - 1) {
		most = MAX(most, os_atomic_load(&gov_cpu_asks[__builtin_ctz(cpus)], relaxed));
	}
	return most;
}

/* up to ROW, if G is under it. Interrupts off, or not */
static void
gov_app_raise(struct gov_group *g, uint32_t row)
{
	const boolean_t interrupts = gov_hold(g);

	if (row > g->row && g->row < g->cap_row) {
		gov_set_held(g, row);
		os_atomic_inc(&gov_app_raises, relaxed);
	}
	gov_let_go(g, interrupts);
}

/* a finger has landed just now */
static bool
gov_touch_begins(uint64_t now)
{
	const uint64_t touch = os_atomic_load(&gov_touch_at, relaxed);

	return touch != 0 && now - touch < gov_hint_span && now - os_atomic_load(&gov_touch_began, relaxed) < gov_onset_span;
}

/* down to what is asked for now, or was in the last one or two looks (held) */
static void
gov_app_settle(struct gov_group *g)
{
	const uint32_t held = MAX(os_atomic_load(&g->asked, relaxed), os_atomic_load(&g->asked_before, relaxed));
	const boolean_t interrupts = gov_hold(g);
	const uint32_t most = MAX(MAX(held, gov_app_running(g)), 1);

	if (most - 1 < g->row) {
		gov_set_held(g, most - 1);
	}
	gov_let_go(g, interrupts);
	/* (as at a look) */
	os_atomic_thread_fence(seq_cst);
	if (gov_app_running(g) > g->row + 1) {
		gov_app_raise(g, gov_app_running(g) - 1);
	}
}

uint32_t
hakios_cpufreq_ask(uint32_t group, uint32_t cpu, uint32_t asks, int how)
{
	struct gov_group *g = &gov[MIN(group, CPUFREQ_GROUPS - 1)];
	uint32_t row;

	if (group >= CPUFREQ_GROUPS || g->base == 0 || cpu >= 32) {
		return asks;
	}
	if (asks == 0) {
		os_atomic_store(&gov_cpu_asks[cpu], 0, relaxed);
		return 0;
	}
	row = gov_app_row(g, asks);
	os_atomic_store(&gov_cpu_asks[cpu], row + 1, relaxed);
	if (how == APP_LOAD_ASK_HELD && row + 1 > os_atomic_load(&g->asked, relaxed)) {
		os_atomic_max(&g->asked, row + 1, relaxed);
	}
	/* (a look that lowers it at this moment looks at the line above again after it has: one of the two sees the other's) */
	os_atomic_thread_fence(seq_cst);
	if (gov_app_live && row > os_atomic_load(&g->row, relaxed)) {
		gov_app_raise(g, row);
	} else if (how == APP_LOAD_ASK_FRAME && gov_app_live && row < os_atomic_load(&g->row, relaxed) &&
	    !gov_touch_begins(mach_absolute_time())) {
		gov_app_settle(g);
	}
	return g->gives[row];
}

void
hakios_cpufreq_settle(uint32_t group)
{
	struct gov_group *g = &gov[MIN(group, CPUFREQ_GROUPS - 1)];

	if (group < CPUFREQ_GROUPS && g->base != 0 && gov_app_live && os_atomic_load(&g->row, relaxed) != 0 &&
	    !gov_touch_begins(mach_absolute_time())) {
		gov_app_settle(g);
	}
}

/* a look (under cpufreq_lock) */
static void
gov_app_look(struct gov_group *g, bool onset)
{
	const uint32_t asked = os_atomic_xchg(&g->asked, 0, relaxed);
	uint32_t most = MAX(MAX(asked, g->asked_before), gov_app_running(g)), row = most != 0 ? most - 1 : 0;

	g->held_row = MAX(asked, g->asked_before) != 0 ? MAX(asked, g->asked_before) - 1 : 0;
	g->asked_before = asked;
	if (onset && (int)(g - gov) != gov_small_group) {
		row = MAX(row, g->hint_row);
	}
	g->load_row = MIN(row, g->cap_row);
	gov_app_lowers += g->load_row < g->row;
	gov_set(g, g->load_row);
	os_atomic_thread_fence(seq_cst);
	if ((most = gov_app_running(g)) > g->row + 1) {
		gov_app_raise(g, most - 1);
	}
}

/* (at a look) by the apps from now on, or not any more */
static void
gov_app_go(bool on)
{
	on = on && hakios_app_load_ask(true);
	if (on == gov_app_live) {
		return;
	}
	if (!on) {
		(void)hakios_app_load_ask(false);
	}
	for (uint32_t d = 0; d < CPUFREQ_GROUPS; d++) {
		os_atomic_store(&gov[d].asked, 0, relaxed);
		gov[d].asked_before = gov[d].down_looks = gov[d].down_most = 0;
	}
	for (uint32_t cpu = 0; cpu < 32 && !on; cpu++) {
		os_atomic_store(&gov_cpu_asks[cpu], 0, relaxed);
	}
	os_atomic_store(&gov_app_live, on, release);
}

/* thermal.c asks to hold a domain at or below row while the governor runs it; false if ungoverned. */
bool
hakios_cpufreq_set_cap(uint32_t domain, uint32_t row)
{
	struct gov_group *g;
	bool owned = false;

	if (domain >= CPUFREQ_GROUPS) {
		return false;
	}
	lck_mtx_lock(&cpufreq_lock);
	g = &gov[domain];
	if (g->base != 0) {
		g->cap_row = MIN(row, g->top);
		g->load_row = MIN(g->load_row, g->cap_row);
		if (g->row > g->cap_row) {
			gov_set(g, g->cap_row);
		}
		owned = true;
	}
	lck_mtx_unlock(&cpufreq_lock);
	return owned;
}

/* the groups the kernel has every core of: their tables, and the governor on (cpufreq=1 has raised them) */
static void
gov_start(void)
{
	const ml_topology_info_t *topology = ml_get_topology_info();
	const struct hakios_board *board = hakios_board();
	uint32_t on = 1, thermal = 1, had[CPUFREQ_GROUPS] = { 0 }, khz[CPUFREQ_GROUPS] = { 0 }, top_khz_of[CPUFREQ_GROUPS] = { 0 };
	int8_t group_of[32];

	PE_parse_boot_argn("cpu_gov", &on, sizeof(on));
	PE_parse_boot_argn("thermal", &thermal, sizeof(thermal));
	if (!on || (thermal >= 2 && !hakios_board_has(HAKIOS_HAS_SOC_SLEEP))) {
		tell("cpufreq: every group at its top row (%s)\n", !on ? "cpu_gov=0" : "thermal=2 holds them back itself");
		return;
	}
	for (unsigned int i = 0; i < topology->num_cpus && i < 32; i++) {
		int d = domain_of(topology->cpus[i].phys_id);

		if (d >= 0) {
			gov[d].cores |= 1u << i;
			had[d]++;
			if (topology->cpus[i].l2_access_penalty != 0 && gov_small_group < 0) {
				gov_small_group = d;
			}
		}
	}
	for (uint32_t d = 0; d < CPUFREQ_GROUPS; d++) {
		struct gov_group *g = &gov[d];
		uint32_t top_khz = 0;

		if (had[d] == 0 || had[d] != board->cpufreq.domain_cores[d]) {
			continue;               /* (none of ours, or a core of the loader's in it) */
		}
		g->base = domain_map(d);
		if (g->base == 0) {
			continue;               /* (not the hardware's: raise_domain() has said so) */
		}
		for (uint32_t row = 0; row < GOV_ROWS && row < CPUFREQ_HW_ROWS; row++) {
			uint32_t khz = cpufreq_hw_khz(rd(g->base + cpufreq_hw_row(layout, row)));

			if (row > 0 && khz <= top_khz) {
				break;
			}
			g->khz[row] = top_khz = khz;
			g->rows = row + 1;
		}
		g->top = g->rows - 1;
		g->cap_row = g->top;
		g->eff_row = g->top;
		if (layout == &cpufreq_hw_layouts[HAKIOS_CPUFREQ_EPSS]) {
			char line[400];
			size_t at = 0;

			for (uint32_t row = 0; row < g->rows; row++) {
				g->mv[row] = rd(g->base + EPSS_VOLT_TABLE + layout->row_size * row) & 0xfffu;
			}
			for (uint32_t row = 0; row < g->rows && g->mv[0] != 0 && at < sizeof(line) - 24; row++) {
				uint32_t pct = 100u * g->mv[row] * g->mv[row] / (g->mv[0] * g->mv[0]);

				at += (size_t)snprintf(line + at, sizeof(line) - at, " %u/%u/%u", g->khz[row] / 1000, g->mv[row], pct);
				if ((int)d == gov_small_group && pct <= 125u) {
					g->eff_row = row;
				}
			}
			tell("cpufreq: group %u MHz/mV/energy a cycle (%% of row 0):%s\n", d, g->mv[0] != 0 ? line : " no voltages");
			if ((int)d == gov_small_group && g->eff_row < g->top) {
				tell("cpufreq: group %u screen-off cap: row %u (%u MHz, %u mV)\n", d, g->eff_row, g->khz[g->eff_row] / 1000,
				    g->mv[g->eff_row]);
			}
		}
		PE_parse_boot_argn("gov_hint_pct", &gov_hint_pct, sizeof(gov_hint_pct));
		PE_parse_boot_argn("gov_split", &gov_split, sizeof(gov_split));
		PE_parse_boot_argn("screen_off_cap", &screen_off_cap, sizeof(screen_off_cap));
		PE_parse_boot_argn("gov_by_app", &gov_by_app, sizeof(gov_by_app));
		gov_hint_row(g);
		/* (an index into khz[] and looks_at[]: never past the table, whatever the register reads; Linux bounds it too) */
		g->load_row = g->row = MIN(rd(g->base + layout->perf_state), g->top);
		g->row_since = mach_absolute_time();
		gov_on = true;
		khz[d] = g->khz[g->row];
		top_khz_of[d] = g->khz[g->top];
		tell("cpufreq: group %u (cores %#x) by its load: %u rows, %u to %u MHz; %u MHz at least while the interface moves\n", d,
		    g->cores, g->rows, g->khz[0] / 1000, g->khz[g->top] / 1000, g->khz[g->hint_row] / 1000);
	}
	if (gov_on) {
		uint64_t best = 0;
		uint32_t asked;

		for (uint32_t d = 0; d < CPUFREQ_GROUPS; d++) {
			/* (what a thread needs of one kind of core says nothing of another without the figures; asked for, it is done all the same) */
			if (gov[d].base != 0 && board->cpufreq.domain_per_mhz[d] == 0 && !PE_parse_boot_argn("gov_by_app", &asked, sizeof(asked))) {
				gov_by_app = 0;
			}
			best = MAX(best, (uint64_t)top_khz_of[d] * (board->cpufreq.domain_per_mhz[d] != 0 ? board->cpufreq.domain_per_mhz[d] : 1024));
		}
		for (uint32_t d = 0; d < CPUFREQ_GROUPS; d++) {
			if (gov[d].base != 0) {
				gov_app_table(&gov[d], board->cpufreq.domain_per_mhz[d] != 0 ? board->cpufreq.domain_per_mhz[d] : 1024, best);
			}
		}
		for (unsigned int i = 0; i < 32; i++) {
			group_of[i] = -1;
			for (uint32_t d = 0; d < CPUFREQ_GROUPS; d++) {
				if (gov[d].base != 0 && (gov[d].cores >> i & 1) != 0) {
					group_of[i] = (int8_t)d;
				}
			}
		}
		hakios_app_load_start(group_of, 32, khz, top_khz_of, board->cpufreq.domain_per_mhz, CPUFREQ_GROUPS);
		/* (from here on the scheduler tells of each switch, and the window server's frames' work) */
		sched_perfcontrol_register_callbacks(&perf_callbacks, hakios_app_load_state_size);
	}
}

/* When the last touch sample was, in mach_absolute_time() (0: none): the GPU's speed asks (board/adreno.c). */
uint64_t
hakios_cpufreq_touch_at(void)
{
	return os_atomic_load(&gov_touch_at, relaxed);
}

/* Touch sample: raise big and fastest groups immediately (no wait for the 8 ms governor tick). */
void
hakios_cpufreq_touch_hint(void)
{
	const uint64_t now = mach_absolute_time(), last = os_atomic_load(&gov_touch_at, relaxed);

	if (last == 0 || now - last > gov_hint_span) {
		os_atomic_store(&gov_touch_began, now, relaxed);
	}
	os_atomic_store(&gov_hint_at, now, relaxed);
	os_atomic_store(&gov_touch_at, now, relaxed);
	if (!gov_on || os_atomic_load(&gov_split, relaxed) == 0) {
		return;
	}
	if (gov_app_live && now - os_atomic_load(&gov_touch_began, relaxed) >= gov_onset_span) {
		return;
	}
	if (!lck_mtx_try_lock(&cpufreq_lock)) {
		return;
	}
	for (uint32_t d = 0; d < CPUFREQ_GROUPS; d++) {
		struct gov_group *g = &gov[d];

		if (g->base == 0 || (int)d == gov_small_group) {
			continue;
		}
		if (g->row < g->hint_row) {
			gov_set(g, g->hint_row);
			cpw_touch_boosts++;
		}
		g->load_row = MAX(g->load_row, MIN(g->hint_row, g->cap_row));
	}
	lck_mtx_unlock(&cpufreq_lock);
}

/*
 * A frame shown, GAP_US after the one before. Three in a row at the panel's own rate: the interface is in motion, and all
 * its programs with it (SpringBoard's part of a frame is told by nobody): the floor of GOV_HINT_PCT, as for a finger.
 * Slower ones are a movie's or the camera's, one like the other: gov_frame_work() has what they need.
 */
#define GOV_IN_MOTION           3
void
hakios_cpufreq_frame_shown(uint32_t gap_us, uint32_t period_us)
{
	static uint32_t quick;          /* (the presenter's thread alone) */
	const uint64_t now = mach_absolute_time();

	os_atomic_store(&gov_hint_at, now, relaxed);
	quick = gap_us < period_us + period_us / 2 ? quick + 1 : 0;
	if (quick >= GOV_IN_MOTION) {
		os_atomic_store(&gov_motion_at, now, relaxed);
	}
}

/*
 * A frame's work, as the window server tells it (os_workgroup_interval_start(), _finish(); bsd/kern/sys_work_interval.c):
 * when it began, when it was done and by when it had to be, which is what the clocks are for. Before, the time between
 * two frames on the panel was all there was to go by: the camera's 60 a second, each a millisecond or three early or late,
 * looked like frames missed all the time, and the fast cores and the memory stood at their top for it.
 * The speed asked for is the one that has the work done in GOV_FRAME_AIM of its time: more at once, less by an eighth of
 * the way a frame. The work is what the thread ran: what it waited for in between takes as long at any speed, and has the
 * rest of the time. The frame's own start is the display's beat, some 2 ms before the thread is at it: its time is from
 * the call on.
 * The fast groups have that speed from the call that begins a frame to the one that ends it, and are at their load's in
 * between: a camera's frame is 3.6 ms of work in 33, and all else ran at the frame's 2.4 and 2.9 GHz meanwhile. The memory
 * does not go up and down with each: it has the frames' speed all along (gov_memory_khz()).
 * The lock is only tried here, in the window server's system call: a look that has it does the same.
 */
#define GOV_FRAME_AIM           70              /* % of its time */
#define GOV_FRAME_MEMORY_KHZ    2600000u        /* as far as the memory goes for frames: the row under its top (soc_sleep.c, floor_rows[]) */
static uint32_t gov_frame_need;                 /* the speed the frames need, in thousandths of the top */
static uint64_t gov_frame_open;                 /* mach_absolute_time() at the start of the frame being worked on (0: none) */
static uint64_t gov_frames, gov_frames_late, gov_frame_us, gov_frame_wait_us, gov_frame_had_us;
static uint64_t gov_frames_apps;                /* that apps told of, of their own */
static uint64_t gov_frames_slow;                /* late, and at the top speed it would have been in time */
/*
 * For gov_by_app: the last frames' work, in ticks at the top speed, and their waiting for the memory (app_load.h); and how much all but
 * GOV_FRAMES_OVER of them stayed within. A new scene's have taken the place of the last one's after a second at 120 a second.
 */
#define GOV_FRAMES              128
#define GOV_FRAMES_OVER         8
static struct { uint32_t work, stalled; } gov_frames_last[GOV_FRAMES];
static uint32_t gov_frames_known, gov_frame_heavy, gov_frame_stalled;
static uint64_t gov_frame_began;                /* mach_absolute_time() at the start of the last one */
static uint32_t gov_frame_pace;                 /* the most the last ones asked for, an eighth less with each: the memory's (gov_memory_khz()) */
static uint32_t gov_frame_asks;                 /* and the speed the last one asked for, of APP_LOAD_FULL */

/* the last frames, one by one (kern.hakios.frame_list): in us the time each had, its plan, what it took, its work, stalls and waiting; the speed
 * it asked for in thousandths, the core it ended on */
#define GOV_FRAMES_KEPT         128
static struct { uint32_t had, plan, took, work, stalled, waited; uint16_t asks, cpu; } gov_frame_list[GOV_FRAMES_KEPT];
static uint32_t gov_frame_listed;

/* the OVERth largest of what the last frames had (0: the largest) */
static uint32_t
gov_frames_within(uint32_t frames, uint32_t over, bool stalled)
{
	uint32_t most[GOV_FRAMES_OVER + 1] = { 0 };

	for (uint32_t i = 0; i < frames; i++) {
		uint32_t is = stalled ? gov_frames_last[i].stalled : gov_frames_last[i].work;

		for (uint32_t n = 0; n <= over; n++) {
			if (is > most[n]) {
				const uint32_t was = most[n];

				most[n] = is;
				is = was;
			}
		}
	}
	return most[over];
}

/* a frame did this much */
static void
gov_frame_learn(struct hakios_app_load_work did)
{
	const uint32_t frames = MIN(gov_frames_known + 1, GOV_FRAMES), over = frames * GOV_FRAMES_OVER / GOV_FRAMES;

	gov_frames_last[gov_frames_known % GOV_FRAMES] = (typeof(gov_frames_last[0])){ (uint32_t)MIN(did.did >> 20, UINT32_MAX),
		(uint32_t)MIN(did.stalled, UINT32_MAX) };
	/* (it goes on from GOV_FRAMES to twice that, and round) */
	gov_frames_known = gov_frames_known + 1 < 2 * GOV_FRAMES ? gov_frames_known + 1 : GOV_FRAMES;
	gov_frame_heavy = MAX(gov_frames_within(frames, over, false), 1u);
	gov_frame_stalled = gov_frames_within(frames, over, true);
}

/*
 * What a frame that begins now and has LEFT ticks asks for: the speed at which 15 in 16 of the last ones would be done with in that time; and
 * from *PLAN ticks on the top, if it is not done then (board/app_load.c), for the others and for what is not counted.
 * One speed, since a cycle's energy goes with the voltage squared: slower at first and the top for the rest had a film's heavy frames in time as
 * well, at 3 to 7 % more from the battery. Which frames count, and from when on the top, was worked out with some 1000 frames each of a
 * film, the home pages, a list, the Control Center and the camera (kern.hakios.frame_list): fewer of them late than with the old rule, or as
 * many, at 3 to 27 % less energy for the work.
 * What a frame waits for the memory no clock shortens: it goes from its time. That is an estimate, believed for half of the time at most.
 */
#define GOV_FRAME_TOP           85              /* % of its time */
static uint32_t
gov_frame_speed(uint64_t left, uint64_t *plan)
{
	const uint64_t work = left - MIN(gov_frame_stalled, left / 2);

	*plan = left * GOV_FRAME_TOP / 100;
	return work == 0 ? APP_LOAD_FULL : (uint32_t)MAX(MIN(((uint64_t)gov_frame_heavy << 20) / work, APP_LOAD_FULL), 1);
}

/* the row of G a frame's work has: its load's and no less than the frames' need while one is worked on */
static uint32_t
gov_frame_row(const struct gov_group *g)
{
	const uint64_t open = os_atomic_load(&gov_frame_open, relaxed);
	const uint32_t need = os_atomic_load(&gov_frame_need, relaxed);
	uint32_t row = g->load_row;

	/* (one that never ends is none) */
	if (os_atomic_load(&gov_split, relaxed) != 0 && (int)(g - gov) != gov_small_group && open != 0 &&
	    mach_absolute_time() - open < gov_hint_span) {
		for (; row < g->top && g->khz[row] < g->khz[g->top] / 1000 * need; row++) {
		}
	}
	return row;
}

static void
gov_frame_rows(void)
{
	if (!lck_mtx_try_lock(&cpufreq_lock)) {
		return;
	}
	for (uint32_t d = 0; gov_on && !gov_app_live && d < CPUFREQ_GROUPS; d++) {
		if (gov[d].base != 0 && (int)d != gov_small_group) {
			gov_set(&gov[d], gov_frame_row(&gov[d]));
		}
	}
	lck_mtx_unlock(&cpufreq_lock);
}

static uint64_t
gov_us(uint64_t ticks)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(ticks, &ns);
	return ns / NSEC_PER_USEC;
}

static void
gov_frame_work(perfcontrol_state_t state, perfcontrol_work_interval_instance_t frame)
{
	static uint64_t number, began, ran;
	static struct hakios_app_load_work before;
	static uint64_t planned;
	struct hakios_app_load_work did;
	const uint64_t now = mach_absolute_time(), runs = thread_get_runtime_self();
	const uint32_t cpu = (uint32_t)cpu_number();
	uint64_t took, used, had = 0;

	/* (what is kept here is of one thread, the window server's) */
	if ((frame->create_flags & WORK_INTERVAL_TYPE_MASK) == WORK_INTERVAL_TYPE_CA_CLIENT) {
		os_atomic_add(&gov_frames_apps, frame->ctl == WORK_INTERVAL_START, relaxed);
		hakios_app_load_draws();
		return;
	}
	if (frame->ctl == WORK_INTERVAL_START) {
		number = frame->instance_id;
		began = now;
		ran = runs;
		os_atomic_store(&gov_frame_open, now, relaxed);
		const bool known = frame->deadline > now && gov_frames_known != 0;
		uint64_t plan = 0;

		/* (a millisecond at least: begun with less, that was not the work's) */
		gov_frame_asks = known ? gov_frame_speed(MAX(frame->deadline - now, gov_hint_span / GOV_HINT_MS), &plan) : 0;
		planned = plan;
		gov_frame_pace = MAX(gov_frame_asks, gov_frame_pace - gov_frame_pace / 8);
		os_atomic_store(&gov_frame_began, now, relaxed);
		before = hakios_app_load_frame(state, true, gov_frame_asks, known ? now + plan : 0);
		gov_frame_rows();
	}
	if (frame->ctl != WORK_INTERVAL_FINISH || frame->instance_id != number) {
		return;
	}
	absolutetime_to_nanoseconds(now - began, &took);
	absolutetime_to_nanoseconds(runs - ran, &used);
	if (frame->deadline > began) {
		absolutetime_to_nanoseconds(frame->deadline - began, &had);
	}
	took /= NSEC_PER_USEC;
	used = MIN(used / NSEC_PER_USEC, took);
	had = MAX(had / NSEC_PER_USEC, 1000);           /* (begun with less than a millisecond left: that was not the work's) */
	for (uint32_t d = 0; frame->deadline != 0 && d < CPUFREQ_GROUPS; d++) {
		const struct gov_group *g = &gov[d];

		if (g->base != 0 && cpu < 32 && (g->cores >> cpu & 1) != 0) {
			const uint64_t speed = 1000ull * g->khz[g->row] / g->khz[g->top];
			const uint32_t need = (uint32_t)MIN(speed * used * 100 / (had * GOV_FRAME_AIM), 1000);
			const uint32_t was = os_atomic_load(&gov_frame_need, relaxed);

			os_atomic_store(&gov_frame_need, need >= was ? need : was - (was - need + 7) / 8, relaxed);
		}
	}
	did = hakios_app_load_frame(state, false, 0, 0);
	did.did -= before.did;
	did.stalled -= before.stalled;
	typeof(gov_frame_list[0]) *kept = &gov_frame_list[gov_frame_listed++ % GOV_FRAMES_KEPT];
	*kept = (typeof(*kept)){ (uint32_t)had, (uint32_t)gov_us(planned), (uint32_t)took, (uint32_t)gov_us(did.did >> 20), (uint32_t)gov_us(did.stalled),
		(uint32_t)(took - used), (uint16_t)(gov_frame_asks * 1000ull >> 20), (uint16_t)cpu };
	gov_frame_learn(did);
	os_atomic_store(&gov_frame_open, 0, relaxed);
	gov_frame_rows();
	if (frame->deadline != 0) {
		os_atomic_inc(&gov_frames, relaxed);
		os_atomic_add(&gov_frames_late, took > had, relaxed);
		os_atomic_add(&gov_frames_slow, took > had && gov_us((did.did >> 20) + did.stalled) + took - used <= had, relaxed);
		os_atomic_add(&gov_frame_us, used, relaxed);
		os_atomic_add(&gov_frame_wait_us, took - used, relaxed);
		os_atomic_add(&gov_frame_had_us, had, relaxed);
	}
}

/*
 * With gov_by_app the memory has its top speed for work that fills a fast core over time, one thread's or many threads' by turns
 * (hakios_app_load_runs_heavy(), _fills(): eight busy threads take turns on the small cores as well, and by its own mean none was heavy;
 * Geekbench's multi-core tests had 2092 MHz of 3196 and a tenth less), and for a finger's first moment. A thread or a frame that runs at the core's top for a millisecond or two does not wait for the memory's last third: a
 * film's late frames alone held it there 80 % of the time, at 4 % more from the battery.
 */
static bool
gov_memory_may_top(const struct gov_group *g, uint64_t now)
{
	if (gov_touch_begins(now)) {
		return true;
	}
	for (uint32_t cpu = 0; cpu < 32; cpu++) {
		if ((g->cores >> cpu & 1) != 0 && (hakios_app_load_runs_heavy(cpu) || hakios_app_load_fills(cpu))) {
			return true;
		}
	}
	return false;
}

/* the speed of group D as the memory follows it (under the lock): its load's, and while frames are shown the one they need */
static uint32_t
gov_memory_khz(uint32_t d)
{
	const struct gov_group *g = &gov[d];
	const uint64_t hint = os_atomic_load(&gov_hint_at, relaxed);
	uint32_t khz = g->khz[g->load_row];

	if (gov_app_live) {
		/* (at the looks it would be at the frames' speed by chance: with it low as one began, a film's took a fifth longer) */
		const uint64_t began = os_atomic_load(&gov_frame_began, relaxed), now = mach_absolute_time();

		/* (what the threads that are no frame's want, and the frames' own pace: not the top that a late one has for the rest of its time) */
		if ((int)d != gov_small_group && !gov_touch_begins(now)) {
			khz = g->khz[MIN(g->held_row, g->cap_row)];
		}
		if ((int)d != gov_small_group && !gov_memory_may_top(g, now)) {
			khz = MIN(khz, GOV_FRAME_MEMORY_KHZ);
		}
		if ((int)d != gov_small_group && began != 0 && now - began < gov_hint_span) {
			khz = MAX(khz, MIN(g->khz[gov_app_row(g, gov_frame_pace)], GOV_FRAME_MEMORY_KHZ));
		}
		return khz;
	}
	if (os_atomic_load(&gov_split, relaxed) != 0 && (int)d != gov_small_group && hint != 0 &&
	    mach_absolute_time() - hint < gov_hint_span) {
		khz = MAX(khz, MIN(g->khz[g->top] / 1000 * os_atomic_load(&gov_frame_need, relaxed), GOV_FRAME_MEMORY_KHZ));
	}
	return khz;
}

static int
frame_list_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	const uint32_t next = gov_frame_listed;
	char line[96];
	int error = 0;

	for (uint32_t i = 0; i < GOV_FRAMES_KEPT && error == 0; i++) {
		const typeof(gov_frame_list[0]) k = gov_frame_list[(next + i) % GOV_FRAMES_KEPT];

		snprintf(line, sizeof(line), "%u %u %u %u %u %u %u %u\n", k.had, k.plan, k.took, k.work, k.stalled, k.waited, k.asks, k.cpu);
		error = SYSCTL_OUT(req, line, strlen(line));
	}
	return error != 0 ? error : SYSCTL_OUT(req, "", 1);
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, frame_list, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0, frame_list_sysctl, "A",
    "the window server's last frames, a line each: us had, planned, taken, of work, stalled, waited; speed asked for, the core");

/*
 * ... at a look (once in each): up at once, down to the most that any look wanted when gov_memory_looks of them wanted less. With
 * gov_by_app the cores' speed is another at each look, and the memory's changed 48 times a second with it as a list was scrolled:
 * 112 frames a second, 116 with the old rule, whose loads come down slowly themselves.
 */
static uint32_t gov_memory_looks = GOV_DOWN_LOOKS;
SYSCTL_UINT(_kern_hakios, OID_AUTO, gov_memory_looks, CTLFLAG_RW | CTLFLAG_LOCKED, &gov_memory_looks, 0,
    "with gov_by_app: after so many looks (of 8 ms) that want less the memory is slower");

static uint32_t
gov_memory_look(uint32_t d)
{
	struct gov_group *g = &gov[d];
	const uint32_t khz = gov_memory_khz(d);

	if (!gov_app_live || khz >= g->memory_khz) {
		g->memory_khz = khz;
		g->memory_most = 0;
		g->memory_downs = 0;
	} else {
		g->memory_most = MAX(g->memory_most, khz);
		if (++g->memory_downs >= gov_memory_looks) {
			g->memory_khz = g->memory_most;
			g->memory_most = 0;
			g->memory_downs = 0;
		}
	}
	return g->memory_khz;
}

static int
frame_work_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	const uint64_t frames = os_atomic_load(&gov_frames, relaxed), n = MAX(frames, 1);
	char text[260];

	snprintf(text, sizeof(text), "%llu frames, %llu late; %llu us of work and %llu of waiting in %llu, the mean; speed needed now "
	    "%u of 1000; apps told of %llu of theirs; %llu late for the speed", frames, os_atomic_load(&gov_frames_late, relaxed), os_atomic_load(&gov_frame_us, relaxed) / n,
	    os_atomic_load(&gov_frame_wait_us, relaxed) / n, os_atomic_load(&gov_frame_had_us, relaxed) / n,
	    os_atomic_load(&gov_frame_need, relaxed), os_atomic_load(&gov_frames_apps, relaxed),
	    os_atomic_load(&gov_frames_slow, relaxed));
	return SYSCTL_OUT(req, text, strlen(text) + 1);
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, frame_work, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0, frame_work_sysctl, "A",
    "the frames' work as the window server tells it, since the boot, and the speed of the fast cores it asks for");

/* (0: with the display off by the busiest small core alone, as with it on -- for an A/B in one boot) */
static uint32_t gov_full_looks = GOV_FULL_LOOKS;
SYSCTL_UINT(_kern_hakios, OID_AUTO, gov_full_looks, CTLFLAG_RW | CTLFLAG_LOCKED, &gov_full_looks, 0,
    "with the display off: so many looks in a row with a core's worth of work on the small cores together, and they have their efficiency row; 0: never");

static struct {
	uint32_t ms, khz;
	uint8_t level, full, busy[4];
} gov_off_list[GOV_LOOKS_KEPT];         /* the last looks with the display off (under the lock) */
static uint32_t gov_off_listed;

static void
gov_off_look(const struct gov_group *g, const uint32_t *busy)
{
	typeof(gov_off_list[0]) *k = &gov_off_list[gov_off_listed++ % GOV_LOOKS_KEPT];
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	k->ms = (uint32_t)(ns / NSEC_PER_MSEC);
	k->khz = g->khz[g->row];
	k->level = psci_smp_screen_off_level != NULL ? (uint8_t)psci_smp_screen_off_level() : 0;
	k->full = (uint8_t)MIN(g->full_looks, 255u);
	for (uint32_t cpu = 0, at = 0; cpu < 32 && at < 4; cpu++) {
		if ((g->cores >> cpu & 1) != 0) {
			k->busy[at++] = (uint8_t)busy[cpu];
		}
	}
}

static int
off_looks_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	const uint32_t next = gov_off_listed;
	char line[64];
	int error = 0;

	for (uint32_t i = 0; i < GOV_LOOKS_KEPT && error == 0; i++) {
		const typeof(gov_off_list[0]) k = gov_off_list[(next + i) % GOV_LOOKS_KEPT];

		snprintf(line, sizeof(line), "%u %u %u %u %u %u %u %u\n", k.ms, k.level, k.busy[0], k.busy[1], k.busy[2], k.busy[3], k.full, k.khz / 1000);
		error = SYSCTL_OUT(req, line, strlen(line));
	}
	return error != 0 ? error : SYSCTL_OUT(req, "", 1);
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, off_looks, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0, off_looks_sysctl, "A",
    "the governor's last looks with the display off, a line each: ms, level, % busy of four small cores, full looks in a row, MHz");

/* a look: BUSY the share of the last look each core was busy, in percent */
static void
gov_look(const uint32_t *busy)
{
	const bool screen_off = hakios_screen_off();
	const uint64_t now = mach_absolute_time();
	const uint64_t hint = os_atomic_load(&gov_hint_at, relaxed);
	const uint64_t touch = os_atomic_load(&gov_touch_at, relaxed);
	const bool moving = hint != 0 && now - hint < gov_hint_span;
	const bool touching = touch != 0 && now - touch < gov_hint_span;
	const bool split = os_atomic_load(&gov_split, relaxed) != 0;
	const bool cap_small = screen_off && os_atomic_load(&screen_off_cap, relaxed) != 0 &&
	    !(hakios_audio_active != NULL && hakios_audio_active()) &&
	    !(psci_smp_screen_off_level != NULL && psci_smp_screen_off_level() >= 2);
	const uint64_t motion = os_atomic_load(&gov_motion_at, relaxed);
	const bool in_motion = motion != 0 && now - motion < gov_hint_span;

	const bool onset = gov_touch_begins(now);

	gov_hinted += moving;
	lck_mtx_lock(&cpufreq_lock);
	gov_app_go(os_atomic_load(&gov_by_app, relaxed) != 0 && !screen_off);
	for (uint32_t d = 0; d < CPUFREQ_GROUPS; d++) {
		struct gov_group *g = &gov[d];
		uint32_t most = 0, together = 0, want, need;

		if (g->base == 0) {
			continue;
		}
		if (g->hint_pct != MIN(gov_hint_pct, 100u)) {
			gov_hint_row(g);
		}
		if (gov_app_live) {
			gov_app_look(g, onset);
			g->looks_at[g->row]++;
			continue;
		}
		for (unsigned int i = 0; i < 32; i++) {
			if ((g->cores >> i) & 1) {
				most = MAX(most, busy[i]);
				together += busy[i];
			}
		}
		/* what the busiest core did, at the speed it had (a frame's work has its own), with room to spare */
		need = (uint32_t)((uint64_t)g->khz[g->load_row] * most * GOV_HEADROOM_PCT / 10000);
		for (want = 0; want < g->top && g->khz[want] < need; want++) {
		}
		if (most >= GOV_UP_BUSY) {
			/* it may want any speed: half as much again, the top in 24 ms from the lowest row */
			for (; want < g->top && g->khz[want] < g->khz[g->load_row] / 2 * 3; want++) {
			}
		}
		if (!split) {
			if (moving && want < g->hint_row) {
				want = g->hint_row;
			}
		} else if ((int)d != gov_small_group && (touching || in_motion)) {
			want = MAX(want, g->hint_row);
		}
		if (cap_small && (int)d == gov_small_group && want > g->eff_row) {
			want = g->eff_row;
		}
		if (screen_off && (int)d == gov_small_group) {
			/*
			 * With the display off, a core's worth of work on the small cores together, look after look: threads that hand a piece
			 * of work to each other and wait for it do one thread's work, on several cores that are each busy for a part of the time.
			 * routined's daily training does that for every distance between two locations: four cores, each a third busy, at 307 MHz
			 * for all of it, and dasd ends it after ten minutes. eff_row then, where a cycle still costs little more than at the
			 * lowest; not for a burst, or the daemons' small work kept the cores there with nothing to do for long.
			 */
			const uint32_t enough = MIN(os_atomic_load(&gov_full_looks, relaxed), 255u);

			g->full_looks = together >= GOV_UP_BUSY ? MIN(g->full_looks + 1, 255u) : 0;
			if (enough != 0 && g->full_looks >= enough) {
				want = MAX(want, g->eff_row);
			}
		}
		want = MIN(want, g->cap_row);
		if (want >= g->load_row) {
			g->load_row = want;
			g->down_looks = 0;
			g->down_most = 0;
		} else {
			g->down_most = MAX(g->down_most, want);
			if (++g->down_looks >= GOV_DOWN_LOOKS) {
				g->load_row = g->down_most;
				g->down_looks = 0;
				g->down_most = 0;
			}
		}
		gov_set(g, gov_frame_row(g));
		g->looks_at[g->row]++;
		if (screen_off && (int)d == gov_small_group) {
			gov_off_look(g, busy);
		}
	}
	lck_mtx_unlock(&cpufreq_lock);
}

/* (every way back to the loader, interrupts off: each governed group at its top row again) */
static void
gov_quiesce(void)
{
	gov_app_live = false;
	for (uint32_t d = 0; d < CPUFREQ_GROUPS; d++) {
		if (gov[d].base != 0) {
			wr(gov[d].base + layout->perf_state, gov[d].top);
		}
	}
	gov_on = false;
}

/* (each look) the time since the last one, at the rows the groups had over it */
static void
cpupower_account(uint64_t span, bool screen_off)
{
	const uint64_t hint = os_atomic_load(&gov_hint_at, relaxed);

	lck_mtx_lock(&cpufreq_lock);
	for (uint32_t d = 0; d < CPUFREQ_GROUPS; d++) {
		if (gov[d].base != 0) {
			const boolean_t interrupts = gov_hold(&gov[d]);

			gov_count(&gov[d]);
			gov_let_go(&gov[d], interrupts);
		}
	}
	gov_count_off = screen_off;
	if (screen_off) {
		cpw_off += span;
	} else {
		cpw_on += span;
		if (hint != 0 && mach_absolute_time() - hint < gov_hint_span) {
			cpw_moving += span;
		}
	}
	lck_mtx_unlock(&cpufreq_lock);
}

static uint64_t
cpupower_ds(uint64_t abs)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(abs, &ns);
	return ns / (NSEC_PER_SEC / 10);
}

static int
cpupower_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	static char text[3600];         /* (under the lock: too big for the stack) */
	size_t at;
	int error;

	lck_mtx_lock(&cpufreq_lock);
	at = (size_t)snprintf(text, sizeof(text),
	    "screen on %llu.%llu s (moving %llu.%llu s, touch_boosts %u), off %llu.%llu s; by app %u, up %llu down %llu, frames ask %llu of 1000 "
	    "for %llu us of work and %llu of stalls",
	    cpupower_ds(cpw_on) / 10, cpupower_ds(cpw_on) % 10, cpupower_ds(cpw_moving) / 10, cpupower_ds(cpw_moving) % 10,
	    cpw_touch_boosts, cpupower_ds(cpw_off) / 10, cpupower_ds(cpw_off) % 10, gov_app_live, os_atomic_load(&gov_app_raises, relaxed),
	    gov_app_lowers, gov_frame_asks * 1000ull >> 20, gov_us(gov_frame_heavy), gov_us(gov_frame_stalled));
	if (psci_smp_screen_off_stats != NULL && at < sizeof(text) - 96) {
		uint64_t lvl_abs[4] = { 0 };
		uint32_t lvls = 0, chg = 0;

		psci_smp_screen_off_stats(lvl_abs, &lvls, &chg);
		at += (size_t)snprintf(text + at, sizeof(text) - at, "; off_lvls (%u chg)", chg);
		for (uint32_t l = 0; l < lvls && l < 4 && at < sizeof(text) - 24; l++) {
			uint64_t ds = cpupower_ds(lvl_abs[l]);

			at += (size_t)snprintf(text + at, sizeof(text) - at, " L%u:%llu.%llu", l, ds / 10, ds % 10);
		}
	}
	for (uint32_t d = 0; d < CPUFREQ_GROUPS && at < sizeof(text) - 64; d++) {
		if (gov[d].base == 0) {
			continue;
		}
		for (uint32_t o = 0; o < 2 && at < sizeof(text) - 64; o++) {
			at += (size_t)snprintf(text + at, sizeof(text) - at, "; g%u %s (MHz: s)", d, o ? "off" : "on");
			for (uint32_t r = 0; r < gov[d].rows && at < sizeof(text) - 24; r++) {
				uint64_t ds = cpupower_ds(gov[d].at[o][r]);

				if (ds != 0) {
					at += (size_t)snprintf(text + at, sizeof(text) - at, " %u: %llu.%llu", gov[d].khz[r] / 1000, ds / 10,
					    ds % 10);
				}
			}
		}
	}
	error = SYSCTL_OUT(req, text, strlen(text) + 1);
	lck_mtx_unlock(&cpufreq_lock);
	return error;
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, cpupower, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0, cpupower_sysctl, "A",
    "time at each row of each governed group with the screen on and off, and under the interface's floor, since the boot");

/* the kernel's cores that are not to be used while the battery cannot give more; the others are left at least one */
static uint32_t
paused_cores(const ml_topology_info_t *topology, uint32_t big)
{
	const uint32_t cores = hakios_bcl_paused_cores != NULL ? hakios_bcl_paused_cores() : 0;
	uint32_t paused = 0;

	for (unsigned int i = 0; cores != 0 && i < topology->num_cpus && i < 32; i++) {
		paused |= (cores >> (topology->cpus[i].phys_id >> 8 & 0xff) & 1) << i;
	}
	return (big & ~paused) != 0 ? paused : 0;
}

static void
park_thread(void *arg __unused, wait_result_t wr __unused)
{
	const ml_topology_info_t *topology = ml_get_topology_info();
	uint64_t idle_before[MAX_CPUS] = { 0 }, then = mach_absolute_time(), said = then, ten;
	uint32_t big = 0, all = 0, calm = 0, told;
	bool parked;

	for (unsigned int i = 0; i < topology->num_cpus && i < MAX_CPUS && i < 32; i++) {
		all |= 1u << i;
		if (topology->cpus[i].l2_access_penalty == 0) {
			big |= 1u << i;
			qos_fast_cluster = topology->cpus[i].cluster_id;
		} else {
			qos_small_cluster = topology->cpus[i].cluster_id;
		}
	}
	const bool unequal = big != all && big != 0;
	const bool placing = unequal && qos_fast_cluster != qos_small_cluster;

	if (!unequal && !gov_on) {
		return;
	}
	nanoseconds_to_absolutetime(10 * NSEC_PER_SEC, &ten);
	nanoseconds_to_absolutetime(GOV_HINT_MS * NSEC_PER_MSEC, &gov_hint_span);
	nanoseconds_to_absolutetime(GOV_ONSET_MS * NSEC_PER_MSEC, &gov_onset_span);
	parked = unequal && park_wanted != 0;
	told = all;
	if (parked) {
		sched_perfcontrol_update_recommended_cores(big);
		told = big;
		park_stat.parks++;
		printf("cpufreq: small cores %#x parked while the big ones (%#x) have room (park_small=0: not)\n", all & ~big, big);
	}
	for (;;) {
		const bool parking = unequal && park_wanted != 0;
		uint64_t now, least = 100;
		uint32_t busy_of[32] = { 0 };

		/*
		 * With the display off (arch/arm64/kernel/psci_smp.c): a look every 400 ms, up to 600 ms later with another wake (a
		 * timer of its own woke a core out of the SoC's sleep 125 times a second), and the small cores given back: the one
		 * processor of screen-off-cores still up is a small one.
		 */
		const bool screen_off = hakios_screen_off();
		const uint32_t place = screen_off ? 0 : MIN(qos_place, 2u);
		uint32_t paused;

		if (placing && place != qos_placed) {
			qos_place_set(place);
		}
		hakios_screen_pause_leeway(PARK_MS, 400, 600);
		now = mach_absolute_time();
		paused = paused_cores(topology, big);
		uint64_t on_mask = (screen_off && psci_smp_screen_off_mask != NULL) ? psci_smp_screen_off_mask() : all;
		uint32_t busy_sum = 0, busy_cnt = 0;
		for (unsigned int i = 0; i < topology->num_cpus && i < MAX_CPUS && i < 32; i++) {
			uint64_t idle = 0, busy;

			if (!ml_cpu_idle_time((int)i, &idle)) {
				continue;
			}
			busy = (now - then) > (idle - idle_before[i]) ? (now - then) - (idle - idle_before[i]) : 0;
			idle_before[i] = idle;
			busy_of[i] = (uint32_t)MIN(100, 100 * busy / (now - then));
			if ((on_mask >> i) & 1) {
				busy_sum += busy_of[i];
				busy_cnt++;
			}
			if (((big & ~paused) >> i) & 1) {
				least = MIN(least, 100 * busy / (now - then));
			}
		}
		if (psci_smp_check_backlog != NULL) {
			psci_smp_check_backlog(busy_cnt != 0 ? busy_sum / busy_cnt : 0);
		}
		if (gov_on) {
			cpupower_account(now - then, screen_off);
		}
		then = now;
		park_stat.looks++;
		if (gov_on) {
			gov_look(busy_of);
		}
		if (hakios_soc_sleep_follow != NULL) {
			uint32_t khz[CPUFREQ_GROUPS] = { 0 };

			lck_mtx_lock(&cpufreq_lock);
			for (uint32_t d = 0; d < CPUFREQ_GROUPS; d++) {
				if (gov[d].base != 0) {
					khz[d] = gov_memory_look(d);
				}
			}
			lck_mtx_unlock(&cpufreq_lock);
			hakios_soc_sleep_follow(khz, CPUFREQ_GROUPS);
		}
		if (!parking && !parked) {
			/* (no parking: the governor alone) */
		} else if (screen_off || !parking || paused != 0) {    /* (with fast cores not to be used, the small ones stand in) */
			if (parked) {
				parked = false;
				park_stat.unparked++;
			}
			calm = 0;
		} else if (parked && least >= PARK_BUSY) {
			parked = false;
			calm = 0;
			park_stat.unparked++;
		} else if (!parked) {
			calm = least < PARK_CALM ? calm + 1 : 0;
			if (calm >= PARK_CALM_TIMES) {
				parked = true;
				park_stat.parks++;
			}
		}
		if (told != ((parked ? big : all) & ~paused)) {
			told = (parked ? big : all) & ~paused;
			sched_perfcontrol_update_recommended_cores(told);
		}
		if (now - said >= ten) {
			char rows[96] = "";
			size_t at = 0;

			/* (and how many looks each governed group spent at each row, its top last: "g1 0:12 7:30 ...") */
			for (uint32_t d = 0; gov_on && d < CPUFREQ_GROUPS && at < sizeof(rows) - 16; d++) {
				if (gov[d].base == 0) {
					continue;
				}
				at += (size_t)snprintf(rows + at, sizeof(rows) - at, " g%u", d);
				for (uint32_t r = 0; r < gov[d].rows && at < sizeof(rows) - 12; r++) {
					if (gov[d].looks_at[r] != 0) {
						at += (size_t)snprintf(rows + at, sizeof(rows) - at, " %u:%llu", r, gov[d].looks_at[r]);
					}
				}
				memset(gov[d].looks_at, 0, sizeof(gov[d].looks_at));
			}
			hakios_tl("tl: k %u looks (%u while the interface moved), %u times the small cores taken, %u times parked again, %s now;%s\n",
			    park_stat.looks, gov_hinted, park_stat.unparked, park_stat.parks, !parking ? "not parked" : parked ? "parked" : "taken",
			    rows);
			gov_hinted = 0;
			memset(&park_stat, 0, sizeof(park_stat));
			said = now;
		}
	}
}

static void
park_start(void)
{
	thread_t thread;

	PE_parse_boot_argn("park_small", &park_wanted, sizeof(park_wanted));
	PE_parse_boot_argn("qos_place", &qos_place, sizeof(qos_place));
	if (kernel_thread_start(park_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

/* every group back at its top row and the cache slices as the boot loader left them, for the loader (hakios_ddr_quiesce) */

void
hakios_cpufreq_quiesce(void)
{
	if (gov_on) {
		gov_quiesce();
	}
	llcc_quiesce();
	if (hakios_llcc_quiesce != NULL) {
		hakios_llcc_quiesce();
	}
}

void
hakios_cpufreq_init(void)
{
	const ml_topology_info_t *topology = ml_get_topology_info();
	uint32_t enabled = 0, cores[CPUFREQ_GROUPS] = { 0 }, before, here;

	hakios_cpuload_start();
	PE_parse_boot_argn("cpufreq", &enabled, sizeof(enabled));
	if (CONFIG_QCOM_DDR_VOTE) {
		hakios_ddr_init(enabled != 0);  /* (the memory first, as before: bsd/dev/board/ddr.c) */
	}
	if (!enabled) {
		park_start();           /* (the small cores parked all the same: no clocks are touched for that) */
		return;
	}
	if (!hakios_board_has(HAKIOS_HAS_CPUFREQ_EPSS)) {
		tell("cpufreq: disabled: this board's board.dts lists no \"cpufreq-epss\"\n");
		park_start();
		return;
	}
	layout = cpufreq_hw_layout(hakios_board());
	for (unsigned int i = 0; i < topology->num_cpus; i++) {
		int domain = domain_of(topology->cpus[i].phys_id);

		if (domain >= 0) {
			cores[domain]++;
		}
	}
	/* (whichever core this thread happens to be on, and stays on or not: it only goes to the log) */
	here = (uint32_t)(__builtin_arm_rsr64("MPIDR_EL1") >> 8) & 0xff;
	before = loop_speed();
	uint32_t top_khz[CPUFREQ_GROUPS] = { 0 };

	for (uint32_t domain = 0; domain < CPUFREQ_GROUPS; domain++) {
		if (cores[domain] != 0) {
			top_khz[domain] = raise_domain(domain, cores[domain]);
		}
	}
	mark_prime(top_khz);
	tell("cpufreq: on core %u a loop ran at %u, now at %u\n", here, before, loop_speed());
	hakios_membench();                      /* (after the cores' clocks: bsd/dev/board/bench.c) */
	l3_raise();
	llcc_setup();
	if (hakios_llcc_start != NULL) {
		hakios_llcc_start();
	}
	/* the groups by their load from here on (cpu_gov), and the small cores parked (park_small): one thread looks */
	gov_start();
	if (hakios_soc_sleep_init != NULL) {
		hakios_soc_sleep_init();
	}
	park_start();
}
