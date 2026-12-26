/*
 * The system cache of the SM8450 (LLCC, four banks of 1 MB between everything on the chip and the memory). It is cut into
 * slices, one for each user; a request carries its slice's number, and only an active slice keeps anything. The boot
 * loader leaves every slice inactive, so until Linux's driver, or this one, starts, nothing of the cache is in use. Linux
 * drivers/soc/qcom/llcc-qcom.c, sm8450_data, which is what the phone's own llcc-qcom.ko writes (waipio_data).
 * (The SM7325's: cpufreq.c, llcc_setup().)
 *
 * On by default, boot-arg llcc=0 or sysctl kern.hakios.llcc=0 not: the table written and the slices Linux switches on at
 * the start switched on: the processors' memory and table walks, the system SMMU's table walks and the write cache.
 * Measured in one boot (2026-12-26), what goes between this cache and the memory (kern.hakios.mem_traffic): the home pages
 * 671 -> 463 MB/s, Control Center 1529 -> 1072, Settings 1067 -> 832, panning in Maps 1752 -> 1461. A load through 8 MB,
 * past the cores' own caches, 25.4 -> 8.5 ns, through 10 MB 50.6 -> 26.4.
 *
 * Not the GPU's slices (11 its SMMU's table walks, 12 its own memory; Linux: a7xx_llc_activate()). Tried in the same boot
 * with GBIF_SCACHE_CNTL0/1 as Linux writes them: slice 12 stayed empty until the core's uncached memory was mapped as the
 * system cache's to keep (0xf4 for 0x44 in the SMMU's MAIR0), then filled its 2 MB, and the GPU took as many cycles a frame
 * as before, with no less going to the memory than with the processors' slices alone.
 *
 * The pages of the modem's slices are not ours: a read of slice 7's status resets the phone at once.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <os/atomic_private.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>

#include "kernel.h"
#include "board.h"
#include "log.h"
#define HAKIOS_MMIO_EXACT
#include "mmio.h"

#define tell hakios_say

#define LLCC_BCAST              0x19a00000      /* live.dts: cache-controller@19200000 (qcom,waipio-llcc), "llcc_broadcast_base": every bank at once */
#define LLCC_SIZE               0x80000
#define LLCC_ACT_CTRL(n)        ((n) * 0x1000)  /* [0] trigger, [2:1] opcode: 1 activate, 2 deactivate */
#define LLCC_ACT_STATUS(n)      (4 + (n) * 0x1000)      /* [0] active, [1] inactive, [31:16] the lines of a bank it holds */
#define LLCC_ATTR0(n)           (0x21000 + 8 * (n))     /* [15:0] reserved ways, [31:16] bonus ways */
#define LLCC_ATTR1(n)           (0x21004 + 8 * (n))     /* [1:0] mode, [2] probe target, [3] fixed, [6:4] priority, [31:16] lines a bank */
#define LLCC_DIS_CAP_ALLOC      0x21f00
#define LLCC_PCB_ACT            0x21f04         /* a bit a slice: kept through a power collapse */
#define LLCC_WRSC_EN            0x21f20
#define LLCC_WRSC_CACHEABLE_EN  0x21f2c
#define LLCC_BANKS              4u              /* (its register 0x3400c, [31:28]; the version, 0x34000: 3.1) */

#define FIXED   1u
#define RETAIN  2u
#define INIT    4u
#define WRITES  8u
#define TCM     16u

static const struct llcc_slice {
	uint8_t id, priority, flags;
	uint16_t kb, bonus, reserved;
} llcc_slices[] = {
	{ 1, 1, RETAIN | INIT, 3072, 0xffff, 0 },               /* CPUSS: the processors */
	{ 2, 3, FIXED | RETAIN, 512, 0xffff, 0 },               /* VIDSC0 */
	{ 6, 1, FIXED, 1024, 0xffff, 0 },                       /* AUDIO */
	{ 7, 3, RETAIN, 1024, 0xffff, 0 },                      /* MDMHPGRW */
	{ 9, 1, FIXED | RETAIN, 1024, 0xffff, 0 },              /* MODHW */
	{ 10, 1, FIXED | RETAIN, 4096, 0xffff, 0 },             /* CMPT */
	{ 11, 1, FIXED | RETAIN, 512, 0xffff, 0 },              /* GPUHTW: the GPU's SMMU's table walks */
	{ 12, 1, FIXED | RETAIN | WRITES, 2048, 0xffff, 0 },    /* GPU */
	{ 13, 1, FIXED | INIT, 768, 0xffff, 0 },                /* MMUHWT: the system SMMU's table walks */
	{ 16, 2, FIXED | RETAIN, 4096, 0xffff, 0 },             /* DISP */
	{ 21, 1, FIXED | RETAIN, 1024, 0xf000, 0 },             /* MDMPNG */
	{ 22, 1, FIXED, 1024, 0xffff, 0 },                      /* AUDHW */
	{ 28, 3, FIXED | RETAIN, 256, 0xffff, 0 },              /* CVP */
	{ 29, 1, FIXED | RETAIN, 64, 0xf000, 0 },               /* MODPE */
	{ 30, 3, FIXED | RETAIN | TCM, 1024, 0, 0xf0 },         /* APTCM */
	{ 31, 1, FIXED | INIT, 512, 0xffff, 0 },                /* WRCACHE */
	{ 17, 1, FIXED | RETAIN, 512, 0xffff, 0 },              /* CVPFW */
	{ 3, 1, FIXED | RETAIN, 1024, 0xffff, 0 },              /* CPUSS1 */
	{ 4, 3, FIXED | RETAIN, 256, 0xffff, 0 },               /* CAMEXP0 */
	{ 23, 1, FIXED | INIT, 256, 0x0fff, 0 },                /* CPUMTE */
	{ 5, 1, FIXED | RETAIN | INIT, 512, 0xffff, 0 },        /* CPUHWT: the processors' table walks */
	{ 27, 3, FIXED | RETAIN, 256, 0xffff, 0 },              /* CAMEXP1 */
	{ 8, 1, FIXED, 2048, 0xffff, 0 },                       /* AENPU */
};
#define LLCC_SLICES     (sizeof(llcc_slices) / sizeof(llcc_slices[0]))

static vm_offset_t llcc_bcast;
static uint32_t llcc_active;            /* the slices switched on here, a bit each */
static bool llcc_programmed;
static LCK_GRP_DECLARE(llcc_group, "hakios-llcc");
static LCK_MTX_DECLARE(llcc_lock, &llcc_group);

void hakios_llcc_start(void);
void hakios_llcc_quiesce(void);
void hakios_llcc_sleep(bool asleep);

/* a slice on or off (Linux: llcc_update_act_ctrl()); reads its status until it is so. Interrupts may be off. */
static bool
llcc_act(uint32_t id, bool on)
{
	const uint32_t opcode = on ? 1u << 1 : 2u << 1, waiting_for = on ? 2u : 1u;

	wr(llcc_bcast + LLCC_ACT_CTRL(id), opcode | 1);
	wr(llcc_bcast + LLCC_ACT_CTRL(id), opcode);
	for (int i = 0; i < 100000; i++) {
		if ((rd(llcc_bcast + LLCC_ACT_STATUS(id)) & waiting_for) == 0) {
			llcc_active = on ? llcc_active | 1u << id : llcc_active & ~(1u << id);
			return true;
		}
	}
	return false;
}

/* every slice's row, as the phone's own driver writes it: writes alone, nothing of the block is read */
static void
llcc_program(void)
{
	uint32_t retain = 0, writes = 0;

	for (unsigned i = 0; i < LLCC_SLICES; i++) {
		const struct llcc_slice *s = &llcc_slices[i];
		const uint32_t lines = s->kb * 1024u / LLCC_BANKS / 64;

		wr(llcc_bcast + LLCC_ATTR1(s->id), ((s->flags & TCM) ? 1u : 0) | ((s->flags & FIXED) ? 1u << 3 : 0) |
		    (uint32_t)s->priority << 4 | lines << 16);
		wr(llcc_bcast + LLCC_ATTR0(s->id), s->reserved | (uint32_t)s->bonus << 16);
		retain |= (s->flags & RETAIN) ? 1u << s->id : 0;
		writes |= (s->flags & WRITES) ? 1u << s->id : 0;
	}
	wr(llcc_bcast + LLCC_WRSC_EN, writes);
	wr(llcc_bcast + LLCC_WRSC_CACHEABLE_EN, 0);
	wr(llcc_bcast + LLCC_DIS_CAP_ALLOC, 0);
	wr(llcc_bcast + LLCC_PCB_ACT, retain);
	llcc_programmed = true;
}

/* on the way back to the loader (interrupts off): what was switched on here, off */
void
hakios_llcc_quiesce(void)
{
	for (uint32_t id = 0; id < 32 && llcc_bcast != 0; id++) {
		if (llcc_active >> id & 1) {
			(void)llcc_act(id, false);
		}
	}
}

/* the slices of the start on or off; how many did not answer */
static unsigned
llcc_switch(bool on)
{
	unsigned failed = 0;

	for (unsigned i = 0; i < LLCC_SLICES; i++) {
		const uint32_t id = llcc_slices[i].id;

		if ((llcc_slices[i].flags & INIT) && ((llcc_active >> id & 1) != 0) != on) {
			failed += llcc_act(id, on) ? 0 : 1;
		}
	}
	return failed;
}

static bool
llcc_ours(void)
{
	const struct hakios_board *board = hakios_board();

	return board != NULL && board->soc != NULL && strcmp(board->soc, "sm8450") == 0;
}

/* with the cores' clocks (hakios_cpufreq_init()) */
void
hakios_llcc_start(void)
{
	uint32_t wanted = 1;
	unsigned failed;

	PE_parse_boot_argn("llcc", &wanted, sizeof(wanted));
	if (!llcc_ours()) {
		return;
	}
	llcc_bcast = ml_io_map(LLCC_BCAST, LLCC_SIZE);
	if (wanted == 0) {
		tell("llcc: the system cache left off (llcc=0)\n");
		return;
	}
	llcc_program();
	failed = llcc_switch(true);
	tell("llcc: the system cache on for the processors: slices %#x, %u not answering\n", llcc_active, failed);
}

/*
 * The system's sleep (GenericARMPE::sleepKernel()), before it and after it: the slices off, so that the chip sleeps with
 * the cache as it did before any of it was used, and on again. (Left on, a sleep that got to CX's collapse stayed in it as
 * long, 88 to 93 % of the time either way; but nothing runs that could gain from it.)
 */
void
hakios_llcc_sleep(bool asleep)
{
	static bool was_on;

	lck_mtx_lock(&llcc_lock);
	if (asleep) {
		was_on = llcc_active != 0;
		(void)llcc_switch(false);
	} else if (was_on) {
		was_on = false;
		(void)llcc_switch(true);
	}
	lck_mtx_unlock(&llcc_lock);
}

static int
llcc_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	int on = llcc_active != 0, error = sysctl_handle_int(oidp, &on, 0, req);

	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	if (llcc_bcast == 0) {
		return ENODEV;
	}
	lck_mtx_lock(&llcc_lock);
	if (on && !llcc_programmed) {
		llcc_program();
	}
	error = llcc_switch(on != 0) == 0 ? 0 : EIO;
	lck_mtx_unlock(&llcc_lock);
	return error;
}
SYSCTL_DECL(_kern_hakios);
SYSCTL_PROC(_kern_hakios, OID_AUTO, llcc, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0, llcc_sysctl, "I",
    "1: the system cache on for the processors; 0: off, as the boot loader leaves it");

/*
 * What goes between the system cache and the memory: the bwmon-ddr block (Linux drivers/soc/qcom/icc-bwmon.c, BWMON v5),
 * which counts in 64 KB, from 0 again some twenty times a second. A thread that runs only while this is on adds up
 * what each 20 ms brought; the look that finds a new window counts what that one has so far. (Cleared at every look, one
 * clear in some tens did not take: Linux's BWMON_NEEDS_FORCE_CLEAR.)
 */
#define BWMON_DDR               0x19091000
#define BWMON_IRQ_CLEAR         0x008
#define BWMON_IRQ_ENABLE        0x00c
#define BWMON_ENABLE            0x010
#define BWMON_CLEAR             0x014
#define BWMON_WINDOW            0x020
#define BWMON_THRES_HIGH        0x024
#define BWMON_THRES_MED         0x028
#define BWMON_THRES_LOW         0x02c
#define BWMON_ACTIONS           0x030
#define BWMON_THRES_COUNT       0x034
#define BWMON_BYTES             0x038           /* (no driver reads it: v4 has it at 0x2d0, eight before its zones' counts) */
#define BWMON_TIMER             0x03c

static vm_offset_t bwmon;
static uint32_t bwmon_wanted, bwmon_running;
static uint64_t bwmon_units, bwmon_ticks, bwmon_looks, bwmon_most, bwmon_windows;

static void
bwmon_thread(__unused void *arg, __unused wait_result_t why)
{
	uint32_t units, timer, units_before = 0, timer_before = 0;

	wr(bwmon + BWMON_ENABLE, 0);
	wr(bwmon + BWMON_IRQ_ENABLE, 0);
	wr(bwmon + BWMON_CLEAR, 2);
	wr(bwmon + BWMON_CLEAR, 0);
	wr(bwmon + BWMON_WINDOW, 0xffffff);
	wr(bwmon + BWMON_THRES_HIGH, 0xfff);
	wr(bwmon + BWMON_THRES_MED, 0xfff);
	wr(bwmon + BWMON_THRES_LOW, 0xfff);
	wr(bwmon + BWMON_THRES_COUNT, 0xffffffff);
	wr(bwmon + BWMON_ACTIONS, 0x95250901);
	wr(bwmon + BWMON_ENABLE, 1);
	while (os_atomic_load(&bwmon_wanted, relaxed) != 0) {
		IOSleep(20);
		units = rd(bwmon + BWMON_BYTES) & 0x0fffffff;           /* (above: flags of the zones) */
		timer = rd(bwmon + BWMON_TIMER) & 0xffffff;
		if (timer < timer_before || units < units_before) {
			units_before = timer_before = 0;
			bwmon_windows++;
		}
		bwmon_units += units - units_before;
		bwmon_ticks += timer - timer_before;
		if (timer > timer_before) {
			bwmon_most = MAX(bwmon_most, (units - units_before) * 1200000ull / (timer - timer_before));        /* MB/s: 19.2 M / 16 */
		}
		bwmon_looks++;
		units_before = units;
		timer_before = timer;
	}
	wr(bwmon + BWMON_ENABLE, 0);
	os_atomic_store(&bwmon_running, 0, release);
	thread_terminate(current_thread());
}

static int
mem_traffic_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	char in[8], line[240];
	int error;

	if (req->newptr != USER_ADDR_NULL) {
		if (req->newlen >= sizeof(in) || (error = SYSCTL_IN(req, in, req->newlen)) != 0) {
			return EINVAL;
		}
		in[req->newlen] = 0;
		if (in[0] == '1' || in[0] == 1) {         /* (sweetd sends a number as one) */
			thread_t thread;

			if (!llcc_ours()) {
				return ENODEV;
			}
			if (bwmon == 0) {
				bwmon = ml_io_map(BWMON_DDR, 0x1000);
			}
			if (os_atomic_cmpxchg(&bwmon_running, 0, 1, acq_rel)) {
				bwmon_wanted = 1;
				bwmon_units = bwmon_ticks = bwmon_looks = bwmon_most = bwmon_windows = 0;
				if (kernel_thread_start(bwmon_thread, NULL, &thread) != KERN_SUCCESS) {
					bwmon_running = 0;
					return ENOMEM;
				}
				thread_deallocate(thread);
			}
		} else {
			os_atomic_store(&bwmon_wanted, 0, relaxed);
		}
	}
	scnprintf(line, sizeof(line), "%s: %llu MB in %llu ms, %llu looks, most %llu MB/s, %llu windows", bwmon_running ? "on" : "off", bwmon_units >> 4,
	    bwmon_ticks / 19200, bwmon_looks, bwmon_most, bwmon_windows);
	return SYSCTL_OUT(req, line, strlen(line) + 1);
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, mem_traffic, CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0, mem_traffic_sysctl, "A",
    "1: count what goes between the system cache and the memory; 0: stop");
