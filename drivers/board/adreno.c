/*
 * The GPU: an Adreno of the A660 family (642, 642L, 643), woken step by step up to a picture that
 * it fills and the panel shows. Where its blocks are is the SoC file's adreno { }, what differs
 * from one GPU to the next the board's gpu { }; nothing here is touched unless a boot-arg asks for it.
 * On the A730, step 22 runs a diagnostic fill and gpu=1 enables BoardGPU.
 *
 * Boot-arg gpu=1, on the phone and with the GPU's firmware in the small image: the GPU is
 * started while the system starts and kept for the window server to draw with (the service
 * HakiosGPU; "the GPU kept on" below). Should a step fail, one line says which, and the system
 * draws in software as it does without the boot-arg.
 *
 * The steps are how this was found out, and they stay for looking: how much of the GPU a kernel
 * under Qualcomm's hypervisor may reach was not known, and an access the hypervisor does not
 * like ends the run, at once or a quarter of a minute later, and often without a word. adreno=N
 * performs steps 1 to N and stops; a step says what it is about to touch before it touches it
 * and what it found after, reads come before writes, and a step that does not find what it
 * needs ends the sequence instead of going on blind.
 *
 *   1  reads   what feeds the GPU from outside: its clocks in the global clock controller, and
 *              the names RPMh knows its supplies by
 *   2  reads   the fuses that say which GPU this is
 *   3  reads   the GPU's own clock controller, as the boot loader left it
 *   4  writes  the "CX" power switch on: the half of the GPU block that is not the 3D core --
 *              the power management processor ("GMU"), the bus interface, the GPU's SMMU
 *   5  writes  the clocks of that half on, and measures with the SoC's frequency counter whether
 *              they run: the control register of one of them does not say
 *   6  reads   the first words from the GPU block itself: registers of the GMU (among them a
 *              counter that should be seen counting) and of the bus interface
 *   7  reads   the GMU's own channel to RPMh
 *   8  reads   the SMMU in front of the GPU: its ID registers, and which stream goes where
 *   9  reads   that SMMU's first translation context
 *  10  writes  two words into the GMU's memory and reads them back: the way its firmware goes
 *  11  asks    TrustZone questions that pass no memory: whether it takes calls from this kernel,
 *              and which firmware images it says it authenticates
 *  12  asks    TrustZone to check the signature of the GPU's "zap shader", the signed image
 *              without which the 3D core stays locked in secure mode: its header goes from the
 *              small image (fw/a660_zap.mdt) into memory of ours that TrustZone is pointed at
 *  13  writes  page tables for the memory the GMU's firmware asks for, and the SMMU: a
 *              translation context with those tables, and the GMU's requests sent through it
 *  14  writes  the GMU's firmware (fw/a660_gmu.bin) into its own memory and into that memory
 *  15  writes  the GMU's configuration, and lets its processor out of reset: the firmware runs
 *  16  writes  the GMU's connection to RPMh; starts its message queues ("HFI")
 *  17  talks   to the GMU: the tables it needs, and the request to power the 3D core, whose
 *              registers are then read
 *  18  writes  the 3D core's translation context, with its ring and its microcode
 *              (fw/a660_sqe.fw) in it
 *  19  asks    TrustZone to load the zap shader (and first to give up the one a kernel before
 *              this one may have left; the stop at the end of a run asks for that too)
 *  20  writes  the 3D core's registers; starts its command processor and gives it its first
 *              command
 *  21  commands the 3D core out of secure mode, and to write a word into a page of ours
 *  22  commands a picture filled with three colours, and shows it on the panel
 * When the steps are over, what they started is stopped again, in reverse, and the CX half
 * switched off: nothing of the GPU block outlives the run (its SMMU contexts point into this
 * kernel's memory), and the next one starts from what the phone's own start leaves.
 *
 * The firmware is the phone's own, from /vendor/firmware of its Android. There is no register that holds the chip ID (0x06030500,
 * "qcom,chipid" in the device tree): the fuses of step 2 are all the hardware says about
 * itself, and the GMU's version is a property of its firmware.
 *
 * More boot-args:
 *   adreno_only=K      step K alone (what steps 6 to 10 need, they check for themselves: within
 *                      one session of the loader, power and clocks stay as an earlier run left them)
 *   adreno_skip=MASK   leave out the steps whose bits are set (bit 2 = step 2)
 *   adreno_pause=MS    how long the newest step waits after announcing a group of accesses
 *                      (default 2200). The loader, watching from another core (bootcpu=N), writes
 *                      the end of our log to storage every two seconds, and after a silent reset
 *                      that note is all there is.
 *   adreno_fine=1      the newest step waits like that before every single access
 *   adreno_keep=1      with adreno=21: the GPU is not stopped again but kept for the system to draw
 *                      with, through the service HakiosGPU (see "the GPU kept on" below); it is
 *                      given back when the run ends (adreno_dirty=1: left as a panic leaves it)
 *   adreno_speed=N     step 17 asks the GMU for the 3D core's Nth speed: 1 315 MHz, 2 450 MHz,
 *                      3 550 MHz (the default: the most this phone's GPU is rated for)
 *   adreno_blind=1     step 20 starts the command processor with its microcode nowhere, and
 *   adreno_stream1=N   step 18 leaves the core's second stream out (0) or gives it an empty
 *                      context of its own (2): what the SMMU then records shows what the core
 *                      asks for. With 0 and the microcode in place the phone resets.
 *   adreno_watch=S     after the last step, say once a second for S seconds (default 20) that
 *                      the machine is still alive, and what was written last
 *   adreno_return=1    when all is over, go back to the loader instead of starting the system
 *   gpu_ifpc=0         a kept A730 is not collapsed between frames (board feature gpu-ifpc; on without it)
 *   display_probe=1   before any step: read what the firmware left the display controller
 *                      doing (display_probe() below; two clocks are turned on, nothing else written)
 * The system does not go on starting until all of this is over, so that the end of the log is
 * ours; the touch screen driver's start would talk across it (leave touchscreen=1 out).
 *
 * Addresses are from the phone's own device tree ("dt:" below; the nodes qcom,kgsl-3d0@3d00000,
 * qcom,gmu@3d69000, clock-controller@3d90000, qcom,gdsc@3d9106c, kgsl-smmu@3da0000,
 * qfprom@780000), register layouts from Linux, where SC7280 is this SoC: drivers/clk/qcom/
 * {gcc,gpucc}-sc7280.c, gdsc.c, clk-rcg2.c, drivers/gpu/drm/msm/adreno/a6xx_gmu.c with
 * registers/adreno/a6xx{,_gmu}.xml, drivers/iommu/arm/arm-smmu/arm-smmu.h, drivers/soc/qcom/
 * cmd-db.c, drivers/firmware/qcom/qcom_scm{,-smc}.c, drivers/soc/qcom/mdt_loader.c. The phone's
 * vendor kernel agrees on every offset used here, and is the only source for the frequency counter.
 */
#include <sys/sysctl.h>
#include <arm/caches_internal.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread_call.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <sys/board/input.h>
#include <sys/errno.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>  /* xnu-12377: the KMA flags and kmem_alloc moved to the internal header */

#include "kernel.h"
#include "scm.h"
#include "smmu.h"
#include "cache.h"
#include "adreno_profile.h"
#include "adreno_usage.h"
#include "frame_times.h"
#include "mdt.h"

#include "board.h"
#include "log.h"
#include "time.h"

static const struct adreno_board_profile *gpu_profile;

static bool
adreno_gen7(void)
{
	return gpu_profile != NULL && gpu_profile->generation == 7;
}

static uint32_t last_step, skip_steps, pause_ms = 2200, fine, watch_seconds = 20;
static uint32_t step;                   /* the one being performed */
static uint32_t speed_bin;              /* which of the GPUs of this kind the fuses say this is (step 2) */
static uint32_t newest_step;            /* the highest one asked for: the one that has not been seen to work */
static char last_write[96] = "nothing written";
static bool quiet;                      /* repeating accesses that have been announced and seen to work: say nothing */
static uint32_t power_quiescing;        /* panic path: never takes the GPU lock, stops runtime transitions */
static uint32_t slumber_config, slumber_on;
static bool slumber_asleep, slumber_resuming, slumber_failed;
static uint64_t slumber_idle_ns, slumber_suspends, slumber_resumes;
static uint64_t slumber_suspend_us, slumber_resume_us;
static bool slumber_stream1, slumber_irq;
static bool slumber_test_stuck;         /* kern.hakios.gpu_hang=3: the next suspend finds the core stuck */
static bool gpu_runtime_suspend(void);
static bool gpu_runtime_resume(void);
static void gpu_slumber_stop(void);

/*
 * gpu-ifpc (the core's power collapse between frames; "inter-frame power collapse" below, after the ring): set up
 * by step 17 and step 20 for a GPU that is to be kept, and from then on the GMU powers the 3D core down whenever it
 * has nothing to do and up again when the ring's write position is written. Every other access to the 3D core's
 * registers is then made inside gpu_gx_get() / gpu_gx_put().
 */
static uint32_t ifpc_config;            /* set up (step 17 asked the GMU for it) */
static uint32_t ifpc_on;                /* the GMU may collapse the core (kern.hakios.gpu_ifpc) */
static uint32_t ifpc_failed;            /* the core did not come back when asked: nothing more is given it */
static uint64_t ifpc_wakes, ifpc_wake_failures;
static void gpu_gx_ref(bool acquire);
static bool gpu_gx_get(void);
static void gpu_gx_put(void);
static void gpu_ifpc_stop(void);
static void doorbell_start(void);
static void doorbell_take_over(void);

/*
 * The kernel's log reaches the loader when a run is over, and a run that ends in a reset
 * without a word leaves none. The loader also reads a log of the kernel's from another core
 * while it runs (loader_return.c; bench keeps it with BENCH_FOLLOW): every line said here goes there
 * as well, before the next register is touched.
 */

HAKIOS_DEFINE_SAY(true)
#define printf say

/* ---- register access ------------------------------------------------------------------------------- */

/* One access is one plain load or store of a general register: board/mmio.h says why. */
#define HAKIOS_MMIO_EXACT
#include "mmio.h"

#if defined(HAKIOS_MMIO_TEST)
/* (a test's model of the registers answers by words: a byte is taken out of the word it lies in) */
static uint32_t
rd8(vm_offset_t address)
{
	return hakios_test_rd(address & ~(vm_offset_t)3) >> 8 * (address & 3) & 0xff;
}
#else
static uint32_t __attribute__((noinline))
rd8(vm_offset_t address)
{
	uint32_t value;

	__asm__ volatile ("ldrb %w0, [%1]" : "=r" (value) : "r" (address) : "memory");
	return value;
}
#endif

/* A stretch of registers; mapped when a step first needs it. */
struct block {
	const char *name;
	uint32_t phys, size;
	vm_offset_t base;
};

static void
need(struct block *b)
{
	if (b->base == 0) {
		printf("adreno: %s is at %#x\n", b->name, b->phys);
		b->base = ml_io_map(b->phys, b->size);
	}
}

/* Time for the loader to note what has just been said, where it is not yet known to be harmless. */
static void
hold(bool single_access)
{
	if (step == newest_step && pause_ms && (!single_access || fine)) {
		sleep_ms(pause_ms);
	}
}

/* What a step is about to do, in a line. */
static void
announce(const char *what)
{
	printf("adreno: step %u: %s\n", step, what);
	hold(false);
}

/*
 * A register whose block has no clock does not answer: the load waits for ever and its core with it (on this SoC a
 * read of a display pipe the firmware left idle, its clock gated by the hardware itself: 202436-run.log, 204350-run.log),
 * while the other cores go on. So every read and write of get() and put() is watched from another core: one that has
 * not come back after WATCH_MS is said in the log ("THE BUS HUNG"), where the host's run sees it and has the loader --
 * which still answers from its own core -- restart the phone at once, not minutes later by the watchdog.
 */
#define WATCH_MS        300
static volatile uint64_t watch_since;          /* mach_absolute_time() an access began, 0: none under way */
static volatile uint32_t watch_phys;
static const char *volatile watch_name;
static thread_call_t watch_call;

static void
watch_again(void)
{
	uint64_t interval;

	nanoseconds_to_absolutetime((uint64_t)WATCH_MS / 2 * NSEC_PER_MSEC, &interval);
	thread_call_enter_delayed(watch_call, mach_absolute_time() + interval);
}

static void
watch_tick(thread_call_param_t p0 __unused, thread_call_param_t p1 __unused)
{
	static uint32_t told_phys;
	const uint64_t since = watch_since, now = mach_absolute_time();
	uint64_t ns = 0;

	if (since != 0 && now > since) {
		absolutetime_to_nanoseconds(now - since, &ns);
		if (ns >= (uint64_t)WATCH_MS * NSEC_PER_MSEC && told_phys != watch_phys) {
			told_phys = watch_phys;
			printf("adreno: THE BUS HUNG: the access to %s at %#x has not come back in %llu ms (its block's clock is off?)\n",
			    watch_name != NULL ? watch_name : "?", watch_phys, ns / NSEC_PER_MSEC);
		}
	}
	watch_again();
}

/* an access to PHYS about to begin (NAME saying what), or (PHYS 0) the last one back; for the display driver too
 * (hakios_mmio_watch) */
static void watch(const char *name, uint32_t phys);
void hakios_mmio_watch(const char *name, uint32_t phys);
void
hakios_mmio_watch(const char *name, uint32_t phys)
{
	watch(name, phys);
}

static void
watch(const char *name, uint32_t phys)
{
	if (watch_call == NULL) {
		watch_call = thread_call_allocate_with_options(watch_tick, NULL, THREAD_CALL_PRIORITY_KERNEL, 0);
		if (watch_call != NULL) {
			watch_again();
		}
	}
	if (phys == 0) {
		watch_since = 0;
		return;
	}
	watch_name = name;
	watch_phys = phys;
	watch_since = mach_absolute_time();
}

static uint32_t
get(struct block *b, const char *name, uint32_t offset)
{
	uint32_t value;

	need(b);
	watch(b->name, b->phys + offset);
	if (quiet) {
		value = rd(b->base + offset);
		watch(NULL, 0);
		return value;
	}
	if (step == newest_step) {
		printf("adreno: %u: about to read %s %s at %#x\n", step, b->name, name, b->phys + offset);
		hold(true);
	}
	value = rd(b->base + offset);
	watch(NULL, 0);
	printf("adreno: %u: %s %s (%#x) = %#x\n", step, b->name, name, b->phys + offset, value);
	return value;
}

static void
put(struct block *b, const char *name, uint32_t offset, uint32_t value)
{
	need(b);
	if (!quiet) {
		printf("adreno: %u: about to write %s %s at %#x: %#x\n", step, b->name, name, b->phys + offset, value);
		snprintf(last_write, sizeof(last_write), "step %u wrote %#x to %s %s at %#x", step, value, b->name, name,
		    b->phys + offset);
		hold(true);
	}
	watch(b->name, b->phys + offset);
	wr(b->base + offset, value);
	watch(NULL, 0);
}

/* Set bits of a register unless they are set. Returns what the register holds afterwards. */
static uint32_t
set(struct block *b, const char *name, uint32_t offset, uint32_t bits)
{
	uint32_t was = get(b, name, offset);

	if ((was & bits) == bits) {
		return was;
	}
	put(b, name, offset, was | bits);
	return get(b, name, offset);
}

/* Look at a register that has been read before until the masked bits have the value, for so many milliseconds. */
static bool
wait_for(struct block *b, uint32_t offset, uint32_t mask, uint32_t value, uint32_t ms)
{
	for (uint32_t i = 0; i < ms * 10; i++) {
		if ((rd(b->base + offset) & mask) == value) {
			return true;
		}
		sleep_us(100);
	}
	return (rd(b->base + offset) & mask) == value;
}

/* ---- step 1: the clocks from outside, and RPMh's names ------------------------------------------------ */

/*
 * dt: clock-controller@100000 (qcom,yupik-gcc). The GPU's clocks there, by the names the GPU's
 * nodes give them: gcc_gpu_memnoc_gfx and gcc_gpu_snoc_dvm_gfx (its two bus connections),
 * "axi_clk" = gcc_ddrss_gpu_axi (memory), gcc_gpu_cfg_ahb (the registers of its clock controller);
 * and the two taps of the 600 MHz PLL that its clock controller takes as inputs. None of them is
 * among that node's protected-clocks, the ones the hypervisor keeps to itself. Offsets:
 * gcc-sc7280.c. The touch screen driver uses this controller too.
 */
static struct block gcc = { "gcc", 0, 0x80000 };                        /* soc: clocks { } gcc */

/*
 * Where the GPU's clocks are, by the SoC's clock drivers in Linux: the SoC file's adreno { clock-layout } picks
 * one (board.h HAKIOS_GPU_CLOCKS_*). A gpucc offset of 0 is a clock that controller does not have. has_counter:
 * the frequency counter of measure() is where its registers say (debugcc-yupik.c); SM8450's is not known
 * (gcc 0x62000 is the PLL votes there), and its clocks are judged by their control registers instead.
 */
struct gpu_clocks {
	uint32_t gcc_size, pll_vote, cfg_ahb, memnoc_gfx, snoc_dvm_gfx, ddrss_gpu_axi;
	uint32_t gpucc_size, pll0, pll1, cxo_aon, gx_sw_reset, gx_gdscr, gx_gmu, cx_gdscr, ahb, cx_gmu, cxo, gmu_rcgr, cb,
	    hub_aon, hub_rcgr, hub_cx_int, cx_hw_ctrl, gx_domain_misc, smmu_vote, cc_memnoc_gfx, cc_cx_snoc_dvm;
	bool has_counter;
};
static const struct gpu_clocks gpu_clocks_of[] = {
	[HAKIOS_GPU_CLOCKS_SC7280] = {          /* gcc-sc7280.c, gpucc-sc7280.c; dt: qcom,yupik-gcc, qcom,yupik-gpucc */
		.gcc_size = 0x80000, .pll_vote = 0x52000, .cfg_ahb = 0x71004, .memnoc_gfx = 0x7100c, .snoc_dvm_gfx = 0x71018,
		.ddrss_gpu_axi = 0x71154,
		.gpucc_size = 0x9000, .pll0 = 0x0000, .pll1 = 0x0100, .cxo_aon = 0x1004, .gx_sw_reset = 0x1008,
		.gx_gdscr = 0x100c, .gx_gmu = 0x1064, .cx_gdscr = 0x106c, .ahb = 0x1078, .cx_gmu = 0x1098, .cxo = 0x109c,
		.gmu_rcgr = 0x1120, .cb = 0x1170, .hub_aon = 0x1178, .hub_rcgr = 0x117c, .hub_cx_int = 0x1204,
		.cx_hw_ctrl = 0x1540, .gx_domain_misc = 0x158c, .smmu_vote = 0x5000, .has_counter = true,
	},
	[HAKIOS_GPU_CLOCKS_SM8450] = {          /* gcc-sm8450.c, gpucc-sm8450.c; dt: qcom,waipio-gpucc-v2 and its nodes */
		.gcc_size = 0x1f4200, .pll_vote = 0x62000, .cfg_ahb = 0x81004, .memnoc_gfx = 0x81010, .snoc_dvm_gfx = 0x81018,
		.ddrss_gpu_axi = 0x81154,
		.gpucc_size = 0xa000, .pll0 = 0x0000, .pll1 = 0x1000, .cxo_aon = 0x9004, .gx_sw_reset = 0x9058,
		.gx_gdscr = 0x905c, .gx_gmu = 0x90bc, .cx_gdscr = 0x9108, .ahb = 0x911c, .cx_gmu = 0x913c, .cxo = 0x9144,
		.gmu_rcgr = 0x9318, .cb = 0, .hub_aon = 0x93e8, .hub_rcgr = 0x93ec, .hub_cx_int = 0x9148,
		.cx_hw_ctrl = 0x953c, .gx_domain_misc = 0x9504, .smmu_vote = 0x7000,
		.cc_memnoc_gfx = 0x9150, .cc_cx_snoc_dvm = 0x9130, .has_counter = false,
	},
};
static const struct gpu_clocks *clk = &gpu_clocks_of[HAKIOS_GPU_CLOCKS_SC7280];  /* blocks_of_board() picks the board's */

#define GCC_PLL_VOTE            (clk->pll_vote) /* bit 15: gcc_gpu_gpll0_clk_src (600 MHz), bit 16: ..._div_clk_src (300 MHz) */
#define GCC_PLL_VOTE_GPU_DIV    (1u << 16)
#define GCC_GPU_CFG_AHB_CBCR    (clk->cfg_ahb)
#define GCC_GPU_MEMNOC_GFX_CBCR (clk->memnoc_gfx)
#define GCC_GPU_SNOC_DVM_GFX_CBCR (clk->snoc_dvm_gfx)
#define GCC_DDRSS_GPU_AXI_CBCR  (clk->ddrss_gpu_axi)
#define CBCR_ENABLE             (1u << 0)       /* a clock's control register: on */
#define CBCR_OFF                (1u << 31)      /* ... and whether it is in fact off */

/* dt: the reserved memory "qcom,cmd-db": the boot loader's list of what RPMh can switch (cmd-db.c);
 * where it is and how long, the SoC file's rpmh { } */
#define CMD_DB_PHYS             (hakios_board()->rpmh.cmd_db)
#define CMD_DB_SIZE             (hakios_board()->rpmh.cmd_db_size)

#include "cmd_db.h"

static const struct cmd_db_header *cmd_db;

/*
 * Where RPMh has a resource (0: nowhere) and, for a supply rail, the levels it knows: the GMU's
 * firmware is told the levels by their position in this list.
 */
static uint32_t
rpmh_resource(const char *name, uint16_t *levels, unsigned *level_count)
{
	if (cmd_db == NULL) {
		cmd_db = (const struct cmd_db_header *)ml_io_map_wcomb(CMD_DB_PHYS, CMD_DB_SIZE);       /* memory, not registers */
	}
	return hakios_cmd_db_levels(cmd_db, CMD_DB_SIZE, name, levels, 16, level_count);
}

static void
show_rpmh_resource(const char *name)
{
	uint16_t level[16];
	unsigned count = 0;
	uint32_t address = rpmh_resource(name, level, &count);
	char levels[160];
	int at = 0;

	if (address == 0) {
		printf("adreno: %u: RPMh has no \"%s\"\n", step, name);
		return;
	}
	levels[0] = 0;
	for (unsigned l = 0; l < count && at < (int)sizeof(levels) - 8; l++) {
		at += snprintf(levels + at, sizeof(levels) - (size_t)at, " %u", level[l]);
	}
	printf("adreno: %u: RPMh has \"%s\" at %#x; levels:%s\n", step, name, address, levels);
}

static bool
step_outside(void)
{
	announce("read the GPU's clocks in the global clock controller (registers the touch screen driver uses too)");
	get(&gcc, "pll votes", GCC_PLL_VOTE);
	get(&gcc, "gpu_cfg_ahb", GCC_GPU_CFG_AHB_CBCR);
	get(&gcc, "gpu_memnoc_gfx", GCC_GPU_MEMNOC_GFX_CBCR);
	get(&gcc, "gpu_snoc_dvm_gfx", GCC_GPU_SNOC_DVM_GFX_CBCR);
	get(&gcc, "ddrss_gpu_axi", GCC_DDRSS_GPU_AXI_CBCR);

	announce("look up the GPU's supply rails in the boot loader's list of RPMh resources (the command database)");
	show_rpmh_resource("gfx.lvl");          /* the 3D core's own rail (dt: VDD_GFX_LEVEL, PM8350C S7) */
	show_rpmh_resource("cx.lvl");           /* the rail of the CX half, shared with most of the SoC */
	show_rpmh_resource("mx.lvl");           /* memories */
	return true;
}

/* ---- step 2: the fuses ------------------------------------------------------------------------------- */

/*
 * dt: qfprom@780000 with gpu_speed_bin@1e9 (two bytes, 8 bits from bit 5) and gpu_gaming_bin@1f5
 * (bit 5). Linux has the same cell 0x4000 further on, in the error-corrected copy of the fuses
 * (sc7280.dtsi: efuse@784000), and that is the copy it reads under this hypervisor on sibling
 * boards; so that one first.
 */
static struct block qfprom = { "qfprom", 0, 0x7000 };                   /* soc: adreno { } qfprom */
#define QFPROM_CORRECTED        0x4000
#define QFPROM_GPU_SPEED_BIN    (gpu_profile ? gpu_profile->speed_fuse : 0x1e9)
#define QFPROM_GPU_GAMING_BIN   (gpu_profile ? gpu_profile->gaming_fuse : 0x1f5)

static uint32_t
get8(struct block *b, const char *name, uint32_t offset)
{
	uint32_t value;

	need(b);
	if (step == newest_step) {
		printf("adreno: %u: about to read %s %s at %#x (a byte)\n", step, b->name, name, b->phys + offset);
		hold(true);
	}
	value = rd8(b->base + offset);
	printf("adreno: %u: %s %s (%#x) = %#x\n", step, b->name, name, b->phys + offset, value);
	return value;
}

static bool
step_fuses(void)
{
	uint32_t bin, gaming;

	if (gpu_profile != NULL && gpu_profile->speed_fuse == 0) {
		/* (the A730's: its node has no nvmem cell and one set of power levels, no bin to tell apart) */
		printf("adreno: %u: %s has no speed-bin fuse (gpu { } speed-fuse 0): nothing to read\n", step, gpu_profile->model);
		return true;
	}
	announce("read the GPU's fuses in the error-corrected copy (0x784000), which Linux reads");
	bin = get8(&qfprom, "speed bin, low", QFPROM_CORRECTED + QFPROM_GPU_SPEED_BIN);
	bin |= get8(&qfprom, "speed bin, high", QFPROM_CORRECTED + QFPROM_GPU_SPEED_BIN + 1) << 8;
	bin = bin >> 5 & 0xff;
	speed_bin = bin;
	gaming = get8(&qfprom, "gaming bin", QFPROM_CORRECTED + QFPROM_GPU_GAMING_BIN) >> 5 & 1;
	/* dt: qcom,gpu-models: some speed bins are sold under another name (gpu { } alt-model, alt-bins: on the first phone 0xac and 0xbe as the 643) */
	printf("adreno: %u: speed bin %u: %s; gaming bin %u\n", step, bin,
	    gpu_profile == NULL ? "unknown" :
	    gpu_profile->alt_model != NULL && (bin == gpu_profile->alt_bins[0] || bin == gpu_profile->alt_bins[1]) ?
	    gpu_profile->alt_model : gpu_profile->model,
	    gaming);

	announce("read the same fuses where the phone's device tree has them (0x780000)");
	bin = get8(&qfprom, "raw speed bin, low", QFPROM_GPU_SPEED_BIN);
	bin |= get8(&qfprom, "raw speed bin, high", QFPROM_GPU_SPEED_BIN + 1) << 8;
	printf("adreno: %u: raw speed bin %u\n", step, bin >> 5 & 0xff);
	return true;
}

/* ---- step 3: the GPU's clock controller ----------------------------------------------------------------- */

/*
 * dt: clock-controller@3d90000 (qcom,yupik-gpucc), 0x9000 long; offsets: gpucc-sc7280.c. Its
 * registers answer only while gcc_gpu_cfg_ahb runs, which Linux turns on for good when it
 * starts (gcc-sc7280.c, the end of the probe function).
 */
static struct block gpucc = { "gpucc", 0, 0x9000 };                     /* soc: adreno { } gpucc */
#define GPUCC_PLL0_MODE         (clk->pll0)     /* the 3D core's PLL: bit 31 locked, bit 0 output on; +4: times 19.2 MHz */
#define GPUCC_PLL1_MODE         (clk->pll1)     /* a 500 MHz PLL, an alternative source for the GMU's clock */
#define GPUCC_CXO_AON_CBCR      (clk->cxo_aon)
#define GPUCC_GX_SW_RESET       (clk->gx_sw_reset)      /* dt: gpu_gx_sw_reset */
#define GPUCC_GX_GDSCR          (clk->gx_gdscr) /* dt: gpu_gx_gdsc, the 3D core's power switch: the GMU's to operate */
#define GPUCC_GX_GMU_CBCR       (clk->gx_gmu)
#define GPUCC_CX_GDSCR          (clk->cx_gdscr) /* dt: gpu_cx_gdsc */
#define GPUCC_AHB_CBCR          (clk->ahb)      /* gpu_cc_ahb_clk: the register bus inside the GPU block */
#define GPUCC_CX_GMU_CBCR       (clk->cx_gmu)   /* gpu_cc_cx_gmu_clk: the GMU */
#define GPUCC_CXO_CBCR          (clk->cxo)      /* gpu_cc_cxo_clk: the crystal, for the GMU's timers */
#define GPUCC_GMU_RCGR          (clk->gmu_rcgr) /* gpu_cc_gmu_clk_src: +0 command, +4 source and divider */
#define GPUCC_CB_CBCR           (clk->cb)       /* gpu_cc_cb_clk: Linux keeps it on always (SM8450: none, 0) */
#define GPUCC_HUB_AON_CBCR      (clk->hub_aon)  /* gpu_cc_hub_aon_clk */
#define GPUCC_HUB_RCGR          (clk->hub_rcgr) /* gpu_cc_hub_clk_src */
#define GPUCC_HUB_CX_INT_CBCR   (clk->hub_cx_int)       /* gpu_cc_hub_cx_int_clk */
#define GPUCC_CX_HW_CTRL        (clk->cx_hw_ctrl)       /* dt: gpu_cx_hw_ctrl: bit 31 is where the vendor's driver sees CX come on */
#define GPUCC_GX_DOMAIN_MISC    (clk->gx_domain_misc)   /* dt: gpu_gx_domain_addr */
#define GPUCC_SMMU_VOTE_CBCR    (clk->smmu_vote)        /* gpu_cc_hlos1_vote_gpu_smmu_clk: our vote for the SMMU's clock */

#define GDSC_SW_COLLAPSE        (1u << 0)       /* a power switch's control register (gdsc.c): off, by software */
#define GDSC_HW_CONTROL         (1u << 1)       /* something else than software operates it */
#define GDSC_POWER_ON           (1u << 31)

static bool
step_gpucc(void)
{
	announce("make sure the clock of the GPU clock controller's registers runs (gcc_gpu_cfg_ahb)");
	if ((set(&gcc, "gpu_cfg_ahb", GCC_GPU_CFG_AHB_CBCR, CBCR_ENABLE) & CBCR_OFF) &&
	    !wait_for(&gcc, GCC_GPU_CFG_AHB_CBCR, CBCR_OFF, 0, 10)) {
		printf("adreno: %u: it stays off (%#x): the GPU's clock controller would not answer\n", step,
		    rd(gcc.base + GCC_GPU_CFG_AHB_CBCR));
		return false;
	}

	announce("read the GPU's clock controller as it is: the first access to the GPU's part of the SoC");
	get(&gpucc, "cx_gdscr", GPUCC_CX_GDSCR);
	get(&gpucc, "cx_hw_ctrl", GPUCC_CX_HW_CTRL);
	get(&gpucc, "gx_gdscr", GPUCC_GX_GDSCR);
	get(&gpucc, "gx_sw_reset", GPUCC_GX_SW_RESET);
	get(&gpucc, "gx_domain_misc", GPUCC_GX_DOMAIN_MISC);
	get(&gpucc, "pll0 mode", GPUCC_PLL0_MODE);
	get(&gpucc, "pll0 multiplier", GPUCC_PLL0_MODE + 4);
	get(&gpucc, "pll1 mode", GPUCC_PLL1_MODE);
	get(&gpucc, "pll1 multiplier", GPUCC_PLL1_MODE + 4);
	get(&gpucc, "gmu_clk_src command", GPUCC_GMU_RCGR);
	get(&gpucc, "gmu_clk_src source", GPUCC_GMU_RCGR + 4);
	get(&gpucc, "hub_clk_src command", GPUCC_HUB_RCGR);
	get(&gpucc, "hub_clk_src source", GPUCC_HUB_RCGR + 4);
	get(&gpucc, "cxo_aon", GPUCC_CXO_AON_CBCR);
	get(&gpucc, "gx_gmu", GPUCC_GX_GMU_CBCR);
	get(&gpucc, "ahb", GPUCC_AHB_CBCR);
	get(&gpucc, "cx_gmu", GPUCC_CX_GMU_CBCR);
	get(&gpucc, "cxo", GPUCC_CXO_CBCR);
	if (GPUCC_CB_CBCR != 0) {
		get(&gpucc, "cb", GPUCC_CB_CBCR);
	}
	if (clk->cc_memnoc_gfx != 0) {
		get(&gpucc, "memnoc_gfx", clk->cc_memnoc_gfx);
		get(&gpucc, "cx_snoc_dvm", clk->cc_cx_snoc_dvm);
	}
	get(&gpucc, "hub_aon", GPUCC_HUB_AON_CBCR);
	get(&gpucc, "hub_cx_int", GPUCC_HUB_CX_INT_CBCR);
	get(&gpucc, "smmu vote", GPUCC_SMMU_VOTE_CBCR);
	return true;
}

/* ---- step 4: CX power --------------------------------------------------------------------------------- */

/* Not to touch the GPU's clock controller without the clock of its registers: where step 3 has not been. */
static bool
gpucc_answers(void)
{
	need(&gcc);
	need(&gpucc);
	if (rd(gcc.base + GCC_GPU_CFG_AHB_CBCR) & CBCR_OFF) {
		printf("adreno: %u: the GPU clock controller's registers have no clock (gcc gpu_cfg_ahb %#x): step 3\n", step,
		    rd(gcc.base + GCC_GPU_CFG_AHB_CBCR));
		return false;
	}
	return true;
}

static bool
cx_is_on(void)
{
	return (rd(gpucc.base + GPUCC_CX_GDSCR) | rd(gpucc.base + GPUCC_CX_HW_CTRL)) & GDSC_POWER_ON;
}

static void stale_stop(void);
static bool cx_ours;                    /* step 4 switched CX on: gpu_block_stop() switches it off if a step failed */

/*
 * The switch hangs on the rail "cx.lvl", which is up for as long as the SoC runs at all; the
 * vendor's driver (gdsc-regulator.c) clears the collapse bit and waits for bit 31 of the register
 * the device tree calls hw-ctrl-addr, Linux for bit 31 of the control register itself.
 */
static bool
step_cx_power(void)
{
	uint32_t gdscr;

	if (!gpucc_answers()) {
		return false;
	}
	announce("switch the CX half of the GPU block on (gpu_cx_gdsc): clear the collapse bit of its power switch");
	gdscr = get(&gpucc, "cx_gdscr", GPUCC_CX_GDSCR);
	get(&gpucc, "cx_hw_ctrl", GPUCC_CX_HW_CTRL);
	if (cx_is_on()) {
		/*
		 * A kernel that kept the GPU for the system to use (adreno_keep) leaves it running when
		 * its run ends. What it left -- the GMU's processor, the 3D core's power, the GMU's
		 * votes in RPMh, the SMMU's contexts pointing into memory that is somebody else's now --
		 * is taken down as gpu_block_stop() would have, and the start is from nothing.
		 */
		printf("adreno: %u: CX is on already: an earlier kernel left the GPU block running; stopping it first\n", step);
		stale_stop();
		if (cx_is_on()) {
			printf("adreno: %u: CX stays on: going on with it as it is\n", step);
			return true;
		}
		gdscr = rd(gpucc.base + GPUCC_CX_GDSCR);
	}
	if (gdscr & GDSC_HW_CONTROL) {
		printf("adreno: %u: the switch is under hardware control: not ours to operate\n", step);
		return false;
	}
	put(&gpucc, "cx_gdscr", GPUCC_CX_GDSCR, gdscr & ~GDSC_SW_COLLAPSE);
	cx_ours = true;
	for (int i = 0; i < 500 && !cx_is_on(); i++) {
		sleep_us(100);
	}
	get(&gpucc, "cx_gdscr", GPUCC_CX_GDSCR);
	get(&gpucc, "cx_hw_ctrl", GPUCC_CX_HW_CTRL);
	if (!cx_is_on()) {
		printf("adreno: %u: CX does not come on\n", step);
		return false;
	}
	if (!quiet) {
		printf("adreno: %u: CX is on\n", step);
	}
	if (rd(gpucc.base + GPUCC_GX_GDSCR) & GDSC_POWER_ON) {
		/*
		 * The 3D core kept its power while the rest of the block lost it: an ending that went
		 * wrong (a GMU that did not answer, before gpu_block_stop() switched the core off
		 * itself). Such a core is where it was, in the middle of things, and does not take the
		 * steps' commands (seen: step 21); switching it off from here has hung the whole phone
		 * (seen once). Left alone: no GPU until the phone has been restarted.
		 */
		printf("adreno: %u: THE 3D CORE HAS POWER ALREADY, left on by an earlier kernel: not usable until the phone is "
		    "restarted\n", step);
		return false;
	}
	return true;
}

/* ---- step 5: clocks ------------------------------------------------------------------------------------ */

#define RCG_UPDATE              (1u << 0)       /* command register (clk-rcg2.c): take the new source and divider */
#define RCG_SOURCE_MASK         0x371fu         /* [4:0] 2*divider-1, [10:8] source, [13:12] mode */
#define RCG_GPLL0_DIV(twice)    (6u << 8 | ((twice) - 1))       /* source 6: the 300 MHz tap; twice the divider wanted */

/* Turn a clock on and see it run. Not every clock's status can be believed (halt_check in Linux): `must` says which. */
static bool
clock_on(struct block *b, const char *name, uint32_t cbcr, bool must)
{
	if (!(set(b, name, cbcr, CBCR_ENABLE) & CBCR_OFF) || wait_for(b, cbcr, CBCR_OFF, 0, 10)) {
		return true;
	}
	printf("adreno: %u: %s %s stays off (%#x)%s\n", step, b->name, name, rd(b->base + cbcr),
	    must ? "" : "; its status bit is not one to rely on, going on");
	return !must;
}

static bool
clock_source(const char *name, uint32_t rcgr, uint32_t source)
{
	uint32_t was = get(&gpucc, name, rcgr + 4);

	if ((was & RCG_SOURCE_MASK) == source) {
		return true;
	}
	put(&gpucc, name, rcgr + 4, (was & ~RCG_SOURCE_MASK) | source);
	put(&gpucc, name, rcgr, rd(gpucc.base + rcgr) | RCG_UPDATE);
	if (!wait_for(&gpucc, rcgr, RCG_UPDATE, 0, 10)) {
		printf("adreno: %u: %s does not take its new source (command %#x)\n", step, name, rd(gpucc.base + rcgr));
		return false;
	}
	get(&gpucc, name, rcgr + 4);
	return true;
}

static bool measure_clocks(void);

/*
 * What of the global clock controller step 5 turned on itself (it was off when the phone started): given back by
 * gpu_block_stop() once CX is off, so the memory interconnect is not kept from its low power after the run.
 */
static struct {
	bool pll_vote, memnoc, snoc, ddrss;
} gcc_ours;

/*
 * The clocks the device tree gives the GMU and the SMMU, at the rates both the vendor's driver
 * and Linux bring the GMU up with: 200 MHz for the GMU, 150 MHz for the "hub" (a6xx_gmu_resume).
 * Both come from the 300 MHz tap of the global 600 MHz PLL, which runs anyway: no PLL of the
 * GPU's own has to be started.
 */
static bool
step_clocks(void)
{
	if (!gpucc_answers()) {
		return false;
	}
	if (!cx_is_on()) {
		printf("adreno: %u: CX is off: step 4\n", step);
		return false;
	}
	announce("in the global clock controller: ask for the 300 MHz tap for the GPU; the GPU's bus and memory clocks on");
	gcc_ours.pll_vote = gcc_ours.pll_vote || !(rd(gcc.base + GCC_PLL_VOTE) & GCC_PLL_VOTE_GPU_DIV);
	gcc_ours.memnoc = gcc_ours.memnoc || !(rd(gcc.base + GCC_GPU_MEMNOC_GFX_CBCR) & CBCR_ENABLE);
	gcc_ours.snoc = gcc_ours.snoc || !(rd(gcc.base + GCC_GPU_SNOC_DVM_GFX_CBCR) & CBCR_ENABLE);
	gcc_ours.ddrss = gcc_ours.ddrss || !(rd(gcc.base + GCC_DDRSS_GPU_AXI_CBCR) & CBCR_ENABLE);
	set(&gcc, "pll votes", GCC_PLL_VOTE, GCC_PLL_VOTE_GPU_DIV);
	if (!clock_on(&gcc, "gpu_memnoc_gfx", GCC_GPU_MEMNOC_GFX_CBCR, false) ||
	    !clock_on(&gcc, "gpu_snoc_dvm_gfx", GCC_GPU_SNOC_DVM_GFX_CBCR, true) ||
	    !clock_on(&gcc, "ddrss_gpu_axi", GCC_DDRSS_GPU_AXI_CBCR, false)) {
		return false;
	}

	announce("in the GPU's clock controller: the GMU's clock to 200 MHz, the hub's to 150 MHz");
	if (!clock_source("gmu_clk_src", GPUCC_GMU_RCGR, RCG_GPLL0_DIV(3)) ||       /* 300 MHz / 1.5 */
	    !clock_source("hub_clk_src", GPUCC_HUB_RCGR, RCG_GPLL0_DIV(4))) {       /* 300 MHz / 2 */
		return false;
	}

	announce("in the GPU's clock controller: the clocks of the GMU and of the SMMU on");
	if ((GPUCC_CB_CBCR != 0 && !clock_on(&gpucc, "cb", GPUCC_CB_CBCR, false)) ||
	    !clock_on(&gpucc, "cxo", GPUCC_CXO_CBCR, true) ||
	    !clock_on(&gpucc, "ahb", GPUCC_AHB_CBCR, false) ||
	    !clock_on(&gpucc, "hub_aon", GPUCC_HUB_AON_CBCR, true) ||
	    !clock_on(&gpucc, "hub_cx_int", GPUCC_HUB_CX_INT_CBCR, true) ||
	    !clock_on(&gpucc, "cx_gmu", GPUCC_CX_GMU_CBCR, true) ||
	    !clock_on(&gpucc, "smmu vote", GPUCC_SMMU_VOTE_CBCR, false)) {
		return false;
	}
	return measure_clocks();
}

/*
 * Whether a clock runs is not always to be had from its control register: the one of the register
 * bus inside the GPU block, gpu_cc_ahb, reads 0 on this phone before and after its enable bit is
 * written (Linux, for which it has "no bit to check", writes the bit and waits 10 us). The SoC can
 * measure instead: a clock controller can put any of its clocks on a debug output, and the global
 * controller counts what it is given there against the crystal. The vendor's kernel shows the
 * result as "clk_measure"; registers, selections and procedure are its debugcc-yupik.c and
 * clk-debug.c (mainline Linux has no counterpart).
 */
#define GCC_DEBUG_MUX           0x62000         /* [9:0] which clock goes to the counter */
#define GCC_DEBUG_MUX_GPUCC     (gpu_profile ? gpu_profile->gcc_debug_gpucc : 0x146)
#define GCC_DEBUG_DIV           0x62004         /* [3:0] divider - 1; both controllers divide by 2 */
#define GCC_DEBUG_CBCR          0x62008
#define GCC_XO_DIV4_CBCR        0x6200c         /* the counter's time base: the crystal / 4, 4.8 MHz */
#define GCC_MEASURE_CTL         0x62038         /* [19:0] how many ticks of the time base to count for */
#define MEASURE_RUN             (1u << 20)
#define MEASURE_CLEAR           (1u << 21)
#define GCC_MEASURE_STATUS      0x6203c         /* [24:0] the count */
#define MEASURE_DONE            (1u << 25)
#define MEASURE_BRIEF           0x1000          /* ticks: a millisecond */
#define MEASURE_FULL            0x20000         /* 27 ms */
#define MEASURE_FAILED          0xffffffffu
#define GPUCC_DEBUG_DIV         0x10fc
#define GPUCC_DEBUG_CBCR        0x1100
#define GPUCC_DEBUG_MUX         0x1568          /* [7:0] which of the GPU's clocks */
#define GPUCC_DEBUG_CXO_AON     0x0b
#define GPUCC_DEBUG_GX_GFX3D    0x0d            /* the 3D core's own clock */
#define GPUCC_DEBUG_GX_GMU      0x11
#define GPUCC_DEBUG_AHB         0x12
#define GPUCC_DEBUG_CX_GMU      0x1a
#define GPUCC_DEBUG_CXO         0x1b
#define GPUCC_DEBUG_HUB_CX_INT  0x1c
#define GPUCC_DEBUG_CB          0x26
#define GPUCC_DEBUG_HUB_AON     0x27

/* Let the counter run for so many ticks of its time base; what it counted of the clock on its input. */
static uint32_t
count_clock(uint32_t ticks)
{
	uint32_t control = get(&gcc, "measure control", GCC_MEASURE_CTL) & ~(MEASURE_RUN | MEASURE_CLEAR | 0xfffffu);
	uint32_t status = 0;

	put(&gcc, "measure control", GCC_MEASURE_CTL, control | MEASURE_CLEAR);
	sleep_us(10);
	put(&gcc, "measure control", GCC_MEASURE_CTL, control | ticks);
	put(&gcc, "measure control", GCC_MEASURE_CTL, control | ticks | MEASURE_RUN);
	for (int i = 0; i < 2000 && !(status & MEASURE_DONE); i++) {
		sleep_us(100);
		status = rd(gcc.base + GCC_MEASURE_STATUS);
	}
	put(&gcc, "measure control", GCC_MEASURE_CTL, control | ticks);
	return status & MEASURE_DONE ? get(&gcc, "measure status", GCC_MEASURE_STATUS) & 0x1ffffff : MEASURE_FAILED;
}

/*
 * The rate in Hz of one of the GPU clock controller's clocks; 0 if it does not run, MEASURE_FAILED
 * if the counter does not finish. Everything that is changed for it is put back.
 */
static LCK_GRP_DECLARE(measure_lck_grp, "hakios-adreno-measure");
static LCK_MTX_DECLARE(measure_lock, &measure_lck_grp);   /* one user of the debug muxes at a time: bring-up, recovery, the thermal lines */

static uint32_t measure_locked(uint32_t select);

static uint32_t
measure(uint32_t select)
{
	uint32_t hz;

	if (!clk->has_counter) {
		return MEASURE_FAILED;          /* (none where struct gpu_clocks knows it) */
	}
	lck_mtx_lock(&measure_lock);
	hz = measure_locked(select);
	lck_mtx_unlock(&measure_lock);
	return hz;
}

static uint32_t
measure_locked(uint32_t select)
{
	uint32_t gpu_mux = get(&gpucc, "debug mux", GPUCC_DEBUG_MUX), gpu_div = get(&gpucc, "debug divider", GPUCC_DEBUG_DIV);
	uint32_t gpu_cbcr = get(&gpucc, "debug output", GPUCC_DEBUG_CBCR), mux = get(&gcc, "debug mux", GCC_DEBUG_MUX);
	uint32_t div = get(&gcc, "debug divider", GCC_DEBUG_DIV), cbcr = get(&gcc, "debug input", GCC_DEBUG_CBCR);
	uint32_t base = get(&gcc, "crystal/4", GCC_XO_DIV4_CBCR), control = get(&gcc, "measure control", GCC_MEASURE_CTL);
	uint32_t brief, full;

	put(&gpucc, "debug mux", GPUCC_DEBUG_MUX, (gpu_mux & ~0xffu) | select);
	put(&gpucc, "debug divider", GPUCC_DEBUG_DIV, (gpu_div & ~0xfu) | 1);
	put(&gpucc, "debug output", GPUCC_DEBUG_CBCR, gpu_cbcr | CBCR_ENABLE);
	put(&gcc, "debug mux", GCC_DEBUG_MUX, (mux & ~0x3ffu) | GCC_DEBUG_MUX_GPUCC);
	put(&gcc, "debug divider", GCC_DEBUG_DIV, (div & ~0xfu) | 1);
	put(&gcc, "debug input", GCC_DEBUG_CBCR, cbcr | CBCR_ENABLE);
	put(&gcc, "crystal/4", GCC_XO_DIV4_CBCR, base | CBCR_ENABLE);
	/* a counter whose input stands still keeps its last count: the two counts differ only if the clock runs */
	brief = count_clock(MEASURE_BRIEF);
	full = brief == MEASURE_FAILED ? MEASURE_FAILED : count_clock(MEASURE_FULL);
	put(&gcc, "measure control", GCC_MEASURE_CTL, control);
	put(&gcc, "crystal/4", GCC_XO_DIV4_CBCR, base);
	put(&gcc, "debug input", GCC_DEBUG_CBCR, cbcr);
	put(&gcc, "debug divider", GCC_DEBUG_DIV, div);
	put(&gcc, "debug mux", GCC_DEBUG_MUX, mux);
	put(&gpucc, "debug output", GPUCC_DEBUG_CBCR, gpu_cbcr);
	put(&gpucc, "debug divider", GPUCC_DEBUG_DIV, gpu_div);
	put(&gpucc, "debug mux", GPUCC_DEBUG_MUX, gpu_mux);

	if (full == MEASURE_FAILED) {
		return MEASURE_FAILED;
	}
	if (full == brief) {
		return 0;
	}
	/* the vendor's formula; times 4 for the two dividers on the way to the counter */
	return (uint32_t)(((uint64_t)full * 10 + 15) * 4800000 / ((uint64_t)MEASURE_FULL * 10 + 35) * 4);
}

static uint32_t
measure_quietly(uint32_t select)
{
	uint32_t hz;

	quiet = true;
	hz = measure(select);
	quiet = false;
	return hz;
}

/*
 * Measure the clocks step 5 has turned on. The crystal's comes first and aloud: its rate is known,
 * so it shows whether the counter can be believed; one that is off (the 3D core's) comes last.
 */
static bool
measure_clocks(void)
{
	static const struct {
		const char *name;
		uint32_t select;
	} clocks[] = {
		{ "cx_gmu (200 MHz was asked for)", GPUCC_DEBUG_CX_GMU }, { "hub_cx_int (from 150 MHz)", GPUCC_DEBUG_HUB_CX_INT },
		{ "hub_aon", GPUCC_DEBUG_HUB_AON }, { "cb", GPUCC_DEBUG_CB }, { "cxo_aon", GPUCC_DEBUG_CXO_AON },
		{ "gx_gmu (should be off)", GPUCC_DEBUG_GX_GMU }, { "ahb, THE ONE IN QUESTION,", GPUCC_DEBUG_AHB },
	};
	uint32_t hz, ahb_hz = MEASURE_FAILED;

	if (!clk->has_counter) {
		/*
		 * No frequency counter known (SM8450): what the control registers say. ahb's reads 0 before and after
		 * its enable bit is written, as on the SC7280, so only a set bit 31 says anything; the GMU answering in
		 * step 6 is what shows the bus has its clock.
		 */
		printf("adreno: %u: no frequency counter on this SoC; by their control registers: ahb %#x cxo %#x hub_aon %#x "
		    "hub_cx_int %#x cx_gmu %#x gx_gmu %#x (bit 31: off)\n", step, rd(gpucc.base + GPUCC_AHB_CBCR),
		    rd(gpucc.base + GPUCC_CXO_CBCR), rd(gpucc.base + GPUCC_HUB_AON_CBCR), rd(gpucc.base + GPUCC_HUB_CX_INT_CBCR),
		    rd(gpucc.base + GPUCC_CX_GMU_CBCR), rd(gpucc.base + GPUCC_GX_GMU_CBCR));
		if (rd(gpucc.base + GPUCC_AHB_CBCR) & CBCR_OFF) {
			printf("adreno: %u: the register bus of the GPU block has no clock\n", step);
			return false;
		}
		return true;
	}
	announce("measure the GPU block's clocks with the SoC's frequency counter (the debug registers of gcc and of "
	    "gpucc)");
	hz = measure(GPUCC_DEBUG_CXO);
	if (hz == MEASURE_FAILED) {
		printf("adreno: %u: the counter did not finish: it cannot be used as it is set up here\n", step);
		return false;
	}
	printf("adreno: %u: measured: cxo runs at %u Hz (the crystal: 19200000)\n", step, hz);
	if (hz < 18600000 || hz > 19800000) {
		printf("adreno: %u: the counter does not show the crystal's rate: nothing it says can be used\n", step);
		return false;
	}
	for (unsigned i = 0; i < sizeof(clocks) / sizeof(clocks[0]); i++) {
		hz = measure_quietly(clocks[i].select);
		if (hz == MEASURE_FAILED) {
			printf("adreno: %u: measured: %s: the counter did not finish\n", step, clocks[i].name);
		} else {
			printf("adreno: %u: measured: %s runs at %u Hz\n", step, clocks[i].name, hz);
		}
		if (clocks[i].select == GPUCC_DEBUG_AHB) {
			ahb_hz = hz;
		}
	}
	if (ahb_hz != MEASURE_FAILED && ahb_hz >= 1000000) {
		printf("adreno: %u: THE REGISTER BUS OF THE GPU BLOCK HAS ITS CLOCK, whatever its control register says\n", step);
		return true;
	}
	/* for study: what else is there in the clock controller that could be its switch */
	printf("adreno: %u: the register bus of the GPU block has no clock; what is not 0 in gpucc 0x1000..0x15fc:\n", step);
	for (uint32_t offset = 0x1000; offset < 0x1600; offset += 16) {
		uint32_t row[4] = { rd(gpucc.base + offset), rd(gpucc.base + offset + 4), rd(gpucc.base + offset + 8),
			            rd(gpucc.base + offset + 12) };

		if (row[0] | row[1] | row[2] | row[3]) {
			printf("adreno: %u: gpucc %#x: %#x %#x %#x %#x\n", step, gpucc.phys + offset, row[0], row[1], row[2],
			    row[3]);
		}
	}
	return false;
}

/*
 * What every later step stands on: CX powered, the GMU's clock running by its control register,
 * and the register bus's clock running by measurement (see above).
 */
static bool
cx_ready(void)
{
	uint32_t gmu_clock, ahb_hz;

	if (!gpucc_answers()) {
		return false;
	}
	gmu_clock = rd(gpucc.base + GPUCC_CX_GMU_CBCR);
	if (!cx_is_on() || (gmu_clock & (CBCR_ENABLE | CBCR_OFF)) != CBCR_ENABLE) {
		printf("adreno: %u: needs CX on (it is %s) and the GMU's clock running (cx_gmu %#x): steps 4 and 5\n", step,
		    cx_is_on() ? "on" : "off", gmu_clock);
		return false;
	}
	if (!clk->has_counter) {
		/* no counter: only ahb's bit 31 can say no (measure_clocks()) */
		if (rd(gpucc.base + GPUCC_AHB_CBCR) & CBCR_OFF) {
			printf("adreno: %u: the GPU block's register bus clock is off (ahb %#x): not touching it\n", step,
			    rd(gpucc.base + GPUCC_AHB_CBCR));
			return false;
		}
		return true;
	}
	ahb_hz = measure_quietly(GPUCC_DEBUG_AHB);
	if (ahb_hz == MEASURE_FAILED) {
		printf("adreno: %u: the frequency counter did not finish (step 5 shows whether it works)\n", step);
	} else {
		printf("adreno: %u: the GPU block's register bus clock (ahb) measures %u Hz\n", step, ahb_hz);
	}
	if (ahb_hz == MEASURE_FAILED || ahb_hz < 1000000) {
		printf("adreno: %u: without that clock a register of the GPU block would not answer: not touching it\n", step);
		return false;
	}
	return true;
}

/* ---- step 6: the first words from the GPU block ------------------------------------------------------- */

/*
 * dt: qcom,gmu "kgsl_gmu_reg" at 0x3d6a000, 0x34000 long. Offsets in a6xx_gmu.xml are in words.
 */
static struct block gmu = { "gmu", 0, 0x34000 };                        /* soc: adreno { } gmu */
#define GMU_WORD(n)             (4u * (n))
#define GMU_DTCM                GMU_WORD(0x1c00)        /* the processor's 16K of data memory (its code: 0x0c00) */
#define GMU_DTCM_VERSIONS       GMU_WORD(0x1c00 + 0xff8) /* five words where loaded firmware carries its versions */
#define GMU_CM3_SYSRESET        GMU_WORD(0x5000)        /* 1: the processor is held in reset */
#define GMU_CM3_BOOT_CONFIG     GMU_WORD(0x5001)
#define GMU_CM3_FW_INIT_RESULT  GMU_WORD(0x501c)        /* 0xbabeface once firmware has started */
#define GMU_CM3_CFG             GMU_WORD(0x502d)
#define GMU_ALWAYS_ON_COUNTER_L GMU_WORD(0x5088)        /* counts the 19.2 MHz crystal */
#define GMU_ALWAYS_ON_COUNTER_H GMU_WORD(0x5089)
#define GMU_SPTPRAC_PWR_CLK_STATUS GMU_WORD(0x50d0)     /* bit 6: the 3D core has no power, bit 7: no clock */
#define GMU_RPMH_POWER_STATE    GMU_WORD(0x50ec)
#define GMU_HFI_CTRL_STATUS     GMU_WORD(0x5180)
#define GMU_HFI_VERSION_INFO    GMU_WORD(0x5181)
#define GMU_GENERAL_7           GMU_WORD(0x51cc)
#define GMU_AO_HOST_INTERRUPT_STATUS GMU_WORD(0x9305)
#define GMU_RSCC_CONTROL_ACK    GMU_WORD(0x9308)
#define GMU_AO_GPU_CX_BUSY_STATUS GMU_WORD(0x930c)
#define GMU_AHB_FENCE_STATUS    GMU_WORD(0x9313)

/*
 * dt: qcom,kgsl-3d0 "kgsl_3d0_reg_memory" at 0x3d00000 is the 3D core, and without power (the GMU
 * gives it) not to be touched -- except its bus interface ("GBIF", words 0x3c00 on in a6xx.xml),
 * which is in the CX half: the vendor's driver writes GBIF_HALT before it starts the GMU.
 * "cx_misc" at 0x3d9e000 is a page of odds and ends in the CX half.
 */
static struct block gbif = { "gbif", 0, 0x1000 };                       /* the 3D core's block + 4 * 0x3c00 */
#define GBIF_SCACHE_CNTL0       (4 * 0x01)
#define GBIF_HALT               (4 * 0x45)
#define GBIF_HALT_ACK           (4 * 0x46)
static struct block cx_misc = { "cx_misc", 0, 0x1000 };                 /* soc: adreno { } cx_misc */
#define CX_MISC_SYSTEM_CACHE_CNTL_0 (4 * 1)
#define CX_MISC_SYSTEM_CACHE_CNTL_1 (4 * 2)
#define CX_MISC_TCM_RET_CNTL    (4 * 0x39)
#define GBIF_QSB_SIDE0          (4 * 0x03)

static bool
step_first_words(void)
{
	uint64_t start, nanos;
	uint32_t before, hz;

	if (!cx_ready()) {
		return false;
	}
	announce("read registers of the GMU: the first words from the GPU block itself");
	get(&gmu, "cm3_sysreset", GMU_CM3_SYSRESET);
	get(&gmu, "cm3_boot_config", GMU_CM3_BOOT_CONFIG);
	get(&gmu, "cm3_fw_init_result", GMU_CM3_FW_INIT_RESULT);
	get(&gmu, "cm3_cfg", GMU_CM3_CFG);
	get(&gmu, "hfi_ctrl_status", GMU_HFI_CTRL_STATUS);
	get(&gmu, "hfi_version_info", GMU_HFI_VERSION_INFO);
	get(&gmu, "general_7", GMU_GENERAL_7);
	get(&gmu, "rpmh_power_state", GMU_RPMH_POWER_STATE);
	get(&gmu, "sptprac_pwr_clk_status", GMU_SPTPRAC_PWR_CLK_STATUS);
	get(&gmu, "ao_host_interrupt_status", GMU_AO_HOST_INTERRUPT_STATUS);
	get(&gmu, "ao_gpu_cx_busy_status", GMU_AO_GPU_CX_BUSY_STATUS);
	get(&gmu, "ahb_fence_status", GMU_AHB_FENCE_STATUS);
	get(&gmu, "always_on_counter_h", GMU_ALWAYS_ON_COUNTER_H);
	get(&gmu, "always_on_counter_l", GMU_ALWAYS_ON_COUNTER_L);
	start = mach_absolute_time();
	before = rd(gmu.base + GMU_ALWAYS_ON_COUNTER_L);
	sleep_ms(10);
	hz = rd(gmu.base + GMU_ALWAYS_ON_COUNTER_L) - before;
	absolutetime_to_nanoseconds(mach_absolute_time() - start, &nanos);
	hz = nanos ? (uint32_t)((uint64_t)hz * NSEC_PER_SEC / nanos) : 0;
	printf("adreno: %u: the GMU's counter counts at %u Hz: %s\n", step, hz, hz > 18000000 && hz < 20500000 ?
	    "the 19.2 MHz crystal: THE GPU BLOCK IS ALIVE" : "not the crystal's 19.2 MHz (firmware may start it): see the rest");
	for (uint32_t i = 0; i < 5; i++) {
		get(&gmu, "dtcm, where firmware has its versions", GMU_DTCM_VERSIONS + 4 * i);
	}

	announce("read the GPU's bus interface and the CX odds and ends");
	get(&gbif, "scache_cntl0", GBIF_SCACHE_CNTL0);
	get(&gbif, "halt", GBIF_HALT);
	get(&gbif, "halt_ack", GBIF_HALT_ACK);
	get(&cx_misc, "system_cache_cntl_0", CX_MISC_SYSTEM_CACHE_CNTL_0);
	get(&cx_misc, "system_cache_cntl_1", CX_MISC_SYSTEM_CACHE_CNTL_1);
	return true;
}

/* ---- step 7: the GMU's channel to RPMh ----------------------------------------------------------------- */

/*
 * dt: qcom,kgsl-3d0 "rscc" at 0x3de0000: the same kind of command slots through which this
 * kernel asks RPMh for the touch screen's supply, but the GMU's own; through them its firmware
 * raises the 3D core's rail. Offsets in words: a6xx_gmu.xml, domain A6XX_RSCC.
 */
static struct block rscc = { "rscc", 0, 0x2000 };                       /* soc: adreno { } rscc */
#define RSCC_RSC_STATUS0_DRV0   (4 * 0x004)
#define RSCC_PDC_SLAVE_ID_DRV0  (4 * 0x00b)
#define RSCC_SEQ_BUSY_DRV0      (4 * 0x101)
#define RSCC_SEQ_MEM_0_DRV0     (4 * 0x180)
#define RSCC_TCS0_DRV0_STATUS   (4 * 0x346)
#define RSCC_ASLEEP             (1u << 16)      /* of rsc_status0: handed over to the always-on sequencer */
#define RSCC_DRV_CONFIG         0x00c
#define RSCC_SLOTS              0xd00           /* +0 interrupts enabled, +4 pending */
#define RSCC_SLOT_SIZE          0x2a0

/*
 * The channel's state and its four command slots (Linux's rpmh-rsc.c: slot n at 0xd00 + 0x2a0 n:
 * +0x10 commands whose completion is waited for, +0x14 control, +0x18 idle, +0x1c commands
 * enabled, then 20 bytes a command from +0x30: number, address, data, status).
 */
static void
rscc_show(void)
{
	get(&rscc, "drv config", RSCC_DRV_CONFIG);
	get(&rscc, "rsc_status0_drv0", RSCC_RSC_STATUS0_DRV0);
	get(&rscc, "seq_busy_drv0", RSCC_SEQ_BUSY_DRV0);
	get(&rscc, "slots' interrupts enabled", RSCC_SLOTS);
	get(&rscc, "slots' interrupts pending", RSCC_SLOTS + 4);
	for (uint32_t slot = 0; slot < 4; slot++) {
		vm_offset_t at = rscc.base + RSCC_SLOTS + RSCC_SLOT_SIZE * slot;

		printf("adreno: %u: rscc slot %u: wait %#x, control %#x, idle %#x, enabled %#x; commands (number, address, data, "
		    "status):\n", step, slot, rd(at + 0x10), rd(at + 0x14), rd(at + 0x18), rd(at + 0x1c));
		printf("adreno: %u:   %x %x %x %x | %x %x %x %x | %x %x %x %x | %x %x %x %x\n", step,
		    rd(at + 0x30), rd(at + 0x34), rd(at + 0x38), rd(at + 0x3c), rd(at + 0x44), rd(at + 0x48), rd(at + 0x4c),
		    rd(at + 0x50), rd(at + 0x58), rd(at + 0x5c), rd(at + 0x60), rd(at + 0x64), rd(at + 0x6c), rd(at + 0x70),
		    rd(at + 0x74), rd(at + 0x78));
	}
}

static bool
step_rscc(void)
{
	if (!cx_ready()) {
		return false;
	}
	announce("read the GMU's RPMh channel");
	get(&rscc, "rsc_status0_drv0", RSCC_RSC_STATUS0_DRV0);
	get(&rscc, "pdc_slave_id_drv0", RSCC_PDC_SLAVE_ID_DRV0);
	get(&rscc, "seq_busy_drv0", RSCC_SEQ_BUSY_DRV0);
	get(&rscc, "seq_mem_0_drv0", RSCC_SEQ_MEM_0_DRV0);
	get(&rscc, "tcs0_drv0_status", RSCC_TCS0_DRV0_STATUS);
	get(&gmu, "rscc_control_ack", GMU_RSCC_CONTROL_ACK);
	return true;
}

/* ---- steps 8 and 9: the SMMU --------------------------------------------------------------------------- */

/*
 * dt: kgsl-smmu@3da0000 (qcom,qsmmu-v500: an Arm MMU-500), 0x20000 long, with "qcom,skip-init":
 * the vendor's driver leaves its stream table as it finds it. Its streams (dt: qcom,kgsl-iommu
 * and qcom,gmu, "iommus"): 0 the GPU, 1 its low-priority twin, 2 secure content, 5 the GMU.
 * The global registers here are the ones the hypervisor imitates; offsets: arm-smmu.h.
 */
static struct block smmu = { "smmu", 0, 0x20000 };                      /* soc: adreno { } smmu */
#define SMMU_IDR2               0x028
#define SMMU_IDR7               0x03c

static uint32_t smmu_page, smmu_pages, smmu_contexts, smmu_matches;

/* The layout of the SMMU's register space from its ID registers; false if it is not what the device tree says. */
static bool
smmu_layout(void)
{
	uint32_t idr0 = get(&smmu, "idr0", SMMU_IDR0), idr1 = get(&smmu, "idr1", SMMU_IDR1);
	uint32_t idr2 = get(&smmu, "idr2", SMMU_IDR2);

	smmu_page = idr1 >> 31 ? 0x10000 : 0x1000;
	smmu_pages = 2u << (idr1 >> 28 & 7);
	smmu_contexts = idr1 & 0xff;
	smmu_matches = idr0 & 0xff;
	printf("adreno: %u: SMMU: %u stream match registers, %u contexts, %u pages of %#x before the contexts' own; "
	    "idr2 %#x (granules:%s%s%s, ias %u oas %u)\n", step,
	    smmu_matches, smmu_contexts, smmu_pages, smmu_page, idr2,
	    (idr2 & (1u << 12)) ? " 4K" : "", (idr2 & (1u << 13)) ? " 16K" : "", (idr2 & (1u << 14)) ? " 64K" : "",
	    idr2 & 0xf, (idr2 >> 4) & 0xf);
	if (2 * smmu_pages * smmu_page != smmu.size) {
		printf("adreno: %u: that makes %#x of registers, the device tree says %#x: not reading further\n", step,
		    2 * smmu_pages * smmu_page, smmu.size);
		return false;
	}
	return true;
}

static bool
step_smmu(void)
{
	if (!cx_ready()) {
		return false;
	}
	announce("read the ID registers of the GPU's SMMU: global registers, which the hypervisor answers for");
	if (!smmu_layout()) {
		return false;
	}
	get(&smmu, "idr2", SMMU_IDR2);
	get(&smmu, "idr7", SMMU_IDR7);
	get(&smmu, "scr0", SMMU_SCR0);
	get(&smmu, "sgfsr", SMMU_SGFSR);

	announce("read the SMMU's stream table and the kinds of its contexts, as the boot loader and hypervisor left them");
	for (uint32_t i = 0; i < smmu_matches && i < 16; i++) {
		get(&smmu, "smr", SMMU_SMR(i));
		get(&smmu, "s2cr", SMMU_S2CR(i));
	}
	for (uint32_t i = 0; i < smmu_contexts && i < 16; i++) {
		get(&smmu, "cbar", smmu_page + SMMU_CBAR(i));
	}
	return true;
}

/*
 * Only context 0, the one both the vendor's driver and Linux give the GPU itself: of the others
 * at least one belongs to TrustZone (secure content), and not all can be expected to answer.
 */
static bool
step_smmu_context(void)
{
	uint32_t context;

	if (!cx_ready()) {
		return false;
	}
	announce("read translation context 0 of the SMMU: registers of the hardware itself, not the hypervisor's");
	if (!smmu_layout()) {
		return false;
	}
	context = smmu_pages * smmu_page;
	get(&smmu, "cb0 sctlr", context + SMMU_CB_SCTLR);
	get(&smmu, "cb0 ttbr0, low", context + SMMU_CB_TTBR0);
	get(&smmu, "cb0 ttbr0, high", context + SMMU_CB_TTBR0 + 4);
	get(&smmu, "cb0 tcr", context + SMMU_CB_TCR);
	get(&smmu, "cb0 fsr", context + SMMU_CB_FSR);
	return true;
}

/* ---- step 10: the GMU's memory -------------------------------------------------------------------------- */

/*
 * Firmware is loaded by writing it through these registers into the processor's memory while
 * the processor is held in reset (a6xx_gmu_fw_load). Two words of data memory go there and back,
 * and what was there is put back.
 */
static bool
step_gmu_memory(void)
{
	static const uint32_t pattern[2] = { 0x600d0001, 0x0a110002 };
	uint32_t was[2], back[2];

	if (!cx_ready()) {
		return false;
	}
	announce("hold the GMU's processor in reset, write two words into its data memory (the GMU's block + 0x7000), read them back");
	if (get(&gmu, "cm3_fw_init_result", GMU_CM3_FW_INIT_RESULT) == 0xbabeface) {
		printf("adreno: %u: firmware is running in the GMU: leaving its memory alone\n", step);
		return false;
	}
	put(&gmu, "cm3_sysreset", GMU_CM3_SYSRESET, 1);
	get(&gmu, "cm3_sysreset", GMU_CM3_SYSRESET);
	for (int i = 0; i < 2; i++) {
		was[i] = get(&gmu, "dtcm", GMU_DTCM + 4 * i);
	}
	for (int i = 0; i < 2; i++) {
		put(&gmu, "dtcm", GMU_DTCM + 4 * i, pattern[i]);
	}
	for (int i = 0; i < 2; i++) {
		back[i] = get(&gmu, "dtcm", GMU_DTCM + 4 * i);
	}
	for (int i = 0; i < 2; i++) {
		put(&gmu, "dtcm", GMU_DTCM + 4 * i, was[i]);
	}
	printf("adreno: %u: the GMU's memory %s\n", step, back[0] == pattern[0] && back[1] == pattern[1] ?
	    "TAKES WHAT IS WRITTEN: its firmware can be loaded" : "does not hold what was written");
	return back[0] == pattern[0] && back[1] == pattern[1];
}

/* ---- memory the GPU block reaches ------------------------------------------------------------------- */

/*
 * Whatever in the GPU block reads or writes memory -- the GMU's processor, later the 3D core --
 * does it through the SMMU, which makes of the address it uses ("the GPU's address" below) a
 * physical one by walking page tables of ours, as a processor's MMU does: here always three
 * levels of 4K pages, 39 bits of address (dt: qcom,use-3-lvl-tables). The SMMU has seven such
 * translations ("contexts") and a table of which stream of requests -- 0 is the 3D core, 5 the
 * GMU (dt: iommus) -- goes through which. Formats and the order of programming: Linux
 * drivers/iommu/io-pgtable-arm.c and arm-smmu.c.
 */
#define PTE_TABLE               3ull
#define PTE_PAGE                3ull
#define PTE_BLOCK               1ull            /* in a table of the second level: 2 MB in one piece, no table below */
#define PTE_KIND                3ull
#define PTE_CONTIGUOUS          (1ull << 52)    /* one of 16 pages that lie in one piece, 64 KB, on both sides */
#define PTE_CACHED              (1ull << 2)     /* memory attribute 1 of SMMU_MAIR0; without it 0, uncached */
#define PTE_UNPRIVILEGED        (1ull << 6)     /* the 3D core's accesses are; the GMU's are not */
#define PTE_SHARED              (2ull << 8)
#define PTE_COHERENT            (PTE_CACHED | 3ull << 8)        /* write-back, inner shareable (Linux: IOMMU_CACHE) */
#define PTE_ACCESSED            (1ull << 10)
#define PTE_NOT_GLOBAL          (1ull << 11)
#define PTE_ADDRESS             0x0000fffffffff000ull
#define PTE_GMU                 (PTE_SHARED | PTE_ACCESSED | PTE_NOT_GLOBAL)

#define SMMU_S2CR_FAULT         (2u << 16)
#define SMMU_SMR_VALID          (1u << 31)
#define SMMU_STREAM_MASK        0x400           /* dt: the second cell of every "iommus" of this SMMU */
#define SMMU_SCTLR_ON           (1u << 0 | 1u << 1 | 1u << 2 | 1u << 5 | 1u << 12) /* on; faults recorded, no interrupt */

/* Push what this processor has written to a stretch of memory out of its cache, and forget it: the GPU block reads memory. */
static void
to_memory(vm_offset_t start, vm_size_t size)
{
	hakios_cache_flush(start, start + size);
	hakios_barrier();
}

#define SPACE_TABLES            2048            /* 4 GB of addresses: covers all of GPU_ADDRESSES_START + GPU_ADDRESSES_SIZE */
#define SPACE_64K               0x10000ull
#define SPACE_2M                0x200000ull

/*
 * Bigger entries: where a buffer's memory lies in one piece, 16 pages of it are marked as one of 64 KB (bit 0), and 2 MB
 * are one entry of the table above (bit 1): the SMMU then looks up, and keeps, one translation for all of it. A change
 * is taken over as the GPU next wakes, its SMMU empty then. Bit 2: memory for the GPU's buffers and for surfaces is taken
 * in pieces of 2 MB down to 64 KB as far as there are any free (osfmk/vm/vm_resident.c, hakios_pieces_begin()); without
 * it next to none of it lies in one piece. Bits 8 to 12, for a comparison: the largest piece asked for, 1 << N bytes.
 */
uint32_t hakios_gpu_big_pages = 7;

/* The largest piece memory for the GPU is asked for in, 1 << N bytes; 0: not in pieces. */
unsigned
hakios_gpu_piece_largest(void)
{
	return (hakios_gpu_big_pages & 4) == 0 ? 0 : (hakios_gpu_big_pages >> 8 & 31) != 0 ? hakios_gpu_big_pages >> 8 & 31 : 21;
}
/* The SMMU's read-ahead of translations for the GPU: ~0 the board's (gpu { smmu-actlr }), 0 as it comes out of reset. */
static uint32_t gpu_smmu_actlr = ~0u;

struct gpu_table {
	uint64_t phys;
	uint64_t *table;
	uint64_t *entry;                /* the one above that leads here (NULL: the root) */
	uint8_t level;                  /* 1 the root, 3 the one with the pages */
	bool whole;                     /* (level 3) all of its 2 MB are one buffer's */
	bool changed;                   /* since it was last written out of this processor's cache (space_commit()) */
};

struct gpu_space {
	const char *name;
	uint32_t context;               /* which of the SMMU's */
	uint32_t control;               /* bits of its control register besides the usual */
	uint32_t table_count;
	uint64_t *root;
	struct gpu_table tables[SPACE_TABLES];
	bool folds;                     /* takes bigger entries (hakios_gpu_mapped()) */
	uint32_t folded;                /* ... as hakios_gpu_big_pages said when they were last all gone through */
	bool actlr_known, actlr_written;
	uint32_t actlr_reset;           /* what the context's read-ahead was before anything was written there */
	uint64_t *last_entry, *last_table;      /* the level 2 entry looked up last, and its table */
	uint32_t last_changed;                  /* the table an entry was written in last */
};

static uint64_t *
space_new_table(struct gpu_space *space)
{
	static vm_offset_t spare;
	static unsigned spare_left;
	uint64_t *table;

	if (space->table_count == SPACE_TABLES) {
		return NULL;
	}
	if (spare_left == 0) {
		if (kmem_alloc(kernel_map, &spare, PAGE_SIZE, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) !=
		    KERN_SUCCESS) {
			return NULL;
		}
		spare_left = PAGE_SIZE / 4096;
	}
	table = (uint64_t *)(spare + PAGE_SIZE - 4096 * spare_left--);
	space->tables[space->table_count].phys = kvtophys((vm_offset_t)table);
	/*
	 * (zeroed in this processor's cache: memory under it holds whatever was there before. Once an entry leads here
	 * the SMMU reads that, so it goes out with the next commit even if nothing is ever written into it -- a mapping
	 * that fails at the level below leaves it so)
	 */
	space->tables[space->table_count].changed = true;
	space->tables[space->table_count].level = 1;
	space->tables[space->table_count++].table = table;
	return table;
}

/* The table an entry of a higher table leads to; made if the entry is empty. */
/* An entry of one of the tables has been written: that table is to go out to memory. */
static void
space_changed(struct gpu_space *space, const uint64_t *entry)
{
	if ((uintptr_t)entry - (uintptr_t)space->tables[space->last_changed].table < 4096) {
		space->tables[space->last_changed].changed = true;      /* page after page of one buffer */
		return;
	}
	for (uint32_t i = space->table_count; i-- > 0;) {
		if ((uintptr_t)entry - (uintptr_t)space->tables[i].table < 4096) {
			space->tables[i].changed = true;
			space->last_changed = i;
			return;
		}
	}
}

/* The SMMU reads the tables from memory, not from this processor's cache. */
static void
space_commit(struct gpu_space *space)
{
	for (uint32_t i = 0; i < space->table_count; i++) {
		if (space->tables[i].changed) {
			to_memory((vm_offset_t)space->tables[i].table, 4096);
			space->tables[i].changed = false;
		}
	}
}

/* The table behind an entry, whether the entry leads to it now or a block of 2 MB stands in its place. */
static struct gpu_table *
space_behind(struct gpu_space *space, const uint64_t *entry)
{
	for (uint32_t i = 0; i < space->table_count; i++) {
		if (space->tables[i].entry == entry) {
			return &space->tables[i];
		}
	}
	return NULL;
}

/*
 * Pages FIRST to END of a table's 512, as the biggest entries they can be: 16 that lie in one piece marked as one of 64 KB,
 * and the whole table, if it is one buffer's and in one piece, a block of 2 MB. The pages' entries stay as they are behind
 * a block, so a walk that still knows the table finds the same memory. Only for pages that no access is under way to.
 */
static void
space_shape(struct gpu_space *space, struct gpu_table *t, unsigned first, unsigned end, uint32_t big)
{
	uint64_t *page = t->table;
	uint64_t block;
	unsigned in_one = 0;

	for (unsigned i = (first + 15) & ~15u; i + 16 <= end; i += 16) {
		uint64_t start = page[i] & ~PTE_CONTIGUOUS;
		bool one = (start & PTE_KIND) == PTE_PAGE && (start & PTE_ADDRESS & (SPACE_64K - 1)) == 0;
		uint64_t mark;

		for (unsigned k = 1; k < 16 && one; k++) {
			one = (page[i + k] & ~PTE_CONTIGUOUS) == start + 4096ull * k;
		}
		mark = one && (big & 1) ? PTE_CONTIGUOUS : 0;
		for (unsigned k = 0; k < 16; k++) {
			page[i + k] = (page[i + k] & ~PTE_CONTIGUOUS) | mark;
		}
		in_one += one && start == (page[0] & ~PTE_CONTIGUOUS) + 4096ull * i;
	}
	block = page[0] & ~PTE_CONTIGUOUS;
	if (t->whole && (big & 2) && in_one == 32 && (block & PTE_ADDRESS & (SPACE_2M - 1)) == 0) {
		*t->entry = (block & ~PTE_KIND) | PTE_BLOCK;
	} else {
		*t->entry = t->phys | PTE_TABLE;
	}
	space->last_entry = NULL;
	t->changed = true;
	space_changed(space, t->entry);
}

static uint64_t *
space_next(struct gpu_space *space, uint64_t *entry, bool make)
{
	uint64_t *table;

	if ((*entry & PTE_KIND) == PTE_BLOCK) {         /* a page of it is about to change: the pages again */
		struct gpu_table *t = space_behind(space, entry);

		if (t == NULL) {
			return NULL;
		}
		*entry = t->phys | PTE_TABLE;
		space_changed(space, entry);
		return t->table;
	}
	if (*entry & 1) {
		for (uint32_t i = 0; i < space->table_count; i++) {
			if (space->tables[i].phys == (*entry & PTE_ADDRESS)) {
				return space->tables[i].table;
			}
		}
		return NULL;
	}
	if (!make) {
		return NULL;
	}
	table = space_new_table(space);
	if (table != NULL) {
		struct gpu_table *t = &space->tables[space->table_count - 1];

		t->entry = entry;
		t->level = (uintptr_t)entry - (uintptr_t)space->root < 4096 ? 2 : 3;
		*entry = kvtophys((vm_offset_t)table) | PTE_TABLE;
		space_changed(space, entry);
	}
	return table;
}

/* One 4K page; with phys and attributes 0, none there any more (an address without tables had none: none are made for it). */
static bool
space_map(struct gpu_space *space, uint64_t address, uint64_t phys, uint64_t attributes)
{
	bool unmap = phys == 0 && attributes == 0;
	uint64_t *level2, *level3;

	if (address >> 39) {
		return false;
	}
	if (space->root == NULL && (unmap || (space->root = space_new_table(space)) == NULL)) {
		return unmap;
	}
	level2 = space_next(space, &space->root[address >> 30 & 0x1ff], !unmap);
	if (level2 == NULL) {
		return unmap;
	}
	if (space->last_entry == &level2[address >> 21 & 0x1ff]) {
		level3 = space->last_table;             /* page after page of one buffer: the same table */
	} else {
		level3 = space_next(space, &level2[address >> 21 & 0x1ff], !unmap);
		space->last_entry = &level2[address >> 21 & 0x1ff];
		space->last_table = level3;
	}
	if (level3 == NULL) {
		space->last_entry = NULL;
		return unmap;
	}
	if (level3[address >> 12 & 0x1ff] & PTE_CONTIGUOUS) {   /* (one of 16 changes: they are no longer one piece) */
		for (unsigned k = 0, i = address >> 12 & 0x1f0; k < 16; k++) {
			level3[i + k] &= ~PTE_CONTIGUOUS;
		}
	}
	level3[address >> 12 & 0x1ff] = unmap ? 0 : phys | attributes | PTE_PAGE;
	space_changed(space, level3);
	return true;
}

/* A buffer's pages are all entered: the biggest entries its memory allows. */
static void
space_fold(struct gpu_space *space, uint64_t address, uint64_t size)
{
	const uint64_t end = address + size;

	if (space->root == NULL || size == 0 || end < address || end >> 39) {
		return;
	}
	for (uint64_t at = address & ~(SPACE_2M - 1); at < end; at += SPACE_2M) {
		uint64_t *level2 = space_next(space, &space->root[at >> 30 & 0x1ff], false);
		struct gpu_table *t = level2 != NULL ? space_behind(space, &level2[at >> 21 & 0x1ff]) : NULL;
		unsigned first = at < address ? (unsigned)((address - at) >> 12) : 0;
		unsigned last = end - at < SPACE_2M ? (unsigned)((end - at) >> 12) : 512;

		if (t != NULL) {
			t->whole = first == 0 && last == 512;
			space_shape(space, t, first, last, hakios_gpu_big_pages);
		}
	}
}

/* All of a space, the SMMU's context off: hakios_gpu_big_pages has changed. */
static void
space_fold_again(struct gpu_space *space)
{
	for (uint32_t i = 0; i < space->table_count; i++) {
		if (space->tables[i].level == 3) {
			space_shape(space, &space->tables[i], 0, 512, hakios_gpu_big_pages);
		}
	}
	space->folded = hakios_gpu_big_pages;
}

/* Memory of ours that the GPU block sees at an address of its own. */
struct gpu_block {
	uint64_t address;               /* the GPU's */
	uint32_t size;
	vm_offset_t memory;             /* ours */
};

static bool
block_new(struct gpu_space *space, struct gpu_block *block, uint64_t address, uint32_t size, uint64_t attributes)
{
	block->address = address;
	block->size = (size + 4095) & ~4095u;
	if (kmem_alloc(kernel_map, &block->memory, round_page(block->size), KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return false;
	}
	for (uint32_t offset = 0; offset < block->size; offset += 4096) {
		if (!space_map(space, address + offset, kvtophys(block->memory + offset), attributes)) {
			return false;
		}
	}
	to_memory(block->memory, block->size);
	printf("adreno: %u: %s sees %#llx..%#llx in memory of ours (%#llx)\n", step, space->name, address,
	    address + block->size - 1, kvtophys(block->memory));
	return true;
}

/*
 * A second view of a block without this processor's cache in between, for memory that both
 * sides write a word at a time. Only blocks of one page of ours: those are in one piece.
 */
static vm_offset_t
block_uncached(const struct gpu_block *block)
{
	uint64_t phys = kvtophys(block->memory);

	for (uint32_t offset = 0; offset < block->size; offset += 4096) {
		if (kvtophys(block->memory + offset) != phys + offset) {
			return 0;
		}
	}
	return ml_io_map_wcomb(phys, block->size);
}

static uint32_t
smmu_context(const struct gpu_space *space)
{
	return (smmu_pages + space->context) * smmu_page;
}

/* What a context has recorded of a request it could not serve. */
static bool
space_faulted(const struct gpu_space *space)
{
	uint32_t context = smmu_context(space), status = rd(smmu.base + context + SMMU_CB_FSR);

	if ((status & SMMU_FSR_ALL) == 0) {             /* bits 10:9 only tell the format of the syndrome */
		return false;
	}
	printf("adreno: %u: THE SMMU REFUSED %s: status %#x, address %#llx, syndrome %#x\n", step, space->name, status,
	    (uint64_t)rd(smmu.base + context + SMMU_CB_FAR + 4) << 32 | rd(smmu.base + context + SMMU_CB_FAR),
	    rd(smmu.base + context + SMMU_CB_FSYNR0));
	return true;
}

/*
 * One more stream through a context that is on. A match is taken only as the device tree has
 * it, a stream and the mask 0x400: one entry for streams 0 and 1 (mask 0x401) reads back 0.
 */
static bool
space_stream(struct gpu_space *space, uint32_t match, uint32_t stream)
{
	put(&smmu, "s2cr", SMMU_S2CR(match), space->context);
	put(&smmu, "smr", SMMU_SMR(match), SMMU_SMR_VALID | SMMU_STREAM_MASK << 16 | stream);
	if (get(&smmu, "smr", SMMU_SMR(match)) != (SMMU_SMR_VALID | SMMU_STREAM_MASK << 16 | stream) ||
	    (get(&smmu, "s2cr", SMMU_S2CR(match)) & 0x300ff) != space->context) {
		printf("adreno: %u: the SMMU did not take what was written: stream %u is not going through context %u\n", step,
		    stream, space->context);
		return false;
	}
	return true;
}

/* Give a context our tables and send a stream through it; `match` is the entry of the stream table to use. */
static bool
space_on(struct gpu_space *space, uint32_t match, uint32_t stream)
{
	uint32_t context = smmu_context(space);
	uint64_t root = space->tables[0].phys | (uint64_t)space->context << 48;        /* tagged with the context's number */
	uint32_t ahead = gpu_smmu_actlr != ~0u ? gpu_smmu_actlr : gpu_profile != NULL ? gpu_profile->smmu_actlr : 0;

	if (space->folds && space->folded != hakios_gpu_big_pages) {
		space_fold_again(space);
	}
	for (uint32_t i = 0; i < space->table_count; i++) {
		to_memory((vm_offset_t)space->tables[i].table, 4096);
	}
	put(&smmu, "cb sctlr", context + SMMU_CB_SCTLR, 0);
	/* how far ahead translations are read, as the phone's own system sets it; left alone where the board does not say */
	if (ahead != 0 || space->actlr_written) {
		if (!space->actlr_known) {
			space->actlr_reset = get(&smmu, "cb actlr", context + SMMU_CB_ACTLR);
			space->actlr_known = true;
		}
		put(&smmu, "cb actlr", context + SMMU_CB_ACTLR, ahead != 0 ? ahead : space->actlr_reset);
		space->actlr_written = true;
	}
	put(&smmu, "cba2r", smmu_page + SMMU_CBA2R(space->context), SMMU_CBA2R_64_BIT);
	put(&smmu, "cbar", smmu_page + SMMU_CBAR(space->context), SMMU_CBAR_STAGE_1);
	put(&smmu, "cb tcr2", context + SMMU_CB_TCR2, SMMU_TCR2);
	put(&smmu, "cb tcr", context + SMMU_CB_TCR, SMMU_TCR_39_BITS);
	put(&smmu, "cb ttbr0, low", context + SMMU_CB_TTBR0, (uint32_t)root);
	put(&smmu, "cb ttbr0, high", context + SMMU_CB_TTBR0 + 4, (uint32_t)(root >> 32));
	put(&smmu, "cb ttbr1, low", context + SMMU_CB_TTBR1, 0);
	put(&smmu, "cb ttbr1, high", context + SMMU_CB_TTBR1 + 4, 0);
	put(&smmu, "cb mair0", context + SMMU_CB_MAIR0, SMMU_MAIR0);
	put(&smmu, "cb mair1", context + SMMU_CB_MAIR1, 0);
	put(&smmu, "cb fsr", context + SMMU_CB_FSR, SMMU_FSR_ALL);
	put(&smmu, "cb tlbiasid", context + SMMU_CB_TLBIASID, space->context);
	put(&smmu, "cb tlbsync", context + SMMU_CB_TLBSYNC, 1);
	if (!wait_for(&smmu, context + SMMU_CB_TLBSTATUS, 1, 0, 100)) {
		printf("adreno: %u: the SMMU does not finish forgetting old translations (%#x)\n", step,
		    rd(smmu.base + context + SMMU_CB_TLBSTATUS));
		return false;
	}
	put(&smmu, "cb sctlr", context + SMMU_CB_SCTLR, SMMU_SCTLR_ON | space->control);
	put(&smmu, "s2cr", SMMU_S2CR(match), space->context);
	put(&smmu, "smr", SMMU_SMR(match), SMMU_SMR_VALID | SMMU_STREAM_MASK << 16 | stream);

	/* the global ones are the hypervisor's to grant: see what it made of them */
	if (get(&smmu, "smr", SMMU_SMR(match)) != (SMMU_SMR_VALID | SMMU_STREAM_MASK << 16 | stream) ||
	    (get(&smmu, "s2cr", SMMU_S2CR(match)) & 0x300ff) != space->context ||
	    (get(&smmu, "cbar", smmu_page + SMMU_CBAR(space->context)) & 0x30000) != (SMMU_CBAR_STAGE_1 & 0x30000) ||
	    !(get(&smmu, "cb sctlr", context + SMMU_CB_SCTLR) & 1) ||
	    get(&smmu, "cb ttbr0, low", context + SMMU_CB_TTBR0) != (uint32_t)root ||
	    get(&smmu, "cb ttbr0, high", context + SMMU_CB_TTBR0 + 4) != (uint32_t)(root >> 32)) {
		printf("adreno: %u: the SMMU did not take what was written: stream %u is not going through context %u\n", step,
		    stream, space->context);
		return false;
	}
	get(&smmu, "cb tcr", context + SMMU_CB_TCR);
	get(&smmu, "cba2r", smmu_page + SMMU_CBA2R(space->context));
	get(&smmu, "cb tcr2", context + SMMU_CB_TCR2);
	get(&smmu, "cb fsr", context + SMMU_CB_FSR);
	get(&smmu, "sgfsr", SMMU_SGFSR);
	return true;
}

/* A stream goes nowhere again, and its context translates nothing. */
static void
space_off(struct gpu_space *space, uint32_t match)
{
	put(&smmu, "smr", SMMU_SMR(match), 0);
	put(&smmu, "s2cr", SMMU_S2CR(match), SMMU_S2CR_FAULT);
	put(&smmu, "cb sctlr", smmu_context(space) + SMMU_CB_SCTLR, 0);
}

/* ---- step 11: TrustZone -------------------------------------------------------------------------------- */

/*
 * The 3D core comes out of reset in "secure" mode, and on a phone only TrustZone lets it out: it
 * does when handed the vendor's signed zap shader to authenticate (a6xx_gpu.c: a6xx_hw_init;
 * qcom_scm.c: qcom_scm_pas_*; the GPU is image 13). Whether it will do that for this kernel
 * decides whether there can be a GPU at all. Questions that pass no memory show whether it
 * listens: the one Linux asks before anything else (is the call "is this call available"
 * available), whether the calls that authenticate an image are, and which images it says it
 * "supports". The last is asked of the GPU's and, for comparison, of images this phone is known
 * to start that way (dt: qcom,pas-id of the audio, modem and video firmware): no GPU driver asks
 * it, Linux's or the vendor's, so what the answer for the GPU means is not known beforehand.
 * A call is an SMC, which the hypervisor passes on; convention: qcom_scm-smc.c.
 */
#define PAS_GPU                 13

/* One call. What TrustZone returns: 0 or an error of its own, and a word of answer. */
static int32_t
scm(const char *what, uint64_t function, uint64_t arguments, uint64_t first, uint64_t second, uint64_t third,
    uint64_t *answer)
{
	int result;

	printf("adreno: %u: about to ask TrustZone %s: smc %#llx, arguments %#llx, %#llx, %#llx\n", step, what, function, first,
	    second, third);
	snprintf(last_write, sizeof(last_write), "step %u asked TrustZone %#llx(%#llx, %#llx)", step, function, first, second);
	hold(true);
	result = hakios_scm_call(function, arguments, first, second, third, answer);
	if (result == SCM_GAVE_UP) {
		printf("adreno: %u: TrustZone keeps saying the call was interrupted\n", step);
		return -1;
	}
	printf("adreno: %u: TrustZone returns %d, answer %#llx\n", step, result, *answer);
	return result;
}

static bool
step_trustzone(void)
{
	static const struct {
		const char *name;
		uint32_t id;
	} images[] = { { "audio", 1 }, { "modem", 4 }, { "video", 9 }, { "GPU zap shader", PAS_GPU } };
	uint64_t answer = 0, how = SCM_FAST | SCM_64 | SCM_SIP;
	uint32_t fast[4] = { 0 }, slow[4] = { 0 };

	announce("ask TrustZone what Linux asks it first: is the call \"is this call available\" available");
	if (scm("whether it can be asked", how | SCM_IS_CALL_AVAILABLE, SCM_ONE_VALUE, SCM_SIP | SCM_IS_CALL_AVAILABLE, 0,
	    0, &answer) != 0 || answer != 1) {
		how = SCM_FAST | SCM_SIP;       /* the same with 32-bit arguments, Linux's second try */
		if (scm("the same, the 32-bit way", how | SCM_IS_CALL_AVAILABLE, SCM_ONE_VALUE, SCM_SIP | SCM_IS_CALL_AVAILABLE,
		    0, 0, &answer) != 0 || answer != 1) {
			printf("adreno: %u: TrustZone does not answer the way it answers Linux\n", step);
			return false;
		}
	}

	announce("ask TrustZone whether it has the calls that authenticate a firmware image");
	scm("for the call that takes an image's signature", how | SCM_IS_CALL_AVAILABLE, SCM_ONE_VALUE,
	    SCM_SIP | SCM_PAS_INIT_IMAGE, 0, 0, &answer);
	scm("for the call that authenticates and starts an image", how | SCM_IS_CALL_AVAILABLE, SCM_ONE_VALUE,
	    SCM_SIP | SCM_PAS_AUTH_AND_RESET, 0, 0, &answer);

	announce("ask TrustZone which images it \"supports\": three this phone starts through it, and the GPU's; each asked "
	    "both ways, at once and (as Linux does) as a call that may be preempted");
	for (unsigned i = 0; i < 4; i++) {
		answer = 0;
		fast[i] = scm(images[i].name, how | SCM_PAS_IS_SUPPORTED, SCM_ONE_VALUE, images[i].id, 0, 0, &answer) == 0 && answer;
		answer = 0;
		slow[i] = scm(images[i].name, (how & ~SCM_FAST) | SCM_PAS_IS_SUPPORTED, SCM_ONE_VALUE, images[i].id, 0,
		    0, &answer) == 0 && answer;
	}
	printf("adreno: %u: \"supported\", asked at once / as Linux asks: audio %u/%u, modem %u/%u, video %u/%u, GPU %u/%u\n",
	    step, fast[0], slow[0], fast[1], slow[1], fast[2], slow[2], fast[3], slow[3]);
	printf("adreno: %u: %s\n", step, fast[3] || slow[3] ? "TrustZone lists the GPU's zap shader" :
	    fast[0] || slow[0] || fast[1] || slow[1] || fast[2] || slow[2] ?
	    "TrustZone lists others but not the GPU's: step 12 will show whether that matters" :
	    "TrustZone lists none, not even those the phone starts: this question tells nothing here");
	return true;
}

/* ---- step 12: the zap shader's signature ----------------------------------------------------------------- */

/*
 * A file of the small image that travels with the kernel -- userland/build.sh puts what is in
 * fw-gpu/ into its directory fw/ -- found in the memory of the RAM disk itself: at this point of
 * the start that image is the root if there is no system image, and not mounted at all if there
 * is one (it is /dev/md1 then; see userland/src/stage0.c).
 */
static bool image_asked_quietly;        /* image_file() says nothing: is the file there at all */

extern const uint8_t *hakios_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out);
static const uint8_t *
image_file(const char *directory, const char *name, uint64_t *size)
{
	int disk = -1;
	const uint8_t *data = hakios_image_file(directory, name, size, &disk);  /* (board/image.c) */

	if (data != NULL) {
		if (!image_asked_quietly) {
			printf("adreno: %u: %s/%s: %llu bytes in the image of /dev/md%d\n", step, directory, name, *size, disk);
		}
		return data;
	}
	if (!image_asked_quietly) {
		printf("adreno: %u: no %s/%s in the small image: put the phone's /vendor/firmware/%s into fw-gpu/ and run "
		    "userland/build.sh\n", step, directory, name, name);
	}
	return NULL;
}

/*
 * The first of the three calls with which Linux has a zap shader loaded (mdt_loader.c:
 * qcom_mdt_pas_init, qcom_scm.c: qcom_scm_pas_init_image): TrustZone is given the image's header --
 * the ELF header and the block of hashes and certificates, which is all of the file a660_zap.mdt
 * -- and checks the signature. Nothing of the GPU is involved, so it can be asked now. The other
 * two (where the image will be, and "authenticate and start") need the 3D core powered.
 *
 * The header goes in memory of ours, page-aligned and in one piece. Qualcomm's note at that
 * call says that for these calls the hypervisor itself arranges TrustZone's access to the memory
 * ("creates SHM bridges on behalf of Linux"), and that TrustZone protects the memory while it
 * works: so it is not touched again here, and never freed.
 */
/* The zap shader's header in a page of ours, as TrustZone wants it; where that page is in physical memory. */
static bool
zap_header(uint64_t *phys)
{
	const uint8_t *header;
	vm_offset_t page = 0;
	uint64_t size = 0;
	uint32_t segments, hashes = 0;
	bool whole;

	header = image_file(gpu_profile ? gpu_profile->firmware_directory : "fw",
	    adreno_gen7() ? "a730_zap.mdt" : "a660_zap.mdt", &size);
	if (header == NULL) {
		return false;
	}
	if (adreno_gen7()) {
		segments = mdt_segment_count(header, size, UINT16_MAX, PAGE_SIZE);
		whole = segments != 0 && mdt_header_whole(header, segments, size, &hashes);
	} else {
		/* The gen6 header carries hashes in the second program header. */
		segments = size >= MDT_ELF_HEADER + 2 * MDT_SEGMENT ? header[44] | header[45] << 8 : 0;
		if (size > PAGE_SIZE || segments < 2 || memcmp(header, "\177ELF\1", 5) != 0) {
			printf("adreno: %u: that is not such a header (%llu bytes, %u segments)\n", step, size, segments);
			return false;
		}
		memcpy(&hashes, header + MDT_ELF_HEADER + MDT_SEGMENT + 16, sizeof(hashes));
		whole = MDT_ELF_HEADER + MDT_SEGMENT * segments + (uint64_t)hashes == size;
	}
	if (!whole) {
		printf("adreno: %u: invalid zap header (%llu bytes, %u segments, %u bytes of hashes)\n",
		    step, size, segments, hashes);
		return false;
	}
	printf("adreno: %u: zap header has %u segments and %u bytes of hashes\n", step, segments, hashes);
	if (kmem_alloc(kernel_map, &page, PAGE_SIZE, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		printf("adreno: %u: no memory\n", step);
		return false;
	}
	memcpy((void *)page, header, size);
	to_memory(page, PAGE_SIZE);             /* TrustZone reads memory, not this processor's cache */
	*phys = kvtophys(page);
	return true;
}

static bool
step_zap_signature(void)
{
	uint64_t header = 0, answer = ~0ull;
	int32_t result;

	announce("find the zap shader's header in the small image that came with the kernel");
	if (!zap_header(&header)) {
		return false;
	}
	announce("hand the header to TrustZone to check its signature (image 13); a call that may be preempted, as Linux's is");
	result = scm("to take the zap shader's signature", SCM_64 | SCM_SIP | SCM_PAS_INIT_IMAGE, SCM_VALUE_AND_BUFFER, PAS_GPU,
	    header, 0, &answer);
	if (result == 0 && answer == 0) {
		printf("adreno: %u: TRUSTZONE ACCEPTS THE ZAP SHADER'S SIGNATURE FROM THIS KERNEL\n", step);
		return true;
	}
	printf("adreno: %u: TrustZone does not take it: the call returns %d, its answer is %#llx\n", step, result, answer);
	return false;
}

/* ---- step 13: memory for the GMU ------------------------------------------------------------------------ */

/*
 * The GMU is a Cortex-M3 with 16K of code memory and 16K of data memory of its own (written
 * through registers, step 10); the rest of its firmware and everything it shares with us it
 * reaches through the SMMU, at addresses the firmware file names: a file of blocks, each "this
 * goes at address A" or, with no data, "I need N bytes at address A" (vendor's
 * adreno_a6xx_gmu.c: a6xx_gmu_parse_fw, a6xx_gmu_load_fw). Besides those, where the vendor's
 * driver puts them: 16K for the firmware's log and a page for the table and queues of the
 * message protocol ("HFI").
 */
#define GMU_ITCM_ADDRESS        0x00000000u
#define GMU_DTCM_ADDRESS        0x10004000u     /* a6xx_gmu_fw_load: the 650 family's */
#define GMU_TCM_SIZE            0x4000u
#define GMU_LOG_ADDRESS         0x60002000u     /* after the two pages the firmware asks for at 0x60000000 */
#define GMU_LOG_SIZE            0x4000u
#define GMU_HFI_ADDRESS         0x60006000u
#define GMU_STREAM              5
#define GMU_MATCH               1               /* entry of the stream table; 0 is kept for the 3D core */

struct gmu_firmware_block {
	uint32_t address, size, type, value;
};
#define GMU_FIRMWARE_NEEDS      1               /* types of blocks without data: memory wanted, value = bytes */
#define GMU_FIRMWARE_NEEDS_KEPT 7

static struct gpu_space gmu_space = { .name = "the GMU", .context = 1 };
static struct gpu_block gmu_blocks[12], gmu_log, gmu_hfi;
static unsigned gmu_block_count;
static const uint8_t *gmu_firmware;
static uint64_t gmu_firmware_size;
static bool gmu_space_is_on, gmu_runs, gmu_talks, core_is_on, rsc_awake, cx_off;
static void gmu_post_mortem(void);

static bool
in_tcm(uint32_t address)
{
	return address - GMU_ITCM_ADDRESS < GMU_TCM_SIZE || address - GMU_DTCM_ADDRESS < GMU_TCM_SIZE;
}

static bool
step_gmu_space(void)
{
	if (!cx_ready()) {
		return false;
	}
	announce("find the GMU's firmware in the small image and map the memory it requests");
	gmu_firmware = image_file(gpu_profile ? gpu_profile->firmware_directory : "fw",
	    adreno_gen7() ? "gmu_gen70000.bin" : "a660_gmu.bin", &gmu_firmware_size);
	if (gmu_firmware == NULL) {
		return false;
	}
	for (uint64_t at = 0; at + sizeof(struct gmu_firmware_block) <= gmu_firmware_size;) {
		struct gmu_firmware_block block;

		memcpy(&block, gmu_firmware + at, sizeof(block));
		at += sizeof(block) + block.size;
		if (at > gmu_firmware_size) {
			printf("adreno: %u: the file ends inside a block\n", step);
			return false;
		}
		if (block.size != 0 || (block.type != GMU_FIRMWARE_NEEDS && block.type != GMU_FIRMWARE_NEEDS_KEPT) ||
		    in_tcm(block.address)) {
			continue;
		}
		if (gmu_block_count == sizeof(gmu_blocks) / sizeof(gmu_blocks[0]) || (block.address & 4095) ||
		    block.value > 0x100000 || !block_new(&gmu_space, &gmu_blocks[gmu_block_count++], block.address, block.value,
		    PTE_GMU)) {
			printf("adreno: %u: cannot make %#x bytes at %#x for the firmware\n", step, block.value, block.address);
			return false;
		}
	}
	if (!block_new(&gmu_space, &gmu_log, GMU_LOG_ADDRESS, GMU_LOG_SIZE, PTE_GMU) ||
	    !block_new(&gmu_space, &gmu_hfi, GMU_HFI_ADDRESS, PAGE_SIZE, PTE_GMU)) {
		return false;
	}

	announce("give the SMMU's context 1 these tables and send the GMU's requests (stream 5) through it: the first "
	    "writes to the SMMU, the global ones (cbar, cba2r, s2cr, smr) through the hypervisor");
	if (!smmu_layout()) {
		return false;
	}
	gmu_space_is_on = true;         /* whatever of it has been written by the time something fails is taken back */
	return space_on(&gmu_space, GMU_MATCH, GMU_STREAM);
}

/* ---- step 14: the GMU's firmware ----------------------------------------------------------------------- */

#define GMU_ITCM                GMU_WORD(0x0c00)

static bool
step_gmu_firmware(void)
{
	uint32_t wrong = 0;

	if (!cx_ready() || gmu_firmware == NULL) {
		return false;
	}
	announce("load the GMU's firmware: its first 16K of code and of data through the GMU's registers (its block "
	    "+ 0x3000 and + 0x7000), the rest into the memory just made");
	put(&gmu, "cm3_sysreset", GMU_CM3_SYSRESET, 1);
	for (int pass = 0; pass < 2; pass++) {
		for (uint64_t at = 0; at + sizeof(struct gmu_firmware_block) <= gmu_firmware_size;) {
			struct gmu_firmware_block block;
			const uint8_t *data = gmu_firmware + at + sizeof(block);

			memcpy(&block, gmu_firmware + at, sizeof(block));
			at += sizeof(block) + block.size;
			if (block.size == 0) {
				continue;
			}
			/* the end is worked out in 64 bits: a block whose address and size wrap past 4 GB is not "inside the TCM" and is not written */
			if (in_tcm(block.address) && (uint64_t)block.address + block.size <= 0x100000000ull &&
			    in_tcm(block.address + block.size - 1)) {
				uint32_t registers = block.address < GMU_DTCM_ADDRESS ? GMU_ITCM + block.address - GMU_ITCM_ADDRESS :
				    GMU_DTCM + block.address - GMU_DTCM_ADDRESS;

				for (uint32_t offset = 0; offset + 4 <= block.size; offset += 4) {
					uint32_t word;

					memcpy(&word, data + offset, sizeof(word));
					if (pass == 0) {
						wr(gmu.base + registers + offset, word);
					} else if (rd(gmu.base + registers + offset) != word) {
						wrong++;
					}
				}
				if (pass == 1 && !quiet) {
					printf("adreno: %u: %#x bytes at the GMU's %#x, through its registers\n", step, block.size,
					    block.address);
				}
				continue;
			}
			for (unsigned i = 0; pass == 0 && i <= gmu_block_count; i++) {
				if (i == gmu_block_count) {
					printf("adreno: %u: the firmware has %#x bytes for %#x, where it asked for no memory\n", step,
					    block.size, block.address);
					return false;
				}
				/* (64-bit sum: with 32 bits a block that wraps would pass and the copy would run past the block's memory) */
				if (block.address >= gmu_blocks[i].address &&
				    (uint64_t)block.address + block.size <= gmu_blocks[i].address + gmu_blocks[i].size) {
					memcpy((void *)(gmu_blocks[i].memory + (block.address - gmu_blocks[i].address)), data, block.size);
					to_memory(gmu_blocks[i].memory, gmu_blocks[i].size);
					if (!quiet) {
						printf("adreno: %u: %#x bytes at the GMU's %#x, in memory\n", step, block.size, block.address);
					}
					break;
				}
			}
		}
	}
	snprintf(last_write, sizeof(last_write), "step %u wrote the GMU's firmware into its code and data memory", step);
	if (wrong) {
		printf("adreno: %u: %u words of the GMU's own memory do not read back as written\n", step, wrong);
		return false;
	}
	if (!quiet) {
		printf("adreno: %u: THE GMU'S FIRMWARE IS LOADED; its versions, read back from the GMU: core %#x, power %#x, HFI %#x\n",
		    step, rd(gmu.base + GMU_DTCM_VERSIONS), rd(gmu.base + GMU_DTCM_VERSIONS + 8), rd(gmu.base + GMU_DTCM_VERSIONS + 16));
	}
	return true;
}

/* ---- step 15: start the GMU ---------------------------------------------------------------------------- */

#define GMU_ICACHE_CONFIG       GMU_WORD(0x4c00)
#define GMU_DCACHE_CONFIG       GMU_WORD(0x4c01)
#define GMU_SYS_BUS_CONFIG      GMU_WORD(0x4c0f)
#define GMU_PWR_COL_INTER_FRAME_CTRL GMU_WORD(0x50c0)
#define GMU_RPMH_CTRL           GMU_WORD(0x50e8)
#define GMU_RPMH_CTRL_ALL       0xf11           /* the RPMh interface, and every vote the firmware may cast */
#define GMU_CX_FAL_INTF         GMU_WORD(0x50f0)
#define GMU_CX_FALNEXT_INTF     GMU_WORD(0x50f1)
#define GMU_PWR_COL_CP_MSG      GMU_WORD(0x5100)        /* at start: where the log is, and its pages - 1 */
#define GMU_PWR_COL_CP_RESP     GMU_WORD(0x5101)        /* ... and how far it was written before */
#define GMU_HFI_SFR_ADDR        GMU_WORD(0x5182)        /* at start: which GPU this is */
#define GMU_HFI_QTBL_INFO       GMU_WORD(0x5184)
#define GMU_HFI_QTBL_ADDR       GMU_WORD(0x5185)
#define GMU_HFI_CTRL_INIT       GMU_WORD(0x5186)
#define GMU_GENERAL_8           GMU_WORD(0x51cd)        /* gen7 log address and page count minus one */
#define GMU_GENERAL_9           GMU_WORD(0x51ce)        /* gen7 log write position */
#define GMU_GENERAL_10          GMU_WORD(0x51cf)        /* gen7 chip ID */
#define GMU_GMU2HOST_INTR_CLR   GMU_WORD(0x5191)
#define GMU_GMU2HOST_INTR_INFO  GMU_WORD(0x5192)        /* bit 0: a message for us; bit 31: the 3D core is ours */
#define GMU_HOST2GMU_INTR_SET   GMU_WORD(0x5194)        /* bit 0: a message for the GMU; bit 30, 31: see step 17 */
#define GMU_RSCC_CONTROL_REQ    GMU_WORD(0x9307)
#define GMU_AO_AHB_FENCE_CTRL   GMU_WORD(0x9310)
#define GMU_AHB_FENCE_RANGE_0   GMU_WORD(0x9311)
#define GMU_CHIP                (gpu_profile ? adreno642_gmu_chip_id(gpu_profile->chip_id) : 0x06035000)
#define GMU_STARTED_MASK        0x1ff           /* of fw_init_result, for firmware newer than core 0x20010004 */
#define GMU_STARTED             0x100
#define GMU_FAILED              0xe00

/* The table at the head of the HFI page and the three queues after it, as the vendor's driver lays them out. */
struct hfi_queue {
	uint32_t status, start, type, words, message_words, unused[5], read, write;
};
struct hfi_table {
	uint32_t version, words, first_queue, queue_words, queues, active_queues;
	struct hfi_queue queue[17];
};
#define HFI_QUEUES              3               /* 0: ours to the GMU; 1: its answers; 2: its debugging messages */
#define HFI_QUEUE_WORDS         1024
#define HFI_QUEUE_AT(n)         (((uint32_t)sizeof(struct hfi_table) + 15) / 16 * 16 + 4096 * (n))

static volatile struct hfi_table *hfi;  /* the uncached view */
static void gmu_rpmh_program(void);

/*
 * Everything the vendor's driver writes before it lets the processor go (a6xx_gmu_register_config,
 * a6xx_gmu_power_config), in its order; then out of reset (a6xx_gmu_device_start).
 */
extern bool hakios_aop_message(const char *text) __attribute__((weak));       /* board/adsp.c */
static void gpu_acd_tell(void);

static bool
step_gmu_start(void)
{
	static const uint8_t priority[HFI_QUEUES] = { 10, 10, 40 };
	uint32_t result = 0;

	if (!cx_ready() || !gmu_space_is_on) {
		return false;
	}
	gpu_acd_tell();
	if (hfi == NULL) {
		hfi = (volatile struct hfi_table *)block_uncached(&gmu_hfi);
	}
	if (hfi == NULL) {
		printf("adreno: %u: the page for the messages is not in one piece\n", step);
		return false;
	}
	hfi->words = sizeof(struct hfi_table) / 4;
	hfi->first_queue = 6;
	hfi->queue_words = sizeof(struct hfi_queue) / 4;
	hfi->queues = hfi->active_queues = HFI_QUEUES;
	for (unsigned i = 0; i < HFI_QUEUES; i++) {
		hfi->queue[i].start = GMU_HFI_ADDRESS + HFI_QUEUE_AT(i);
		hfi->queue[i].type = i | (uint32_t)priority[i] << 8;
		hfi->queue[i].words = HFI_QUEUE_WORDS;
		hfi->queue[i].status = 1;
	}

	announce("tell the GMU where things are, by its registers: the message table, the log, which GPU this is; its "
	    "caches and its use of RPMh; then let its processor out of reset");
	if (get(&gmu, "cm3_sysreset", GMU_CM3_SYSRESET) != 1) {
		printf("adreno: %u: the GMU's processor is not held in reset: not configuring it while it runs\n", step);
		return false;
	}
	/*
	 * Our own leaving (gpu_block_stop) hands the GMU's RPMh channel to the always-on sequencer, and
	 * until it is taken back nothing the GMU asks of RPMh gets there: the vendor's
	 * a6xx_rscc_wakeup_sequence, before the firmware starts.
	 */
	rscc_show();
	if (rd(rscc.base + RSCC_RSC_STATUS0_DRV0) & RSCC_ASLEEP) {
		put(&gmu, "rscc_control_req", GMU_RSCC_CONTROL_REQ, 2);
		if (!wait_for(&gmu, GMU_RSCC_CONTROL_ACK, 2, 2, 100) || !wait_for(&rscc, RSCC_SEQ_BUSY_DRV0, ~0u, 0, 100)) {
			printf("adreno: %u: the GMU's RPMh channel does not wake\n", step);
			if (slumber_resuming) {
				return false;
			}
		}
		get(&gmu, "rscc_control_ack", GMU_RSCC_CONTROL_ACK);
		put(&gmu, "rscc_control_req", GMU_RSCC_CONTROL_REQ, 0);
		get(&rscc, "rsc_status0_drv0", RSCC_RSC_STATUS0_DRV0);
		get(&rscc, "seq_busy_drv0", RSCC_SEQ_BUSY_DRV0);
	}
	rsc_awake = true;
	if (adreno_gen7()) {
		gmu_rpmh_program();
	}
	put(&gmu, "cx_falnext_intf", GMU_CX_FALNEXT_INTF, 1);
	put(&gmu, "cx_fal_intf", GMU_CX_FAL_INTF, 1);
	if (adreno_gen7()) {
		put(&cx_misc, "tcm_ret_cntl", CX_MISC_TCM_RET_CNTL, 1);
	} else {
		put(&gmu, "general_7", GMU_GENERAL_7, 1);
	}
	put(&gmu, "cm3_fw_init_result", GMU_CM3_FW_INIT_RESULT, 0);
	put(&gmu, "cm3_boot_config", GMU_CM3_BOOT_CONFIG, 2);
	put(&gmu, "hfi_qtbl_addr", GMU_HFI_QTBL_ADDR, GMU_HFI_ADDRESS);
	put(&gmu, "hfi_qtbl_info", GMU_HFI_QTBL_INFO, 1);
	put(&gmu, "ahb_fence_range_0", GMU_AHB_FENCE_RANGE_0, 1u << 31 | (adreno_gen7() ? 0x32u : 0x28u) << 18 | 0x8a0);
	put(&gmu, "cm3_cfg", GMU_CM3_CFG, 0x4052);
	put(&gbif, "halt", GBIF_HALT, 0);
	uint32_t log_config = GMU_LOG_ADDRESS | (GMU_LOG_SIZE / 4096 - 1);
	if (adreno_gen7()) {
		uint32_t chip = gpu_profile->chip_id;
		uint32_t gmu_chip = (chip & 0xffff0000) | ((chip & 0xff) << 8) | (chip >> 8 & 0xff);

		put(&gmu, "general_9", GMU_GENERAL_9, 0);
		put(&gmu, "general_10", GMU_GENERAL_10, gmu_chip);
		put(&gmu, "general_8", GMU_GENERAL_8, log_config);
		for (unsigned i = 0; i < 4; i++) {
			put(&gbif, "qsb_side", GBIF_QSB_SIDE0 + 4 * i, 0x00071620);
		}
	} else {
		put(&gmu, "pwr_col_cp_resp", GMU_PWR_COL_CP_RESP, 0);
		put(&gmu, "hfi_sfr_addr", GMU_HFI_SFR_ADDR, GMU_CHIP);
		put(&gmu, "pwr_col_cp_msg", GMU_PWR_COL_CP_MSG, log_config);
	}
	put(&gmu, "sys_bus_config", GMU_SYS_BUS_CONFIG, 1);
	put(&gmu, "icache_config", GMU_ICACHE_CONFIG, 1);
	put(&gmu, "dcache_config", GMU_DCACHE_CONFIG, 1);
	if (!adreno_gen7()) {
		put(&gmu, "pwr_col_inter_frame_ctrl", GMU_PWR_COL_INTER_FRAME_CTRL, 0x9c40400);
		set(&gmu, "rpmh_ctrl", GMU_RPMH_CTRL, GMU_RPMH_CTRL_ALL);
	}
	put(&gmu, "gmu2host_intr_clr", GMU_GMU2HOST_INTR_CLR, 0xffffffff);

	gmu_runs = true;
	put(&gmu, "cm3_sysreset", GMU_CM3_SYSRESET, 0);
	for (int i = 0; i < 5000 && (result & GMU_STARTED_MASK) != GMU_STARTED && !(result & GMU_FAILED); i++) {
		sleep_us(100);
		result = rd(gmu.base + GMU_CM3_FW_INIT_RESULT);
	}
	get(&gmu, "cm3_fw_init_result", GMU_CM3_FW_INIT_RESULT);
	get(&gmu, "gmu2host_intr_info", GMU_GMU2HOST_INTR_INFO);
	get(&gmu, "ao_host_interrupt_status", GMU_AO_HOST_INTERRUPT_STATUS);
	get(&gmu, "hfi_ctrl_status", GMU_HFI_CTRL_STATUS);
	if (space_faulted(&gmu_space) || (result & GMU_STARTED_MASK) != GMU_STARTED) {
		printf("adreno: %u: the GMU's firmware does not come up\n", step);
		gmu_post_mortem();
		return false;
	}
	if (!quiet) {
		printf("adreno: %u: THE GMU'S FIRMWARE RUNS\n", step);
	}
	return true;
}

/* ---- step 16: the GMU's way to RPMh, and its message queues ------------------------------------------------ */

/*
 * The GMU raises and drops the 3D core's supply by itself, through command slots of its own
 * (step 7) and a sequencer in the always-on part of the SoC, "PDC". On this SoC the always-on
 * processor programs the PDC; left to us are its two enabling registers and the GMU side's
 * little program (vendor's a6xx_load_pdc_ucode with pdc_in_aop, a6xx_load_rsc_ucode).
 * Gen6 programs it before starting HFI. Gen7 programs it before releasing the GMU from reset.
 */
static struct block pdc = { "pdc", 0, 0x10000 };        /* soc: adreno { } pdc (dt: qcom,gmu "kgsl_gmu_pdc_cfg") */
#define PDC_GPU_ENABLE          (4 * 0x1140)
#define PDC_GPU_SEQ_START_ADDR  (4 * 0x1148)
#define RSCC_PDC_SEQ_START_ADDR (4 * 0x008)
#define RSCC_PDC_MATCH_VALUE_LO (4 * 0x009)
#define RSCC_PDC_MATCH_VALUE_HI (4 * 0x00a)
#define RSCC_HIDDEN_TCS_CMD0_ADDR (4 * 0x00d)
#define RSCC_HIDDEN_TCS_CMD0_DATA (4 * 0x00e)
#define RSCC_OVERRIDE_START_ADDR (4 * 0x100)

static void
gmu_rpmh_program(void)
{
	static const uint32_t program[5] = { 0xeaaae5a0, 0xe1a1ebab, 0xa2e0a581, 0xecac82e2, 0x0020edad };
	const uint32_t tcs_cmd2_data = adreno_gen7() ? 0x80000000 : 0x80000021;

	announce("enable the GPU's part of the always-on sequencer (pdc: a part of the SoC not "
	    "touched before)");
	get(&pdc, "gpu_enable", PDC_GPU_ENABLE);
	get(&pdc, "gpu_seq_start_addr", PDC_GPU_SEQ_START_ADDR);
	put(&pdc, "gpu_seq_start_addr", PDC_GPU_SEQ_START_ADDR, 0);
	put(&pdc, "gpu_enable", PDC_GPU_ENABLE, 0x80000001);
	get(&pdc, "gpu_enable", PDC_GPU_ENABLE);

	announce("give the GMU's RPMh channel its sleep and wake program (rscc), unless it has it");
	if (get(&rscc, "seq_mem_0_drv0", RSCC_SEQ_MEM_0_DRV0) == program[0] &&
	    get(&rscc, "hidden_tcs_cmd2_data", RSCC_HIDDEN_TCS_CMD0_DATA + 4 * 4) == tcs_cmd2_data) {
		return;
	}
	put(&rscc, "rsc_status0_drv0", RSCC_RSC_STATUS0_DRV0, 1u << 24);
	put(&rscc, "pdc_slave_id_drv0", RSCC_PDC_SLAVE_ID_DRV0, 1);
	put(&rscc, "hidden_tcs_cmd0_data", RSCC_HIDDEN_TCS_CMD0_DATA, 0);
	put(&rscc, "hidden_tcs_cmd0_addr", RSCC_HIDDEN_TCS_CMD0_ADDR, 0);
	put(&rscc, "hidden_tcs_cmd1_data", RSCC_HIDDEN_TCS_CMD0_DATA + 4 * 2, 0);
	put(&rscc, "hidden_tcs_cmd1_addr", RSCC_HIDDEN_TCS_CMD0_ADDR + 4 * 2, 0);
	put(&rscc, "hidden_tcs_cmd2_data", RSCC_HIDDEN_TCS_CMD0_DATA + 4 * 4, tcs_cmd2_data);
	put(&rscc, "hidden_tcs_cmd2_addr", RSCC_HIDDEN_TCS_CMD0_ADDR + 4 * 4, 0);
	put(&rscc, "override_start_addr", RSCC_OVERRIDE_START_ADDR, 0);
	put(&rscc, "pdc_seq_start_addr", RSCC_PDC_SEQ_START_ADDR, 0x4520);
	put(&rscc, "pdc_match_value_lo", RSCC_PDC_MATCH_VALUE_LO, 0x4510);
	put(&rscc, "pdc_match_value_hi", RSCC_PDC_MATCH_VALUE_HI, 0x4514);
	for (unsigned i = 0; i < 5; i++) {
		put(&rscc, "seq_mem_drv0", RSCC_SEQ_MEM_0_DRV0 + 4 * i, program[i]);
	}
	get(&rscc, "seq_mem_0_drv0", RSCC_SEQ_MEM_0_DRV0);
}

static bool
step_gmu_queues(void)
{
	if (!cx_ready() || !gmu_runs) {
		return false;
	}
	if (!adreno_gen7()) {
		gmu_rpmh_program();
	}
	announce("ask the GMU to start its message queues");
	put(&gmu, "hfi_ctrl_init", GMU_HFI_CTRL_INIT, 1);
	if (!wait_for(&gmu, GMU_HFI_CTRL_STATUS, 1, 1, 500)) {
		get(&gmu, "hfi_ctrl_status", GMU_HFI_CTRL_STATUS);
		get(&gmu, "cm3_fw_init_result", GMU_CM3_FW_INIT_RESULT);
		space_faulted(&gmu_space);
		printf("adreno: %u: the GMU does not start its message queues\n", step);
		return false;
	}
	get(&gmu, "hfi_ctrl_status", GMU_HFI_CTRL_STATUS);
	get(&gmu, "hfi_version_info", GMU_HFI_VERSION_INFO);
	gmu_talks = true;
	if (!quiet) {
		printf("adreno: %u: THE GMU'S MESSAGE QUEUES ARE UP\n", step);
	}
	return !space_faulted(&gmu_space);
}

/* ---- step 17: talk to the GMU; the 3D core powered ---------------------------------------------------------- */

/*
 * A message is words: the first says which (bits 7:0), how many words (15:8), a request or an
 * answer (19:16), and a number (31:20) that the answer repeats in its second word; the third word
 * of an answer is the GMU's verdict, 0 for done. Vendor's adreno_a6xx_hfi.c, Linux a6xx_hfi.c.
 */
#define HFI_BW_TABLE            3
#define HFI_PERF_TABLE          4
#define HFI_ACD_TABLE           7               /* struct hfi_acd_table: KGSL H2F_MSG_ACD_TBL */
#define HFI_START               10
#define HFI_FEATURE_CTRL        11              /* {feature, on, data}: KGSL adreno_hfi.h H2F_MSG_FEATURE_CTRL */
#define HFI_CORE_FW_START       14
#define HFI_GX_BW_PERF_VOTE     30
#define HFI_PREPARE_SLUMBER     33
#define HFI_ERROR               100
#define HFI_ANSWER              1               /* in bits 19:16 */
#define HFI_NO_INDEX            0xff

struct hfi_perf_table {
	uint32_t header, gpu_levels, gmu_levels;
	struct {
		uint32_t vote, acd, khz;
	} gpu[16];
	struct {
		uint32_t vote, khz;
	} gmu[4];
};
struct hfi_bw_table {
	uint32_t header, levels, cnoc_commands, ddr_commands, cnoc_wait, ddr_wait;
	uint32_t cnoc_address[6], cnoc_data[2][6], ddr_address[8], ddr_data[16][8];
};

struct hfi_acd_table {
	uint32_t header, version, by_level /* a bit for each speed in the table of speeds that has one */, stride, count, data[32];
};

static uint32_t hfi_number;
static bool post_mortem_done;

/* Everything waiting in a queue of the GMU's; true if the answer to the message numbered `number` was among it. */
static bool
hfi_receive(unsigned which, uint32_t number, uint32_t *verdict)
{
	volatile struct hfi_queue *queue = &hfi->queue[which];
	volatile uint32_t *data = (volatile uint32_t *)((vm_offset_t)hfi + HFI_QUEUE_AT(which));
	bool answered = false;

	/*
	 * (at most as many messages as the queue holds: the write index is the GMU's, in memory it writes, and one that is not
	 * where a message ends -- of firmware that does not round to four words, or of a GMU that has gone wrong -- would
	 * never be reached)
	 */
	for (unsigned taken = 0; queue->read != queue->write; taken++) {
		uint32_t message[8] = { 0 }, at = queue->read % HFI_QUEUE_WORDS, words = data[at] >> 8 & 0xff;

		if (taken >= HFI_QUEUE_WORDS / 4) {
			printf("adreno: %u: the GMU's queue %u does not end where it says (read %u, written %u): no more read of it\n",
			    step, which, queue->read, queue->write);
			break;
		}

		for (uint32_t i = 0; i < words; i++) {
			if (i < 8) {
				message[i] = data[at];
			}
			at = (at + 1) % HFI_QUEUE_WORDS;
		}
		queue->read = (at + 3) / 4 * 4 % HFI_QUEUE_WORDS;
		if ((message[0] >> 16 & 0xf) == HFI_ANSWER && message[1] >> 20 == number) {
			/* (fewer than three words hold no verdict: the 0 in its place would be ours, not the GMU's yes) */
			*verdict = words >= 3 ? message[2] : ~0u;
			answered = true;
		} else {
			if ((message[0] & 0xff) == HFI_ERROR) {         /* vendor's adreno_a6xx_receive_err_req */
				/* (the GMU's bytes, not text of ours: what is not printable goes into the log as '?') */
				const uint8_t *bytes = (const uint8_t *)&message[2];
				char text[21];
				unsigned n;

				for (n = 0; n < sizeof(text) - 1 && bytes[n] != 0; n++) {
					text[n] = bytes[n] >= 0x20 && bytes[n] <= 0x7e ? (char)bytes[n] : '?';
				}
				text[n] = 0;
				printf("adreno: %u: THE GMU REPORTS AN ERROR: %u, %u, \"%s\"\n", step, message[1] >> 16,
				    message[1] & 0xffff, text);
			} else {
				printf("adreno: %u: the GMU says (queue %u, %u words): %#x %#x %#x %#x %#x %#x\n", step, which, words,
				    message[0], message[1], message[2], message[3], message[4], message[5]);
			}
		}
		if (words == 0) {
			break;
		}
	}
	return answered;
}

/* A word of the GMU's own data, by the GMU's address for it; only what lies in memory of ours. */
static uint32_t
gmu_data(uint32_t address)
{
	for (unsigned i = 0; i < gmu_block_count; i++) {
		if (address - (uint32_t)gmu_blocks[i].address < gmu_blocks[i].size - 3) {
			vm_offset_t at = gmu_blocks[i].memory + (address - (uint32_t)gmu_blocks[i].address);

			to_memory(at, 4);               /* what the GMU wrote, not what our cache remembers */
			return *(volatile uint32_t *)at;
		}
	}
	return 0xdeadbeef;
}

/*
 * What can be seen of a GMU that has stopped answering: the tail of its log (16 bytes an event:
 * which, the crystal's counter, two values; the firmware's function at 0x1a98; where it writes
 * next is in pwr_col_cp_resp), its record of what it was asked for and what it has (firmware
 * 1.8's data at 0x108454: +0x28 is what is in flight, +0x40.. what is in force), its RPMh
 * channel, and the 3D core's switch and PLLs, which only the GMU's firmware writes.
 */
#define GMU_STATE_ADDRESS       0x108454

static void
gmu_post_mortem(void)
{
	uint32_t next = rd(gmu.base + (adreno_gen7() ? GMU_GENERAL_9 : GMU_PWR_COL_CP_RESP)) & 0xffff;
	uint32_t entries = GMU_LOG_SIZE / 16;
	const volatile uint32_t *log = (const volatile uint32_t *)gmu_log.memory;

	to_memory(gmu_log.memory, GMU_LOG_SIZE);
	printf("adreno: %u: the GMU's log (event, time, two values), %u events in, the last 40:\n", step, next);
	for (uint32_t i = next > 40 ? next - 40 : 0; i < next && i + 4 <= entries; i += 4) {
		printf("adreno: %u:   %x %x %x %x | %x %x %x %x | %x %x %x %x | %x %x %x %x\n", step,
		    log[4 * i], log[4 * i + 1], log[4 * i + 2], log[4 * i + 3],
		    log[4 * i + 4], log[4 * i + 5], log[4 * i + 6], log[4 * i + 7],
		    log[4 * i + 8], log[4 * i + 9], log[4 * i + 10], log[4 * i + 11],
		    log[4 * i + 12], log[4 * i + 13], log[4 * i + 14], log[4 * i + 15]);
	}
	for (uint32_t i = 0; i < 24; i += 8) {
		printf("adreno: %u: the GMU's state +%#x: %x %x %x %x %x %x %x %x\n", step, 4 * i,
		    gmu_data(GMU_STATE_ADDRESS + 4 * i), gmu_data(GMU_STATE_ADDRESS + 4 * i + 4),
		    gmu_data(GMU_STATE_ADDRESS + 4 * i + 8), gmu_data(GMU_STATE_ADDRESS + 4 * i + 12),
		    gmu_data(GMU_STATE_ADDRESS + 4 * i + 16), gmu_data(GMU_STATE_ADDRESS + 4 * i + 20),
		    gmu_data(GMU_STATE_ADDRESS + 4 * i + 24), gmu_data(GMU_STATE_ADDRESS + 4 * i + 28));
	}
	rscc_show();
	get(&gpucc, "gx_gdscr", GPUCC_GX_GDSCR);
	get(&gpucc, "gx_sw_reset", GPUCC_GX_SW_RESET);
	get(&gpucc, "gx_domain_misc", GPUCC_GX_DOMAIN_MISC);
	get(&gpucc, "pll0 mode", GPUCC_PLL0_MODE);
	get(&gpucc, "pll0 multiplier", GPUCC_PLL0_MODE + 4);
	get(&gpucc, "pll1 mode", GPUCC_PLL1_MODE);
	get(&gpucc, "pll1 multiplier", GPUCC_PLL1_MODE + 4);
	get(&gmu, "rpmh_power_state", GMU_RPMH_POWER_STATE);
	get(&gmu, "sptprac_pwr_clk_status", GMU_SPTPRAC_PWR_CLK_STATUS);
	get(&gmu, "ao_host_interrupt_status", GMU_AO_HOST_INTERRUPT_STATUS);
	get(&gmu, "ahb_fence_status", GMU_AHB_FENCE_STATUS);
}

static bool hfi_quiet;                  /* a speed asked for while the GPU is kept (gpu-dcvs): said only when refused */

/* Send a message whose first word is yet to be made and wait for the GMU's verdict on it. */
static bool
hfi_send(const char *what, uint32_t id, uint32_t *message, uint32_t words)
{
	volatile struct hfi_queue *queue = &hfi->queue[0];
	volatile uint32_t *data = (volatile uint32_t *)((vm_offset_t)hfi + HFI_QUEUE_AT(0));
	uint32_t at = queue->write % HFI_QUEUE_WORDS, number = ++hfi_number & 0xfff, verdict = 0, waiting = 0;
	bool answered = false;

	message[0] = id | words << 8 | number << 20;
	if (!hfi_quiet) {
		printf("adreno: %u: about to send the GMU %s: message %u, %u words, number %u\n", step, what, id, words, number);
	}
	snprintf(last_write, sizeof(last_write), "step %u sent the GMU message %u (%s)", step, id, what);
	hold(true);
	for (uint32_t i = 0; i < (words + 3) / 4 * 4; i++) {
		data[at] = i < words ? message[i] : 0xfafafafa;
		at = (at + 1) % HFI_QUEUE_WORDS;
	}
	queue->write = at;
	hakios_barrier();
	wr(gmu.base + GMU_HOST2GMU_INTR_SET, 1);
	for (int i = 0; i < 10000 && !answered; i++) {
		sleep_us(100);
		waiting = rd(gmu.base + GMU_GMU2HOST_INTR_INFO);
		if (waiting & 1) {
			wr(gmu.base + GMU_GMU2HOST_INTR_CLR, 1);
			answered = hfi_receive(1, number, &verdict);
		}
		if (rd(gmu.base + GMU_CM3_FW_INIT_RESULT) & GMU_FAILED) {
			break;
		}
	}
	hfi_receive(2, ~0u, &waiting);
	if (!answered || verdict != 0) {
		printf("adreno: %u: the GMU %s (%#x) to %s; fw_init_result %#x, gmu2host_intr_info %#x\n", step,
		    answered ? "says no" : "does not answer", verdict, what, rd(gmu.base + GMU_CM3_FW_INIT_RESULT),
		    rd(gmu.base + GMU_GMU2HOST_INTR_INFO));
		space_faulted(&gmu_space);
		if (!post_mortem_done) {
			post_mortem_done = true;
			gmu_post_mortem();
		}
		return false;
	}
	if (!hfi_quiet) {
		printf("adreno: %u: the GMU accepts %s\n", step, what);
	}
	return true;
}

/*
 * A vote for a level of a supply: the level, its place in RPMh's list for the rail, and the place
 * of the level the memories' rail must have with it (vendor's setup_volt_dependency_tbl).
 */
static bool
rail_vote(uint32_t level, const uint16_t *rail, unsigned rail_levels, const uint16_t *mx, unsigned mx_levels, uint32_t *vote)
{
	unsigned at, with = 0;

	for (at = 0; at < rail_levels && rail[at] < level; at++) {
	}
	if (at == rail_levels || mx_levels == 0) {
		return false;
	}
	while (with + 1 < mx_levels && mx[with] < rail[at]) {
		with++;
	}
	*vote = (uint32_t)rail[at] << 16 | with << 8 | at;
	return true;
}

/* dt: kgsl_3d0_reg_memory: the 3D core's registers; a6xx.xml counts in words */
static struct block gpu = { "gpu", 0, 0x40000 };                        /* soc: adreno { } gpu */
#define GPU_WORD(n)             (4u * (n))
#define RBBM_INT_0_STATUS       GPU_WORD(0x0201)
#define RBBM_STATUS             GPU_WORD(0x0210)
#define RBBM_CLOCK_CNTL         GPU_WORD(0x00ae)
#define CP_RB_BASE              GPU_WORD(0x0800)
#define GMU_CORE_REQUEST        (1u << 30)      /* of host2gmu_intr_set: keep the 3D core up for us; bit 31: no more */
#define GMU_CORE_GRANTED        (1u << 31)      /* of gmu2host_intr_info */

static uint32_t core_khz;               /* the 3D core's speed, as asked of the GMU */
static uint32_t core_speed;             /* ... which of the board's speeds that is, from 1 */
static uint32_t core_bus = HFI_NO_INDEX;        /* the bus vote asked for with it (HFI_NO_INDEX: none) */
static uint32_t core_bus_levels;        /* how many bus votes the GMU's table has */

/*
 * gpu-ifpc, the GMU's half: between the tables and "start the core firmware", the feature asked for (KGSL
 * adreno_gen7_hfi.c, gen7_hfi_send_feature_ctrl: message 11 {feature 9, IFPC; on; KGSL's hysteresis, 0x1680}). Only
 * for an A730 that is to be kept (gpu=1, or adreno_keep=1) on a board with the feature; gpu_ifpc=0 leaves it out.
 * From here until the GPU is handed over (gpu_ifpc_handover()), the steps keep the core up by the keepalive word.
 */
static bool gpu_keep_asked;             /* the steps are to end with the GPU kept (hakios_adreno_init()) */

static bool
gpu_ifpc_boot(void)
{
	uint32_t wanted = 1;
	uint32_t feature[4] = { 0, 9, 1, 0x1680 };

	if (!slumber_resuming) {
		ifpc_config = ifpc_on = 0;
		if (!adreno_gen7() || !hakios_board_has(HAKIOS_HAS_GPU_IFPC)) {
			return true;
		}
		PE_parse_boot_argn("gpu_ifpc", &wanted, sizeof(wanted));
		if (!gpu_keep_asked || !wanted) {
			printf("adreno: %u: gpu-ifpc: %s: the core is not collapsed between frames\n", step,
			    !gpu_keep_asked ? "the GPU is not to be kept" : "gpu_ifpc=0");
			return true;
		}
		ifpc_config = 1;
		ifpc_on = 1;
		doorbell_start();
	} else if (!ifpc_config) {
		return true;
	}
	gpu_gx_ref(true);
	if (!hfi_send("the feature IFPC", HFI_FEATURE_CTRL, feature, 4)) {
		ifpc_failed = 1;
		return false;
	}
	return true;
}

/*
 * gpu-acd ("adaptive clock distribution"): where the 3D core's supply dips, its clock slows by itself for that moment, so
 * the rail can be given less in hand. What to do at each speed is the vendor's word for it (dt: qcom,acd-level, the board's
 * acd-levels), which the GMU gets as a table before "start the core firmware" (KGSL gen7_hfi_send_acd_feature_ctrl, Linux
 * a6xx_hfi_enable_acd: message 11 {feature 12, ACD; on; 0}, then message 7). The always-on processor, which sets the rail,
 * is told before the GMU starts (KGSL gen7_gmu_aop_send_acd_state, Linux a6xx_gmu_acd_probe); it takes ACD as off until
 * then. Without its word the table is not sent. Asked for anew at each start of the GMU: kern.hakios.gpu_acd takes
 * effect when the GPU next wakes. A GMU that refuses it runs on without.
 */
static uint32_t gpu_acd = 1;            /* wanted */
static uint32_t gpu_acd_on;             /* what this GMU runs with */
static uint32_t gpu_acd_refused;
static int gpu_acd_told = -1;           /* what the always-on processor last heard; -1: nothing */

SYSCTL_DECL(_kern_hakios);
SYSCTL_UINT(_kern_hakios, OID_AUTO, gpu_acd, CTLFLAG_RW | CTLFLAG_LOCKED, &gpu_acd, 0,
    "1: the 3D core's clock follows dips of its supply (ACD), from the GPU's next wake on; 0: not");
SYSCTL_UINT(_kern_hakios, OID_AUTO, gpu_acd_on, CTLFLAG_RD | CTLFLAG_LOCKED, &gpu_acd_on, 0,
    "1: the GMU that runs now was given the ACD table");
SYSCTL_UINT(_kern_hakios, OID_AUTO, gpu_acd_refused, CTLFLAG_RD | CTLFLAG_LOCKED, &gpu_acd_refused, 0,
    "GMU starts that refused the ACD table");

/* The table for a board's speeds: how many have a level; 0, and nothing to send */
static unsigned
gpu_acd_table(const struct adreno_board_profile *profile, struct hfi_acd_table *table)
{
	bzero(table, sizeof(*table));
	table->version = 1;
	table->stride = 1;
	for (unsigned i = 1; i < profile->speed_count && i < 16; i++) {
		if (profile->acd_levels[i] != 0) {
			table->by_level |= 1u << i;
			table->data[table->count++] = profile->acd_levels[i];
		}
	}
	return table->count;
}

/* Before the GMU's processor is started: the always-on processor's half */
static void
gpu_acd_tell(void)
{
	struct hfi_acd_table table;
	const int want = gpu_acd != 0 && gpu_acd_refused == 0 && adreno_gen7() && gpu_acd_table(gpu_profile, &table) != 0;

	if (!slumber_resuming) {
		uint32_t asked = 1;

		if (PE_parse_boot_argn("gpu_acd", &asked, sizeof(asked)) && asked == 0) {
			gpu_acd = 0;
			return;
		}
	}
	if (want == gpu_acd_told || (!want && gpu_acd_told < 0) || hakios_aop_message == NULL) {
		return;
	}
	if (hakios_aop_message(want ? "{class: gpu, res: acd, val: 1}" : "{class: gpu, res: acd, val: 0}")) {
		gpu_acd_told = want;
		printf("adreno: gpu-acd: the always-on processor told: %s\n", want ? "on" : "off");
	}
}

/* ... and the GMU's, among its tables */
static void
gpu_acd_boot(void)
{
	static struct hfi_acd_table table;
	uint32_t feature[4] = { 0, 12, 1, 0 };

	gpu_acd_on = 0;
	if (gpu_acd_told != 1 || gpu_acd == 0 || gpu_acd_table(gpu_profile, &table) == 0) {
		return;
	}
	if (!hfi_send("the feature ACD", HFI_FEATURE_CTRL, feature, 4) ||
	    !hfi_send("the table of ACD", HFI_ACD_TABLE, &table.header, sizeof(table) / 4)) {
		gpu_acd_refused++;
		printf("adreno: gpu-acd: THE GMU REFUSES IT: without from here on\n");
		return;
	}
	gpu_acd_on = 1;
}

/*
 * What the vendor's driver sends at this point (a6xx_hfi_start; Linux the same with fewer
 * levels): the table of speeds of the 3D core with the supply level each needs -- the phone's
 * three lowest (dt: qcom,gpu-pwrlevels: 315, 450, 550 MHz at "levels" 64, 128, 192) -- and of the
 * GMU itself; the table of bus bandwidth votes, of which Linux gets by with the one for "off"
 * (a6xx_hfi.c: adreno_7c3_build_bw_table); "start"; and the speed wanted now. Then the request
 * to keep the 3D core powered while we use it (a6xx_gmu_oob_set), and its registers can be read.
 */
static bool
step_core_power(void)
{
	/* A730 RPMh bandwidth levels for SH0, MC0 and ACV. */
	static const uint32_t ddr_8450[12][3] = {
		{ 0x40000000, 0x40000000, 0x40000000 }, { 0x600002e8, 0x600003d0, 0x60000008 },
		{ 0x6000068d, 0x6000089a, 0x60000008 }, { 0x600007f2, 0x60000a6e, 0x60000008 },
		{ 0x600009e5, 0x60000cfd, 0x60000008 }, { 0x60000b29, 0x60000ea6, 0x60000008 },
		{ 0x60001698, 0x60001da8, 0x60000008 }, { 0x600018d2, 0x60002093, 0x60000008 },
		{ 0x60001e66, 0x600027e6, 0x60000008 }, { 0x600027c2, 0x6000342f, 0x60000008 },
		{ 0x60002e71, 0x60003cf5, 0x60000008 }, { 0x600030ae, 0x60003fe5, 0x60000008 },
	};
	const struct adreno_speed *speeds;
	static struct hfi_perf_table perf;
	static struct hfi_bw_table bw;
	uint32_t core_start[2] = { 0, 0 }, start[1] = { 0 }, vote[4] = { 0, 1, 3, HFI_NO_INDEX }, granted = 0, speed = 0;
	uint16_t gfx[16], cx[16], mx[16];
	unsigned gfx_levels, cx_levels, mx_levels;

	if (gpu_profile == NULL) {
		return false;           /* (the driver does not start without one: hakios_adreno_init) */
	}
	speeds = gpu_profile->speeds;

	if (!cx_ready() || !gmu_talks) {
		return false;
	}
	if (!rpmh_resource("gfx.lvl", gfx, &gfx_levels) || !rpmh_resource("cx.lvl", cx, &cx_levels) ||
	    !rpmh_resource("mx.lvl", mx, &mx_levels)) {
		printf("adreno: %u: RPMh's list lacks one of the rails\n", step);
		return false;
	}
	perf.gpu_levels = gpu_profile->speed_count;
	vote[2] = gpu_profile->default_speed;
	for (unsigned i = 0; i < perf.gpu_levels; i++) {
		perf.gpu[i].khz = speeds[i].khz;
		perf.gpu[i].acd = 0xffffffff;           /* (KGSL: no vote for CX with it; the ACD table is its own message) */
		if (!rail_vote(speeds[i].level, gfx, gfx_levels, mx, mx_levels, &perf.gpu[i].vote)) {
			printf("adreno: %u: RPMh has no level %u for the 3D core's rail\n", step, speeds[i].level);
			return false;
		}
	}
	perf.gmu_levels = 2;
	perf.gmu[1].khz = 200000;
	if (!rail_vote(0, cx, cx_levels, mx, mx_levels, &perf.gmu[0].vote) ||
	    !rail_vote(adreno_gen7() ? 64 : 48, cx, cx_levels, mx, mx_levels, &perf.gmu[1].vote)) {
		return false;
	}
	if (!quiet) {
		char gpu_votes[192];
		int at = 0;

		gpu_votes[0] = 0;
		for (unsigned i = 0; i < perf.gpu_levels && at < (int)sizeof(gpu_votes) - 12; i++) {
			at += snprintf(gpu_votes + at, sizeof(gpu_votes) - (size_t)at, "%s%#x", i ? " " : "", perf.gpu[i].vote);
		}
		printf("adreno: %u: votes: 3D core %s, GMU %#x %#x\n", step, gpu_votes,
		    perf.gmu[0].vote, perf.gmu[1].vote);
	}

	bw.levels = 1;
	bw.ddr_commands = 3;
	bw.ddr_wait = 7;
	bw.ddr_address[0] = rpmh_resource("SH0", NULL, NULL);
	bw.ddr_address[1] = rpmh_resource("MC0", NULL, NULL);
	bw.ddr_address[2] = rpmh_resource("ACV", NULL, NULL);
	if (adreno_gen7()) {
		bw.levels = sizeof(ddr_8450) / sizeof(ddr_8450[0]);
		for (unsigned i = 0; i < bw.levels; i++) {
			memcpy(bw.ddr_data[i], ddr_8450[i], sizeof(ddr_8450[i]));
		}
	} else {
		bw.ddr_data[0][0] = bw.ddr_data[0][1] = bw.ddr_data[0][2] = 0x40000000;
		bw.cnoc_commands = 1;
		bw.cnoc_wait = 1;
		bw.cnoc_address[0] = rpmh_resource("CN0", NULL, NULL);
		bw.cnoc_data[0][0] = 0x40000000;
		bw.cnoc_data[1][0] = 0x60000001;
	}
	core_bus_levels = bw.levels;
	if (!quiet) {
		printf("adreno: %u: RPMh's bus resources: SH0 %#x, MC0 %#x, ACV %#x, CN0 %#x (Linux has 0x50004, 0x50000, 0x50088, "
		    "0x5006c)\n", step, bw.ddr_address[0], bw.ddr_address[1], bw.ddr_address[2], bw.cnoc_address[0]);
	}
	if (bw.ddr_address[0] == 0 || bw.ddr_address[1] == 0 || bw.ddr_address[2] == 0 ||
	    (bw.cnoc_commands != 0 && bw.cnoc_address[0] == 0)) {
		return false;
	}

	if (PE_parse_boot_argn("adreno_speed", &speed, sizeof(speed)) && speed >= 1 && speed < perf.gpu_levels) {
		vote[2] = speed;
	}
	core_khz = speeds[vote[2]].khz;
	core_speed = vote[2];
	core_bus = HFI_NO_INDEX;
	if (!quiet) {
		printf("adreno: %u: the speed wanted: %u MHz\n", step, core_khz / 1000);
	}
	announce("send the GMU its tables (speeds and supply levels, bus votes), \"start\", and the speed wanted; "
	    "from here on it casts votes in RPMh by itself");
	if (!hfi_send("the table of speeds", HFI_PERF_TABLE, &perf.header, sizeof(perf) / 4) ||
	    !hfi_send("the table of bus votes", HFI_BW_TABLE, &bw.header, sizeof(bw) / 4) ||
	    (gpu_acd_boot(), !gpu_ifpc_boot()) ||
	    !hfi_send("\"start the core firmware\"", HFI_CORE_FW_START, core_start, 2) ||
	    (adreno_gen7() && !hfi_send("\"start\"", HFI_START, start, 1)) ||
	    !hfi_send("the speed wanted", HFI_GX_BW_PERF_VOTE, vote, 4)) {
		return false;
	}

	announce("ask the GMU to power the 3D core and keep it powered");
	get(&gmu, "sptprac_pwr_clk_status", GMU_SPTPRAC_PWR_CLK_STATUS);
	get(&gpucc, "gx_gdscr", GPUCC_GX_GDSCR);
	put(&gmu, "host2gmu_intr_set", GMU_HOST2GMU_INTR_SET, GMU_CORE_REQUEST);
	for (int i = 0; i < 5000 && !(granted & GMU_CORE_GRANTED); i++) {
		sleep_us(100);
		granted = rd(gmu.base + GMU_GMU2HOST_INTR_INFO);
	}
	core_is_on = true;                      /* asked for, at least: to be given back */
	put(&gmu, "gmu2host_intr_clr", GMU_GMU2HOST_INTR_CLR, GMU_CORE_GRANTED);
	get(&gmu, "sptprac_pwr_clk_status", GMU_SPTPRAC_PWR_CLK_STATUS);
	uint32_t gx_status = get(&gpucc, "gx_gdscr", GPUCC_GX_GDSCR);
	get(&gmu, "rpmh_power_state", GMU_RPMH_POWER_STATE);
	bool powered = adreno_gen7() ? (gx_status & GDSC_POWER_ON) != 0 :
	    (rd(gmu.base + GMU_SPTPRAC_PWR_CLK_STATUS) & 0xc0) == 0;
	if (!(granted & GMU_CORE_GRANTED) || !powered) {
		printf("adreno: %u: the GMU does not power the 3D core (gmu2host_intr_info %#x, fw_init_result %#x)\n", step,
		    granted, rd(gmu.base + GMU_CM3_FW_INIT_RESULT));
		space_faulted(&gmu_space);
		return false;
	}
	if (!adreno_gen7() && !hfi_send("\"start\"", HFI_START, start, 1)) {
		return false;
	}
	if (clk->has_counter) {
		printf("adreno: %u: measured: the 3D core's clock runs at %u Hz (%u MHz was asked for), the GMU's in it at %u Hz\n",
		    step, measure_quietly(GPUCC_DEBUG_GX_GFX3D), core_khz / 1000, measure_quietly(GPUCC_DEBUG_GX_GMU));
	}

	announce("read registers of the 3D core itself: the first time it has power");
	get(&gpu, "rbbm_status", RBBM_STATUS);
	get(&gpu, "rbbm_int_0_status", RBBM_INT_0_STATUS);
	get(&gpu, "rbbm_clock_cntl", RBBM_CLOCK_CNTL);
	get(&gpu, "cp_rb_base", CP_RB_BASE);
	if (!quiet) {
		printf("adreno: %u: THE 3D CORE HAS POWER AND ANSWERS\n", step);
	}
	return !space_faulted(&gmu_space);
}

/* ---- step 18: the 3D core's memory and its microcode -------------------------------------------------------- */

/*
 * The 3D core takes its orders as words in a ring of memory, which a small processor inside it
 * ("SQE", with microcode of its own: a660_sqe.fw) reads up to where a register says we have
 * written. Like the GMU it reaches memory through the SMMU: stream 0, to which this gives
 * context 0, with tables of ours that hold the ring, the microcode and later what is drawn into.
 * What is written to the core's registers before its processor is started, and in what order,
 * is Linux's a6xx_gpu.c hw_init for this GPU, less what only matters once it draws (clock gating,
 * the protection of registers against user programs' commands, counters).
 */
#define CORE_STREAM             0
#define CORE_MATCH              0
#define PTE_CORE                (PTE_GMU | PTE_UNPRIVILEGED)
#define PTE_READ_ONLY           (1ull << 7)     /* Linux gives the core its microcode so (MSM_BO_GPU_READONLY) */
#define CORE_RING_ADDRESS       0x01000000u
#define CORE_RING_SIZE          0x8000u         /* Linux's; 8192 words */
#define CORE_SQE_ADDRESS        0x01100000u
#define CORE_SCRATCH_ADDRESS    0x01200000u
#define CORE_RESTORE_ADDRESS    0x01300000u     /* gpu-ifpc: what the command processor writes back after a collapse */
#define CORE_TARGET_ADDRESS     0x10000000u
#define CORE_NOWHERE            0x7f000000u     /* never given anything */

#define RBBM_GBIF_CLIENT_QOS_CNTL GPU_WORD(0x0011)
#define RBBM_GBIF_HALT          GPU_WORD(0x0016)
#define RBBM_GBIF_HALT_ACK      GPU_WORD(0x0017)
#define RBBM_INTERFACE_HANG_INT_CNTL GPU_WORD(0x001f)
#define RBBM_PERFCTR_CNTL       GPU_WORD(0x0500)
#define RBBM_PERFCTR_GPU_BUSY_MASKED GPU_WORD(0x050b)
#define CP_RB_CNTL              GPU_WORD(0x0802)
#define CP_RB_RPTR              GPU_WORD(0x0806)
#define CP_RB_WPTR              GPU_WORD(0x0807)
#define CP_SQE_CNTL             GPU_WORD(0x0808)
#define CP_HW_FAULT             GPU_WORD(0x0821)
#define CP_INTERRUPT_STATUS     GPU_WORD(0x0823)
#define CP_PROTECT_STATUS       GPU_WORD(0x0824)
#define CP_SQE_INSTR_BASE       GPU_WORD(0x0830)
#define CP_CHICKEN_DBG          GPU_WORD(0x0841)
#define CP_ADDR_MODE_CNTL       GPU_WORD(0x0842)
#define CP_APRIV_CNTL           GPU_WORD(0x0844)
#define CP_ROQ_THRESHOLDS_1     GPU_WORD(0x08c1)
#define CP_ROQ_THRESHOLDS_2     GPU_WORD(0x08c2)
#define CP_MEM_POOL_SIZE        GPU_WORD(0x08c3)
#define CP_AHB_CNTL             GPU_WORD(0x098d)
#define CP_LPAC_PROG_FIFO_SIZE  GPU_WORD(0x0b34)
#define UCHE_WRITE_RANGE_MAX    GPU_WORD(0x0e05)
#define UCHE_WRITE_THRU_BASE    GPU_WORD(0x0e07)
#define UCHE_TRAP_BASE          GPU_WORD(0x0e09)
#define UCHE_CACHE_WAYS         GPU_WORD(0x0e17)
#define UCHE_FILTER_CNTL        GPU_WORD(0x0e18)
#define UCHE_CLIENT_PF          GPU_WORD(0x0e19)
#define RB_DBG_ECO_CNTL         GPU_WORD(0x8e04)
#define PC_DBG_ECO_CNTL         GPU_WORD(0x9e00)
#define RBBM_SECVID_TSB_TRUSTED_BASE GPU_WORD(0xf800)
#define RBBM_SECVID_TSB_TRUSTED_SIZE GPU_WORD(0xf802)
#define RBBM_SECVID_TSB_CNTL    GPU_WORD(0xf803)
#define RBBM_SECVID_TSB_ADDR_MODE_CNTL GPU_WORD(0xf810)
#define CP_RB_CNTL_VALUE        (12u | 2u << 8 | 1u << 27)      /* 2^12 pairs of words; do not copy the read position to memory */

/* commands (Mesa's adreno_pm4.xml); a packet is a header word and so many more */
#define CP_NOP                  0x10
#define CP_WAIT_FOR_IDLE        0x26
#define CP_BLIT                 0x2c
#define CP_MEM_WRITE            0x3d
#define CP_EVENT_WRITE          0x46
#define CP_ME_INIT              0x48
#define CP_SET_MARKER           0x65
#define CP_SET_SECURE_MODE      0x66

/*
 * Linux (qcom_adreno_smmu_write_sctlr): after a fault the core's other requests are served, or it
 * hangs. And the core has a second stream, 1 (dt: gfx3d_lpac; Linux's sc7280.dtsi gives the GPU
 * both): once started, the microcode starts a second command processor ("LPAC"), which fetches
 * its own part of the microcode as that stream at once -- seen on the phone as a request for
 * 0x7e60 into the microcode, refused by an empty context given to stream 1 (adreno_stream1=2).
 * With nothing at all set up for stream 1 the phone resets without a word the moment the
 * command processor is started (adreno_stream1=0); a start with the microcode nowhere
 * (adreno_blind=1) does not get that far.
 */
#define SMMU_SCTLR_SERVE_AFTER_FAULT (1u << 8)
static struct gpu_space core_space = {
	.name = "the 3D core", .context = 0, .control = SMMU_SCTLR_SERVE_AFTER_FAULT, .folds = true, .folded = 7,
};
/* adreno_stream1=2: the second stream gets a context of its own with nothing in it, to see what it asks for */
static struct gpu_space second_space = {
	.name = "the 3D core's second stream", .context = 2, .control = SMMU_SCTLR_SERVE_AFTER_FAULT,
};
#define SECOND_MATCH            2
static bool second_space_is_on, second_stream_is_on;
static struct gpu_block core_ring, core_sqe, core_scratch, core_target, core_restore;
static bool core_space_is_on, core_runs, zap_is_loaded;
#define RING_WORDS              (CORE_RING_SIZE / 4)
static uint32_t ring_at;                /* where the next word goes: the ring goes round */
static uint32_t ring_sent;              /* up to where the core has been told to read */

/* ---- inter-frame power collapse (board feature gpu-ifpc) ----------------------------------------------------- */

/*
 * The GMU powers the 3D core down once it has been idle for a while (the hysteresis of step 17's request) and up
 * again when the ring's write position is written, which goes through the GMU's AHB fence: a write the fence holds
 * back is replayed once the core is up, or dropped (ahb_fence_status bit 0), and then written again. The command
 * processor finds the registers the collapse lost in the list of step 20 (core_restore_list()) and writes them back
 * before it reads the ring. Any other access to the core's registers needs it up and kept so: the keepalive word,
 * shared by the threads and the completion interrupt (a count under a spin lock, interrupts off: the handler takes no
 * other lock), and then the fence open and the core's power and clock on (gmu_gx_status bits 0 and 1 clear). A core
 * that does not come back within 10 ms is given up (ifpc_failed): nothing more is submitted, and the end of the run
 * reaches none of its registers. From the OnePlus 10 Pro's port (negroni-dev, docs/negroni-gpu-ifpc.md), after KGSL's
 * gen7 (adreno_gen7.c, adreno_gen7_ringbuffer.c, adreno_gen7_gmu.c).
 */
#include "adreno_ifpc.h"

#define GMU_KEEPALIVE           GMU_WORD(0x50c3)        /* gmu_cx_gmu_pwr_col_keepalive: 1, the core is not collapsed */
#define GMU_GX_STATUS           GMU_WORD(0x50d0)        /* gmu_cx_gmu_gfx_pwr_clk_status: bit 0 power off, bit 1 clock off */
#define GMU_IFPC_COUNT_LO       GMU_WORD(0x504c)        /* the power counter's XOCLK 4 (countable 4: collapses), two words */
#define GMU_IFPC_COUNT_HI       GMU_WORD(0x504d)
#define GMU_IFPC_COUNT_SELECT   GMU_WORD(0x5042)        /* its low byte: the countable */
#define GMU_COUNTERS_ON         GMU_WORD(0x5040)        /* cx_gmu_power_counter_enable (gpu-dcvs's busy counter too) */

extern boolean_t ml_set_interrupts_enabled(boolean_t);
static LCK_GRP_DECLARE(gpu_gx_group, "adreno-gx");
static LCK_SPIN_DECLARE(gpu_gx_lock, &gpu_gx_group);
static uint32_t gx_users;

static void
gpu_gx_ref(bool acquire)
{
	boolean_t interrupts = ml_set_interrupts_enabled(FALSE);

	lck_spin_lock(&gpu_gx_lock);
	if (acquire) {
		gx_users++;
	} else if (gx_users != 0) {
		gx_users--;
	}
	wr(gmu.base + GMU_KEEPALIVE, gx_users != 0);
	hakios_barrier();
	lck_spin_unlock(&gpu_gx_lock);
	ml_set_interrupts_enabled(interrupts);
}

/* The 3D core up and kept up, for a thread; true at once without gpu-ifpc. */
static bool
gpu_gx_get(void)
{
	if (!ifpc_config) {
		return true;
	}
	doorbell_take_over();
	gpu_gx_ref(true);
	for (unsigned i = 0; i < 10000; i++) {
		if (rd(gmu.base + GMU_AO_AHB_FENCE_CTRL) == 0 && !(rd(gmu.base + GMU_GX_STATUS) & 3)) {
			ifpc_wakes++;
			return true;
		}
		/* (the write position is the one register that wakes it: the last one sent, again) */
		wr(gpu.base + CP_RB_WPTR, ring_sent);
		hakios_barrier();
		spin_us(1);
	}
	ifpc_wake_failures++;
	ifpc_failed = 1;
	gpu_gx_ref(false);
	printf("adreno: gpu-ifpc: the 3D core does not come back (gx status %#x, fence %#x): it is given up\n",
	    rd(gmu.base + GMU_GX_STATUS), rd(gmu.base + GMU_AO_AHB_FENCE_CTRL));
	return false;
}

static void
gpu_gx_put(void)
{
	if (ifpc_config) {
		gpu_gx_ref(false);
	}
}

/* How far the core has read the ring: with gpu-ifpc, the copy it writes to memory, which a collapse does not lose. */
static uint32_t
ring_read_position(void)
{
	if (!ifpc_config) {
		return rd(gpu.base + CP_RB_RPTR);
	}
	to_memory(core_scratch.memory + 0x80, 64);
	return *(volatile uint32_t *)(core_scratch.memory + 0x80) % RING_WORDS;
}

/*
 * The list the command processor writes back after a collapse (KGSL gen7_patch_pwrup_reglist): a 16-byte header of
 * three lock words and the counts (u8 IFPC-only pairs, u8 shared pairs, u16 dynamic ones: none), then register and
 * value pairs, the values as step 20 has just written them. Made once, before the command processor runs, and not
 * touched again while it does.
 */
static void
core_restore_list(void)
{
	uint32_t *out = (uint32_t *)core_restore.memory;
	unsigned only = sizeof(ifpc_only) / sizeof(ifpc_only[0]), shared = sizeof(ifpc_shared) / sizeof(ifpc_shared[0]);
	unsigned at = 4;

	_Static_assert(4 * (4 + 2 * (sizeof(ifpc_only) / sizeof(ifpc_only[0]) + sizeof(ifpc_shared) / sizeof(ifpc_shared[0])))
	    <= 4096, "the restore list fits its page");
	bzero(out, 4096);
	out[3] = only | shared << 8;
	for (unsigned i = 0; i < only + shared; i++) {
		uint32_t reg = i < only ? ifpc_only[i] : ifpc_shared[i - only];

		out[at++] = reg;
		out[at++] = rd(gpu.base + GPU_WORD(reg));
	}
	to_memory(core_restore.memory, 4096);
	printf("adreno: %u: gpu-ifpc: the restore list: %u registers after a collapse, %u shared, at %#x\n", step, only,
	    shared, CORE_RESTORE_ADDRESS);
}

/* gpu-ifpc's clock gating (KGSL gen7_hwcg_program, the A730's tables), with step 20's registers. */
static void
core_clock_gating(void)
{
	for (unsigned i = 0; i < sizeof(gen7_0_0_hwcg_regs) / sizeof(gen7_0_0_hwcg_regs[0]); i++) {
		wr(gpu.base + GPU_WORD(gen7_0_0_hwcg_regs[i][0]), gen7_0_0_hwcg_regs[i][1]);
	}
	for (unsigned i = 0; i < sizeof(gen7_0_0_ao_hwcg_regs) / sizeof(gen7_0_0_ao_hwcg_regs[0]); i++) {
		wr(gmu.base + GMU_WORD(gen7_0_0_ao_hwcg_regs[i][0] - 0x1a800), gen7_0_0_ao_hwcg_regs[i][1]);
	}
	printf("adreno: %u: gpu-ifpc: clock gating: %u registers of the core, %u always-on\n", step,
	    (unsigned)(sizeof(gen7_0_0_hwcg_regs) / sizeof(gen7_0_0_hwcg_regs[0])),
	    (unsigned)(sizeof(gen7_0_0_ao_hwcg_regs) / sizeof(gen7_0_0_ao_hwcg_regs[0])));
}

static uint32_t
odd_parity(uint32_t v)
{
	return 0x9669 >> (0xf & (v ^ v >> 4 ^ v >> 8 ^ v >> 12 ^ v >> 16 ^ v >> 20 ^ v >> 24 ^ v >> 28)) & 1;
}

static void
ring(uint32_t word)
{
	((uint32_t *)core_ring.memory)[ring_at] = word;
	ring_at = (ring_at + 1) % RING_WORDS;
}

/* The header of a command with so many words after it. */
static void
ring_command(uint32_t command, uint32_t words)
{
	ring(7u << 28 | words | odd_parity(words) << 15 | command << 16 | odd_parity(command) << 23);
}

/* A register of the 3D core (by its word number) written by command, in the order of the other commands. */
static void
ring_register(uint32_t number, uint32_t value)
{
	ring(4u << 28 | 1 | odd_parity(1) << 7 | number << 8 | odd_parity(number) << 27);
	ring(value);
}

/*
 * gpu-ifpc's doorbell: a write position the GMU's fence dropped (the core was collapsed) is written again by a thread of
 * its own until the core takes it, as KGSL's dispatcher thread does (gen7_fenced_write) -- not by the program that
 * submitted. The core collapses after 300 us idle, so at 120 Hz every frame's first submission found it down, and the
 * window server's render thread spun in ring_send() while it woke: a quarter of that thread's time in the kernel
 * (DRAW-STATE-PLAN.md 12.2). The position, its writes and the fence's answer are taken under doorbell_lock (interrupts
 * off), so the core is never told an older position after a newer one. gpu_gx_get() takes a pending doorbell over
 * (its own writes wake the core), and every way to power the GPU down passes through it first, so the thread does not
 * touch a register after that. gpu_doorbell=0: the submitting thread waits, as before.
 */
static LCK_SPIN_DECLARE(doorbell_lock, &gpu_gx_group);
static bool doorbell_pending;           /* a dropped write position the doorbell thread is to write again */
static bool doorbell_started;
static uint64_t doorbell_since, doorbell_deferred, doorbell_wait;  /* (doorbell_wait: absolute time, all the waits) */
extern uint32_t hakios_gpu_fence_event;

static bool
ring_send_waiting(void)
{
	for (unsigned i = 0; i < 10000; i++) {
		hakios_barrier();
		if (!(rd(gmu.base + GMU_AHB_FENCE_STATUS) & 1)) {
			return true;
		}
		spin_us(1);
		wr(gpu.base + CP_RB_WPTR, ring_at);
	}
	ifpc_failed = 1;
	ifpc_wake_failures++;
	printf("adreno: gpu-ifpc: the GMU's fence drops the ring's write position (status %#x, gx status %#x): the 3D core "
	    "is given up\n", rd(gmu.base + GMU_AHB_FENCE_STATUS), rd(gmu.base + GMU_GX_STATUS));
	return false;
}

static uint64_t
doorbell_wait_us(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(doorbell_wait, &ns);
	return ns / 1000;
}

/* The doorbell thread's one job: the pending write position written again until the fence lets it through. */
static void
doorbell_ring(void)
{
	boolean_t interrupts;
	uint32_t status = 0, gx = 0;
	bool failed = false;

	for (unsigned i = 0; i < 10000; i++) {
		spin_us(1);
		interrupts = ml_set_interrupts_enabled(FALSE);
		lck_spin_lock(&doorbell_lock);
		if (!doorbell_pending) {        /* (gpu_gx_get() has it) */
			lck_spin_unlock(&doorbell_lock);
			ml_set_interrupts_enabled(interrupts);
			return;
		}
		if (!(rd(gmu.base + GMU_AHB_FENCE_STATUS) & 1)) {
			doorbell_pending = false;
			doorbell_wait += mach_absolute_time() - doorbell_since;
			lck_spin_unlock(&doorbell_lock);
			ml_set_interrupts_enabled(interrupts);
			return;
		}
		wr(gpu.base + CP_RB_WPTR, ring_sent);
		hakios_barrier();
		lck_spin_unlock(&doorbell_lock);
		ml_set_interrupts_enabled(interrupts);
	}
	interrupts = ml_set_interrupts_enabled(FALSE);
	lck_spin_lock(&doorbell_lock);
	if (doorbell_pending) {
		doorbell_pending = false;
		ifpc_failed = 1;
		ifpc_wake_failures++;
		failed = true;
		status = rd(gmu.base + GMU_AHB_FENCE_STATUS);
		gx = rd(gmu.base + GMU_GX_STATUS);
	}
	lck_spin_unlock(&doorbell_lock);
	ml_set_interrupts_enabled(interrupts);
	if (failed) {
		printf("adreno: gpu-ifpc: the GMU's fence drops the ring's write position (status %#x, gx status %#x): the 3D "
		    "core is given up\n", status, gx);
		thread_wakeup((event_t)&hakios_gpu_fence_event);        /* (whoever waits for a submission: it will not come) */
	}
}

static void
doorbell_main(__unused void *arg, __unused wait_result_t result)
{
	for (;;) {
		boolean_t interrupts = ml_set_interrupts_enabled(FALSE);

		lck_spin_lock(&doorbell_lock);
		if (!doorbell_pending) {
			assert_wait((event_t)&doorbell_pending, THREAD_UNINT);
			lck_spin_unlock(&doorbell_lock);
			ml_set_interrupts_enabled(interrupts);
			(void)thread_block(THREAD_CONTINUE_NULL);
			continue;
		}
		lck_spin_unlock(&doorbell_lock);
		ml_set_interrupts_enabled(interrupts);
		doorbell_ring();
	}
}

/* With gpu-ifpc set up: the doorbell thread, once a boot (gpu_doorbell=0: none, the submitter waits). */
static void
doorbell_start(void)
{
	uint32_t wanted = 1;
	thread_t thread;

	if (doorbell_started) {
		return;
	}
	PE_parse_boot_argn("gpu_doorbell", &wanted, sizeof(wanted));
	if (!wanted) {
		printf("adreno: gpu-ifpc: gpu_doorbell=0: a submission waits for the core to wake\n");
		return;
	}
	if (kernel_thread_start(doorbell_main, NULL, &thread) != KERN_SUCCESS) {
		printf("adreno: gpu-ifpc: no doorbell thread: a submission waits for the core to wake\n");
		return;
	}
	thread_deallocate(thread);
	doorbell_started = true;
}

/* gpu_gx_get(): a pending doorbell is the caller's from here (its own writes of the position wake the core). */
static void
doorbell_take_over(void)
{
	boolean_t interrupts = ml_set_interrupts_enabled(FALSE);

	lck_spin_lock(&doorbell_lock);
	doorbell_pending = false;
	lck_spin_unlock(&doorbell_lock);
	ml_set_interrupts_enabled(interrupts);
}

/*
 * What has been written to the ring since the last time: out to memory, and the core told how far to read. With
 * gpu-ifpc the write goes through the GMU's fence and wakes a collapsed core; one the fence dropped is written again
 * (KGSL gen7_fenced_write) by the doorbell thread, or without one here, for 10 ms at most: false, and the core is
 * given up.
 */
static bool
ring_send(void)
{
	boolean_t interrupts;
	bool wake = false;

	if (ring_at >= ring_sent) {
		to_memory(core_ring.memory + 4 * ring_sent, 4 * (ring_at - ring_sent));
	} else {
		to_memory(core_ring.memory + 4 * ring_sent, 4 * (RING_WORDS - ring_sent));
		to_memory(core_ring.memory, 4 * ring_at);
	}
	if (!ifpc_config || !doorbell_started) {
		ring_sent = ring_at;
		wr(gpu.base + CP_RB_WPTR, ring_at);
		return !ifpc_config || ring_send_waiting();
	}
	interrupts = ml_set_interrupts_enabled(FALSE);
	lck_spin_lock(&doorbell_lock);
	ring_sent = ring_at;
	wr(gpu.base + CP_RB_WPTR, ring_at);
	hakios_barrier();
	if (!doorbell_pending && (rd(gmu.base + GMU_AHB_FENCE_STATUS) & 1)) {
		doorbell_pending = wake = true;
		doorbell_since = mach_absolute_time();
		doorbell_deferred++;
	}
	lck_spin_unlock(&doorbell_lock);
	ml_set_interrupts_enabled(interrupts);
	if (wake) {
		thread_wakeup_one((event_t)&doorbell_pending);
	}
	return true;
}

/* Let the 3D core have what is in the ring, and wait until it has taken all of it and rests. */
static bool
ring_run(const char *what)
{
	uint32_t taken = ~0u, status = ~0u;

	if (!quiet) {
		printf("adreno: %u: about to have the 3D core %s: the ring up to word %u\n", step, what, ring_at);
	}
	snprintf(last_write, sizeof(last_write), "step %u had the 3D core %s", step, what);
	hold(true);
	if (!ring_send()) {
		return false;
	}
	for (int i = 0; i < 20000 && (taken != ring_at || (status & ~1u)); i++) {
		sleep_us(100);
		taken = rd(gpu.base + CP_RB_RPTR);
		status = rd(gpu.base + RBBM_STATUS);
	}
	if (taken == ring_at && !(status & ~1u) && rd(gpu.base + CP_HW_FAULT) == 0 && !space_faulted(&core_space)) {
		if (!quiet) {
			printf("adreno: %u: the 3D core has done it (ring read up to %u, status %#x)\n", step, taken, status);
		}
		return true;
	}
	printf("adreno: %u: the 3D core does not get through: ring read up to %u of %u, status %#x, interrupts %#x, "
	    "command processor: fault %#x, interrupts %#x, protection %#x\n", step, taken, ring_at, status,
	    rd(gpu.base + RBBM_INT_0_STATUS), rd(gpu.base + CP_HW_FAULT), rd(gpu.base + CP_INTERRUPT_STATUS),
	    rd(gpu.base + CP_PROTECT_STATUS));
	space_faulted(&core_space);
	return false;
}

static void
put64(struct block *b, const char *name, uint32_t offset, uint64_t value)
{
	put(b, name, offset, (uint32_t)value);
	put(b, name, offset + 4, (uint32_t)(value >> 32));
}

static bool
step_core_space(void)
{
	const uint8_t *microcode;
	uint64_t size = 0;
	uint32_t stream1 = 1, private = 0;
	uint64_t kernels;

	if (!cx_ready() || !core_is_on) {
		return false;
	}
	PE_parse_boot_argn("adreno_stream1", &stream1, sizeof(stream1));
	/*
	 * gpu_private=1: the ring and the page of fences for the core's privileged accesses alone, as Linux maps them
	 * (MSM_BO_MAP_PRIV): CP_APRIV_CNTL makes the ring's own fetches and writes privileged, and a program's command buffer,
	 * run unprivileged, then cannot write into the ring or forge a fence. Off by default until a phone has run with it.
	 */
	PE_parse_boot_argn("gpu_private", &private, sizeof(private));
	kernels = private ? PTE_GMU : PTE_CORE;
	if (private) {
		printf("adreno: gpu_private=1: the ring and the fences are the core's privileged accesses' alone\n");
	}
	announce("make the 3D core's memory: its ring, its microcode, a page to try writing to");
	microcode = image_file(gpu_profile ? gpu_profile->firmware_directory : "fw", adreno_gen7() ? "a730_sqe.fw" : "a660_sqe.fw", &size);
	if (microcode == NULL || size < 8 || size > 0x40000 ||
	    !block_new(&core_space, &core_ring, CORE_RING_ADDRESS, CORE_RING_SIZE, kernels) ||
	    !block_new(&core_space, &core_sqe, CORE_SQE_ADDRESS, (uint32_t)size - 4, PTE_CORE | PTE_READ_ONLY) ||
	    !block_new(&core_space, &core_scratch, CORE_SCRATCH_ADDRESS, 4096, kernels)) {
		return false;
	}
	/* gpu-ifpc: the restore list's own page, apart from the scratch page (whose 0x400 on holds the times) */
	if (ifpc_config && !block_new(&core_space, &core_restore, CORE_RESTORE_ADDRESS, 4096, kernels)) {
		return false;
	}
	memcpy((void *)core_sqe.memory, microcode + 4, size - 4);       /* the file's first word is not microcode */
	to_memory(core_sqe.memory, core_sqe.size);

	announce("give the SMMU's context 0 these tables and send the 3D core's requests (stream 0) through it");
	core_space_is_on = true;
	if (!space_on(&core_space, CORE_MATCH, CORE_STREAM)) {
		return false;
	}
	if (stream1 == 2) {
		if ((second_space.root = space_new_table(&second_space)) == NULL) {
			return false;
		}
		second_space_is_on = true;
		if (!space_on(&second_space, SECOND_MATCH, 1)) {
			return false;
		}
	} else if (stream1 == 1) {
		second_stream_is_on = true;
		if (!space_stream(&core_space, SECOND_MATCH, 1)) {
			return false;
		}
	}
	get(&gpu, "rbbm_status", RBBM_STATUS);
	return !space_faulted(&core_space);
}

/* ---- step 19: the zap shader, loaded -------------------------------------------------------------------- */

/*
 * The rest of what Linux does with the zap shader (mdt_loader.c: qcom_mdt_pas_init,
 * qcom_mdt_load; adreno_gpu.c: zap_shader_load_mdt): after the header (step 12), TrustZone is
 * told where the image will be -- the two pages the device tree reserves for it
 * (reserved-memory gpu_micro_code@8b71a000, the zap-shader node's memory-region) --, the image's
 * one segment (the file a660_zap.b02, relocatable: at the start of that memory) is put there,
 * and TrustZone is asked to authenticate it and run it. The vendor's driver does this before it
 * starts the 3D core's command processor (a6xx_rb_start: a6xx_microcode_load), Linux after;
 * this phone's own order is kept. Once that is done the memory is TrustZone's, and nothing
 * here can see whether it is so; to write there again would be the end of the run. Our kernels
 * come and go without the phone restarting, so a kernel leaves no zap shader behind: when it
 * gives the GPU back it has TrustZone take the shader away again (gpu_block_stop(); the
 * vendor's driver does the same when it is unloaded: kgsl_zap_shader_unload), and the next one
 * loads it as if the phone had just started. A kernel that did not end in order cannot have
 * done that. So the same request is made here first: TrustZone answers it with success whether
 * it had a shader or not, and hands the memory back cleared (it then reads as zeroes). Should
 * it ever refuse, and then refuse the header or the place too, that is taken to mean that it
 * has a zap shader from before and keeps it: it is used as it is, and nothing is written.
 * (Step 21 is what tells whether the 3D core gets out of secure mode with it.) There was a
 * boot-arg adreno_zap=0 for the second and later runs of a started phone; nothing reads it now.
 */
#define ZAP_MEMORY_A6XX         0x8b71a000ull
#define ZAP_MEMORY_SIZE         0x2000u

/* TrustZone is to give the zap shader up, and its memory with it. */
static bool
zap_unload(void)
{
	uint64_t answer = ~0ull;

	return scm("to give up the zap shader", SCM_64 | SCM_SIP | SCM_PAS_SHUTDOWN, SCM_ONE_VALUE, PAS_GPU, 0, 0, &answer) == 0 &&
	       answer == 0;
}

static bool
step_zap_load(void)
{
	const uint8_t *segment;
	volatile uint8_t *memory;
	uint64_t size = 0, header = 0, answer = ~0ull;
	uint64_t zap_memory = hakios_board()->adreno.zap_memory;

	if (!cx_ready() || !core_is_on) {
		return false;
	}
	if (zap_memory == 0 && !adreno_gen7()) {
		zap_memory = ZAP_MEMORY_A6XX;
	}
	if (zap_memory == 0 || (zap_memory & 0xfff) != 0) {
		printf("adreno: %u: missing or unaligned reserved zap memory\n", step);
		return false;
	}
	announce("ask TrustZone to give up a zap shader that a kernel before this one may have left");
	printf("adreno: %u: %s\n", step, zap_unload() ? "TrustZone has given up what it had (it says so with none, too)" :
	    "TRUSTZONE DOES NOT GIVE IT UP: the next answers tell whether it keeps one");
	segment = image_file(gpu_profile ? gpu_profile->firmware_directory : "fw", adreno_gen7() ? "a730_zap.b01" : "a660_zap.b02", &size);
	if (segment == NULL || size == 0 || size > 0x1000) {
		return false;
	}
	announce("hand the zap shader's header to TrustZone, tell it where the image goes, put the image there, and ask "
	    "TrustZone to authenticate and run it");
	if (!zap_header(&header)) {
		return false;
	}
	if (scm("to take the zap shader's signature", SCM_64 | SCM_SIP | SCM_PAS_INIT_IMAGE, SCM_VALUE_AND_BUFFER, PAS_GPU,
	    header, 0, &answer) != 0 || answer != 0) {
		printf("adreno: %u: TrustZone does not take the signature (%#llx)\n", step, answer);
		if (adreno_gen7() || (gpu_profile != NULL && gpu_profile->zap_must_authenticate)) {
			printf("adreno: %s: authentication not confirmed; GPU startup stops\n", gpu_profile->board);
			return false;
		}
		printf("adreno: using the zap shader presumed to remain from before\n");
		zap_is_loaded = true;
		return true;
	}
	if (scm("where the image will be", SCM_64 | SCM_SIP | SCM_PAS_MEM_SETUP, SCM_THREE_VALUES, PAS_GPU, zap_memory, 0x1000,
	    &answer) != 0 || answer != 0) {
		printf("adreno: %u: TrustZone does not take the place (%#llx)\n", step, answer);
		if (adreno_gen7() || (gpu_profile != NULL && gpu_profile->zap_must_authenticate)) {
			printf("adreno: %s: zap memory setup not confirmed; GPU startup stops\n", gpu_profile->board);
			return false;
		}
		printf("adreno: using the zap shader presumed to remain from before\n");
		zap_is_loaded = true;
		return true;
	}
	/* (the memory is looked at only now: TrustZone has just said that it is not its own) */
	memory = (volatile uint8_t *)ml_io_map_wcomb(zap_memory, ZAP_MEMORY_SIZE);
	if (memory == NULL) {
		return false;
	}
	printf("adreno: %u: the reserved memory begins %02x %02x %02x %02x, the zap shader %02x %02x %02x %02x\n", step,
	    memory[0], memory[1], memory[2], memory[3], size > 0 ? segment[0] : 0, size > 1 ? segment[1] : 0,
	    size > 2 ? segment[2] : 0, size > 3 ? segment[3] : 0);     /* (a file of fewer than four bytes: not read past) */
	printf("adreno: %u: about to write %llu bytes at %#llx\n", step, size, zap_memory);
	snprintf(last_write, sizeof(last_write), "step %u wrote the zap shader into memory at %#llx", step, zap_memory);
	hold(true);
	for (uint64_t i = 0; i < 0x1000; i++) {
		memory[i] = i < size ? segment[i] : 0;
	}
	hakios_barrier();
	if (scm("to authenticate the zap shader and run it", SCM_64 | SCM_SIP | SCM_PAS_AUTH_AND_RESET, SCM_ONE_VALUE, PAS_GPU, 0,
	    0, &answer) != 0 || answer != 0) {
		printf("adreno: %u: TrustZone does not authenticate the zap shader (%#llx)\n", step, answer);
		return false;
	}
	printf("adreno: %u: TRUSTZONE HAS AUTHENTICATED AND STARTED THE ZAP SHADER\n", step);
	zap_is_loaded = true;
	return true;
}

/* ---- step 20: the 3D core's registers, its command processor started, its first command ------------------- */

/*
 * Which of the GPU's registers the command buffers of programs may write (and read): Linux's a660_protect_regs
 * (a6xx_catalog.c; the 7c+ Gen 3, this GPU's chip ID, has the A660's), written as a6xx_set_cp_protect() writes them:
 * 48 slots, the last range open to the end. The command processor reaches every register of the GPU block with its
 * register writes, the GMU's, the GPU's clock controller and its SMMU among them; unprotected, one stray write --
 * a command buffer read before it was all in memory, a program's mistake -- can switch off a clock or a power switch
 * under the core's bus, which stops the bus and every core of the SoC behind it. Protected, it is a fault of the
 * command processor (cp_protect_status, in the report of a submission that does not come back). Boot-arg
 * adreno_protect=0 leaves the protection off, as before.
 */
#define CP_PROTECT_CNTL         GPU_WORD(0x084f)
#define CP_PROTECT(n)           GPU_WORD(0x0850 + (n))
#define CP_PROTECT_SLOTS        48
#define PROTECT_RDONLY(reg, len) ((((uint32_t)(len) & 0x3fff) << 18) | ((reg) & 0x3ffff))
#define PROTECT_NORDWR(reg, len) (1u << 31 | PROTECT_RDONLY(reg, len))
static const uint32_t cp_protect[] = {
	PROTECT_RDONLY(0x00000, 0x04ff), PROTECT_RDONLY(0x00501, 0x0005), PROTECT_RDONLY(0x0050b, 0x02f4),
	PROTECT_NORDWR(0x0050e, 0x0000), PROTECT_NORDWR(0x00510, 0x0000), PROTECT_NORDWR(0x00534, 0x0000),
	PROTECT_NORDWR(0x00800, 0x0082), PROTECT_NORDWR(0x008a0, 0x0008), PROTECT_NORDWR(0x008ab, 0x0024),
	PROTECT_RDONLY(0x008de, 0x00ae), PROTECT_NORDWR(0x00900, 0x004d), PROTECT_NORDWR(0x0098d, 0x0272),
	PROTECT_NORDWR(0x00e00, 0x0001), PROTECT_NORDWR(0x00e03, 0x000c), PROTECT_NORDWR(0x03c00, 0x00c3),
	PROTECT_RDONLY(0x03cc4, 0x1fff), PROTECT_NORDWR(0x08630, 0x01cf), PROTECT_NORDWR(0x08e00, 0x0000),
	PROTECT_NORDWR(0x08e08, 0x0000), PROTECT_NORDWR(0x08e50, 0x001f), PROTECT_NORDWR(0x08e80, 0x027f),
	PROTECT_NORDWR(0x09624, 0x01db), PROTECT_NORDWR(0x09e60, 0x0011), PROTECT_NORDWR(0x09e78, 0x0187),
	PROTECT_NORDWR(0x0a630, 0x01cf), PROTECT_NORDWR(0x0ae02, 0x0000), PROTECT_NORDWR(0x0ae50, 0x012f),
	PROTECT_NORDWR(0x0b604, 0x0000), PROTECT_NORDWR(0x0b608, 0x0006), PROTECT_NORDWR(0x0be02, 0x0001),
	PROTECT_NORDWR(0x0be20, 0x015f), PROTECT_NORDWR(0x0d000, 0x05ff), PROTECT_NORDWR(0x0f000, 0x0bff),
	PROTECT_RDONLY(0x0fc00, 0x1fff), PROTECT_NORDWR(0x18400, 0x1fff), PROTECT_NORDWR(0x1a400, 0x1fff),
	PROTECT_NORDWR(0x1f400, 0x0443), PROTECT_RDONLY(0x1f844, 0x007b), PROTECT_NORDWR(0x1f860, 0x0000),
	PROTECT_NORDWR(0x1f887, 0x001b),
	PROTECT_NORDWR(0x1f8c0, 0x0000),        /* (the last: to the end, LAST_SPAN_INF_RANGE) */
};

static void
core_protect(void)
{
	const unsigned count = sizeof(cp_protect) / sizeof(cp_protect[0]);
	uint32_t protect = 1;

	PE_parse_boot_argn("adreno_protect", &protect, sizeof(protect));
	if (!protect) {
		return;
	}
	put(&gpu, "cp_protect_cntl", CP_PROTECT_CNTL, 1u << 3 | 1u << 1 | 1u << 0);     /* infinite last span, fault, on */
	for (unsigned i = 0; i + 1 < count; i++) {
		put(&gpu, "cp_protect", CP_PROTECT(i), cp_protect[i]);
	}
	put(&gpu, "cp_protect", CP_PROTECT(CP_PROTECT_SLOTS - 1), cp_protect[count - 1]);
}

#define CP_RB_RPTR_ADDR         GPU_WORD(0x0804)
#define CP_BV_RB_RPTR_ADDR      GPU_WORD(0x0a98)
#define CP_BV_APRIV_CNTL        GPU_WORD(0x0ad0)
#define CP_LPAC_APRIV_CNTL      GPU_WORD(0x0b31)
#define UCHE_GBIF_GX_CONFIG     GPU_WORD(0x0e3a)
#define UCHE_CMDQ_CONFIG        GPU_WORD(0x0e3c)
#define RB_CMP_DBG_ECO_CNTL     GPU_WORD(0x8e28)
#define CP_THREAD_CONTROL       0x17            /* a command: which of the A7xx's two command threads (BR, BV) the next are for */

static void
core_registers_a730(void)
{
	for (unsigned i = 0; i < 4; i++) {
		put(&gbif, "qsb_side", GBIF_QSB_SIDE0 + 4 * i, 0x00071620);
	}
	put(&gpu, "rbbm_gbif_client_qos_cntl", RBBM_GBIF_CLIENT_QOS_CNTL, 0x2120212);
	put(&gpu, "uche_gbif_gx_config", UCHE_GBIF_GX_CONFIG, 0x10240e0);
	put(&gpu, "rbbm_perfctr_gpu_busy_masked", RBBM_PERFCTR_GPU_BUSY_MASKED, 0xffffffff);
	put64(&gpu, "uche_trap_base", UCHE_TRAP_BASE, 0x0001fffffffff000ull);
	put64(&gpu, "uche_write_thru_base", UCHE_WRITE_THRU_BASE, 0x0001fffffffff000ull);
	put(&gpu, "uche_cache_ways", UCHE_CACHE_WAYS, 1u << 23);
	put(&gpu, "cp_ahb_cntl", CP_AHB_CNTL, 1);
	put(&gpu, "rbbm_perfctr_cntl", RBBM_PERFCTR_CNTL, 1);
	/*
	 * The tiled and compressed layouts (a6xx_calc_ubwc_config for the A730): highest bank bit 16
	 * (hbb_lo 3), UBWC 4.0.
	 */
	put(&gpu, "rb_nc_mode_cntl", GPU_WORD(0x8e08), 1u << 11 | 1u << 4 | 3u << 1);
	put(&gpu, "tpl1_nc_mode_cntl", GPU_WORD(0xb604), 3u << 1);
	put(&gpu, "sp_nc_mode_cntl", GPU_WORD(0xae02), 2u << 4 | 3u << 1);
	put(&gpu, "gras_nc_mode_cntl", GPU_WORD(0x8602), 3u << 5);
	put(&gpu, "uche_mode_cntl", GPU_WORD(0x0e01), 3u << 21);
	put(&gpu, "rbbm_nc_mode_cntl", GPU_WORD(0x0534), 1);
	put(&gpu, "rbbm_interface_hang_int_cntl", RBBM_INTERFACE_HANG_INT_CNTL, 1u << 30 | gpu_profile->hang_cycles);
	put(&gpu, "uche_client_pf", UCHE_CLIENT_PF, 1u << 7 | 1);
	put(&gpu, "uche_cmdq_config", UCHE_CMDQ_CONFIG, gpu_profile->uche_cmdq_config);
	put(&gpu, "cp_apriv_cntl", CP_APRIV_CNTL, 0x6f);        /* BR: as the BV and LPAC, and the crash dumper's */
	put(&gpu, "cp_bv_apriv_cntl", CP_BV_APRIV_CNTL, 0xf);   /* microcode, ring, ring's commands, read position */
	put(&gpu, "cp_lpac_apriv_cntl", CP_LPAC_APRIV_CNTL, 0xf);
	if (ifpc_config) {
		core_clock_gating();
	}
	/* non-UBWC reads may not pass writes */
	put(&gpu, "rb_cmp_dbg_eco_cntl", RB_CMP_DBG_ECO_CNTL, rd(gpu.base + RB_CMP_DBG_ECO_CNTL) | 1u << 11);
}

static void
core_registers_a6xx(void)
{
	static const uint32_t address_modes[] = { 0x0842, 0x0c01, 0x8601, 0x8e05, 0x9e01, 0xbe05, 0xa601, 0x9601, 0x0e00, 0xae01,
		                                  0xb601, 0xf810 };

	for (unsigned i = 0; i < sizeof(address_modes) / sizeof(address_modes[0]); i++) {
		put(&gpu, "address mode: 64 bits", GPU_WORD(address_modes[i]), 1);
	}
	for (unsigned i = 0; i < 4; i++) {
		put(&gbif, "qsb_side", GBIF_QSB_SIDE0 + 4 * i, 0x00071620);
	}
	put(&gpu, "rbbm_gbif_client_qos_cntl", RBBM_GBIF_CLIENT_QOS_CNTL, 3);
	put(&gpu, "rbbm_perfctr_gpu_busy_masked", RBBM_PERFCTR_GPU_BUSY_MASKED, 0xffffffff);
	put64(&gpu, "uche_write_range_max", UCHE_WRITE_RANGE_MAX, 0x0001ffffffffffc0ull);
	put64(&gpu, "uche_trap_base", UCHE_TRAP_BASE, 0x0001fffffffff000ull);
	put64(&gpu, "uche_write_thru_base", UCHE_WRITE_THRU_BASE, 0x0001fffffffff000ull);
	put(&gpu, "uche_filter_cntl", UCHE_FILTER_CNTL, 0x804);
	put(&gpu, "uche_cache_ways", UCHE_CACHE_WAYS, 0x4);
	put(&gpu, "cp_roq_thresholds_2", CP_ROQ_THRESHOLDS_2, 0x02000140);
	put(&gpu, "cp_roq_thresholds_1", CP_ROQ_THRESHOLDS_1, 0x8040362c);
	put(&gpu, "cp_lpac_prog_fifo_size", CP_LPAC_PROG_FIFO_SIZE, 0x20);
	put(&gpu, "cp_mem_pool_size", CP_MEM_POOL_SIZE, 128);
	put(&gpu, "pc_dbg_eco_cntl", PC_DBG_ECO_CNTL, (gpu_profile ? gpu_profile->primitive_fifo : 0x00200000) | 0x200);
	put(&gpu, "cp_ahb_cntl", CP_AHB_CNTL, 1);
	/*
	 * How textures in the GPU's own tiled and compressed layouts are laid out in memory (Linux's
	 * a6xx_calc_ubwc_config, a6xx_set_ubwc_config for this GPU: highest bank bit 14, and the
	 * rest as below); Mesa is told the same (hakios_gpu_parameter()).
	 */
	put(&gpu, "rb_nc_mode_cntl", GPU_WORD(0x8e08), 1u << 11 | 1u << 4 | 1u << 1);
	put(&gpu, "tpl1_nc_mode_cntl", GPU_WORD(0xb604), 1u << 1);
	put(&gpu, "sp_nc_mode_cntl", GPU_WORD(0xae02), 2u << 4 | 1u << 1);
	put(&gpu, "uche_mode_cntl", GPU_WORD(0x0e01), 1u << 21);
	put(&gpu, "rbbm_nc_mode_cntl", GPU_WORD(0x0534), 1);
	put(&gpu, "rbbm_perfctr_cntl", RBBM_PERFCTR_CNTL, 1);
	put(&gpu, "rbbm_interface_hang_int_cntl", RBBM_INTERFACE_HANG_INT_CNTL, 1u << 30 | (gpu_profile ? gpu_profile->hang_cycles : 0x1fffff));
	put(&gpu, "uche_client_pf", UCHE_CLIENT_PF, 1u << 7 | 1);
	/* a6xx_start: A642 uses the A660 dual queue / almost-full configuration. */
	if (gpu_profile != NULL && gpu_profile->uche_cmdq_config != 0) {
		put(&gpu, "uche_cmdq_config", UCHE_CMDQ_CONFIG, gpu_profile->uche_cmdq_config);
	}
	core_protect();
	put(&gpu, "cp_chicken_dbg", CP_CHICKEN_DBG, 1);
	put(&gpu, "rbbm_gbif_client_qos_cntl", RBBM_GBIF_CLIENT_QOS_CNTL, 0);
	put(&gpu, "cp_apriv_cntl", CP_APRIV_CNTL, 1u << 6 | 1u << 5 | 1u << 3 | 1u << 2 | 1u << 1);
	put(&gpu, "rb_dbg_eco_cntl", RB_DBG_ECO_CNTL, 0x04100000);     /* Mesa's value for this GPU */
}

static bool
step_core_start(void)
{
	uint32_t blind = 0;

	if (!cx_ready() || !core_is_on || !core_space_is_on) {
		return false;
	}
	announce("write the 3D core's registers as Linux does before it starts the command processor: the first writes "
	    "to the core itself");
	put(&gbif, "halt", GBIF_HALT, 0);
	put(&gpu, "rbbm_gbif_halt", RBBM_GBIF_HALT, 0);
	put(&gpu, "rbbm_secvid_tsb_cntl", RBBM_SECVID_TSB_CNTL, 0);
	put64(&gpu, "rbbm_secvid_tsb_trusted_base", RBBM_SECVID_TSB_TRUSTED_BASE, 0);
	put(&gpu, "rbbm_secvid_tsb_trusted_size", RBBM_SECVID_TSB_TRUSTED_SIZE, 0);
	if (adreno_gen7()) {
		core_registers_a730();
	} else {
		core_registers_a6xx();
	}
	/*
	 * adreno_blind=1: the command processor is started with its microcode at an address where
	 * nothing is. All it can do then is ask the SMMU for it, and the SMMU's record of the refusal
	 * shows that its requests come through context 0 as meant, and what they look like.
	 */
	PE_parse_boot_argn("adreno_blind", &blind, sizeof(blind));
	put64(&gpu, "cp_sqe_instr_base", CP_SQE_INSTR_BASE, blind ? CORE_NOWHERE : CORE_SQE_ADDRESS);
	put64(&gpu, "cp_rb_base", CP_RB_BASE, CORE_RING_ADDRESS);
	/* (gpu-ifpc: the read position copied to memory, scratch + 0x80, where it can be read while the core is collapsed) */
	put(&gpu, "cp_rb_cntl", CP_RB_CNTL, ifpc_config ? CP_RB_CNTL_VALUE & ~(1u << 27) : CP_RB_CNTL_VALUE);
	if (adreno_gen7()) {
		put64(&gpu, "cp_rb_rptr_addr", CP_RB_RPTR_ADDR, CORE_SCRATCH_ADDRESS + 0x80);
		put64(&gpu, "cp_bv_rb_rptr_addr", CP_BV_RB_RPTR_ADDR, CORE_SCRATCH_ADDRESS + 0x100);
	}
	if (ifpc_config) {
		core_restore_list();
	}
	get(&gpu, "cp_sqe_instr_base", CP_SQE_INSTR_BASE);
	get(&gpu, "cp_rb_base", CP_RB_BASE);
	get(&gpu, "cp_rb_cntl", CP_RB_CNTL);
	get(&gpu, "cp_apriv_cntl", CP_APRIV_CNTL);
	get(&gpu, "rbbm_status", RBBM_STATUS);

	announce(blind ? "start the 3D core's command processor with its microcode nowhere" :
	    "start the 3D core's command processor");
	core_runs = true;
	put(&gpu, "cp_sqe_cntl", CP_SQE_CNTL, 1);
	sleep_ms(20);
	if (!quiet) {
		printf("adreno: %u: alive after it; status %#x, interrupts %#x, command processor: fault %#x, interrupts %#x, "
		    "protection %#x, ring read up to %u\n", step, rd(gpu.base + RBBM_STATUS), rd(gpu.base + RBBM_INT_0_STATUS),
		    rd(gpu.base + CP_HW_FAULT), rd(gpu.base + CP_INTERRUPT_STATUS), rd(gpu.base + CP_PROTECT_STATUS),
		    rd(gpu.base + CP_RB_RPTR));
	}
	get(&smmu, "sgfsr", SMMU_SGFSR);
	get(&smmu, "sgfsynr0", SMMU_SGFSR + 8);
	get(&smmu, "sgfsynr1", SMMU_SGFSR + 12);
	if (blind) {
		return space_faulted(&core_space);
	}
	if (second_space_is_on) {
		sleep_ms(200);
		return space_faulted(&second_space) | !space_faulted(&core_space);
	}
	if (space_faulted(&core_space)) {
		return false;
	}

	announce("give the 3D core its first command, \"initialize\"");
	if (adreno_gen7()) {
		/*
		 * a7xx_cp_init with the BR thread alone; with gpu-ifpc, bit 8 and the restore list's address, its last
		 * word's bit 31 saying dynamic entries are triplets (there are none: KGSL gen7_cp_init).
		 */
		ring_command(CP_THREAD_CONTROL, 1);
		ring(1u << 27);
		ring_command(CP_ME_INIT, 7);
		ring(1u << 0 | 1u << 1 | 1u << 3 | 1u << 6 | (ifpc_config ? 1u << 8 : 0));
		ring(0x00000003);                /* hardware contexts */
		ring(0x20000000);                /* error detection */
		ring(0x00000002);                /* operation mode */
		ring(ifpc_config ? CORE_RESTORE_ADDRESS : 0);
		ring(0);
		ring(ifpc_config ? 1u << 31 : 0);
	} else {
		ring_command(CP_ME_INIT, 8);            /* a6xx_cp_init */
		ring(0x0000002f);
		ring(0x00000003);                       /* several hardware contexts */
		ring(0x20000000);                       /* error detection */
		ring(0);
		ring(0);
		ring(0);
		ring(0);
		ring(0);
	}
	if (!ring_run("initialize its command processor")) {
		return false;
	}
	if (!quiet) {
		printf("adreno: %u: THE 3D CORE TAKES COMMANDS\n", step);
	}
	return true;
}

/* ---- step 21: out of secure mode; a word written on command ------------------------------------------------ */

static bool
step_core_commands(void)
{
	volatile uint32_t *scratch = (volatile uint32_t *)core_scratch.memory;

	if (!cx_ready() || !core_runs) {
		return false;
	}
	announce("command the 3D core out of secure mode (it asks the zap shader), then to write a word into a page of ours");
	ring_command(CP_SET_SECURE_MODE, 1);
	ring(0);
	if (!ring_run("leave secure mode")) {
		return false;
	}
	ring_command(CP_MEM_WRITE, 3);
	ring(CORE_SCRATCH_ADDRESS);
	ring(0);
	ring(0x600dc0de);
	if (!ring_run("write a word to memory")) {
		return false;
	}
	to_memory(core_scratch.memory, 64);
	if (!quiet || scratch[0] != 0x600dc0de) {
		printf("adreno: %u: the page reads %#x: %s\n", step, scratch[0], scratch[0] == 0x600dc0de ?
		    "THE 3D CORE WRITES OUR MEMORY ON COMMAND" : "not what it was told to write");
	}
	return scratch[0] == 0x600dc0de;
}

/* ---- step 22: a frame filled by the GPU, on the panel ------------------------------------------------------ */

/*
 * The simplest thing the 3D core draws: its 2D engine filling a rectangle with one colour (Mesa's
 * fd6_blitter.cc: fd6_clear_surface; the registers under their older names, as in Linux's
 * a6xx.xml), three times for three bands. The picture is 32-bit pixels in rows of a multiple of
 * 64 bytes, in memory of ours; the framebuffer driver copies it to the panel.
 */
#define RB_CCU_CNTL             0x8e07          /* register numbers: these are written by command */
#define GRAS_2D_BLIT_CNTL       0x8400
#define GRAS_2D_DST_TL          0x8405
#define GRAS_2D_DST_BR          0x8406
#define RB_2D_BLIT_CNTL         0x8c00
#define RB_2D_PIXEL_CNTL        0x8c01
#define RB_2D_DST_INFO          0x8c17
#define RB_2D_DST               0x8c18
#define RB_2D_DST_PITCH         0x8c1a
#define RB_2D_SRC_SOLID_C0      0x8c2c
#define SP_2D_DST_FORMAT        0xacc0
#define FORMAT_8888             0x30
#define BLIT_SOLID_8888         (1u << 7 | FORMAT_8888 << 8 | 0xfu << 20 | 0x10u << 24) /* one colour; all channels; 8-bit */
#define DST_BGRA_LINEAR         (FORMAT_8888 | 1u << 10)        /* rows of pixels, blue first in memory */
#define EVENT_FLUSH_COLOR       0x1d
#define EVENT_CACHE_FLUSH       0x04
#define TARGET_WIDTH            1080
#define EVENT_CACHE_CLEAN       0x31            /* A7xx cache writeback */
#define EVENT_WRITE_ENABLED     (1u << 27)      /* CP_EVENT_WRITE7 includes an address and value */
#define TARGET_HEIGHT           2400
#define TARGET_ROW              4352            /* 1088 pixels: the next multiple of 64 bytes */

extern void MiniIOMobileFramebufferShow(const uint8_t *pixels, uint32_t width, uint32_t height, uint32_t row_bytes);

extern void MiniIOMobileFramebufferPanel(uint32_t *width, uint32_t *height);

static void
ring_fill(uint32_t top, uint32_t bottom, uint32_t red, uint32_t green, uint32_t blue)
{
	ring_register(GRAS_2D_DST_TL, top << 16);
	ring_register(GRAS_2D_DST_BR, (TARGET_WIDTH - 1) | (bottom - 1) << 16);
	ring_register(RB_2D_SRC_SOLID_C0, red);         /* a register for each part of the colour, 0 to 255 */
	ring_register(RB_2D_SRC_SOLID_C0 + 1, green);
	ring_register(RB_2D_SRC_SOLID_C0 + 2, blue);
	ring_register(RB_2D_SRC_SOLID_C0 + 3, 255);
	ring_register(RB_2D_BLIT_CNTL, BLIT_SOLID_8888);
	ring_register(GRAS_2D_BLIT_CNTL, BLIT_SOLID_8888);
	ring_register(SP_2D_DST_FORMAT, 1 | FORMAT_8888 << 3 | 0xfu << 12);
	ring_register(RB_2D_PIXEL_CNTL, 0);
	ring_register(RB_2D_DST_INFO, DST_BGRA_LINEAR);
	ring_register(RB_2D_DST, CORE_TARGET_ADDRESS);
	ring_register(RB_2D_DST + 1, 0);
	ring_register(RB_2D_DST_PITCH, TARGET_ROW >> 6);
	ring_command(CP_WAIT_FOR_IDLE, 0);
	ring_command(CP_BLIT, 1);
	ring(3);                                /* "scale": the 2D engine's one operation */
}

static bool
step_frame(void)
{
	const volatile uint8_t *pixel;
	uint32_t height = TARGET_HEIGHT, width = TARGET_WIDTH;
	uint32_t last;

	if (!cx_ready() || !core_runs) {
		return false;
	}
	if (adreno_gen7()) {
		MiniIOMobileFramebufferPanel(&width, &height);
		if (width != TARGET_WIDTH || height <= 1600 || height > 4096) {
			printf("adreno: %u: unsupported diagnostic framebuffer size %ux%u\n", step, width, height);
			return false;
		}
	}
	last = height - 1;
	announce("make a picture's worth of memory for the 3D core and have it fill three bands of colour");
	if (!block_new(&core_space, &core_target, CORE_TARGET_ADDRESS, TARGET_ROW * height, PTE_CORE)) {
		return false;
	}
	/* tables that the SMMU has in use have grown: it has not seen these addresses, so nothing stale to forget */
	for (uint32_t i = 0; i < core_space.table_count; i++) {
		to_memory((vm_offset_t)core_space.tables[i].table, 4096);
	}
	if (!adreno_gen7()) {
		ring_command(CP_SET_MARKER, 1);
		ring(12);                               /* "2D blits follow" */
		ring_register(RB_CCU_CNTL, 0x10000004); /* Mesa's for this GPU when it draws straight into memory */
	}
	ring_fill(0, 800, 255, 128, 0);         /* orange */
	ring_fill(800, 1600, 255, 255, 255);
	ring_fill(1600, height, 0, 128, 255);
	if (adreno_gen7()) {
		ring_command(CP_EVENT_WRITE, 1);
		ring(EVENT_FLUSH_COLOR);
		ring_command(CP_EVENT_WRITE, 4);
		ring(EVENT_CACHE_CLEAN | EVENT_WRITE_ENABLED);
		ring(CORE_SCRATCH_ADDRESS + 16);
		ring(0);
		ring(0x0d0e0d0e);
	} else {
		/*
		 * What it has drawn out of its caches into memory. Each of the two events is followed by an
		 * address and a word that the core writes there when it is done (Linux's a6xx_submit; Mesa's
		 * tu6_emit_event_write: the events named ..._TS): the core takes those three words whether
		 * they are there or not.
		 */
		ring_command(CP_EVENT_WRITE, 4);
		ring(EVENT_FLUSH_COLOR);
		ring(CORE_SCRATCH_ADDRESS + 32);
		ring(0);
		ring(0x0c0c0c0c);
		ring_command(CP_EVENT_WRITE, 4);
		ring(EVENT_CACHE_FLUSH);
		ring(CORE_SCRATCH_ADDRESS + 16);
		ring(0);
		ring(0x0d0e0d0e);
	}
	ring_command(CP_WAIT_FOR_IDLE, 0);
	if (!ring_run("fill a picture")) {
		return false;
	}
	to_memory(core_scratch.memory, 64);
	if (adreno_gen7()) {
		uint32_t fence = ((volatile uint32_t *)core_scratch.memory)[4];

		printf("adreno: %u: cache clean wrote %#x (expected 0xd0e0d0e)\n", step, fence);
		if (fence != 0x0d0e0d0e) {
			return false;
		}
	} else {
		printf("adreno: %u: the words it writes when its caches are in memory: %#x, %#x (told: 0xc0c0c0c, 0xd0e0d0e)\n", step,
		    ((volatile uint32_t *)core_scratch.memory)[8], ((volatile uint32_t *)core_scratch.memory)[4]);
	}
	to_memory(core_target.memory, core_target.size);
	pixel = (const volatile uint8_t *)core_target.memory;
	printf("adreno: %u: the picture's first pixel is %02x %02x %02x %02x (blue green red alpha; told: 00 80 ff ff), one in "
	    "the middle %02x %02x %02x %02x, one in the last row %02x %02x %02x %02x\n", step, pixel[0], pixel[1], pixel[2],
	    pixel[3], pixel[1200 * TARGET_ROW + 2160], pixel[1200 * TARGET_ROW + 2161], pixel[1200 * TARGET_ROW + 2162],
	    pixel[1200 * TARGET_ROW + 2163], pixel[last * TARGET_ROW + 4316], pixel[last * TARGET_ROW + 4317],
	    pixel[last * TARGET_ROW + 4318], pixel[last * TARGET_ROW + 4319]);
	const volatile uint32_t *top_pixel = (const volatile uint32_t *)pixel;
	const volatile uint32_t *middle_pixel = (const volatile uint32_t *)(pixel + 1200 * TARGET_ROW + 2160);
	const volatile uint32_t *last_pixel = (const volatile uint32_t *)(pixel + last * TARGET_ROW + 4316);
	bool correct = adreno_gen7() ?
	    *top_pixel == 0xffff8000 && *middle_pixel == 0xffffffff && *last_pixel == 0xff0080ff :
	    (*top_pixel & 0xffffff) != 0 && (*middle_pixel & 0xff) != 0 && (*last_pixel & 0xffffff) != 0;
	if (!correct) {
		printf("adreno: %u: the picture is not what the 3D core was told to draw\n", step);
		return false;
	}
	MiniIOMobileFramebufferShow((const uint8_t *)core_target.memory, width, height, TARGET_ROW);
	printf("adreno: %u: A PICTURE DRAWN BY THE GPU IS ON THE PANEL: orange, white, blue from the top\n", step);
	return true;
}

/* ---- the way back ------------------------------------------------------------------------------------- */

/*
 * Nothing of the GPU block may outlive the kernel that started it: the memory its SMMU context
 * points into is the next kernel's to use. In the order of Linux's a6xx_gmu_shutdown: the 3D
 * core given back, the GMU told to drop its votes ("slumber") and stopped, its RPMh channel put
 * to sleep; then the processor into reset and its stream sent nowhere.
 */
/*
 * The 3D core's own power switch is the GMU's to operate. Where the GMU is gone and has left it
 * on (it is in reset; it did not answer when told to slumber), the switch is turned off from
 * here (vendor's a6xx_gmu_suspend): a core that keeps its power while the rest of the block
 * loses it is found by the next start as the last one left it, in the middle of things.
 */
static void
gx_off(void)
{
	uint32_t gx = get(&gpucc, "gx_gdscr", GPUCC_GX_GDSCR);

	if (gx & GDSC_POWER_ON) {
		put(&gpucc, "gx_gdscr", GPUCC_GX_GDSCR, gx | GDSC_SW_COLLAPSE);
		wait_for(&gpucc, GPUCC_GX_GDSCR, GDSC_POWER_ON, 0, 100);
		get(&gpucc, "gx_gdscr", GPUCC_GX_GDSCR);
	}
}

/* What step 4 does when it finds the GPU block running: see there. Nothing here has been set up by this kernel. */
/* A clock of the GPU block running: its control register says on, and the clock is not said to be off */
static bool
gpucc_running(uint32_t cbcr)
{
	return (rd(gpucc.base + cbcr) & (CBCR_ENABLE | CBCR_OFF)) == CBCR_ENABLE;
}

/* The register bus's clock, whose control register says nothing on this phone: measured, as cx_ready() does */
static bool
ahb_running(void)
{
	uint32_t hz = measure_quietly(GPUCC_DEBUG_AHB);

	return hz != MEASURE_FAILED && hz >= 1000000;
}

static void
stale_stop(void)
{
	/*
	 * (the GMU, the RSCC and the SMMU are written only while their clocks run: a kernel that stopped before its step 5,
	 * or failed in it, leaves CX on with them off -- and a register of a block whose clock is off hangs the bus. Then CX
	 * alone is switched off: a GMU without its clock does not run anyway.)
	 */
	if (!gpucc_running(GPUCC_CX_GMU_CBCR) || !gpucc_running(GPUCC_HUB_AON_CBCR) || !ahb_running()) {
		printf("adreno: %u: the GMU's clocks are off: the GMU, the RSCC and the SMMU are not touched, CX alone switched off\n",
		    step);
		put(&gpucc, "cx_gdscr", GPUCC_CX_GDSCR, rd(gpucc.base + GPUCC_CX_GDSCR) | GDSC_SW_COLLAPSE);
		for (int i = 0; i < 1000 && cx_is_on(); i++) {
			sleep_us(100);
		}
		get(&gpucc, "cx_gdscr", GPUCC_CX_GDSCR);
		return;
	}
	need(&gmu);
	need(&rscc);
	put(&gmu, "cm3_sysreset", GMU_CM3_SYSRESET, 1);
	gx_off();
	if (rd(rscc.base + RSCC_SEQ_MEM_0_DRV0) == 0xeaaae5a0 && !(rd(rscc.base + RSCC_RSC_STATUS0_DRV0) & RSCC_ASLEEP)) {
		put(&gmu, "rscc_control_req", GMU_RSCC_CONTROL_REQ, 1);
		wait_for(&rscc, RSCC_RSC_STATUS0_DRV0, RSCC_ASLEEP, RSCC_ASLEEP, 100);
		get(&rscc, "rsc_status0_drv0", RSCC_RSC_STATUS0_DRV0);
		put(&gmu, "rscc_control_req", GMU_RSCC_CONTROL_REQ, 0);
	}
	if (smmu_layout()) {
		for (uint32_t match = 0; match < 3; match++) {
			put(&smmu, "smr", SMMU_SMR(match), 0);
			put(&smmu, "s2cr", SMMU_S2CR(match), SMMU_S2CR_FAULT);
			put(&smmu, "cb sctlr", (smmu_pages + match) * smmu_page + SMMU_CB_SCTLR, 0);
		}
	}
	put(&gpucc, "cx_gdscr", GPUCC_CX_GDSCR, rd(gpucc.base + GPUCC_CX_GDSCR) | GDSC_SW_COLLAPSE);
	for (int i = 0; i < 1000 && cx_is_on(); i++) {
		sleep_us(100);
	}
	get(&gpucc, "cx_gdscr", GPUCC_CX_GDSCR);
	get(&gpucc, "cx_hw_ctrl", GPUCC_CX_HW_CTRL);
}

/*
 * The GPU block's bus interface is told to let what is under way finish and to start nothing
 * more (Linux's a6xx_bus_clear_pending_transactions). (Without it, a core whose SMMU context is
 * taken away under a draw leaves the SMMU waiting for good, and the CX half cannot be switched
 * off any more: only a restart of the phone gets the GPU back.)
 * `for_good`: the 3D core may be in the middle of a frame and nobody will tell it to stop (a
 * panic; a core that does not come to rest): its own side is halted too, and all of it stays
 * halted, so that nothing of it reaches memory after this, whatever becomes of its tables.
 * Otherwise the halt is lifted again at once, as Linux does: the GMU reaches its memory through
 * the same interface, and one that cannot read its messages does not answer "slumber".
 */
static bool
core_bus_halt(bool for_good)
{
	bool acknowledged = true;

	/* (each acknowledgement waited for 100 ms at most, by the clock -- also with interrupts off, on a run's way back) */
	if (for_good) {
		wr(gpu.base + RBBM_GBIF_HALT, 1);
		for (int i = 0; i < 10000 && !(rd(gpu.base + RBBM_GBIF_HALT_ACK) & 1); i++) {
			spin_us(10);
		}
		acknowledged &= (rd(gpu.base + RBBM_GBIF_HALT_ACK) & 1) != 0;
	}
	wr(gbif.base + GBIF_HALT, 1);
	for (int i = 0; i < 10000 && !(rd(gbif.base + GBIF_HALT_ACK) & 1); i++) {
		spin_us(10);
	}
	wr(gbif.base + GBIF_HALT, 2);
	for (int i = 0; i < 10000 && !(rd(gbif.base + GBIF_HALT_ACK) & 2); i++) {
		spin_us(10);
	}
	acknowledged &= (rd(gbif.base + GBIF_HALT_ACK) & 3) == 3;
	if (!for_good) {
		wr(gbif.base + GBIF_HALT, 0);
	}
	return acknowledged;
}

static bool core_stuck;                 /* the 3D core has not finished what it was given, and is not waited for */
/*
 * The A730's hang recovery (gpu_recover_a730()): the block is taken down as Linux's a6xx_gmu_force_off() does for a GMU
 * that has hung (a6xx_gmu.c, also the A7xx's): the core's bus halted for good, the core's own half reset, the GMU's
 * processor reset -- and none of the GMU's handshakes asked for first, neither its idle state nor "slumber", which a
 * GMU with a core busy for good does not give.
 */
static bool gpu_forcing;
#define RBBM_SW_RESET_CMD       GPU_WORD(0x0043)        /* a6xx.xml (also the A7xx's); 1 holds the 3D core's own half (GX) in reset */

static bool gpu_gx_lost;                /* the 3D core's half found without power or clock: gx_on() */

static bool
gpu_block_suspend(bool runtime)
{
	/* A730 PREPARE_SLUMBER needs a valid performance entry and DDR index. */
	uint32_t slumber[3] = { 0, adreno_gen7() ? 2u : 0u, adreno_gen7() ? 1u : 0u };
	bool power_off = cx_ours;               /* (also where a step failed before the GMU had its memory: steps 5 to 12) */
	bool ok = true;

	step = 0;
	newest_step = ~0u;
	if (core_runs && core_is_on && !gpu_gx_lost) {
		/* (what the core looks like when it is given back: a GMU that then does not answer may have its reasons here) */
		if (!runtime) {
			printf("adreno: %u: the 3D core before it is stopped: status %#x, interrupts %#x, ring read up to %u of %u; the GMU "
			    "sees it busy: %#x\n", step, rd(gpu.base + RBBM_STATUS), rd(gpu.base + RBBM_INT_0_STATUS),
			    rd(gpu.base + CP_RB_RPTR), ring_at, rd(gmu.base + GMU_AO_GPU_CX_BUSY_STATUS));
		}
		core_bus_halt(core_stuck);
		if (!runtime) {
			printf("adreno: %u: the GPU block's bus has been halted%s (rbbm_gbif_halt_ack %#x, gbif halt_ack %#x)\n", step,
			    core_stuck ? ", the 3D core's side too, and stays so" : " and let go again", rd(gpu.base + RBBM_GBIF_HALT_ACK),
			    rd(gbif.base + GBIF_HALT_ACK));
		}
	}
	if (core_is_on) {
		put(&gmu, "host2gmu_intr_set", GMU_HOST2GMU_INTR_SET, 1u << 31);
		core_is_on = false;
	}
	if (ifpc_config) {
		/*
		 * gpu-ifpc: the keepalive let go (whoever still held it: a step that failed, or the stop's own
		 * gpu_gx_get()), and the GMU's slumber asked for only once it has gone down to its lowest idle state by
		 * itself, power state 3 with the core off: asked any sooner, gen7's firmware refuses it (negroni-dev).
		 */
		boolean_t interrupts = ml_set_interrupts_enabled(FALSE);

		lck_spin_lock(&gpu_gx_lock);
		gx_users = 0;
		wr(gmu.base + GMU_KEEPALIVE, 0);
		lck_spin_unlock(&gpu_gx_lock);
		ml_set_interrupts_enabled(interrupts);
		if (gmu_talks && !gpu_forcing &&
		    (!wait_for(&gmu, GMU_RPMH_POWER_STATE, 0xf, 3, 100) || !wait_for(&gmu, GMU_GX_STATUS, 3, 3, 100))) {
			printf("adreno: %u: gpu-ifpc: the GMU does not go down to its idle state (power state %#x, gx status %#x)\n",
			    step, rd(gmu.base + GMU_RPMH_POWER_STATE), rd(gmu.base + GMU_GX_STATUS));
			ok = false;
		}
	}
	if (gmu_talks && gpu_forcing) {
		gmu_talks = false;                      /* (a6xx_gmu_force_off: no message; the GMU is reset below) */
	}
	if (gmu_talks) {
		if (!hfi_send("\"slumber\"", HFI_PREPARE_SLUMBER, slumber, 3)) {
			ok = false;
		}
		if (!wait_for(&gmu, GMU_AO_GPU_CX_BUSY_STATUS, 1u << 23, 0, 100)) {
			get(&gmu, "ao_gpu_cx_busy_status", GMU_AO_GPU_CX_BUSY_STATUS);
			ok = false;
		}
		get(&gmu, "sptprac_pwr_clk_status", GMU_SPTPRAC_PWR_CLK_STATUS);
		get(&gpucc, "gx_gdscr", GPUCC_GX_GDSCR);
		gmu_talks = false;
	}
	if (gpu_forcing && core_runs) {
		/* a6xx_gmu_force_off: "Reset GPU core blocks", 100 us, before the GMU's processor is halted */
		wr(gpu.base + RBBM_SW_RESET_CMD, 1);
		rd(gpu.base + RBBM_SW_RESET_CMD);
		sleep_us(100);
	}
	if (gmu_runs) {
		put(&gmu, "cm3_sysreset", GMU_CM3_SYSRESET, 1);
		gmu_runs = false;
		gx_off();                               /* (a GMU that has slumbered has done it itself) */
		core_runs = false;                      /* (no register of the 3D core is to be reached from here on) */
	}
	if (zap_is_loaded && !runtime) {
		/* the next kernel loads its own: see step_zap_load(); runtime slumber keeps it authenticated */
		printf("adreno: %u: the zap shader: %s\n", step, zap_unload() ? "TrustZone has given it up" :
		    "TRUSTZONE DOES NOT GIVE IT UP; the next kernel will find it there");
		zap_is_loaded = false;
	}
	/* vendor's a6xx_rscc_sleep_sequence: the GMU's votes in RPMh are dropped, by the always-on sequencer */
	if (rsc_awake && rd(rscc.base + RSCC_SEQ_MEM_0_DRV0) == 0xeaaae5a0) {
		put(&gmu, "rscc_control_req", GMU_RSCC_CONTROL_REQ, 1);
		if (!wait_for(&rscc, RSCC_RSC_STATUS0_DRV0, RSCC_ASLEEP, RSCC_ASLEEP, 100)) {
			printf("adreno: %u: the GMU's RPMh channel does not go to sleep\n", step);
			ok = false;
		}
		get(&rscc, "rsc_status0_drv0", RSCC_RSC_STATUS0_DRV0);
		put(&gmu, "rscc_control_req", GMU_RSCC_CONTROL_REQ, 0);
	}
	rsc_awake = false;
	if (gmu_space_is_on) {
		space_faulted(&gmu_space);
		space_off(&gmu_space, GMU_MATCH);
		gmu_space_is_on = false;
		power_off = true;
	}
	if (second_space_is_on) {
		space_faulted(&second_space);
		space_off(&second_space, SECOND_MATCH);
		second_space_is_on = false;
	}
	if (second_stream_is_on) {
		put(&smmu, "smr", SMMU_SMR(SECOND_MATCH), 0);
		put(&smmu, "s2cr", SMMU_S2CR(SECOND_MATCH), SMMU_S2CR_FAULT);
		second_stream_is_on = false;
	}
	if (core_space_is_on) {
		space_faulted(&core_space);
		space_off(&core_space, CORE_MATCH);
		core_space_is_on = core_runs = false;
	}
	/*
	 * And the CX half off again, as it was when the phone started: the GMU with all it remembers
	 * and the SMMU lose their power, and the next time starts from nothing (vendor's
	 * a6xx_gmu_suspend). The switch takes votes; ours is all this withdraws.
	 */
	if (power_off && gpucc_answers()) {
		put(&gpucc, "cx_gdscr", GPUCC_CX_GDSCR, rd(gpucc.base + GPUCC_CX_GDSCR) | GDSC_SW_COLLAPSE);
		for (int i = 0; i < 1000 && cx_is_on(); i++) {
			sleep_us(100);
		}
		get(&gpucc, "cx_gdscr", GPUCC_CX_GDSCR);
		get(&gpucc, "cx_hw_ctrl", GPUCC_CX_HW_CTRL);
		cx_off = !cx_is_on();
		cx_ours = false;
	}
	/* (and what step 5 turned on in the global controller, once nothing of the GPU's runs: as the phone's start leaves it) */
	if (cx_off) {
		/*
		 * In slumber all of them, the boot loader's too, as a6xx_gmu_suspend's clk_bulk_disable: left on, gpu_memnoc_gfx
		 * ran with the GPU collapsed and kept CX up through the SoC's sleep (negroni-dev, POWER-COLLAPSE-PLAN.md 5e);
		 * step_clocks() turns them on again at the resume, as ours.
		 */
		if (runtime) {
			gcc_ours.ddrss = gcc_ours.snoc = gcc_ours.memnoc = gcc_ours.pll_vote = true;
		}
		if (gcc_ours.ddrss) {
			put(&gcc, "ddrss_gpu_axi", GCC_DDRSS_GPU_AXI_CBCR, rd(gcc.base + GCC_DDRSS_GPU_AXI_CBCR) & ~CBCR_ENABLE);
		}
		if (gcc_ours.snoc) {
			put(&gcc, "gpu_snoc_dvm_gfx", GCC_GPU_SNOC_DVM_GFX_CBCR, rd(gcc.base + GCC_GPU_SNOC_DVM_GFX_CBCR) & ~CBCR_ENABLE);
		}
		if (gcc_ours.memnoc) {
			put(&gcc, "gpu_memnoc_gfx", GCC_GPU_MEMNOC_GFX_CBCR, rd(gcc.base + GCC_GPU_MEMNOC_GFX_CBCR) & ~CBCR_ENABLE);
		}
		if (gcc_ours.pll_vote) {
			put(&gcc, "pll votes", GCC_PLL_VOTE, rd(gcc.base + GCC_PLL_VOTE) & ~GCC_PLL_VOTE_GPU_DIV);
		}
		bzero(&gcc_ours, sizeof(gcc_ours));
	}
	core_runs = false;
	return ok && cx_off && !(rd(gpucc.base + GPUCC_GX_GDSCR) & GDSC_POWER_ON);
}

static void
gpu_block_stop(void)
{
	(void)gpu_block_suspend(false);
}

/*
 * The same when there is no time for asking: the kernel is on its way back to the loader (the
 * end of a run, a panic). Only the two writes that keep the GMU out of memory that is no longer
 * its to use.
 */
static void gpu_irq_quiesce(void);

void
hakios_adreno_quiesce(void)
{
	__atomic_store_n(&power_quiescing, 1, __ATOMIC_RELEASE);
	gpu_irq_quiesce();
	if (cx_off) {
		return;
	}
	if (gmu_runs) {
		wr(gmu.base + GMU_CM3_SYSRESET, 1);
		gmu_runs = false;
	}
	if (core_runs) {
		/*
		 * (only while the 3D core has its power: a stop that a panic cut short after gx_off() leaves core_runs set, and a
		 * register of a block whose power is off hangs the bus)
		 */
		if (rd(gpucc.base + GPUCC_GX_GDSCR) & GDSC_POWER_ON) {
			core_bus_halt(true);
		}
		core_runs = false;
	}
	/*
	 * (each stream's match taken away and its stream sent to fault, as space_off() does: a context with its SCTLR alone
	 * cleared is one whose translation is skipped, and what the core or the GMU still writes would go to the physical
	 * memory its addresses name -- somebody else's after the run)
	 */
	if (gmu_space_is_on) {
		wr(smmu.base + SMMU_SMR(GMU_MATCH), 0);
		wr(smmu.base + SMMU_S2CR(GMU_MATCH), SMMU_S2CR_FAULT);
		wr(smmu.base + smmu_context(&gmu_space) + SMMU_CB_SCTLR, 0);
		gmu_space_is_on = false;
	}
	/* (the core's second stream goes through context 0 too: sent to fault before that context stops translating) */
	if (second_stream_is_on) {
		wr(smmu.base + SMMU_SMR(SECOND_MATCH), 0);
		wr(smmu.base + SMMU_S2CR(SECOND_MATCH), SMMU_S2CR_FAULT);
		second_stream_is_on = false;
	}
	if (core_space_is_on) {
		wr(smmu.base + SMMU_SMR(CORE_MATCH), 0);
		wr(smmu.base + SMMU_S2CR(CORE_MATCH), SMMU_S2CR_FAULT);
		wr(smmu.base + smmu_context(&core_space) + SMMU_CB_SCTLR, 0);
		core_space_is_on = false;
	}
	if (second_space_is_on) {
		wr(smmu.base + SMMU_SMR(SECOND_MATCH), 0);
		wr(smmu.base + SMMU_S2CR(SECOND_MATCH), SMMU_S2CR_FAULT);
		wr(smmu.base + smmu_context(&second_space) + SMMU_CB_SCTLR, 0);
		second_space_is_on = false;
	}
}

/* ---- the GPU kept on, for the system to draw with --------------------------------------------------- */

/*
 * With boot-arg adreno_keep=1 the steps are not undone: the GPU block stays as step 21 leaves it,
 * the 3D core powered and taking commands, and the service HakiosGPU (iokit/Kernel/BoardGPU.cpp)
 * hands it to programs through the interface of Linux's msm driver, which is what Mesa's
 * freedreno speaks. That file keeps the buffers and the clients; what is the GPU's is here:
 * addresses in the 3D core's SMMU context, the ring, and the word by which the core says how
 * far it has got (a "fence": a submission's number, written by the core when it is through
 * with it). The caller holds one lock around all of these.
 *
 * Boot-arg gpu_recover=1 (on the A730 without it; gpu_recover=0 off): a submission the core never finishes does not
 * cost the rest of the run. The core's own half is reset and started again, and what was outstanding is given up
 * (hakios_gpu_recover() below, which says what is done and which source says so). Without it
 * such a submission is only reported, and the GPU stays stopped. On the A730 (gen7) it is on
 * unless gpu_recover=0, and is the whole block powered down and up again, as Linux does it for
 * a GMU of its own (gpu_recover_a730()); the power worker also looks for a core that has stopped
 * when nobody waits for it (gpu_hangcheck(): 2 s without progress).
 */
#define GPU_CHIP_ID             (gpu_profile ? (uint64_t)gpu_profile->chip_id : 0x06030500ull)
#define GPU_ADDRESSES_START     0x20000000ull   /* above everything the steps use; below 4 GB, as Linux keeps them */
#define GPU_ADDRESSES_SIZE      0xe0000000ull
#define GPU_BV_FENCE_AT         0x50            /* BV completes before BR signals the client fence */
#define GPU_FENCE_AT            0x40            /* in the scratch page */
#define GPU_TIMES_AT            0x400           /* ... and when the core began and ended each of its last submissions */
#define GPU_TIMES               64
#define CP_ALWAYS_ON_COUNTER    0x0980          /* ticks of the 19.2 MHz crystal, 64 bits: for the core to read itself */
#define CP_REG_TO_MEM           0x3e
#define CP_SCRATCH_REG2         0x0885
#define CP_IB1_BASE             GPU_WORD(0x0928)
#define CP_IB1_REM_SIZE         GPU_WORD(0x092a)
#define CP_IB2_BASE             GPU_WORD(0x092b)
#define CP_IB2_REM_SIZE         GPU_WORD(0x092d)
#define CP_INDIRECT_BUFFER      0x3f
#define EVENT_INVALIDATE_DEPTH  0x18
#define EVENT_INVALIDATE_COLOR  0x19
/* and, for a core that has stopped answering (gpu_recover=1: hakios_gpu_recover() below) */
#define RBBM_INT_CLEAR_CMD      GPU_WORD(0x0037)        /* the bits of rbbm_int_0_status written here are forgotten */
#define GMU_PWR_COL_KEEPALIVE   GMU_WORD(0x50c3)        /* a6xx_gmu.xml; 1: the GMU keeps the core powered, whatever it makes of it */
#define GMU_AHB_FENCE_STATUS_CLR GMU_WORD(0x9314)       /* the bits of ahb_fence_status written here are forgotten */
#define GPU_RECOVERIES          64                      /* at most in one run: a program that hangs every submission fills no log with this */

static bool gpu_kept;
static bool dcvs_running;               /* gpu-dcvs: the speed follows the load (hakios_gpu_dcvs_start() below) */
static void gpu_dcvs_submitted(void);
static void gpu_dcvs_done(const struct adreno_sent *sent, uint64_t begin, uint64_t end);
static void gpu_dcvs_sent(uint32_t who);
static void gpu_dcvs_stop(void);
static uint32_t gpu_fence;              /* the number of the last submission */
static uint32_t gpu_timed;              /* ... of the last whose times have been added up */
static uint64_t gpu_ticks;              /* how long the core has worked on the submissions added up */
static uint32_t gpu_timed_count;
static uint32_t gpu_timed_by[7];        /* ... how many of them under 0.1, 0.25, 0.5, 1, 2, 4 ms, and longer */
static struct adreno_sent gpu_sent[GPU_TIMES];  /* those submissions as they were given: whose, when, at what speed */
static struct adreno_usage gpu_ws;      /* the window server's, since last asked (hakios_gpu_window_server()) */
static uint32_t gpu_exact = 1;          /* boot-arg gpu_exact=0: the core does not wait to be idle before it notes the time */
static uint32_t gpu_recover;            /* boot-arg gpu_recover=1: a core that has stopped answering is reset and given work again */
static uint32_t gpu_recoveries;         /* ... and how many times that has been done in this run */
static uint32_t gpu_recover_failures;   /* ... tried and did not work (the GPU is then given up: gpu_lost) */
static uint64_t gpu_recover_us;         /* the last one's length */
static uint64_t gpu_given_up;           /* submissions given up as done by them */
static uint32_t gpu_hangchecks;         /* of them, started by gpu_hangcheck() (nobody was waiting) */
static uint32_t gpu_faults;             /* looks that found the 3D core refused an address (gpu_fault_look()) */
#define GPU_FAULTS_SAID         32              /* the first of them said in the log; the rest counted */
static bool gpu_lost;                   /* a recovery did not work: nothing more is taken */
struct adreno_hang {                    /* gpu_hangcheck()'s: what was last seen of the oldest submission outstanding */
	uint32_t seen;                  /* the fence word */
	uint64_t place;                 /* where in its commands the command processor was (0: not looked at yet) */
	uint64_t since;                 /* ... and since when neither has moved (0: nothing outstanding) */
	uint64_t began;                 /* since when that submission has been the oldest */
};
static struct adreno_hang gpu_hang;
#define GPU_HANG_NS             2000000000ull   /* no progress for so long */
#define GPU_HANG_LONGEST_NS     10000000000ull  /* one submission for so long, whatever its progress: nobody else draws meanwhile */
#define GPU_HANG_LOOK_NS        500000000ull    /* one outstanding for so long is looked at closer (registers are read) */
uint32_t gpu_log;                       /* boot-arg gpu_log=1: a line for every submission and the time the core spent on it */
extern void hakios_tl(const char *format, ...) __printflike(1, 2);
static struct {
	uint64_t start, size;
} gpu_free[1024];                       /* the addresses not in use, in order */
static unsigned gpu_free_count;

/*
 * ---- the 3D core's addresses, and who owns them -------------------------------------------
 *
 * There is one address space for everything the 3D core reads and writes: context 0 of the
 * GPU's SMMU, 39 bits of it, three levels of 4K pages, made by step 18 (core_space above).
 * Below GPU_ADDRESSES_START the steps put their own blocks at constants of their own -- the
 * ring at 0x01000000, the microcode at 0x01100000, the scratch page at 0x01200000, the test's
 * target at 0x10000000 -- and those are constants and not allocations: there is one of each
 * for the whole run. From GPU_ADDRESSES_START up the addresses are handed out a buffer at a
 * time by hakios_gpu_address() out of gpu_free, which is this driver's whole allocator: a
 * list of what is not in use, lowest first, first fit, coalesced when given back.
 *
 * That division of labour is Linux's msm, not an invention here. There the kernel picks an
 * address out of a drm_mm when a buffer is first asked about and keeps it in the object until
 * the object goes (msm_gem_get_iova -> get_vma_locked), and userspace only asks:
 * MSM_INFO_GET_IOVA. Mesa's freedreno does exactly that and nothing else -- fd_bo_init_common
 * sets bo->iova from msm_bo_iova(), one GEM_INFO call per buffer -- so the kernel is the
 * allocator for both of this port's consumers and neither of them fights it.
 *
 * One thing to know before anything is built on these addresses: there is one space, so an
 * address is the same memory in every program. That is what makes an argument buffer possible
 * at all -- a buffer of addresses means something wherever it is read -- and it is also why
 * one program's shader can reach another's buffers by naming an address it was never given.
 * Nothing here can check an address a shader computes; only page tables of the client's own
 * could, and there is one context for everybody (space_on() above, context 0).
 *
 * boot-arg gpu_va:
 *   0 (the default)  as it has always been. Addresses packed one allocation after another,
 *                    and VA_START/VA_SIZE not answered.
 *   1                VA_START and VA_SIZE answered, and the space's state printed with the
 *                    other GPU numbers. Not one address changes.
 *   2               ... and a granule of addresses left unmapped after every buffer, so that a
 *                    read or a write that runs off the end of one buffer falls into nothing and
 *                    the SMMU says so with the address (space_faulted()) instead of landing
 *                    silently in whatever buffer was made next. This is for argument buffers
 *                    above all: there the GPU dereferences an address that a program wrote into
 *                    memory, and a wrong address is otherwise indistinguishable from wrong data.
 *                    Every address moves, so it is not the default.
 *
 * Why VA_START and VA_SIZE are behind the arg rather than always answered: in msm they mean
 * "this space is yours to place buffers in", and msm refuses them outright to a client that
 * does not have page tables of its own (adreno_gpu.c, adreno_get_param: -EINVAL when
 * ctx->aspace == gpu->aspace). Here every client is in the one context 0, so the honest
 * default is msm's refusal; with the arg they are answered as what they are here, which is
 * the range the kernel allocates out of -- a number to size a heap or maxBufferLength against,
 * not a licence to place anything. Nothing in Mesa is affected either way: freedreno asks
 * VA_SIZE only at drm version 9 and up (FD_VERSION_VA_SIZE), and components/metal/tools/mesa/darwin-drm says 1.7.
 */
uint32_t gpu_va;                        /* boot-arg gpu_va: 0 as before, 1 describe, 2 also guard */
#define GPU_ADDRESS_GRANULE     0x10000ull      /* what one allocation is rounded up to */
static uint64_t gpu_va_used;            /* addresses handed out and not given back */
static uint32_t gpu_va_live;            /* ... to how many buffers */
static unsigned gpu_va_holes;           /* the most entries of gpu_free ever in use at once */
static uint64_t gpu_va_lost;            /* given back, and gpu_free had no room to remember it */
static uint32_t gpu_va_refused;         /* allocations that found no run long enough */

/*
 * How many addresses a buffer of so many bytes takes. Both ends of the allocator use this, so
 * the guard is part of the allocation and not a hole left between two: a buffer given back
 * returns its guard with it and the free list coalesces exactly as it did without the arg.
 * A hole per live buffer would instead fill the 1024 entries and start losing addresses.
 */
static uint64_t
gpu_address_span(uint64_t size)
{
	uint64_t span = (size + (GPU_ADDRESS_GRANULE - 1)) & ~(GPU_ADDRESS_GRANULE - 1);

	return gpu_va >= 2 ? span + GPU_ADDRESS_GRANULE : span;
}

extern void HakiosGPUStart(void);
extern void HakiosGPUStop(void);       /* takes the clients' lock, then calls hakios_gpu_stop() */
static void gpu_block_stop(void);

/*
 * A730 completion IRQ, opt-in. The SoC data supplies its level-high GIC INTID.
 * KGSL gen7_reg.h / adreno_gen7_ringbuffer.c: CACHE_CLEAN_TS bit 20, EVENT_WRITE7
 * IRQ bit 31. Only the final BR fence requests it, after BR has waited for BV.
 * The fence word, not this notification, remains the completion authority.
 */
#define GPU_IRQ_COMPLETION      (1u << 20)
#define GPU_EVENT_IRQ           (1u << 31)
#define GPU_IRQ_MASK            GPU_WORD(0x0038)
#define GPU_IRQ_STORM           20000u          /* maximum interrupts in one second */

uint32_t hakios_gpu_fence_event;                /* address used as a scheduler event; no payload */
static uint32_t gpu_irq_state;                 /* 0 off, 1 armed, 2 disabled after an unsafe/storm IRQ */
static uint32_t gpu_irq_count, gpu_irq_completions, gpu_irq_unexpected, gpu_irq_unsafe, gpu_irq_status;

SYSCTL_DECL(_kern_hakios);
SYSCTL_UINT(_kern_hakios, OID_AUTO, gpu_irq_state, CTLFLAG_RD | CTLFLAG_LOCKED, &gpu_irq_state, 0, "GPU IRQ: 0 off, 1 armed, 2 disabled");
SYSCTL_UINT(_kern_hakios, OID_AUTO, gpu_irq_count, CTLFLAG_RD | CTLFLAG_LOCKED, &gpu_irq_count, 0, "GPU interrupts received");
SYSCTL_UINT(_kern_hakios, OID_AUTO, gpu_irq_completions, CTLFLAG_RD | CTLFLAG_LOCKED, &gpu_irq_completions, 0, "GPU completion interrupts");
SYSCTL_UINT(_kern_hakios, OID_AUTO, gpu_irq_unexpected, CTLFLAG_RD | CTLFLAG_LOCKED, &gpu_irq_unexpected, 0, "GPU unexpected or storm interrupts");
SYSCTL_UINT(_kern_hakios, OID_AUTO, gpu_irq_unsafe, CTLFLAG_RD | CTLFLAG_LOCKED, &gpu_irq_unsafe, 0, "GPU IRQ register access refused");
SYSCTL_UINT(_kern_hakios, OID_AUTO, gpu_irq_status, CTLFLAG_RD | CTLFLAG_LOCKED, &gpu_irq_status, 0, "GPU interrupt status bits observed");

#if defined(GENERIC_GIC_V3_IRQ)
static uint32_t gpu_irq_intid, gpu_irq_old_mask, gpu_irq_period_count;
static uint64_t gpu_irq_period, gpu_irq_second;

extern kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *, uint32_t), void *context);
extern void gic_v3_spi_mask(uint32_t intid);
extern void gic_v3_spi_detach(uint32_t intid);

static void
gpu_irq_arrived(__unused void *context, uint32_t intid)
{
	uint32_t status, i;
	uint64_t now = mach_absolute_time();

	__atomic_fetch_add(&gpu_irq_count, 1, __ATOMIC_RELAXED);
	if (__atomic_load_n(&gpu_irq_state, __ATOMIC_ACQUIRE) != 1) {
		gic_v3_spi_mask(intid);
		return;
	}
	if (now - gpu_irq_period >= gpu_irq_second) {
		gpu_irq_period = now;
		gpu_irq_period_count = 0;
	}
	if (++gpu_irq_period_count > GPU_IRQ_STORM) {
		goto disable;
	}
	/*
	 * KGSL gen7_irq_handler: keep GX reachable, then check the GMU's AHB fence. The keepalive is the threads' too
	 * (gpu_gx_ref(): a count, so that this handler's letting go does not take a thread's away); with gpu-ifpc the
	 * core also has to have come up, power and clock.
	 */
	gpu_gx_ref(true);
	for (i = 0; i < 100 && (rd(gmu.base + GMU_AO_AHB_FENCE_CTRL) != 0 ||
	    (ifpc_config && (rd(gmu.base + GMU_GX_STATUS) & 3))); i++) {
		delay(1);
	}
	if (i == 100 || !(rd(gpucc.base + GPUCC_GX_GDSCR) & GDSC_POWER_ON)) {
		__atomic_fetch_add(&gpu_irq_unsafe, 1, __ATOMIC_RELAXED);
		gpu_gx_ref(false);
		goto disable;
	}
	status = rd(gpu.base + RBBM_INT_0_STATUS);
	__atomic_fetch_or(&gpu_irq_status, status, __ATOMIC_RELAXED);
	/* Leave fault bits for the existing hang report; only completion is enabled by us. */
	if (status & GPU_IRQ_COMPLETION) {
		wr(gpu.base + RBBM_INT_CLEAR_CMD, GPU_IRQ_COMPLETION);
		hakios_barrier();
		__atomic_fetch_add(&gpu_irq_completions, 1, __ATOMIC_RELAXED);
	}
	gpu_gx_ref(false);
	if (!(status & GPU_IRQ_COMPLETION)) {
		goto disable;
	}
	thread_wakeup((event_t)&hakios_gpu_fence_event);
	return;
disable:
	gic_v3_spi_mask(intid);
	__atomic_store_n(&gpu_irq_state, 2, __ATOMIC_RELEASE);
	__atomic_fetch_add(&gpu_irq_unexpected, 1, __ATOMIC_RELAXED);
	thread_wakeup((event_t)&hakios_gpu_fence_event);
}
#endif

bool
hakios_gpu_irq_active(void)
{
	return __atomic_load_n(&gpu_irq_state, __ATOMIC_ACQUIRE) == 1;
}

static void
gpu_irq_start(void)
{
	uint32_t enabled = 0;

	/* gpu_irq=1: A730 final-fence interrupt and counters; default keeps the old path. */
	PE_parse_boot_argn("gpu_irq", &enabled, sizeof(enabled));
	if (!enabled || !adreno_gen7()) {
		return;
	}
#if defined(GENERIC_GIC_V3_IRQ)
	uint32_t intid = hakios_board()->adreno.interrupt;

	if (intid < 32 || intid > 1019) {
		printf("adreno: GPU completion IRQ has no board INTID; polling retained\n");
		return;
	}
	nanoseconds_to_absolutetime(NSEC_PER_SEC, &gpu_irq_second);
	gpu_irq_old_mask = rd(gpu.base + GPU_IRQ_MASK);
	wr(gpu.base + GPU_IRQ_MASK, 0);
	wr(gpu.base + RBBM_INT_CLEAR_CMD, GPU_IRQ_COMPLETION);
	hakios_barrier();
	/* attach enables the GIC line: handler state and device masking must be ready first. */
	__atomic_store_n(&gpu_irq_state, 1, __ATOMIC_RELEASE);
	if (gic_v3_spi_attach(intid, false, gpu_irq_arrived, NULL) != KERN_SUCCESS) {
		__atomic_store_n(&gpu_irq_state, 0, __ATOMIC_RELEASE);
		wr(gpu.base + GPU_IRQ_MASK, gpu_irq_old_mask);
		printf("adreno: GPU completion IRQ attach failed; polling retained\n");
		return;
	}
	gpu_irq_intid = intid;
	wr(gpu.base + GPU_IRQ_MASK, GPU_IRQ_COMPLETION);
	hakios_barrier();
	if (!quiet) {
		printf("adreno: GPU completion IRQ armed on GIC INTID %u\n", intid);
	}
#else
	printf("adreno: GPU completion IRQ needs GICv3; polling retained\n");
#endif
}

/* Panic path: no sleeping, lock acquisition or waiting on a potentially stopped CPU. */
static void
gpu_irq_quiesce(void)
{
#if defined(GENERIC_GIC_V3_IRQ)
	if (gpu_irq_intid != 0) {
		__atomic_store_n(&gpu_irq_state, 0, __ATOMIC_RELEASE);
		gic_v3_spi_mask(gpu_irq_intid);
	}
#endif
}

/* Thread context, before any GX/GMU teardown: detach drains an in-flight handler. */
static void
gpu_irq_stop(void)
{
#if defined(GENERIC_GIC_V3_IRQ)
	if (gpu_irq_intid != 0) {
		gpu_irq_quiesce();
		gic_v3_spi_detach(gpu_irq_intid);
		gpu_irq_intid = 0;
		if (rd(gpucc.base + GPUCC_GX_GDSCR) & GDSC_POWER_ON &&
		    rd(gmu.base + GMU_AO_AHB_FENCE_CTRL) == 0) {
			wr(gpu.base + GPU_IRQ_MASK, gpu_irq_old_mask);
			wr(gpu.base + RBBM_INT_CLEAR_CMD, GPU_IRQ_COMPLETION);
		}
		hakios_barrier();
		thread_wakeup((event_t)&hakios_gpu_fence_event);
	}
#endif
}

/*
 * A run that ends in order -- its time is up, the host asks for the end, five fingers on the
 * screen, a halt: whoever is about to call loader_return() for one of these calls
 * hakios_adreno_stop() first, from a thread that may wait -- gives the GPU back as the steps'
 * own ending does, and the next kernel finds the GPU block as the phone's start leaves it. A
 * panic cannot: it leaves the GPU block running but quiet (hakios_adreno_quiesce()), and the
 * next kernel's step 4 takes it down (stale_stop()). Boot-arg adreno_dirty=1 makes every ending
 * a panic's in this respect, to see that work.
 */
void
hakios_gpu_stop(void)
{
	if (gpu_kept) {
		uint32_t waited = 0;

		gpu_kept = false;                       /* (nothing more is taken) */
		quiet = false;
		if (slumber_asleep || cx_off) {
			gpu_slumber_stop();
			gpu_dcvs_stop();
			if (zap_is_loaded) {
				printf("adreno: 0: the zap shader: %s\n", zap_unload() ? "TrustZone has given it up" :
				    "TRUSTZONE DOES NOT GIVE IT UP; the next kernel will find it there");
				zap_is_loaded = false;
			}
			printf("adreno: the run is about to end: the GPU was already asleep\n");
			thread_wakeup((event_t)&hakios_gpu_fence_event);
			return;
		}
		/*
		 * What the core has been given, it finishes first: told to slumber in the middle of a
		 * frame, the GMU may not answer. Half a second at the most; then its bus is halted
		 * for good, and its power switched off from here.
		 */
		while (!hakios_gpu_done(gpu_fence) && waited < 5000) {
			sleep_us(100);
			waited++;
		}
		core_stuck = !hakios_gpu_done(gpu_fence);
		gpu_slumber_stop();
		gpu_ifpc_stop();                        /* (before the counters are turned off with gpu-dcvs) */
		gpu_dcvs_stop();
		/* (gpu-ifpc: the core up for the rest, which reads and halts it; one that does not come back is not reached) */
		if (!gpu_gx_get()) {
			core_stuck = true;
			core_runs = false;
		}
		gpu_irq_stop();
		printf("adreno: the run is about to end: the GPU is given back (%s after %u us)\n",
		    core_stuck ? "STILL AT WORK" : "it had finished what it was given", 100 * waited);
		gpu_block_stop();
	}
}

void
hakios_adreno_stop(void)
{
	uint32_t dirty = 0;

	if (gpu_kept && !(PE_parse_boot_argn("adreno_dirty", &dirty, sizeof(dirty)) && dirty)) {
		HakiosGPUStop();
	}
}

bool
hakios_gpu_ready(void)
{
	return gpu_kept;
}

/*
 * The 3D core's clock now, as the SoC's frequency counter measures it, in MHz (28 ms, asleep); 0 when the GPU is
 * not up or its core has no power. For board/thermal.c's lines: the core's speed is the GMU's to set, and a GPU
 * slowed by heat is told apart from a slow frame only so.
 */
uint32_t
hakios_adreno_core_mhz(void)
{
	uint32_t hz;

	if (!gpu_kept || !core_is_on) {
		return 0;
	}
	hz = measure(GPUCC_DEBUG_GX_GFX3D);
	return hz == MEASURE_FAILED ? 0 : (hz + 500000) / 1000000;
}

/* The answers to msm's GET_PARAM (Linux's adreno_get_param for this GPU; the numbers are msm_drm.h's). */
bool
hakios_gpu_parameter(uint32_t which, uint64_t *value)
{
	if (gpu_profile == NULL) { return false; }
	switch (which) {
	case 0x01:                              /* GPU_ID: none, the chip ID says it */
	case 0x06:                              /* GMEM_BASE */
	case 0x08:                              /* PP_PGTABLE */
	case 0x09:                              /* FAULTS */
	case 0x0a:                              /* SUSPENDS */
	case 0x11:                              /* RAYTRACING */
		*value = 0;
		return true;
	case 0x02:                              /* GMEM_SIZE */
		*value = gpu_profile->gmem_bytes;
		return true;
	case 0x03:                              /* CHIP_ID, with the speed bin above it */
		*value = GPU_CHIP_ID | (uint64_t)speed_bin << 32;
		return true;
	case 0x04:                              /* MAX_FREQ: with gpu-dcvs, the fastest it may be asked for */
		*value = (dcvs_running ? gpu_profile->speeds[gpu_profile->speed_count - 1].khz : core_khz) * 1000ull;
		return true;
	case 0x05:                              /* TIMESTAMP */
		*value = mach_absolute_time();
		return true;
	case 0x07:                              /* PRIORITIES */
		*value = 1;
		return true;
	case 0x10:                              /* HIGHEST_BANK_BIT */
		*value = gpu_profile->highest_bank_bit;
		return true;
	case 0x12:                              /* UBWC_SWIZZLE */
		*value = 6;
		return true;
	case 0x13:                              /* MACROTILE_MODE */
		*value = 1;
		return true;
	case 0x100:                             /* our own: the core's clock now, kHz (a program's passes compared in cycles) */
		*value = core_khz;
		return true;
	case 0x0e:                              /* VA_START */
	case 0x0f:                              /* VA_SIZE */
		/*
		 * Addresses are ours to give, so without gpu_va these are refused, which is what
		 * Linux's msm does for a client that shares the GPU's own page tables. With the
		 * arg they say what the range the kernel allocates out of is -- see gpu_va above.
		 */
		if (gpu_va == 0) {
			return false;
		}
		*value = which == 0x0e ? GPU_ADDRESSES_START : GPU_ADDRESSES_SIZE;
		return true;
	default:
		return false;
	}
}

/*
 * Addresses for a buffer of so many bytes; 0: none left. The address is the buffer's from here
 * until hakios_gpu_address_free(): nothing moves a live buffer, which is what userspace is
 * promised when it asks MSM_INFO_GET_IOVA once and keeps the answer (as freedreno does).
 *
 * `phys` is where its memory begins and `piece` how much of it lies in one piece from there: the address falls in the same
 * place of a 64 KB, or of 2 MB where there is a piece of that size, as the memory does, or no bigger entry could hold the
 * two (space_shape()). What is taken begins at the 64 KB the address is in; hakios_gpu_address_free() finds it so.
 */
uint64_t
hakios_gpu_address(uint64_t size, uint64_t phys, uint64_t piece)
{
	uint64_t align = GPU_ADDRESS_GRANULE, place, within;

	/*
	 * (a size of 0, or one within a granule of 2^64, made a span of 0: an address given and not taken from the free
	 * list, given again to the next buffer, and its free later a hole of nothing that made the real one's look freed twice)
	 */
	if (size == 0 || size > UINT64_MAX - 2 * GPU_ADDRESS_GRANULE) {
		gpu_va_refused++;
		return 0;
	}
	if (size >= SPACE_2M && piece > PAGE_SIZE) {    /* (a surface's begin a page into the first piece) */
		align = SPACE_2M;
	}
	place = size >= SPACE_64K ? phys & (align - 1) & ~4095ull : 0;
	within = place & (GPU_ADDRESS_GRANULE - 1);
	place -= within;
	size = gpu_address_span(size + within);
	for (int pass = align == GPU_ADDRESS_GRANULE; pass < 2; pass++) {       /* (no such place: any that is long enough) */
		for (unsigned i = 0; i < gpu_free_count; i++) {
			uint64_t before = pass == 0 ? (place - gpu_free[i].start) & (align - 1) : 0;
			uint64_t address = gpu_free[i].start + before, after;

			if (gpu_free[i].size < before || gpu_free[i].size - before < size) {
				continue;
			}
			after = gpu_free[i].size - before - size;
			if (before != 0 && after != 0) {        /* a hole on either side: one entry more */
				if (gpu_free_count == sizeof(gpu_free) / sizeof(gpu_free[0])) {
					continue;
				}
				memmove(&gpu_free[i + 1], &gpu_free[i], (gpu_free_count++ - i) * sizeof(gpu_free[0]));
				gpu_free[i].size = before;
				gpu_free[i + 1].start = address + size;
				gpu_free[i + 1].size = after;
				if (gpu_free_count > gpu_va_holes) {
					gpu_va_holes = gpu_free_count;
				}
			} else if (before != 0) {
				gpu_free[i].size = before;
			} else if (after != 0) {
				gpu_free[i].start = address + size;
				gpu_free[i].size = after;
			} else {
				memmove(&gpu_free[i], &gpu_free[i + 1], (--gpu_free_count - i) * sizeof(gpu_free[0]));
			}
			gpu_va_used += size;
			gpu_va_live++;
			return address + within;
		}
	}
	gpu_va_refused++;
	return 0;
}

void
hakios_gpu_address_free(uint64_t address, uint64_t size)
{
	const uint64_t within = address & (GPU_ADDRESS_GRANULE - 1);
	unsigned at;

	size = gpu_address_span(size + within);
	address -= within;
	for (at = 0; at < gpu_free_count && gpu_free[at].start < address; at++) {
	}
	/* a range that overlaps one that is free already was given back twice: leave the list as it is, instead of merging it into nonsense */
	if ((at > 0 && gpu_free[at - 1].start + gpu_free[at - 1].size > address) ||
	    (at < gpu_free_count && address + size > gpu_free[at].start)) {
		printf("adreno: the addresses %#llx (%#llx bytes) are free already: not given back again\n", address, size);
		return;
	}
	gpu_va_used -= size;
	gpu_va_live--;
	if (at > 0 && gpu_free[at - 1].start + gpu_free[at - 1].size == address) {
		gpu_free[at - 1].size += size;
		if (at < gpu_free_count && address + size == gpu_free[at].start) {
			gpu_free[at - 1].size += gpu_free[at].size;
			memmove(&gpu_free[at], &gpu_free[at + 1], (--gpu_free_count - at) * sizeof(gpu_free[0]));
		}
	} else if (at < gpu_free_count && address + size == gpu_free[at].start) {
		gpu_free[at].start = address;
		gpu_free[at].size += size;
	} else if (gpu_free_count < sizeof(gpu_free) / sizeof(gpu_free[0])) {
		memmove(&gpu_free[at + 1], &gpu_free[at], (gpu_free_count++ - at) * sizeof(gpu_free[0]));
		gpu_free[at].start = address;
		gpu_free[at].size = size;
	} else {
		/*
		 * These addresses are lost: there is no room to remember the hole, and handing
		 * them out again without remembering would hand out somebody's live buffer. It
		 * is counted rather than passed over in silence, because a program that makes
		 * and frees buffers in an order that leaves 1024 holes loses address space
		 * steadily and nothing else would say so.
		 */
		gpu_va_lost += size;
	}
	if (gpu_free_count > gpu_va_holes) {
		gpu_va_holes = gpu_free_count;
	}
}

/*
 * What the 3D core's address space holds, for whoever prints the GPU's numbers (gpu_va=1).
 * `largest` is the longest run of addresses still free -- what the biggest buffer that can
 * still be made is bounded by -- and `most` is the most holes there have ever been at once,
 * which is the distance to the one way this allocator fails: at 1024 it starts losing them.
 */
void
hakios_gpu_space(uint64_t *used, uint32_t *live, uint64_t *largest, unsigned *holes, unsigned *most, uint64_t *lost,
    uint32_t *refused)
{
	*largest = 0;
	for (unsigned i = 0; i < gpu_free_count; i++) {
		if (gpu_free[i].size > *largest) {
			*largest = gpu_free[i].size;
		}
	}
	*used = gpu_va_used;
	*live = gpu_va_live;
	*holes = gpu_free_count;
	*most = gpu_va_holes;
	*lost = gpu_va_lost;
	*refused = gpu_va_refused;
}

/*
 * One 4K page of ours at an address of the 3D core's; after the last of a buffer's, hakios_gpu_mapped(). A page the
 * kernel does not manage (not memory it hands out: a carve-out, or a device's registers) is said, the first few of a
 * run: a 3D core writing where no memory answers would stop the bus behind it, every core of the SoC with it.
 */
extern boolean_t pmap_valid_page(ppnum_t pn);
static unsigned gpu_unmanaged_said;

/*
 * Whether the 3D core can use a program's ordinary memory as it is: through a coherent entry its reads and writes go by
 * the processors' caches, and nothing has to be pushed out of them for it, or thrown away after it (Linux:
 * ADRENO_QUIRK_HAS_CACHED_COHERENT; Qualcomm's driver: ADRENO_IOCOHERENT). Tried on the A730 only; Linux has it for
 * the A635 and the A660 too. kern.hakios.gpu_coherent=0: the buffers made from then on without it.
 */
static unsigned gpu_coherent = 1;

bool
hakios_gpu_coherent(void)
{
	return gpu_coherent != 0 && gpu_profile != NULL && gpu_profile->generation >= 7;
}

bool
hakios_gpu_map(uint64_t address, uint64_t phys, bool read_only, bool coherent)
{
	if (gpu_unmanaged_said < 8 && !pmap_valid_page((ppnum_t)(phys >> PAGE_SHIFT))) {
		gpu_unmanaged_said++;
		printf("adreno: gpu: %#llx mapped to %#llx%s, a page the kernel does not manage\n", address, phys,
		    read_only ? " (read only)" : "");
	}
	return space_map(&core_space, address, phys, PTE_CORE | (read_only ? PTE_READ_ONLY : 0) | (coherent ? PTE_COHERENT : 0));
}

void
hakios_gpu_mapped(uint64_t address, uint64_t size)
{
	space_fold(&core_space, address, size);
	space_commit(&core_space);
}

SYSCTL_DECL(_kern_hakios);
SYSCTL_UINT(_kern_hakios, OID_AUTO, gpu_coherent, CTLFLAG_RW | CTLFLAG_LOCKED, &gpu_coherent, 0,
    "a program's own memory as a GPU buffer: 1 the GPU goes by the processors' caches, 0 they are pushed out for it");
SYSCTL_UINT(_kern_hakios, OID_AUTO, gpu_big_pages, CTLFLAG_RW | CTLFLAG_LOCKED, &hakios_gpu_big_pages, 0,
    "GPU memory in one piece as one entry: 1 of 64 KB, 2 of 2 MB, from the GPU's next wake; 4: new memory asked for in pieces");
SYSCTL_UINT(_kern_hakios, OID_AUTO, gpu_smmu_actlr, CTLFLAG_RW | CTLFLAG_LOCKED, &gpu_smmu_actlr, 0,
    "the GPU SMMU's read-ahead of translations: 4294967295 the board's, 0 as after a reset; from the GPU's next wake");

/* How the 3D core's memory is entered, in pages of 4 KB: for kern.hakios.gpu_pages_state. */
extern uint64_t hakios_pieces_asked, hakios_pieces_without, hakios_pieces_pages[], hakios_pieces_left, hakios_pieces_ticks;

void
hakios_gpu_pages_line(char *line, size_t size)
{
	uint64_t took, got = 0;
	size_t said;
	uint32_t pages = 0, marked = 0, blocks = 0, pieces = 0, beside = 0;

	for (uint32_t i = 0; i < core_space.table_count; i++) {
		const struct gpu_table *t = &core_space.tables[i];
		unsigned run = 0;

		if (t->level != 3) {
			continue;
		}
		if ((*t->entry & PTE_KIND) == PTE_BLOCK) {
			blocks++;
			pages += 512;
			continue;
		}
		for (unsigned p = 0; p <= 512; p++) {
			uint64_t entry = p < 512 ? t->table[p] & ~PTE_CONTIGUOUS : 0;

			if ((entry & 1) == 0 || p == 0 || entry != (t->table[p - 1] & ~PTE_CONTIGUOUS) + 4096) {
				pieces += run >= 16 ? run : 0;
				/* (a piece whose addresses fall beside its memory's 64 KB: none of it can be one entry) */
				beside += run >= 16 && (((t->table[p - 1] & PTE_ADDRESS) >> 12 ^ (p - 1)) & 15) != 0 ? run : 0;
				run = 0;
			}
			run += entry & 1;
			pages += entry & 1;
			marked += p < 512 && (t->table[p] & PTE_CONTIGUOUS) != 0;
		}
	}
	said = scnprintf(line, size, "big %u (in use %u): %u pages, %u in entries of 64K, %u blocks of 2M; %u in pieces of 64K and more, %u of them "
	    "beside; read-ahead %#x (after reset %#x, now %#x)\n", hakios_gpu_big_pages, core_space.folded, pages, marked, blocks, pieces, beside,
	    gpu_smmu_actlr != ~0u ? gpu_smmu_actlr : gpu_profile != NULL ? gpu_profile->smmu_actlr : 0, core_space.actlr_reset,
	    gpu_kept && core_space_is_on ? rd(smmu.base + smmu_context(&core_space) + SMMU_CB_ACTLR) : 0);
	/* the memory asked for in pieces since the start, MB by the size they came in */
	absolutetime_to_nanoseconds(hakios_pieces_ticks, &took);
	for (unsigned order = 0; order <= 21 - PAGE_SHIFT; order++) {
		got += hakios_pieces_pages[order];
	}
	said += scnprintf(line + said, size - said, "pieces: %llu allocations, %llu without, %llu MB:", hakios_pieces_asked,
	    hakios_pieces_without, got >> (20 - PAGE_SHIFT));
	for (unsigned order = 21 - PAGE_SHIFT; order >= 16 - PAGE_SHIFT; order--) {
		said += scnprintf(line + said, size - said, " %u KB %llu,", (unsigned)(PAGE_SIZE >> 10) << order,
		    hakios_pieces_pages[order] >> (20 - PAGE_SHIFT));
	}
	scnprintf(line + said, size - said, " single %llu; %llu pages not used, %llu us in all\n", hakios_pieces_pages[0] >> (20 - PAGE_SHIFT),
	    hakios_pieces_left, took / 1000);
}

bool
hakios_gpu_unmap(uint64_t address, uint64_t size)
{
	uint32_t context = smmu_context(&core_space);

	for (uint64_t offset = 0; offset < size; offset += 4096) {
		space_map(&core_space, address + offset, 0, 0);
	}
	space_commit(&core_space);
	if (!gpu_kept || !core_space_is_on) {
		return true;            /* (the GPU given back or asleep: its SMMU context is off, and resume flushes TLBs) */
	}
	wr(smmu.base + context + SMMU_CB_TLBIASID, core_space.context);
	wr(smmu.base + context + SMMU_CB_TLBSYNC, 1);
	/* (the pages go back to the system once this returns: what the TLB held of them is gone first, 10 ms at most) */
	for (int i = 0; i < 1000 && (rd(smmu.base + context + SMMU_CB_TLBSTATUS) & 1); i++) {
		spin_us(10);
	}
	if (rd(smmu.base + context + SMMU_CB_TLBSTATUS) & 1) {
		printf("adreno: gpu: the SMMU's TLB did not say it had forgotten %#llx..%#llx: the 3D core may yet reach them, and they "
		    "stay its own\n", address, address + size);
		return false;
	}
	return true;
}

/* Memory that the 3D core and a program see without this processor's cache in between: out of that cache. */
void
hakios_gpu_to_memory(void *start, uint64_t size)
{
	to_memory((vm_offset_t)start, size);
}

/*
 * gpu_fair_ms (iokit/Kernel/BoardGPU.cpp): every program but the window server submits once its last submission is done
 * or that many milliseconds have gone by. 30 by default: Maps panned, A/B in one boot (26.11, fair2/fair3), 60.5 -> 65.2
 * frames a second at 2x samples and 42 -> 50.5 at 4x, the frames over 34 ms 52-61 -> 1-9 a stretch -- Maps handed the
 * GPU frame after frame, 71 a second where the window server showed 54, each of the window server's waiting ~30 ms behind
 * them. Boot-arg gpu_fair_ms=N sets it (0: off); sysctl kern.hakios.gpu_fair_ms changes it in a run.
 */
uint32_t hakios_gpu_fair_ms = 30;
SYSCTL_DECL(_kern_hakios);
SYSCTL_UINT(_kern_hakios, OID_AUTO, gpu_fair_ms, CTLFLAG_RW | CTLFLAG_LOCKED, &hakios_gpu_fair_ms, 0,
    "every program but the window server waits for its last GPU submission, at most this many ms (0: off)");

/* Runtime switch for DCVS policy (0: legacy load policy; 1: frame-deadline policy). */
uint32_t hakios_gpu_dcvs_policy = 1;
SYSCTL_UINT(_kern_hakios, OID_AUTO, gpu_dcvs_policy, CTLFLAG_RW | CTLFLAG_LOCKED, &hakios_gpu_dcvs_policy, 0,
    "GPU DCVS policy (1: frame-deadline, 0: load-based)");

/*
 * gpu_turn_us (iokit/Kernel/BoardGPU.cpp, adreno_turn.h): a program's work that would still be worked on when the window
 * server's next frame is due waits for that frame to be given first, until so many microseconds after its time (0: never).
 * Off: with 1000, on the OnePlus 10 Pro, 1 to 10 submissions waited in the interface's steps and three unlocks, and the
 * window server stood behind others' work as long as without (0.7 s in three unlocks, half its submissions, 1.5 ms each:
 * most likely the wallpaper's own full-screen pictures, which are not held back).
 */
uint32_t hakios_gpu_turn_us = 0;
SYSCTL_UINT(_kern_hakios, OID_AUTO, gpu_turn_us, CTLFLAG_RW | CTLFLAG_LOCKED, &hakios_gpu_turn_us, 0,
    "a program's work waits for the window server's next frame until this long after it is due (0: never)");

/*
 * The GPU's programs' buffers given back and kept for the next of the same size (iokit/Kernel/BoardGPU.cpp, struct
 * gpu_kept) are let go once given back longer than this many seconds ago (0: only when their program asks again, as
 * before); sysctl kern.hakios.gpu_kept_seconds. And what every program holds, a line each: sysctl kern.hakios.gpu_memory.
 */
uint32_t hakios_gpu_kept_seconds = 10;
SYSCTL_UINT(_kern_hakios, OID_AUTO, gpu_kept_seconds, CTLFLAG_RW | CTLFLAG_LOCKED, &hakios_gpu_kept_seconds, 0,
    "a GPU buffer kept for its program is let go this many seconds after it was given back (0: never so)");

extern int hakios_gpu_memory_report(char *out, size_t room);

static int
sysctl_gpu_memory SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	const size_t room = 16384;
	char *text = kalloc_data(room, Z_WAITOK | Z_ZERO);
	int n, error;

	if (text == NULL) {
		return ENOMEM;
	}
	n = hakios_gpu_memory_report(text, room);
	error = SYSCTL_OUT(req, text, (size_t)n + 1);
	kfree_data(text, room);
	return error;
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, gpu_memory, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, sysctl_gpu_memory, "A",
    "what each program of the GPU holds: its own buffers, the surfaces it draws into, what it keeps; and the surfaces");

/* How far the 3D core has got. */
bool
hakios_gpu_done(uint32_t fence)
{
	volatile uint32_t *word = (volatile uint32_t *)(core_scratch.memory + GPU_FENCE_AT);

	to_memory((vm_offset_t)word, 4);
	return (int32_t)(*word - fence) >= 0;
}

uint32_t
hakios_gpu_last(void)
{
	return gpu_fence;
}

/* How long the core worked on submission `fence`, in microseconds: 0 when it is not done, or no longer known. */
uint32_t
hakios_gpu_took(uint32_t fence)
{
	volatile uint64_t *times = (volatile uint64_t *)(core_scratch.memory + GPU_TIMES_AT);
	const uint32_t slot = fence % GPU_TIMES;
	uint64_t begin, end;

	if (fence == 0 || gpu_fence - fence >= GPU_TIMES || !hakios_gpu_done(fence)) {
		return 0;
	}
	to_memory((vm_offset_t)&times[2 * slot], 16);
	begin = times[2 * slot];
	end = times[2 * slot + 1];
	return begin != 0 && end > begin && end - begin < 19200000u ? (uint32_t)((end - begin) * 10 / 192) : 0;
}

/* The core is to write down what time it is: at one end of submission `fence`. */
static void
ring_time(uint32_t fence, uint32_t end)
{
	ring_command(CP_REG_TO_MEM, 3);
	ring(CP_ALWAYS_ON_COUNTER | 2u << 18 | 1u << 30);       /* two words, a 64-bit register */
	ring(CORE_SCRATCH_ADDRESS + GPU_TIMES_AT + 16 * (fence % GPU_TIMES) + 8 * end);
	ring(0);
}

/* What the core's always-on counter says now, by the GMU's copy of it (the same count as the ring's CP_REG_TO_MEM). */
static uint64_t
gpu_clock(void)
{
	uint32_t high = rd(gmu.base + GMU_ALWAYS_ON_COUNTER_H), low = rd(gmu.base + GMU_ALWAYS_ON_COUNTER_L);
	uint32_t again = rd(gmu.base + GMU_ALWAYS_ON_COUNTER_H);

	if (again != high) {
		low = rd(gmu.base + GMU_ALWAYS_ON_COUNTER_L);
	}
	return (uint64_t)again << 32 | low;
}

/* Whose the submission just given is (ADRENO_SENT_*; the kernel's own unless said), under the lock it was given with. */
void
hakios_gpu_sent_by(uint32_t fence, uint32_t who)
{
	if (fence != 0 && gpu_sent[fence % GPU_TIMES].fence == fence) {
		gpu_sent[fence % GPU_TIMES].who = who;
		gpu_dcvs_sent(who);
	}
}

/* Add up the times of the submissions the core has finished since this was last done. */
static void
gpu_times(void)
{
	volatile uint64_t *times = (volatile uint64_t *)(core_scratch.memory + GPU_TIMES_AT);
	uint32_t done;

	to_memory(core_scratch.memory, 4096);
	done = *(volatile uint32_t *)(core_scratch.memory + GPU_FENCE_AT);
	if (done - gpu_timed > GPU_TIMES) {
		gpu_timed = done - GPU_TIMES;           /* (the older ones have been written over) */
	}
	while (gpu_timed != done) {
		uint32_t slot = ++gpu_timed % GPU_TIMES;

		adreno_usage_done(&gpu_ws, gpu_sent, times, GPU_TIMES, gpu_timed);
		if (hakios_frame_times && gpu_sent[slot].fence == gpu_timed) {
			hakios_frame_times_done(gpu_timed, gpu_sent[slot].khz, gpu_sent[slot].given, times[2 * slot], times[2 * slot + 1]);
		}
		if (gpu_sent[slot].fence == gpu_timed) {
			gpu_dcvs_done(&gpu_sent[slot], times[2 * slot], times[2 * slot + 1]);
		}
		if (gpu_timed != 0 && times[2 * slot + 1] > times[2 * slot]) {
			static const uint32_t under[6] = { 1920, 4800, 9600, 19200, 38400, 76800 };     /* (19.2 ticks a microsecond) */
			uint64_t ticks = times[2 * slot + 1] - times[2 * slot];
			unsigned by = 0;

			if (gpu_log) {
				/* "tl: q FENCE took US from US": what the core spent on that submission, and when it began by the
				 * GPU's always-on counter (19.2 MHz, as the processor's; from another origin, some 21525 s from mach
				 * time on redwood, so against iokit/Kernel/BoardGPU.cpp's tl: Q, when it was given, the gaps
				 * between submissions are what compare) */
				hakios_tl("tl: q %u took %llu from %llu\n", gpu_timed, ticks * 10 / 192, times[2 * slot] * 10 / 192);
			}

			while (by < 6 && ticks >= under[by]) {
				by++;
			}
			gpu_timed_by[by]++;
			gpu_ticks += ticks;
			gpu_timed_count++;
		}
	}
}

/*
 * How long the 3D core has worked since this was last asked, on how many submissions, and how
 * many of those took it under 0.1, 0.25, 0.5, 1, 2, 4 milliseconds and longer.
 */
void
hakios_gpu_worked(uint64_t *microseconds, uint32_t *submissions, uint32_t by[7])
{
	gpu_times();
	*microseconds = gpu_ticks * 10 / 192;
	*submissions = gpu_timed_count;
	memcpy(by, gpu_timed_by, sizeof(gpu_timed_by));
	bzero(gpu_timed_by, sizeof(gpu_timed_by));
	gpu_ticks = 0;
	gpu_timed_count = 0;
}

/*
 * The window server's own part of it since last asked, for BoardGPU.cpp's report (which asks hakios_gpu_worked() first,
 * so the times are added up): a line, empty when it gave nothing.
 */
void
hakios_gpu_window_server(char *line, size_t size)
{
	struct adreno_usage use = gpu_ws;

	bzero(&gpu_ws, sizeof(gpu_ws));
	line[0] = 0;
	if (use.count == 0 && use.untimed == 0) {
		return;
	}
	snprintf(line, size, "%u submissions, %llu us of the GPU each at %llu MHz, longest %llu us, %llu ms in all; %u behind another "
	    "program's work, %llu us each, longest %llu us; %u without times, %u without a wait", use.count,
	    use.count ? use.ticks * 10 / 192 / use.count : 0, use.ticks ? use.khz_ticks / use.ticks / 1000 : 0,
	    use.longest * 10 / 192, use.ticks / 19200, use.behind, use.behind ? use.behind_ticks * 10 / 192 / use.behind : 0,
	    use.behind_longest * 10 / 192, use.untimed, use.clockless);
}

#define CP_WAIT_TIMESTAMP       0x14
#define CP_SET_THREAD_BR        1u
#define CP_SET_THREAD_BV        2u
#define CP_SET_THREAD_BOTH      3u
#define CP_SYNC_THREADS         (1u << 31)
#define A730_SUBMIT_WORDS       50u     /* fixed packets, including the optional idle */

/* A cache clean, and the fence written when the thread that is current is through with it (the A7xx's CP_EVENT_WRITE7). */
static void
ring_fence_a730(uint32_t at, uint32_t fence)
{
	ring_command(CP_EVENT_WRITE, 4);
	ring(EVENT_CACHE_CLEAN | EVENT_WRITE_ENABLED |
	    (at == GPU_FENCE_AT && hakios_gpu_irq_active() ? GPU_EVENT_IRQ : 0));
	ring(CORE_SCRATCH_ADDRESS + at);
	ring(0);
	ring(fence);
}

/* BR waits for BV to write its fence before publishing the fence visible to clients. */
static void
gpu_submit_a730(const uint64_t *addresses, const uint32_t *words, uint32_t count)
{
	ring_command(CP_THREAD_CONTROL, 1);
	ring(CP_SYNC_THREADS | CP_SET_THREAD_BR);
	ring_command(CP_THREAD_CONTROL, 1);
	ring(CP_SET_THREAD_BOTH);
	ring_command(CP_SET_MARKER, 1);
	ring(0x101);                            /* IFPC inhibited inside this submission, enabled by its final 0x100 marker */
	ring_command(CP_SET_MARKER, 1);
	ring(0x00d);                            /* the submission's buffers begin */
	ring_time(gpu_fence, 0);
	for (uint32_t i = 0; i < count; i++) {
		ring_command(CP_INDIRECT_BUFFER, 3);
		ring((uint32_t)addresses[i]);
		ring((uint32_t)(addresses[i] >> 32));
		ring(words[i]);
	}
	ring_command(CP_SET_MARKER, 1);
	ring(0x00e);                            /* ... and end */
	if (gpu_exact) {
		ring_command(CP_WAIT_FOR_IDLE, 0);
	}
	ring_time(gpu_fence, 1);
	ring_register(CP_SCRATCH_REG2, gpu_fence);
	ring_command(CP_THREAD_CONTROL, 1);
	ring(CP_SET_THREAD_BR);
	ring_command(CP_EVENT_WRITE, 1);
	ring(EVENT_INVALIDATE_DEPTH);
	ring_command(CP_EVENT_WRITE, 1);
	ring(EVENT_INVALIDATE_COLOR);
	ring_command(CP_THREAD_CONTROL, 1);
	ring(CP_SET_THREAD_BV);
	ring_fence_a730(GPU_BV_FENCE_AT, gpu_fence);
	ring_command(CP_THREAD_CONTROL, 1);
	ring(CP_SET_THREAD_BR);
	ring_command(CP_WAIT_TIMESTAMP, 4);
	ring(0);
	ring(CORE_SCRATCH_ADDRESS + GPU_BV_FENCE_AT);
	ring(0);
	ring(gpu_fence);
	ring_fence_a730(GPU_FENCE_AT, gpu_fence);
	ring_command(CP_THREAD_CONTROL, 1);
	ring(CP_SET_THREAD_BOTH);
	ring_command(CP_SET_MARKER, 1);
	ring(0x100);
}

/*
 * Whether the 3D core's half (GX) has power and its clock, by the GMU's word for it (the CX half, ours for the whole run):
 * Linux's a6xx_gmu_gx_is_on(). A register of the 3D core read or written while GX has neither is a bus access nobody
 * answers, and that does not stop at the core that made it -- the register bus behind it stops, and with it every core
 * of the SoC, the loader's too, without a word. So every register of the 3D core touched after the steps is touched
 * only once this has said yes; the first no is said, with what the GMU and the core's power switch say, and the GPU is
 * then given nothing more (gpu_gx_lost; nor is it looked at or halted when it is given back). It is a guard, not the
 * cause of the runs that stop dead on a submission never seen done (darwin/tools/gpuhang.py): one did, at 550 MHz,
 * with it in place and never having said no.
 */

static bool
gx_on(const char *when)
{
	uint32_t status;

	/* (A7xx has no SPTPRAC to ask, and its GMU takes the core's power away between frames: gpu-ifpc, slumber) */
	if (adreno_gen7()) {
		return true;
	}
	if (gpu_gx_lost) {
		return false;
	}
	status = rd(gmu.base + GMU_SPTPRAC_PWR_CLK_STATUS);
	if ((status & 0xc0) == 0) {
		return true;
	}
	/* (a moment's gap -- the GMU's own clock gating, if it does that -- is waited out, 50 ms at most, and said) */
	for (int i = 0; i < 5000; i++) {
		uint32_t again;

		spin_us(10);
		again = rd(gmu.base + GMU_SPTPRAC_PWR_CLK_STATUS);
		if ((again & 0xc0) == 0) {
			printf("adreno: gpu: the 3D core was without power or clock for a moment (%s, submission %u): sptprac %#x, "
			    "back after %d us\n", when, gpu_fence, status, 10 * (i + 1));
			return true;
		}
	}
	gpu_gx_lost = true;
	printf("adreno: gpu: THE 3D CORE HAS LOST ITS POWER OR CLOCK (%s, submission %u, the core has done %u): sptprac %#x "
	    "(bit 6 power, 7 clock), gx_gdscr %#x, rpmh_power_state %#x, cx_busy %#x, gmu2host %#x, fence status %#x, fw_init "
	    "%#x: nothing of it is touched again, nothing more is given it\n", when, gpu_fence,
	    *(volatile uint32_t *)(core_scratch.memory + GPU_FENCE_AT), status, rd(gpucc.base + GPUCC_GX_GDSCR),
	    rd(gmu.base + GMU_RPMH_POWER_STATE), rd(gmu.base + GMU_AO_GPU_CX_BUSY_STATUS), rd(gmu.base + GMU_GMU2HOST_INTR_INFO),
	    rd(gmu.base + GMU_AHB_FENCE_STATUS), rd(gmu.base + GMU_CM3_FW_INIT_RESULT));
	return false;
}

/*
 * Command buffers for the 3D core to run, in order: each an address and a count of words. As
 * Linux's a6xx_submit and a7xx_submit put them in the ring. Returns the submission number,
 * or zero if the ring cannot accept the submission.
 */
uint32_t
hakios_gpu_submit(const uint64_t *addresses, const uint32_t *words, uint32_t count)
{
	uint32_t wanted, room = 0;

	wanted = adreno_gen7() ? A730_SUBMIT_WORDS : 26u;
	if (count > (RING_WORDS - 1 - wanted) / 4) {
		return 0;
	}
	wanted += 4 * count;

	/*
	 * (the run is ending, or has given the GPU back: its core has no power, and a register of it would hang the bus. The
	 * caller holds the lock hakios_gpu_stop() is called under, so what it sees here stays so until it lets go; a
	 * submission that looked before taking the lock -- BoardGPU.cpp's externalMethod -- is turned away here.)
	 */
	if (!gpu_kept || gpu_lost || ifpc_failed || slumber_failed || __atomic_load_n(&power_quiescing, __ATOMIC_ACQUIRE) ||
	    !gx_on("a submission")) {
		return 0;
	}
	if (slumber_asleep && !gpu_runtime_resume()) {
		return 0;
	}
	slumber_idle_ns = 0;

	for (int i = 0; i < 20000; i++) {
		room = (ring_read_position() + RING_WORDS - ring_at - 1) % RING_WORDS;
		if (room >= wanted) {
			break;
		}
		sleep_us(100);
	}
	if (room < wanted) {
		return 0;
	}
	gpu_dcvs_submitted();                   /* (a new burst: the speed up before the core sees the work) */
	gpu_times();
	if (++gpu_fence == 0) {
		gpu_fence = 1;
	}
	gpu_sent[gpu_fence % GPU_TIMES] = (struct adreno_sent){
		.given = gpu_clock(), .fence = gpu_fence, .khz = core_khz, .who = ADRENO_SENT_KERNEL
	};
	if (adreno_gen7()) {
		gpu_submit_a730(addresses, words, count);
		return ring_send() ? gpu_fence : 0;       /* (gpu-ifpc: a core that does not wake is given up) */
	}
	ring_time(gpu_fence, 0);
	ring_command(CP_EVENT_WRITE, 1);
	ring(EVENT_INVALIDATE_DEPTH);
	ring_command(CP_EVENT_WRITE, 1);
	ring(EVENT_INVALIDATE_COLOR);
	for (uint32_t i = 0; i < count; i++) {
		ring_command(CP_INDIRECT_BUFFER, 3);
		ring((uint32_t)addresses[i]);
		ring((uint32_t)(addresses[i] >> 32));
		ring(words[i]);
	}
	if (gpu_exact) {
		ring_command(CP_WAIT_FOR_IDLE, 0);      /* the time is the pipeline's, not the command processor's, which is ahead of it */
	}
	ring_time(gpu_fence, 1);
	ring_register(CP_SCRATCH_REG2, gpu_fence);
	ring_command(CP_EVENT_WRITE, 4);
	ring(EVENT_CACHE_FLUSH);
	ring(CORE_SCRATCH_ADDRESS + GPU_FENCE_AT);
	ring(0);
	ring(gpu_fence);
	ring_send();
	return gpu_fence;
}

/*
 * The command buffers the command processor was in at the last report (hakios_gpu_report(), which reads them with the
 * core up): the GPU's addresses, the last fetched of each level even with nothing left of it to fetch -- a core that
 * hangs in the pipeline has fetched all of both, and whose they were is still the question (0: none read).
 */
static uint64_t gpu_reported_ib[2];

void
hakios_gpu_ib(uint64_t ib[2])
{
	ib[0] = gpu_reported_ib[0];
	ib[1] = gpu_reported_ib[1];
}

/* The GPU's address to ours, through the core's tables, none made (0: nothing mapped there). */
static uint64_t
space_phys(struct gpu_space *space, uint64_t address)
{
	uint64_t *level2, *level3, entry;

	if (space->root == NULL || address >> 39) {
		return 0;
	}
	level2 = space_next(space, &space->root[address >> 30 & 0x1ff], false);
	level3 = level2 != NULL ? space_next(space, &level2[address >> 21 & 0x1ff], false) : NULL;
	if (level3 == NULL) {
		return 0;
	}
	entry = level3[address >> 12 & 0x1ff];
	return entry & 1 ? (entry & PTE_ADDRESS) | (address & 0xfff) : 0;
}

/*
 * A word of the GPU's memory as the GPU sees it (~0 with nothing there), from a copy of its page. A copy, and no mapping
 * of ours: the page is a program's, and ml_io_map's mappings are for good. One left behind here was a kernel panic
 * (pmap_assert_free) as soon as the program gave the buffer back or ended, seconds after a hang the GPU had recovered from.
 */
static struct {
	uint64_t page;          /* the GPU's */
	bool valid;
} gpu_peeked;
static uint32_t gpu_peeked_words[1024] __attribute__((aligned(4096)));
extern void bcopy_phys(addr64_t from, addr64_t to, vm_size_t bytes);    /* (osfmk/arm/misc_protos.h, which bsd/ does not see) */

static uint32_t
gpu_peek(uint64_t address, bool *mapped)
{
	uint64_t phys;

	if ((address & ~0xfffull) != gpu_peeked.page || !gpu_peeked.valid) {
		gpu_peeked.valid = false;
		phys = space_phys(&core_space, address & ~0xfffull);
		if (phys == 0) {
			if (mapped != NULL) {
				*mapped = false;
			}
			return ~0u;
		}
		flush_dcache64(phys, 4096, TRUE);       /* (what the GPU wrote, not what a cache holds of the page) */
		bcopy_phys(phys, kvtophys((vm_offset_t)gpu_peeked_words), 4096);
		gpu_peeked.page = address & ~0xfffull;
		gpu_peeked.valid = true;
	}
	if (mapped != NULL) {
		*mapped = true;
	}
	return gpu_peeked_words[(address & 0xffc) / 4];
}

/*
 * Where the command processor stopped, in words: the packets of the first-level command buffer before the place it has
 * fetched up to (it fetches ahead of what it runs, so the one it waits in is among the last of them), and for a packet
 * that waits for memory (CP_WAIT_REG_MEM, CP_WAIT_MEM_GTE) what that memory holds now. Its size is in the ring's
 * CP_INDIRECT_BUFFER for it.
 */
#define GPU_DUMP_BEFORE         320             /* words before the fetch place */
#define GPU_DUMP_AFTER          24
#define CP_WAIT_MEM_GTE         0x14
#define CP_WAIT_REG_MEM         0x3c

static unsigned gpu_ib_dumps;
extern void hakios_gpu_say_whose(void);

static void
gpu_ib_dump(uint64_t base, uint32_t rem, const char *which)
{
	const uint32_t *r = (const uint32_t *)core_ring.memory;
	uint32_t at = rd(gpu.base + CP_RB_RPTR) % RING_WORDS, size = 0, pos, off, lines = 0;
	bool mapped;

	gpu_peeked.valid = false;       /* (the page of the last dump may be another program's by now) */
	for (uint32_t n = 0; n < RING_WORDS; n++) {
		uint32_t i = (at + 2 * RING_WORDS - 1 - n) % RING_WORDS;

		if (r[i] >> 28 == 7 && (r[i] >> 16 & 0x7f) == CP_INDIRECT_BUFFER && r[(i + 1) % RING_WORDS] == (uint32_t)base &&
		    r[(i + 2) % RING_WORDS] == (uint32_t)(base >> 32)) {
			size = r[(i + 3) % RING_WORDS] & 0xfffff;
			break;
		}
	}
	if (size == 0 || rem > size) {
		printf("adreno: dump: %s buffer %#llx: its size not in the ring (%u), %u to go\n", which, base, size, rem);
		return;
	}
	pos = size - rem;
	printf("adreno: dump: %s buffer %#llx: %u words, fetched up to %u\n", which, base, size, pos);
	for (off = 0; off < size && off < pos + GPU_DUMP_AFTER && lines < 200;) {
		uint32_t h = gpu_peek(base + 4ull * off, &mapped), len, op = 0;
		bool t7 = h >> 28 == 7, t4 = h >> 28 == 4;

		if (!mapped || (!t7 && !t4)) {
			printf("adreno: dump:   +%u: %#x: %s; the walk stops\n", off, h, mapped ? "no packet" : "nothing mapped");
			break;
		}
		len = t7 ? (h & 0x3fff) : (h & 0x7f);
		op = t7 ? (h >> 16 & 0x7f) : (h >> 8 & 0x7ffff);
		if (off + 1 + len + GPU_DUMP_BEFORE >= pos) {
			uint32_t w[6] = {0};

			for (uint32_t k = 0; k < len && k < 6; k++) {
				w[k] = gpu_peek(base + 4ull * (off + 1 + k), NULL);
			}
			printf("adreno: dump:   +%u%s %s %#x, %u: %x %x %x %x %x %x\n", off, off + 1 + len >= pos && off < pos ? " <-" : ":",
			    t7 ? "op" : "reg", op, len, w[0], w[1], w[2], w[3], w[4], w[5]);
			lines++;
			if (t7 && (op == CP_WAIT_REG_MEM || op == CP_WAIT_MEM_GTE) && len >= 3) {
				uint64_t a = (uint64_t)w[2] << 32 | w[1];     /* (both: the address in their second and third words) */
				uint32_t v = gpu_peek(a & ~3ull, &mapped);

				printf("adreno: dump:     waits on %#llx, which holds %#x%s\n", a, v, mapped ? "" : " (nothing mapped)");
			}
		}
		off += 1 + len;
	}
}

/* A submission does not come back: what the 3D core and its SMMU context say. */
void
hakios_gpu_report(const char *why)
{
	uint32_t context = smmu_context(&core_space);

	if (!gpu_kept) {
		printf("adreno: gpu: %s: the GPU has been given back: nothing of it is read\n", why);
		return;
	}
	if (slumber_asleep) {
		printf("adreno: gpu: %s: gpu-slumber: the GPU is asleep (failed %u); nothing of it is read\n", why, slumber_failed);
		return;
	}
	/* (gpu-ifpc: the core's registers only with it up; otherwise what memory and the GMU say) */
	if (ifpc_failed || !gpu_gx_get()) {
		printf("adreno: gpu: %s: gpu-ifpc: the 3D core is not up: submission %u is the last, the core has done %u, read "
		    "the ring up to %u of %u; gx status %#x, power state %#x, fence %#x\n", why, gpu_fence,
		    *(volatile uint32_t *)(core_scratch.memory + GPU_FENCE_AT), ring_read_position(), ring_at,
		    rd(gmu.base + GMU_GX_STATUS), rd(gmu.base + GMU_RPMH_POWER_STATE), rd(gmu.base + GMU_AO_AHB_FENCE_CTRL));
		space_faulted(&core_space);
		return;
	}
	if (!gx_on(why)) {
		return;
	}

	printf("adreno: gpu: %s: submission %u is the last, the core has done %u; ring: read up to %u, written up to %u; status "
	    "%#x, interrupts %#x; command processor: fault %#x, interrupts %#x, protection %#x\n", why, gpu_fence,
	    *(volatile uint32_t *)(core_scratch.memory + GPU_FENCE_AT), rd(gpu.base + CP_RB_RPTR), ring_at,
	    rd(gpu.base + RBBM_STATUS), rd(gpu.base + RBBM_INT_0_STATUS), rd(gpu.base + CP_HW_FAULT),
	    rd(gpu.base + CP_INTERRUPT_STATUS), rd(gpu.base + CP_PROTECT_STATUS));
	printf("adreno: gpu:   in the first command buffer at %#llx, %u words to go; in the second at %#llx, %u to go\n",
	    (uint64_t)rd(gpu.base + CP_IB1_BASE + 4) << 32 | rd(gpu.base + CP_IB1_BASE), rd(gpu.base + CP_IB1_REM_SIZE),
	    (uint64_t)rd(gpu.base + CP_IB2_BASE + 4) << 32 | rd(gpu.base + CP_IB2_BASE), rd(gpu.base + CP_IB2_REM_SIZE));
	gpu_reported_ib[0] = (uint64_t)rd(gpu.base + CP_IB1_BASE + 4) << 32 | rd(gpu.base + CP_IB1_BASE);
	gpu_reported_ib[1] = (uint64_t)rd(gpu.base + CP_IB2_BASE + 4) << 32 | rd(gpu.base + CP_IB2_BASE);
	if (gpu_ib_dumps < 3 && rd(gpu.base + CP_IB1_REM_SIZE) != 0) {
		gpu_ib_dumps++;
		gpu_ib_dump((uint64_t)rd(gpu.base + CP_IB1_BASE + 4) << 32 | rd(gpu.base + CP_IB1_BASE), rd(gpu.base + CP_IB1_REM_SIZE),
		    "the first");
	}
	gpu_gx_put();
	step = 0;
	if (space_faulted(&core_space)) {
		wr(smmu.base + context + SMMU_CB_FSR, SMMU_FSR_ALL);    /* so that the next one shows */
	}
}

/*
 * boot-arg gpu_recover=1: the 3D core is put back where step 20 and step 21 left it, and
 * everything it had been given is given up, so that the next submission is its own again.
 * Returns whether that worked; without the boot-arg, false at once and nothing is touched.
 *
 * Why it is worth doing: one submission the core never finishes otherwise costs the rest of the
 * run. gpuWait() (iokit/Kernel/BoardGPU.cpp) stops waiting for good after the first such
 * submission, and from then on every wait says at once that the GPU is not done -- so every
 * later submission "succeeds" and writes nothing, which reads like a measurement and is not
 * one. With this, a core that hangs costs one submission.
 *
 * What is done, and who says so (Linux, drivers/gpu/drm/msm/adreno/a6xx_gpu.c unless said
 * otherwise):
 *
 *   - the command processor is halted first, so that nothing more of the ring is fetched while
 *     the rest of this happens (a6xx_recover: "Halt SQE first", cp_sqe_cntl = 3; step 20 starts
 *     it with 1, and bit 0 is what runs it);
 *   - the GMU is told to keep the core powered whatever it makes of what follows (Linux sets
 *     the same word when its hang interrupt is about to look at a core that has stopped:
 *     a6xx_fault_detect_irq. Nothing has set it here, there being no interrupt of ours);
 *   - what the core has under way on the bus is let finish and nothing new is taken
 *     (a6xx_bus_clear_pending_transactions with gx_off, which a6xx_recover calls before it
 *     pulls the reset line: core_bus_halt(true) here, which also halts the core's own side);
 *   - the reset line of the core's own half (GX) is pulled and let go (a6xx_gpu_sw_reset, whose
 *     timings and read in between these are: the line is held for 100 us). Everything that was
 *     wedged is in that half -- the shader cores, the depth and colour pipeline, the caches,
 *     the command processor. The CX half is not reset, so the SMMU keeps its tables and the
 *     core's memory stays where it was mapped; nothing of ours has to be made again;
 *   - the ring is put back to where the core says it reads from, with nothing to read;
 *   - and the core is started again exactly as the steps start it: step 20's registers, its
 *     command processor, "initialize"; then step 21, out of secure mode and a word written to
 *     memory on command, which is that step's own proof that the core does as it is told. The
 *     zap shader stays where TrustZone put it -- Linux does not load it again either
 *     (a6xx_zap_shader_init keeps a flag) and asks the core to leave secure mode after every
 *     reset just the same.
 *
 * Not Linux's, and the reason this is behind a boot-arg: Linux never lets go of that reset line
 * on a part whose GMU runs firmware of its own. a6xx_recover() does the reset only for the a6xx
 * parts whose "GMU" is a wrapper with no firmware; on a part like this one it takes the whole
 * CX half's power away instead and starts from nothing, because its GMU is set up afresh every
 * time the GPU is woken. The one place Linux resets GX on a part with a real GMU is
 * a6xx_gmu_force_off() (a6xx_gmu.c), and there it pulls the line and leaves it pulled -- the CX
 * half is about to lose power anyway. Here the GMU is set up once, by steps 15 to 17, and never
 * spoken to again, so there is nothing of its state that a submission depends on; but whether a
 * GMU that was told none of this goes on believing it owns a core that has just been reset is a
 * question the phone answers, not the sources. So: with the boot-arg left out, none of this
 * runs and a wedge costs the run, exactly as before.
 *
 * Steps 20 and 21 are called as they are rather than copied, so that there is one list of the
 * core's registers and not two. That costs their two cx_ready() calls, which measure the
 * register bus's clock (some 28 ms each) and leave `quiet` false, so the recovery says every
 * register it writes. Once per hang, that is evidence rather than noise.
 */
static bool gpu_recover_a730(void);

bool
hakios_gpu_recover(void)
{
	uint32_t fence_status;

	if (!gpu_kept || !gpu_recover || gpu_lost || gpu_gx_lost) {
		return false;
	}
	if (adreno_gen7()) {
		return gpu_recover_a730();
	}
	if (gpu_recoveries >= GPU_RECOVERIES) {
		printf("adreno: gpu: the 3D core has been recovered %u times in this run already: no more\n", gpu_recoveries);
		return false;
	}
	gpu_recoveries++;
	step = 0;                               /* (the steps are over: no line of theirs waits for the loader any more) */
	newest_step = ~0u;

	wr(gpu.base + CP_SQE_CNTL, 3);
	wr(gmu.base + GMU_PWR_COL_KEEPALIVE, 1);
	if (!core_bus_halt(true)) {
		/* (a reset pulled while the bus still has the core's transactions under way leaves the SMMU waiting for good) */
		printf("adreno: gpu: the core's bus did not say it had halted: not reset, the GPU is not waited for again\n");
		wr(gmu.base + GMU_PWR_COL_KEEPALIVE, 0);        /* (so that the slumber at the end is not refused for it) */
		return false;
	}
	wr(gpu.base + RBBM_SW_RESET_CMD, 1);
	rd(gpu.base + RBBM_SW_RESET_CMD);       /* (Linux reads it back and waits, to be sure of the order) */
	sleep_us(101);
	wr(gpu.base + RBBM_SW_RESET_CMD, 0);
	rd(gpu.base + RBBM_SW_RESET_CMD);
	sleep_us(1);
	/*
	 * Whatever the GMU dropped of writes of ours while the core was wedged is forgotten, and its
	 * fence is put back where it lets them through -- Linux does both before it resets a core
	 * (a6xx_gmu_force_off, a6xx_gmu.c; nothing here has ever written the fence's control word, so
	 * zero is what it already holds). A fence gone to dropping writes would swallow every
	 * register step 20 writes below, silently, and the failure would then read as a core that
	 * does not start rather than as writes that never arrived. Hence also the status word in the
	 * line below: its bits are exactly those writes.
	 */
	fence_status = rd(gmu.base + GMU_AHB_FENCE_STATUS);
	wr(gmu.base + GMU_AHB_FENCE_STATUS_CLR, 7);
	wr(gmu.base + GMU_AO_AHB_FENCE_CTRL, 0);
	/*
	 * Where the ring stands is the core's word for it: a position left over from before would
	 * have it fetch words it has run already, or words of a submission that is being given up.
	 * The two positions are made equal, whatever it says, so there is nothing to fetch until
	 * something is submitted; step 20 then writes the ring's address and size again itself.
	 */
	ring_at = ring_sent = rd(gpu.base + CP_RB_RPTR) % RING_WORDS;
	wr(gpu.base + CP_RB_WPTR, ring_at);
	wr(gpu.base + RBBM_INT_CLEAR_CMD, rd(gpu.base + RBBM_INT_0_STATUS));    /* so that what is reported next is this core's */
	printf("adreno: gpu: the 3D core's half has been reset: status %#x, interrupts %#x, ring at %u; the GMU sees it busy: "
	    "%#x, and powered: %#x (bits 6 and 7 clear); it had dropped writes of ours: %#x\n", rd(gpu.base + RBBM_STATUS),
	    rd(gpu.base + RBBM_INT_0_STATUS), ring_at, rd(gmu.base + GMU_AO_GPU_CX_BUSY_STATUS),
	    rd(gmu.base + GMU_SPTPRAC_PWR_CLK_STATUS), fence_status);

	if (!step_core_start() || !step_core_commands()) {
		printf("adreno: gpu: THE 3D CORE DOES NOT TAKE COMMANDS AGAIN after the reset: it is given up for this run, as it "
		    "would have been without gpu_recover=1\n");
		wr(gmu.base + GMU_PWR_COL_KEEPALIVE, 0);
		quiet = true;
		return false;
	}
	wr(gmu.base + GMU_PWR_COL_KEEPALIVE, 0);
	quiet = true;                           /* (cx_ready() measures a clock, and measure_quietly() ends by clearing this) */

	/*
	 * And everything the core had been given is given up: the word by which it says how far it
	 * has got is set to the last submission's number, so that every wait outstanding ends. The
	 * submission that hung, and whatever was behind it in the ring, did not run and now never
	 * will; calling them done is what Linux does with the ring's fence when it recovers
	 * (msm_gpu.c, recover_worker: "advance the fence by one more to clear the faulting
	 * submit"), and it is the only answer that lets the waiters go. Their times go with them:
	 * a submission that did not run is not counted among those the core worked on.
	 */
	bzero((void *)core_scratch.memory, 4096);
	*(volatile uint32_t *)(core_scratch.memory + GPU_FENCE_AT) = gpu_fence;
	to_memory(core_scratch.memory, 4096);
	gpu_timed = gpu_fence;
	printf("adreno: gpu: THE 3D CORE IS RECOVERED (%u time%s in this run); submissions up to %u are given up as done\n",
	    gpu_recoveries, gpu_recoveries == 1 ? "" : "s", gpu_fence);
	return true;
}

/* ---- all of it together ---------------------------------------------------------------------------- */

static bool(*const steps[])(void) = {
	step_outside, step_fuses, step_gpucc, step_cx_power, step_clocks, step_first_words, step_rscc, step_smmu,
	step_smmu_context, step_gmu_memory, step_trustzone, step_zap_signature, step_gmu_space, step_gmu_firmware,
	step_gmu_start, step_gmu_queues, step_core_power, step_core_space, step_zap_load, step_core_start, step_core_commands,
	step_frame,
};
#define STEPS                   ((uint32_t)(sizeof(steps) / sizeof(steps[0])))
/* Gen7 diagnostics end at GX power. The command processor and runtime path are separate. */

/* ---- beside the steps: how warm the GPU is ------------------------------------------------------------------ */

/*
 * The SoC's temperature sensors report by themselves, in a block that is always on (dt: tsens1,
 * whose readings are at 0xc265000; Linux's tsens-v2.c): a status word a sensor, the last reading
 * in its low 12 bits, signed, in tenths of a degree, and bit 21 when there is one. The GPU's two
 * (dt: gpuss-0, gpuss-1) are the SoC's adreno { tsens-sensors }: 1 and 2 of tsens1 on the SC7280,
 * 14 and 15 of tsens0 (0xc263000) on the SM8450. Read, never written: once a minute while the GPU is
 * kept, for the line beside the kernel's line about memory (osfmk/arm64/loader_return.c). A
 * sensor caught between two readings has none for a moment and is asked again; one that still
 * has none is put down as -273.0.
 */
static struct block tsens = { "tsens", 0, 0x200 };                      /* soc: adreno { } tsens; 0: none to read */
static uint8_t tsens_sensor[2] = { 1, 2 };                              /* soc: adreno { } tsens-sensors */
#define TSENS_STATUS(sensor)    (0xa0 + 4 * (sensor))
#define TSENS_VALID             (1u << 21)

void
hakios_adreno_minute(void)
{
	int32_t tenths[2];

	if (!gpu_kept || tsens.phys == 0) {
		return;
	}
	need(&tsens);
	for (unsigned i = 0; i < 2; i++) {
		tenths[i] = -2730;
		for (unsigned again = 0; again < 16 && tenths[i] == -2730; again++) {
			uint32_t status = rd(tsens.base + TSENS_STATUS(tsens_sensor[i]));

			if (status & TSENS_VALID) {
				tenths[i] = (int32_t)(status << 20) >> 20;
			}
		}
	}
	printf("adreno: the GPU's sensors read %d.%d and %d.%d degrees; its clock is set to %u MHz\n", tenths[0] / 10,
	    tenths[0] % 10 < 0 ? -(tenths[0] % 10) : tenths[0] % 10, tenths[1] / 10,
	    tenths[1] % 10 < 0 ? -(tenths[1] % 10) : tenths[1] % 10, core_khz / 1000);
}

/* ---- beside the steps: how fast the GPU runs (board feature gpu-dcvs) --------------------------------------- */

/*
 * Without the feature, the 3D core runs at the board's default speed for the whole run. With it, a worker of
 * BoardGPU.cpp (every 50 ms, 250 ms while the GPU idles at the slowest; under the GPU's lock, as everything here)
 * asks the GMU for the speed the load wants, by the policy of adreno_dcvs.h, and never above what the GPU's two
 * sensors allow, nor above what board/thermal.c's hold on the processors allows (adreno_soc_cap(): the SoC hot from
 * whatever heats it, the GPU slower as well), nor above what the battery can give (board/bcl.c); a submission after 200 ms without one asks for the fastest allowed before the core sees it.
 * The load is the GMU's busy counter, which counts 19.2 MHz ticks while the GPU is busy whatever its speed
 * (Linux v6.12 a6xx_gpu.c: hw_init and a6xx_gpu_busy, a6xx_gmu.xml). The bus vote that goes with each speed is the
 * board's gpu { } speed-bus (an index into the GMU's table of bus votes, step 17); without it, none is changed.
 * A refused vote ends it: the speed is then the GMU's last accepted, left as it is.
 *
 *   gpu_dcvs=0                    the speed does not follow the load (the board's default; the sensors still cap it)
 *   kern.hakios.gpu_speed         the speed asked for now, from 1; written, a fixed one (and gpu_dcvs off)
 *   kern.hakios.gpu_dcvs          1 the speed follows the load, 0 it does not
 *   kern.hakios.gpu_max_speed     the fastest the load may ask for (the sensors' cap comes on top)
 *   kern.hakios.gpu_dcvs_state    a line: speed, cap, load, temperatures, votes, time spent at each speed; the SoC
 *                                 limiter's cap and step, the test temperature
 *   kern.hakios.gpu_temp_test     (root) millidegrees both sensors read as, to test the cap; 0 the sensors
 *
 * From the OnePlus 10 Pro's port (negroni-dev's hakios.adreno.c, GPU-POWER-PLAN.md task 2).
 */
#include "adreno_dcvs.h"

#define GMU_POWER_ENABLE        GMU_WORD(0x5040)        /* cx_gmu_power_counter_enable */
#define GMU_POWER_SELECT        GMU_WORD(0x5041)        /* cx_gmu_power_counter_select_0: bit 5 of its low byte, busy */
#define GMU_BUSY_LO             GMU_WORD(0x5044)        /* cx_gmu_power_counter_xoclk_0, low and high words */
#define GMU_BUSY_HI             GMU_WORD(0x5045)
#define GMU_BUSY_MASK           GMU_WORD(0x930e)        /* gpu_gmu_ao_gpu_cx_busy_mask */

static bool dcvs_auto = true;           /* boot-arg gpu_dcvs=0, kern.hakios.gpu_dcvs */
static bool dcvs_failed;
static unsigned dcvs_top, dcvs_cap, dcvs_limit, dcvs_manual;
static uint8_t dcvs_bus[15];
static bool dcvs_has_bus;
static uint64_t dcvs_last_load, dcvs_last_submit, dcvs_last_tick;
static uint64_t dcvs_ms_at[16];         /* time spent at each speed, in ns (by the worker's ticks) */
static struct adreno_dcvs_deadline dcvs_deadline;       /* the frame-deadline policy's */
static uint32_t dcvs_khz[15];
static unsigned dcvs_want;              /* the speed the frames done since ask for, not asked of the GMU yet (0: none) */
static bool dcvs_rested;                /* the submission being given is the first in 200 ms */
static uint32_t dcvs_app_fence;         /* the newest program's picture counted (hakios_gpu_app_frame()) */
static uint32_t dcvs_front_fence;       /* the last submission of the app in front (hakios_gpu_front_sent()) */
extern uint64_t hakios_cpufreq_touch_at(void) __attribute__((weak));    /* board/cpufreq.c */
static uint32_t dcvs_votes, dcvs_rejected;
static uint64_t busy_previous, busy_sample_ns;
static bool busy_valid;
static unsigned busy_pct;
static int32_t dcvs_mc[2];
static uint32_t dcvs_temps_valid;
static unsigned dcvs_soc;               /* the cap the SoC's thermal limiter puts on it (adreno_soc_cap()) */
static uint32_t dcvs_soc_step, dcvs_soc_most;
static int32_t gpu_temp_test;           /* kern.hakios.gpu_temp_test: millidegrees read for both sensors (0: the sensors) */

/* board/thermal.c, when it is in the kernel (QCOM_THERMAL): how far it holds the processors back, of how far it can */
extern uint32_t hakios_thermal_step(uint32_t *of) __attribute__((weak));
/* board/bcl.c: how many speeds below its fastest the battery leaves the GPU */
extern uint32_t hakios_bcl_gpu_down(void) __attribute__((weak));

static uint64_t
dcvs_ns(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns;
}

/* The GPU's two sensors, in thousandths of a degree; bit 0 and 1 of the result: which have a reading. */
static uint32_t
gpu_temperatures(int32_t mc[2])
{
	uint32_t valid = 0;

	if (tsens.phys == 0) {
		return 0;
	}
	if (gpu_temp_test != 0) {
		/* (root's test of the cap: both sensors read as this; the SoC's limiter still reads the real ones) */
		mc[0] = mc[1] = gpu_temp_test;
		return 3;
	}
	need(&tsens);
	for (unsigned i = 0; i < 2; i++) {
		for (unsigned again = 0; again < 16; again++) {
			uint32_t status = rd(tsens.base + TSENS_STATUS(tsens_sensor[i]));

			if (status & TSENS_VALID) {
				mc[i] = ((int32_t)(status << 20) >> 20) * 100;
				if (mc[i] >= -40000 && mc[i] <= 125000) {
					valid |= 1u << i;
				}
				break;
			}
		}
	}
	return valid;
}

/* The busy counter since the last look: busy_valid and busy_pct. The high word read twice, the low between. */
static void
gpu_busy_sample(uint64_t now)
{
	busy_valid = false;
	for (unsigned i = 0; i < 4; i++) {
		uint32_t hi = rd(gmu.base + GMU_BUSY_HI), lo = rd(gmu.base + GMU_BUSY_LO);

		if (rd(gmu.base + GMU_BUSY_HI) == hi) {
			uint64_t ticks = (uint64_t)hi << 32 | lo;

			if (busy_sample_ns != 0) {
				int pct = adreno_busy_pct(ticks, busy_previous, now - busy_sample_ns);

				if (pct >= 0) {
					busy_pct = (unsigned)pct;
					busy_valid = true;
				} else {
					dcvs_rejected++;
				}
			}
			busy_previous = ticks;
			busy_sample_ns = now;
			return;
		}
	}
	dcvs_rejected++;
}

/* Ask the GMU for speed `level` (1 to dcvs_top) and its bus vote; nothing is sent for what is asked for already. */
static void
gpu_vote(unsigned level)
{
	uint32_t vote[4] = { 0, 1, level, HFI_NO_INDEX };
	bool accepted;

	if (dcvs_failed || level < 1 || level > dcvs_top) {
		return;
	}
	if (dcvs_has_bus && dcvs_bus[level - 1] < core_bus_levels) {
		vote[3] = dcvs_bus[level - 1];
	}
	if (level == core_speed && (vote[3] == HFI_NO_INDEX || vote[3] == core_bus)) {
		return;
	}
	hfi_quiet = true;
	accepted = hfi_send("a speed", HFI_GX_BW_PERF_VOTE, vote, 4);
	hfi_quiet = false;
	if (!accepted) {
		dcvs_failed = true;
		printf("adreno: gpu-dcvs: the GMU refused speed %u (%u MHz): the speed stays as the GMU has it, "
		    "%u MHz last accepted; nothing more is asked\n", level, gpu_profile->speeds[level].khz / 1000, core_khz / 1000);
		return;
	}
	dcvs_votes++;
	core_speed = level;
	core_khz = gpu_profile->speeds[level].khz;
	if (vote[3] != HFI_NO_INDEX) {
		core_bus = vote[3];
	}
}

static unsigned
dcvs_ceiling(void)
{
	unsigned ceiling = dcvs_cap < dcvs_limit ? dcvs_cap : dcvs_limit;

	if (dcvs_soc >= 1 && dcvs_soc < ceiling) {
		ceiling = dcvs_soc;
	}
	return hakios_bcl_gpu_down != NULL ? MIN(ceiling, adreno_battery_cap(dcvs_top, hakios_bcl_gpu_down())) : ceiling;
}

/* The SoC limiter's cap, from where board/thermal.c holds the processors now; said when it changes. */
static void
dcvs_soc_look(void)
{
	unsigned previous = dcvs_soc;

	dcvs_soc_most = 0;
	dcvs_soc_step = hakios_thermal_step != NULL ? hakios_thermal_step(&dcvs_soc_most) : 0;
	dcvs_soc = adreno_soc_cap(dcvs_top, dcvs_soc_step, dcvs_soc_most);
	if (dcvs_soc != previous && previous != 0) {
		printf("adreno: gpu-dcvs: the SoC's limiter holds the processors back %u of %u: at most %u MHz\n",
		    dcvs_soc_step, dcvs_soc_most, gpu_profile->speeds[dcvs_soc].khz / 1000);
	}
}

static void
gpu_dcvs_counters_start(void)
{
	busy_valid = false;
	busy_sample_ns = 0;
	dcvs_want = 0;
	if (!dcvs_running) {
		return;
	}
	wr(gmu.base + GMU_BUSY_MASK, 0xff000000);
	wr(gmu.base + GMU_POWER_SELECT, (rd(gmu.base + GMU_POWER_SELECT) & ~0xffu) | 1u << 5);
	wr(gmu.base + GMU_POWER_ENABLE, 1);
	dcvs_last_load = dcvs_last_tick = dcvs_ns();
}

/*
 * With the GPU's lock held, once the GPU is kept: whether the speed is to follow the load (the board's feature
 * gpu-dcvs, more than one speed); if so, the busy counter is started and the worker is to run.
 */
static bool
gpu_dcvs_start(void)
{
	const struct hakios_board *board = hakios_board();
	uint32_t off = 1;

	if (!gpu_kept || board == NULL || !hakios_board_has(HAKIOS_HAS_GPU_DCVS) || gpu_profile->speed_count < 3) {
		return false;
	}
	dcvs_top = gpu_profile->speed_count - 1;
	dcvs_cap = dcvs_limit = dcvs_soc = dcvs_top;
	dcvs_manual = core_speed >= 1 && core_speed <= dcvs_top ? core_speed : 1;
	/* gpu_dcvs=0: the speed stays the board's default, under the sensors' cap (gpu-dcvs; on without it) */
	if (PE_parse_boot_argn("gpu_dcvs", &off, sizeof(off)) && off == 0) {
		dcvs_auto = false;
	}
	dcvs_has_bus = board->gpu.speed_bus_count == dcvs_top;
	for (unsigned i = 0; dcvs_has_bus && i < dcvs_top; i++) {
		dcvs_bus[i] = board->gpu.speed_bus[i];
	}
	for (unsigned i = 0; i < dcvs_top && i < 15; i++) {
		dcvs_khz[i] = gpu_profile->speeds[i + 1].khz;
	}
	adreno_dcvs_deadline_init(&dcvs_deadline, dcvs_manual);
	dcvs_running = true;
	gpu_dcvs_counters_start();
	printf("adreno: gpu-dcvs: %u to %u MHz %s, at most what the GPU's sensors allow (%s) and the SoC's limiter (%s); "
	    "bus votes %s\n",
	    gpu_profile->speeds[1].khz / 1000, gpu_profile->speeds[dcvs_top].khz / 1000,
	    dcvs_auto ? "by the GPU's load" : "fixed (gpu_dcvs=0)",
	    tsens.phys != 0 ? "one speed less each look from 95 degrees, the slowest from 105" : "NONE: the slowest",
	    hakios_thermal_step != NULL ? "its hold for the case, or for all" : "not in this kernel",
	    dcvs_has_bus ? "with each speed" : "left alone");
	return true;
}

/* The worker's look, with the GPU's lock held: the milliseconds until the next; 0, no more. */
static uint32_t
gpu_dcvs_tick(void)
{
	int32_t mc[2] = { 0, 0 };
	unsigned previous_cap = dcvs_cap, target;
	uint64_t now;

	if (!dcvs_running || !gpu_kept || dcvs_failed) {
		return 0;
	}
	now = dcvs_ns();
	if (core_speed >= 1 && core_speed <= dcvs_top) {
		dcvs_ms_at[core_speed] += now - dcvs_last_tick;
	}
	dcvs_last_tick = now;
	gpu_busy_sample(now);
	dcvs_temps_valid = gpu_temperatures(mc);
	dcvs_mc[0] = mc[0];
	dcvs_mc[1] = mc[1];
	dcvs_cap = adreno_thermal_cap(dcvs_cap, dcvs_top, dcvs_temps_valid, mc[0], mc[1]);
	dcvs_soc_look();
	if (dcvs_cap != previous_cap) {
		printf("adreno: gpu-dcvs: the GPU's sensors read %d and %d millidegrees (valid %u): at most %u MHz\n",
		    mc[0], mc[1], dcvs_temps_valid, gpu_profile->speeds[dcvs_cap].khz / 1000);
	}
	if (dcvs_auto) {
		if (hakios_gpu_dcvs_policy != 0) {
			gpu_times();
			if (dcvs_front_fence != 0 && !hakios_gpu_done(dcvs_front_fence)) {
				adreno_dcvs_front(&dcvs_deadline, now);
			}
			target = adreno_dcvs_look(&dcvs_deadline, dcvs_want != 0 ? dcvs_want : core_speed, dcvs_top, dcvs_khz,
			    busy_valid, busy_pct, !hakios_gpu_done(gpu_fence), now - dcvs_last_submit < ADRENO_DCVS_IDLE_NS, now);
			dcvs_want = 0;
			target = MIN(target, dcvs_ceiling());
		} else {
			target = adreno_dcvs_target(core_speed, dcvs_top, dcvs_ceiling(), busy_valid, busy_pct,
			    !hakios_gpu_done(gpu_fence), now - dcvs_last_submit < ADRENO_DCVS_IDLE_NS, now, &dcvs_last_load);
		}
	} else {
		target = dcvs_manual < dcvs_ceiling() ? dcvs_manual : dcvs_ceiling();
	}
	gpu_vote(target);
	if (dcvs_failed) {
		return 0;
	}
	return core_speed == 1 && now - dcvs_last_submit >= 1000000000ull ? 250 : 50;
}

/* A submission is about to be put in the ring (the lock held): after 200 ms without one, the fastest allowed now. (The
 * frame-deadline policy asks once it is given, by whose it is: gpu_dcvs_sent().) */
static void
gpu_dcvs_submitted(void)
{
	uint64_t now;

	if (!dcvs_running || dcvs_failed || !dcvs_auto) {
		return;
	}
	now = dcvs_ns();
	dcvs_rested = now - dcvs_last_submit >= ADRENO_DCVS_IDLE_NS;
	if (dcvs_rested) {
		if (hakios_gpu_dcvs_policy == 0) {
			gpu_vote(dcvs_ceiling());
		}
		dcvs_last_load = now;
	}
	dcvs_last_submit = now;
}

/* The five-second report's line on the frame-deadline policy; empty when it is not the one at work. */
void
hakios_gpu_deadline_line(char *line, size_t size)
{
	struct adreno_dcvs_deadline *st = &dcvs_deadline;

	line[0] = 0;
	if (hakios_gpu_dcvs_policy != 0 && dcvs_running && st->frames != 0) {
		snprintf(line, size, "%u frames, %u late; a recent high of %llu us at %u MHz; speed %u, needed %u, the load's %u, app %d",
		    st->frames, st->frames_late, dcvs_top ? st->peak_cycles / dcvs_khz[dcvs_top - 1] : 0,
		    dcvs_top ? dcvs_khz[dcvs_top - 1] / 1000 : 0, core_speed, st->last_needed, st->load_level,
		    adreno_dcvs_app(st, dcvs_ns()));
	}
	st->frames = st->frames_late = 0;
}

static bool
dcvs_by_deadline(void)
{
	return hakios_gpu_dcvs_policy != 0 && dcvs_running && !dcvs_failed && dcvs_auto;
}

/* A submission's times are in (gpu_times()): what it asks for is kept until a place where the GMU may be asked. */
static void
gpu_dcvs_done(const struct adreno_sent *sent, uint64_t begin, uint64_t end)
{
	if (dcvs_by_deadline() && sent->who != ADRENO_SENT_PROGRAM) {
		dcvs_want = adreno_dcvs_done(&dcvs_deadline, sent->who == ADRENO_SENT_WINDOW_SERVER, sent->given, begin, end,
		    sent->khz, dcvs_want != 0 ? dcvs_want : core_speed, dcvs_top, dcvs_khz, dcvs_ns());
	}
}

/* A submission of `who`'s is in the ring: the speed for what is done by now, and for this one if it ends a pause. */
static void
gpu_dcvs_sent(uint32_t who)
{
	unsigned level = dcvs_want != 0 ? dcvs_want : core_speed;
	uint64_t now, touch = 0;

	dcvs_want = 0;
	if (!dcvs_by_deadline()) {
		return;
	}
	now = dcvs_ns();
	if (hakios_cpufreq_touch_at != NULL) {
		absolutetime_to_nanoseconds(hakios_cpufreq_touch_at(), &touch);
	}
	level = adreno_dcvs_wake(&dcvs_deadline, who == ADRENO_SENT_WINDOW_SERVER, dcvs_rested,
	    touch != 0 && now - touch < 500000000ull, level, dcvs_top, now);
	gpu_vote(MIN(level, dcvs_ceiling()));
}

/* Submission `fence` is one of the app in front. With the GPU's lock held. */
void
hakios_gpu_front_sent(uint32_t fence)
{
	if (fence != 0 && dcvs_by_deadline()) {
		dcvs_front_fence = fence;
		adreno_dcvs_front(&dcvs_deadline, dcvs_ns());
	}
}

/*
 * A surface about the size of the screen is shown, or read by the window server, that submission `fence` drew last: a
 * program's frame, if that was a program's and has not been counted yet. With the GPU's lock held.
 */
void
hakios_gpu_app_frame(uint32_t fence)
{
	const struct adreno_sent *sent = &gpu_sent[fence % GPU_TIMES];

	if (dcvs_by_deadline() && fence != 0 && (int32_t)(fence - dcvs_app_fence) > 0 && sent->fence == fence &&
	    sent->who == ADRENO_SENT_PROGRAM) {
		dcvs_app_fence = fence;
		adreno_dcvs_app_frame(&dcvs_deadline, dcvs_ns());
	}
}

/* The run ends (hakios_gpu_stop(), the worker already stopped): the counter off; the GMU's slumber follows. */
static void
gpu_dcvs_stop(void)
{
	if (dcvs_running) {
		char mhz_buf[96], ms_buf[160];
		int ma = 0, ta = 0;

		dcvs_running = false;
		if (!slumber_asleep && !cx_off) {
			wr(gmu.base + GMU_POWER_ENABLE, 0);
		}
		mhz_buf[0] = ms_buf[0] = 0;
		for (unsigned i = 1; i <= dcvs_top && i < 16; i++) {
			ma += snprintf(mhz_buf + ma, sizeof(mhz_buf) - (size_t)ma, "%s%u", i > 1 ? "/" : "", gpu_profile->speeds[i].khz / 1000);
			ta += snprintf(ms_buf + ta, sizeof(ms_buf) - (size_t)ta, "%s%llu", i > 1 ? "/" : "", dcvs_ms_at[i] / 1000000);
		}
		printf("adreno: gpu-dcvs: %u votes; ms at %s MHz: %s; %u busy readings refused\n",
		    dcvs_votes, mhz_buf, ms_buf, dcvs_rejected);
	}
}

/*
 * The sysctls (BoardGPU.cpp), with the GPU's lock held. kind 0: the speed (written: fixed, and the load no longer
 * followed), 1: whether it follows the load, 2: the fastest the load may ask for. Returns the value read, or 0 / an
 * errno for a write.
 */
int
hakios_gpu_dcvs_control(unsigned kind, int value, bool write)
{
	if (!write) {
		switch (kind) {
		case 0: return (int)core_speed;
		case 1: return dcvs_auto;
		case 2: return (int)dcvs_limit;
		default: return -EINVAL;
		}
	}
	if (kind > 2 || (kind == 1 ? (value < 0 || value > 1) : (value < 1 || (unsigned)value > dcvs_top))) {
		return EINVAL;
	}
	if (!dcvs_running || dcvs_failed || slumber_failed || !gpu_kept ||
	    __atomic_load_n(&power_quiescing, __ATOMIC_ACQUIRE)) {
		return ENXIO;
	}
	if (slumber_asleep && !gpu_runtime_resume()) {
		return EIO;
	}
	switch (kind) {
	case 0:
		dcvs_manual = (unsigned)value;
		dcvs_auto = false;
		gpu_vote(dcvs_manual < dcvs_ceiling() ? dcvs_manual : dcvs_ceiling());
		break;
	case 1:
		dcvs_auto = value != 0;
		dcvs_manual = core_speed;
		dcvs_last_load = dcvs_ns();
		break;
	case 2:
		dcvs_limit = (unsigned)value;
		if (core_speed > dcvs_ceiling()) {
			gpu_vote(dcvs_ceiling());
		}
		break;
	default:
		return EINVAL;
	}
	return dcvs_failed ? EIO : 0;
}

/* kern.hakios.gpu_dcvs_state, with the GPU's lock held */
void
hakios_gpu_dcvs_line(char *line, size_t size)
{
	if (!dcvs_running) {
		snprintf(line, size, "off (%s)\n", dcvs_failed ? "a speed was refused" : !hakios_board_has(HAKIOS_HAS_GPU_DCVS) ?
		    "no gpu-dcvs on this board" : "not started");
		return;
	}
	snprintf(line, size, "speed %u (%u MHz) auto %d cap %u limit %u busy %d temps %d %d valid %u votes %u refused %d "
	    "rejected %u ms", core_speed, core_khz / 1000, dcvs_auto, dcvs_cap, dcvs_limit,
	    busy_valid ? (int)busy_pct : -1, dcvs_mc[0], dcvs_mc[1], dcvs_temps_valid, dcvs_votes, dcvs_failed,
	    dcvs_rejected);
	{
		size_t at = strlen(line);

		for (unsigned i = 1; i <= dcvs_top && i < 16 && at < size - 16; i++) {
			at += (size_t)snprintf(line + at, size - at, " %llu", dcvs_ms_at[i] / 1000000);
		}
		snprintf(line + at, size - at, " soc %u step %u of %u test %d policy %u needed %u load %u app %d\n", dcvs_soc,
		    dcvs_soc_step, dcvs_soc_most, gpu_temp_test, hakios_gpu_dcvs_policy, dcvs_deadline.last_needed,
		    dcvs_deadline.load_level, adreno_dcvs_app(&dcvs_deadline, dcvs_ns()));
	}
}

/*
 * kern.hakios.gpu_temp_test (root; for testing the cap): millidegrees both GPU sensors are read as from now on, from
 * 1 to 125000; 0, the sensors again. The worker's next look (50 ms) caps the speed by it; board/thermal.c still reads
 * the real sensors. With the GPU's lock held.
 */
int
hakios_gpu_temp_test(int millidegrees)
{
	if (millidegrees < 0 || millidegrees > 125000) {
		return EINVAL;
	}
	if (!dcvs_running) {
		return ENXIO;
	}
	gpu_temp_test = millidegrees;
	printf("adreno: gpu-dcvs: kern.hakios.gpu_temp_test=%d: %s\n", millidegrees,
	    millidegrees ? "both sensors read as this" : "the sensors again");
	return 0;
}

int
hakios_gpu_temp_test_value(void)
{
	return gpu_temp_test;
}

/* ---- beside the steps: the core's power collapse between frames (board feature gpu-ifpc) -------------------- */

/*
 * Set up by step 17 (the GMU's feature) and step 20 (the restore list, the clock gating), for an A730 that is kept;
 * "inter-frame power collapse" above, after the ring, has how the core's registers are reached meanwhile. Here: the
 * hand-over, once the steps are over (the hold the steps had on the core let go, and the GMU's counter of collapses
 * started), the end of the run, and the sysctls (BoardGPU.cpp, under the GPU's lock):
 *
 *   gpu_ifpc=0                    not set up at all (step 17)
 *   kern.hakios.gpu_ifpc          1 the core may collapse; 0 it may not, from now on: the GMU asked to keep it up as at
 *                                 step 17 (this firmware says yes to the feature turned off and goes on collapsing:
 *                                 negroni-dev's test run 2)
 *   kern.hakios.gpu_ifpc_state    a line: set up, allowed, given up; collapses so far (the GMU's own count); whether
 *                                 the core is down now; wakes and failed ones
 */
static bool
gpu_ifpc_count(uint64_t *count)
{
	for (unsigned i = 0; i < 4; i++) {
		uint32_t hi = rd(gmu.base + GMU_IFPC_COUNT_HI), lo = rd(gmu.base + GMU_IFPC_COUNT_LO);

		if (rd(gmu.base + GMU_IFPC_COUNT_HI) == hi) {
			*count = (uint64_t)hi << 32 | lo;
			return true;
		}
	}
	return false;
}

/* The steps are over and the GPU is kept (single-threaded at boot, or under gGPULock on runtime resume). */
static void
gpu_ifpc_handover(void)
{
	if (!ifpc_config) {
		return;
	}
	wr(gmu.base + GMU_IFPC_COUNT_SELECT, (rd(gmu.base + GMU_IFPC_COUNT_SELECT) & ~0xffu) | 4);
	wr(gmu.base + GMU_COUNTERS_ON, 1);
	/* step 17's "keep the 3D core up" taken back (bit 31) unless IFPC is held off */
	if (ifpc_on) {
		wr(gmu.base + GMU_HOST2GMU_INTR_SET, 1u << 31);
	}
	gpu_gx_put();
	if (!slumber_resuming) {
		printf("adreno: gpu-ifpc: the GMU may now power the 3D core down between frames\n");
	}
}

/* The run ends (hakios_gpu_stop(), before the core is woken for the last time). */
static void
gpu_ifpc_stop(void)
{
	uint64_t count = 0;
	bool counted;

	if (!ifpc_config) {
		return;
	}
	counted = gpu_ifpc_count(&count);
	printf("adreno: gpu-ifpc: %llu collapses%s, %llu wakes asked for, %llu failed%s\n", count,
	    counted ? "" : " (the count did not read the same twice)", ifpc_wakes, ifpc_wake_failures,
	    ifpc_failed ? "; THE CORE WAS GIVEN UP" : "");
}

int
hakios_gpu_ifpc_control(int value, bool write)
{
	if (!write) {
		return (int)ifpc_on;
	}
	if (value < 0 || value > 1) {
		return EINVAL;
	}
	if (!ifpc_config || !gpu_kept || ifpc_failed || slumber_failed ||
	    __atomic_load_n(&power_quiescing, __ATOMIC_ACQUIRE)) {
		return ENXIO;
	}
	if ((uint32_t)value == ifpc_on) {
		return 0;
	}
	if (slumber_asleep && !gpu_runtime_resume()) {
		return EIO;
	}
	if (value == 0) {
		uint32_t granted = 0;

		wr(gmu.base + GMU_GMU2HOST_INTR_CLR, GMU_CORE_GRANTED);
		wr(gmu.base + GMU_HOST2GMU_INTR_SET, GMU_CORE_REQUEST);
		for (int i = 0; i < 5000 && !(granted & GMU_CORE_GRANTED); i++) {
			sleep_us(100);
			granted = rd(gmu.base + GMU_GMU2HOST_INTR_INFO);
		}
		wr(gmu.base + GMU_GMU2HOST_INTR_CLR, GMU_CORE_GRANTED);
		if (!(granted & GMU_CORE_GRANTED)) {
			ifpc_failed = 1;
			ifpc_wake_failures++;
			printf("adreno: gpu-ifpc: the GMU does not keep the core up when asked: it is given up\n");
			return EIO;
		}
	} else {
		wr(gmu.base + GMU_HOST2GMU_INTR_SET, 1u << 31);
	}
	ifpc_on = (uint32_t)value;
	return 0;
}

void
hakios_gpu_ifpc_line(char *line, size_t size)
{
	uint64_t count = 0;
	bool counted;

	if (!ifpc_config || !gpu_kept) {
		snprintf(line, size, "off (%s)\n", !hakios_board_has(HAKIOS_HAS_GPU_IFPC) ? "no gpu-ifpc on this board" :
		    !gpu_kept ? "the GPU is not kept" : "gpu_ifpc=0");
		return;
	}
	if (slumber_asleep) {
		snprintf(line, size, "on %u failed %u asleep 1 collapses -1 gx_status 0 power_state 0 wakes %llu wake_failures %llu "
		    "doorbell %u deferred %llu waited_us %llu\n", ifpc_on, ifpc_failed, ifpc_wakes, ifpc_wake_failures,
		    doorbell_started, doorbell_deferred, doorbell_wait_us());
		return;
	}
	counted = gpu_ifpc_count(&count);
	snprintf(line, size, "on %u failed %u collapses %lld gx_status %#x power_state %#x wakes %llu wake_failures %llu "
	    "doorbell %u deferred %llu waited_us %llu\n",
	    ifpc_on, ifpc_failed, counted ? (long long)count : -1ll, rd(gmu.base + GMU_GX_STATUS),
	    rd(gmu.base + GMU_RPMH_POWER_STATE), ifpc_wakes, ifpc_wake_failures, doorbell_started, doorbell_deferred,
	    doorbell_wait_us());
}

/* ---- beside the steps: deeper idle collapse (board feature gpu-slumber) ------------------------------------- */

/*
 * After 1 s with all fences complete and no new submissions, the worker puts the A730 into deeper slumber: drains
 * the ring, detaches completion IRQs, sends PREPARE_SLUMBER, resets the GMU, sleeps RSCC, disables SMMU streams,
 * and collapses CX. Client allocations, page tables, VAs, fence numbering, and the authenticated zap shader are
 * retained; on the next submission (or runtime sysctl write), resume restores CX, clocks, GMU firmware/HFI, SMMU,
 * ring, CP/IFPC, IRQs, counters and DCVS policy before publishing work. A suspend that fails is made good by force
 * (gpu_suspend_by_force()); only if that fails too, or a resume does, slumber_failed is latched and later submissions
 * are refused (no retry). The resume is also the second half of the A730's hang recovery (gpu_recover_a730(), below).
 *
 *   gpu_slumber=0                 not set up at all (the GPU stays awake)
 *   kern.hakios.gpu_slumber       1 deeper idle collapse allowed; 0 kept awake (wakes immediately if asleep)
 *   kern.hakios.gpu_slumber_state a line: on, asleep, failed, suspends, resumes, last transition us, cx_off
 *
 * From the OnePlus 10 Pro's port (negroni-dev's 39cd50c0, GPU-POWER-PLAN.md task 4).
 */
#define GPU_SLUMBER_IDLE_NS     1000000000ull

/*
 * What the SMMU refused the 3D core since the last look, said and forgotten so that the next one shows. A refused read
 * or write is ended there and the core goes on (SMMU_SCTLR_SERVE_AFTER_FAULT): what it drew may be wrong, but it is not
 * stuck, and the record of it says nothing about the core's state later. (Left standing, it made ring_run() take a core
 * that had done everything for a stuck one as it was put to sleep: its bus halted for good, the GMU then did not answer
 * "slumber", and the GPU was given up: run-20261226-025851.) With the GPU awake only; under gGPULock.
 */
static bool
gpu_fault_look(void)
{
	uint32_t context = smmu_context(&core_space);

	if (!core_space_is_on || (rd(smmu.base + context + SMMU_CB_FSR) & SMMU_FSR_ALL) == 0) {
		return false;
	}
	if (++gpu_faults <= GPU_FAULTS_SAID) {
		const struct adreno_sent *last = &gpu_sent[gpu_fence % GPU_TIMES];

		step = 0;
		space_faulted(&core_space);
		printf("adreno: gpu: that was the 3D core's fault %u in this run, seen with submission %u the last given (%s) and %u "
		    "done; the core goes on%s\n", gpu_faults, gpu_fence, last->who == ADRENO_SENT_WINDOW_SERVER ?
		    "the window server's" : last->who == ADRENO_SENT_PROGRAM ? "a program's" : "the kernel's",
		    *(volatile uint32_t *)(core_scratch.memory + GPU_FENCE_AT),
		    gpu_faults == GPU_FAULTS_SAID ? "; further ones are only counted" : "");
	}
	wr(smmu.base + context + SMMU_CB_FSR, SMMU_FSR_ALL);
	return true;
}

/*
 * A suspend that did not go as asked (a core that did not come to rest, a GMU that did not answer): everything given to
 * the GPU was done before it, so nothing is lost by taking the block down by force, as a hang's recovery does
 * (gpu_recover_a730()), and the next submission's resume starts it from nothing. Whether the block is down.
 */
static bool
gpu_suspend_by_force(void)
{
	/* (CX off already: no register of the GMU is to be reached any more, and there is nothing left to take down) */
	bool down = cx_off && !(rd(gpucc.base + GPUCC_GX_GDSCR) & GDSC_POWER_ON);

	if (!gpu_recover || gpu_recoveries >= GPU_RECOVERIES) {
		return false;
	}
	gpu_recoveries++;
	if (!down && !cx_off) {
		core_stuck = gpu_forcing = true;
		down = gpu_block_suspend(true);
		gpu_forcing = false;
	}
	core_stuck = false;
	if (!down) {
		gpu_recover_failures++;
	}
	return down;
}

static bool
gpu_runtime_suspend(void)
{
	uint64_t began = dcvs_ns();
	bool gx_access, off;

	(void)gpu_fault_look();
	slumber_stream1 = second_stream_is_on;
	slumber_irq = hakios_gpu_irq_active();
	gx_access = gpu_gx_get();
	core_stuck = !gx_access;
	if (gx_access) {
		core_stuck = !ring_run("drain before runtime suspend") || slumber_test_stuck;
		slumber_test_stuck = false;
	} else {
		core_runs = false;              /* never touch GX after a failed wake */
	}
	gpu_times();
	busy_valid = false;
	if (dcvs_running || ifpc_config) {
		wr(gmu.base + GMU_POWER_ENABLE, 0);
	}
	gpu_irq_stop();
	hfi_quiet = true;
	off = gpu_block_suspend(true);
	if (!off || core_stuck) {
		bool stuck = core_stuck, was_off = cx_off, down = gpu_suspend_by_force();

		printf("adreno: gpu-slumber: runtime suspend failed (off %d, stuck %d, cx_off %d): %s\n", off, stuck, was_off,
		    down ? "taken down by force; it starts afresh with the next submission" : "the GPU is given up");
		slumber_failed = !down;
	}
	hfi_quiet = false;
	slumber_suspend_us = (dcvs_ns() - began) / 1000;
	if (slumber_failed) {
		return false;
	}
	slumber_asleep = true;
	slumber_suspends++;
	return true;
}

static bool
gpu_runtime_resume(void)
{
	uint64_t began = dcvs_ns();

	if (!slumber_asleep || slumber_failed || __atomic_load_n(&power_quiescing, __ATOMIC_ACQUIRE)) {
		return false;
	}
	slumber_resuming = true;
	hfi_quiet = true;
	/* Mark potentially on before the first power write, including partial failure. */
	cx_off = false;
	if (!step_cx_power() || !step_clocks()) {
		goto failed;
	}
	gmu_space_is_on = true;
	if (!space_on(&gmu_space, GMU_MATCH, GMU_STREAM)) {
		goto failed;
	}
	/* No new allocations: firmware blocks, queue mapping and page tables persist. */
	for (unsigned i = 0; i < gmu_block_count; i++) {
		bzero((void *)gmu_blocks[i].memory, gmu_blocks[i].size);
		to_memory(gmu_blocks[i].memory, gmu_blocks[i].size);
	}
	for (unsigned i = 0; i < gmu_hfi.size / 4; i++) {
		((volatile uint32_t *)hfi)[i] = 0;
	}
	hakios_barrier();
	if (!step_gmu_firmware() || !step_gmu_start() || !step_gmu_queues() || !step_core_power()) {
		goto failed;
	}
	core_space_is_on = true;
	if (!space_on(&core_space, CORE_MATCH, CORE_STREAM)) {
		goto failed;
	}
	if (slumber_stream1) {
		second_stream_is_on = true;
		if (!space_stream(&core_space, SECOND_MATCH, 1)) {
			goto failed;
		}
	}
	/* Nothing is pending. Restart an empty ring; retain all fence/timing words. */
	ring_at = ring_sent = 0;
	bzero((void *)core_ring.memory, core_ring.size);
	to_memory(core_ring.memory, core_ring.size);
	*(volatile uint32_t *)(core_scratch.memory + 0x80) = 0;
	*(volatile uint32_t *)(core_scratch.memory + 0x100) = 0;
	to_memory(core_scratch.memory + 0x80, 0x84);
	if (!step_core_start() || !step_core_commands()) {
		goto failed;
	}
	if (slumber_irq) {
		gpu_irq_start();
		if (!hakios_gpu_irq_active()) {
			goto failed;
		}
	}
	gpu_ifpc_handover();
	gpu_dcvs_counters_start();
	hfi_quiet = false;
	slumber_resuming = false;
	slumber_asleep = false;
	/* Restore DCVS policy and thermal ceiling before the next user command. */
	if (dcvs_running && !dcvs_failed) {
		int32_t mc[2] = { 0, 0 };
		unsigned cap, target;

		dcvs_temps_valid = gpu_temperatures(mc);
		dcvs_mc[0] = mc[0];
		dcvs_mc[1] = mc[1];
		dcvs_cap = adreno_thermal_cap(dcvs_cap, dcvs_top, dcvs_temps_valid, mc[0], mc[1]);
		dcvs_soc_look();
		cap = dcvs_ceiling();
		target = !dcvs_auto ? dcvs_manual : hakios_gpu_dcvs_policy != 0 ? dcvs_deadline.last_needed : cap;
		target = target < cap ? target : cap;
		gpu_vote(target);
		if (dcvs_failed) {
			goto failed;
		}
	}
	slumber_idle_ns = 0;
	slumber_resumes++;
	slumber_resume_us = (dcvs_ns() - began) / 1000;
	return true;
failed:
	/* One bounded attempt. Quiesce partial initialization; never retry or claim recovery. */
	hfi_quiet = true;
	if (core_is_on && !gpu_gx_get()) {
		core_runs = false;
	}
	gpu_irq_stop();
	core_stuck = true;
	(void)gpu_block_suspend(true);
	hfi_quiet = false;
	slumber_resuming = false;
	slumber_asleep = false;
	slumber_failed = true;
	busy_valid = false;
	slumber_resume_us = (dcvs_ns() - began) / 1000;
	printf("adreno: gpu-slumber: runtime resume failed after %llu us: the GPU is given up\n", slumber_resume_us);
	return false;
}

/* ---- beside the steps: the A730's hang recovery (gpu_recover, on by default on gen7) ----------------------------- */

/*
 * A submission the A730 does not finish: the whole GPU block is powered down by force and brought up again, and what
 * was outstanding is given up as done. As Linux does it for a GPU whose GMU runs firmware of its own (a6xx_recover():
 * the GMU stopped -- a6xx_gmu_force_off() once it has hung -- and the GPU started afresh; KGSL's gen7 fault recovery
 * the same: gen7_gmu_suspend(), then the full boot), and not as the A6XX path above does it, by the core's reset line
 * alone with the GMU left running, which Linux never does on such a part.
 *
 * Down: the core's bus halted for good, the core reset, the GMU's processor reset, its RPMh channel put to sleep, the
 * SMMU's streams sent to fault, CX collapsed -- gpu_block_suspend() with gpu_forcing, which skips the GMU's idle state
 * and "slumber", neither of which a GMU with a core stuck at work gives. Up: gpu-slumber's resume (gpu_runtime_resume()),
 * verified on the phone: CX, clocks, GMU firmware and HFI, the SMMU's streams, an empty ring, the command processor,
 * IFPC, IRQs, counters and the DCVS vote. What persists across it is what persists across slumber: every client's
 * buffers and addresses, page tables, the fence numbering, the zap shader that TrustZone has already authenticated (Linux
 * does not load it again after a recovery either: a6xx_zap_shader_init keeps a flag).
 *
 * Given up: every submission up to the last is called done (msm_gpu.c recover_worker: "advance the fence by one more to
 * clear the faulting submit"); they did not run, and whatever they were to draw is not there. Their times are not
 * counted. A program whose next frame draws everything it needs (CoreAnimation, Metal) carries on.
 *
 * gpu_recover=0 turns it off: a hung core then costs the run, as it did before.
 */
static bool
gpu_recover_a730(void)
{
	uint64_t began = dcvs_ns(), resumes = slumber_resumes, resume_us = slumber_resume_us;
	uint32_t done = *(volatile uint32_t *)(core_scratch.memory + GPU_FENCE_AT);
	bool off = true, up = true;

	if (slumber_failed || __atomic_load_n(&power_quiescing, __ATOMIC_ACQUIRE)) {
		return false;
	}
	if (gpu_recoveries >= GPU_RECOVERIES) {
		printf("adreno: gpu: the 3D core has been recovered %u times in this run already: no more\n", gpu_recoveries);
		gpu_lost = true;
		return false;
	}
	gpu_recoveries++;
	step = 0;
	newest_step = ~0u;
	if (!slumber_asleep) {
		/* (asleep, nothing was outstanding: there is nothing to take down) */
		slumber_stream1 = second_stream_is_on;
		slumber_irq = hakios_gpu_irq_active();
		if (!gpu_gx_get()) {
			core_runs = false;      /* (a core that does not wake is not reached: no register of its half is read) */
		}
		busy_valid = false;
		if (dcvs_running || ifpc_config) {
			wr(gmu.base + GMU_POWER_ENABLE, 0);
		}
		gpu_irq_stop();
		hfi_quiet = true;
		core_stuck = gpu_forcing = true;
		off = gpu_block_suspend(true);
		core_stuck = gpu_forcing = false;
		if (off) {
			slumber_asleep = true;
			up = gpu_runtime_resume();
		}
		hfi_quiet = false;
		slumber_resumes = resumes;      /* (a recovery is not a slumber) */
		slumber_resume_us = resume_us;
	}
	/* (and the waiters let go, also if it did not work: a GPU with no power writes no fence) */
	*(volatile uint32_t *)(core_scratch.memory + GPU_BV_FENCE_AT) = gpu_fence;
	*(volatile uint32_t *)(core_scratch.memory + GPU_FENCE_AT) = gpu_fence;
	to_memory(core_scratch.memory + GPU_FENCE_AT, 0x20);
	thread_wakeup((event_t)&hakios_gpu_fence_event);
	gpu_given_up += (uint32_t)(gpu_fence - done);
	gpu_timed = gpu_fence;
	gpu_hang.since = 0;
	gpu_recover_us = (dcvs_ns() - began) / 1000;
	if (!off || !up) {
		gpu_lost = true;
		gpu_recover_failures++;
		printf("adreno: gpu: THE A730 DOES NOT COME BACK after a hang (%s, %llu us): it is given up for this run\n",
		    !off ? "it did not power down" : "it did not start again", gpu_recover_us);
		return false;
	}
	ifpc_failed = 0;                        /* (a core that did not wake was the hang; IFPC is set up afresh by the resume) */
	printf("adreno: gpu: THE A730 IS RECOVERED (%u time%s in this run, %llu us): submissions %u to %u given up as done\n",
	    gpu_recoveries, gpu_recoveries == 1 ? "" : "s", gpu_recover_us, done + 1, gpu_fence);
	return true;
}

/*
 * For the power worker: work outstanding and no progress for GPU_HANG_NS. Progress is a fence written, or the command
 * processor (PLACE, gpu_place(); 0: not looked at) further on in what it was given: it waits for a dispatch or a draw to
 * end before it goes on to the next. By the fence alone, a submission of a program that computes in earnest was taken for a
 * hang and thrown away at 2 s, however steadily it ran: Geekbench 7's fluid simulation hands over 2600 dispatches at once,
 * some 3.6 s of a warm GPU. One submission gets GPU_HANG_LONGEST_NS at most. NOW is not 0. Pure, for the host test.
 */
static bool
adreno_hang_due(uint32_t done, uint32_t last, uint64_t place, uint64_t now, struct adreno_hang *h)
{
	if ((int32_t)(done - last) >= 0) {
		h->since = 0;
		return false;
	}
	if (h->since == 0 || done != h->seen) {
		h->seen = done;
		h->place = place;
		h->since = h->began = now;
		return false;
	}
	if (place != 0 && place != h->place) {
		if (h->place != 0) {
			h->since = now;
		}
		h->place = place;
	}
	return now - h->since >= GPU_HANG_NS || now - h->began >= GPU_HANG_LONGEST_NS;
}

/* Where the command processor is: the ring, and both levels of command buffers, in one number (never 0; 0: the core is not up). */
static uint64_t
gpu_place(void)
{
	uint64_t place = 0xcbf29ce484222325ull;
	uint32_t at[5];

	if (ifpc_failed || !gpu_gx_get()) {
		return 0;
	}
	at[0] = rd(gpu.base + CP_RB_RPTR);
	at[1] = rd(gpu.base + CP_IB1_BASE);
	at[2] = rd(gpu.base + CP_IB1_REM_SIZE);
	at[3] = rd(gpu.base + CP_IB2_BASE);
	at[4] = rd(gpu.base + CP_IB2_REM_SIZE);
	gpu_gx_put();
	for (unsigned i = 0; i < 5; i++) {
		place = (place ^ at[i]) * 0x100000001b3ull;
	}
	return place != 0 ? place : 1;
}

static bool
gpu_hangcheck(uint64_t now)
{
	volatile uint32_t *word = (volatile uint32_t *)(core_scratch.memory + GPU_FENCE_AT);
	uint64_t place = 0;

	if (!gpu_recover || gpu_lost || !adreno_gen7()) {
		return false;
	}
	to_memory((vm_offset_t)word, 4);
	now = now ? now : 1;
	/* (a frame is done long before that, and costs no register read) */
	if (gpu_hang.since != 0 && *word == gpu_hang.seen && now - gpu_hang.began >= GPU_HANG_LOOK_NS) {
		place = gpu_place();
	}
	return adreno_hang_due(*word, gpu_fence, place, now, &gpu_hang);
}

/*
 * Whether the power worker looks for hangs: then every submission ends, by itself or given up, and a wait that runs out
 * has met work that goes on, not a core to be reset.
 */
bool hakios_gpu_watched(void);
bool
hakios_gpu_watched(void)
{
	return gpu_kept && gpu_recover && !gpu_lost && !slumber_failed && adreno_gen7() &&
	    !__atomic_load_n(&power_quiescing, __ATOMIC_ACQUIRE);
}

/* The worker found the core stopped (or gpu-ifpc gave it up): reported, and recovered. False: the GPU is given up. */
static bool
gpu_hang_found(const char *why)
{
	gpu_hangchecks++;
	hakios_gpu_report(why);
	hakios_gpu_say_whose();         /* (iokit/Kernel/BoardGPU.cpp: whose command buffers those were) */
	return hakios_gpu_recover();
}

/*
 * kern.hakios.gpu_hang (root, written; for testing the recovery): one submission of the kernel's own that the A730
 * never finishes. 1: the command processor waits for a word of memory that never changes (CP_WAIT_REG_MEM); 2: a
 * command buffer at an address nothing is mapped at (the SMMU answers with an abort: no command the core can run).
 * 3: nothing is given to the core, but the next gpu-slumber finds it stuck (gpu_suspend_by_force()).
 */
#define GPU_HANG_IB_AT          0xc00           /* in the scratch page: the commands of kind 1 */
#define GPU_HANG_WORD_AT        0xd00           /* ... and the word they wait for */
#define GPU_HANG_UNMAPPED       0x1ff00000ull   /* below GPU_ADDRESSES_START, above everything the steps map */
#define CP_WAIT_REG_MEM         0x3c

int
hakios_gpu_hang_test(int kind)
{
	uint32_t *ib = (uint32_t *)(core_scratch.memory + GPU_HANG_IB_AT);
	uint64_t address;
	uint32_t words = 0, fence;

	if (!gpu_kept || !adreno_gen7() || gpu_lost) {
		return ENXIO;
	}
	if (kind == 3) {
		slumber_test_stuck = true;
		return 0;
	}
	if (kind == 1) {
		*(volatile uint32_t *)(core_scratch.memory + GPU_HANG_WORD_AT) = 0;
		ib[words++] = 7u << 28 | 6 | odd_parity(6) << 15 | CP_WAIT_REG_MEM << 16 | odd_parity(CP_WAIT_REG_MEM) << 23;
		ib[words++] = 3 | 1u << 4;              /* WRITE_EQ, POLL_MEMORY (adreno_pm4.xml) */
		ib[words++] = CORE_SCRATCH_ADDRESS + GPU_HANG_WORD_AT;
		ib[words++] = 0;
		ib[words++] = 1;                        /* the word is to become 1, and stays 0 */
		ib[words++] = ~0u;
		ib[words++] = 16;
		to_memory(core_scratch.memory + GPU_HANG_IB_AT, 0x200);
		address = CORE_SCRATCH_ADDRESS + GPU_HANG_IB_AT;
	} else if (kind == 2) {
		address = GPU_HANG_UNMAPPED;
		words = 64;
	} else {
		return EINVAL;
	}
	fence = hakios_gpu_submit(&address, &words, 1);
	printf("adreno: gpu: kern.hakios.gpu_hang=%d: submission %u %s\n", kind, fence,
	    kind == 1 ? "waits for memory that never changes" : "runs commands at an address nothing is mapped at");
	return fence != 0 ? 0 : EIO;
}

void
hakios_gpu_recover_line(char *line, size_t size)
{
	if (!gpu_kept || !gpu_recover) {
		snprintf(line, size, "off (%s)\n", !gpu_kept ? "the GPU is not kept" : "gpu_recover=0");
		return;
	}
	if (adreno_gen7() && !gpu_lost && !slumber_asleep && !slumber_failed && !__atomic_load_n(&power_quiescing, __ATOMIC_ACQUIRE)) {
		(void)gpu_fault_look();         /* (what the last submission did, without waiting for the worker's look) */
	}
	snprintf(line, size, "on 1 recoveries %u hangchecks %u failed %u lost %d given_up %llu last_us %llu faults %u\n",
	    gpu_recoveries, gpu_hangchecks, gpu_recover_failures, gpu_lost, gpu_given_up, gpu_recover_us, gpu_faults);
}

static bool
gpu_slumber_start(void)
{
	uint32_t wanted = 1;

	slumber_config = slumber_on = 0;
	if (!gpu_kept || !adreno_gen7() || !hakios_board_has(HAKIOS_HAS_GPU_SLUMBER)) {
		return false;
	}
	/* gpu_slumber=0: deeper idle collapse off (gpu-slumber; on without it) */
	if (PE_parse_boot_argn("gpu_slumber", &wanted, sizeof(wanted)) && wanted == 0) {
		printf("adreno: gpu-slumber: off (gpu_slumber=0)\n");
		return false;
	}
	slumber_config = slumber_on = 1;
	slumber_idle_ns = 0;
	printf("adreno: gpu-slumber: deeper idle collapse after 1 s without work\n");
	return true;
}

static void
gpu_slumber_stop(void)
{
	if (!slumber_config) {
		return;
	}
	printf("adreno: gpu-slumber: %llu suspends, %llu resumes (last %llu / %llu us)%s\n", slumber_suspends,
	    slumber_resumes, slumber_suspend_us, slumber_resume_us, slumber_failed ? "; THE GPU WAS GIVEN UP" : "");
}

/* Called under gGPULock once the GPU is kept: start DCVS and/or slumber; returns whether the periodic worker is needed. */
bool
hakios_gpu_power_start(void)
{
	bool dcvs = gpu_dcvs_start();
	bool slumber = gpu_slumber_start();

	if (gpu_kept && gpu_recover && adreno_gen7()) {
		printf("adreno: gpu: hang recovery on: no progress for 2 s, or 10 s of one submission, powers the A730 down and up again\n");
	}
	return dcvs || slumber || (gpu_kept && gpu_recover && adreno_gen7());
}

/*
 * The system about to sleep (GenericARMPE::sleepKernel() through BoardGPU.cpp, under gGPULock): slumber now rather than
 * after GPU_SLUMBER_IDLE_NS, since the worker's tick does not run while the system sleeps. Awake, the GMU's vote kept
 * CX up through whole test sleeps that came seconds after the display went off (run-20261127-042012: the AOP's CX
 * monitor showed GPU in 17 of 42 lines, no aosd/cxsd with the APSS sleep set armed). 1 asleep (or now), 0 awake
 * (work outstanding, slumber off or failed), -1 no GPU.
 */
int hakios_gpu_slumber_now(void);
int
hakios_gpu_slumber_now(void)
{
	if (!gpu_kept || gpu_lost) {
		return -1;
	}
	if (slumber_asleep) {
		return 1;
	}
	if (!slumber_on || slumber_failed || gpu_irq_state == 2 || !hakios_gpu_done(gpu_fence) ||
	    __atomic_load_n(&power_quiescing, __ATOMIC_ACQUIRE)) {
		return 0;
	}
	return gpu_runtime_suspend() ? 1 : 0;
}

/* The worker's tick under gGPULock: returns ms until the next tick, or 0 to stop. */
uint32_t
hakios_gpu_power_tick(void)
{
	uint64_t now;
	uint32_t idle = slumber_config ? 50 : gpu_recover && adreno_gen7() ? 250 : 0;

	if (!gpu_kept || gpu_lost || slumber_failed || __atomic_load_n(&power_quiescing, __ATOMIC_ACQUIRE)) {
		return 0;
	}
	if (ifpc_failed) {
		/* (gpu-ifpc gave a core up that did not wake: with gpu_recover, that is a hang like any other) */
		return gpu_recover && adreno_gen7() && gpu_hang_found("gpu-ifpc: the 3D core did not wake") ? 50 : 0;
	}
	if (slumber_asleep) {
		return 1000;                    /* asleep: never touch powered-off CX/GMU/GX (a look a second, coalesced: BoardGPU.cpp) */
	}
	now = dcvs_ns();
	(void)gpu_fault_look();
	if (gpu_hangcheck(now)) {
		return gpu_hang_found(now - gpu_hang.since >= GPU_HANG_NS ? "no progress for 2 s" : "one submission for 10 s") ? 50 : 0;
	}
	if (slumber_on && gpu_irq_state != 2 && hakios_gpu_done(gpu_fence)) {
		if (slumber_idle_ns == 0) {
			slumber_idle_ns = now;
		}
		if (now - slumber_idle_ns >= GPU_SLUMBER_IDLE_NS) {
			return gpu_runtime_suspend() ? 250 : 0;
		}
	} else {
		slumber_idle_ns = 0;
	}
	if (dcvs_running && !dcvs_failed) {
		uint32_t ms = gpu_dcvs_tick();

		if (ms == 0) {
			return idle;
		}
		return slumber_on ? 50 : ms;
	}
	return idle;
}

int
hakios_gpu_slumber_control(int value, bool write)
{
	if (!write) {
		return (int)slumber_on;
	}
	if (value < 0 || value > 1) {
		return EINVAL;
	}
	if (!slumber_config || !gpu_kept || slumber_failed || __atomic_load_n(&power_quiescing, __ATOMIC_ACQUIRE)) {
		return ENXIO;
	}
	if (value == 0 && slumber_asleep && !gpu_runtime_resume()) {
		return EIO;
	}
	slumber_on = (uint32_t)value;
	slumber_idle_ns = 0;
	return 0;
}

void
hakios_gpu_slumber_line(char *line, size_t size)
{
	if (!slumber_config || !gpu_kept) {
		snprintf(line, size, "off (%s)\n", !hakios_board_has(HAKIOS_HAS_GPU_SLUMBER) ? "no gpu-slumber on this board" :
		    !gpu_kept ? "the GPU is not kept" : "gpu_slumber=0");
		return;
	}
	snprintf(line, size, "on %u asleep %d failed %d suspends %llu resumes %llu suspend_us %llu resume_us %llu cx_off %d\n",
	    slumber_on, slumber_asleep, slumber_failed, slumber_suspends, slumber_resumes, slumber_suspend_us,
	    slumber_resume_us, cx_off);
}

/* ---- beside the steps: what the firmware left the display doing (boot-arg display_probe=1) ---------------- */

/*
 * The panel is a DSI video panel (dt: qcom,mdss_dsi_m20_36_02_0a_dsc_vid: 1080 x 2400 at 120
 * frames a second, 2432 lines with the porches; or at 60 with a longer vertical front porch):
 * the display controller sends it the framebuffer over and over at the rate of its timing
 * registers, which nobody has touched since the firmware. This reads them. Each read is behind
 * a check that what it reads has its clock: the bus clock of the display's clock controller (by
 * GCC, which answers always; the firmware leaves it off, Linux keeps it on always, and so it is
 * turned on here: one write), in that controller the display block's power switch and the bus
 * clock of its registers (the firmware set the panel going and took that clock away again; it
 * is turned on here: the other write, and the last), then the timing of the interface the panel
 * hangs on (Linux's dpu_hw_intf.c has the registers' meaning) and its two counters, read twice a
 * known time apart: how many frames a second the panel is really sent. Neither clock is turned
 * off again. Every access is announced and waited for (adreno_pause), as in the newest step.
 *
 * Seen: 476 clocks a line (360 of them picture: the panel takes it compressed three to one),
 * 2432 lines a frame of which 2400 are shown, and 119.93 frames a second: the panel runs in
 * its 120 Hz mode, whatever is put into the framebuffer 60 times a second. The two counters
 * count although the register that enables them reads 0; the line counter goes from 0 to 2431,
 * 429 lines in 1.47 ms. (The first clock is found off again by the next kernel.)
 */
static struct block dispcc = { "dispcc", 0, 0x20000 };                  /* soc: clocks { } dispcc */
static struct block disp_intf;                                          /* the interface the panel hangs on */
#define GCC_DISP_AHB_CBCR       (hakios_board()->clocks.gcc_disp_ahb_cbcr)      /* gcc_disp_ahb_clk */
/*
 * Where the clocks and the panel's interface are differs between SoCs (on shima the DSI interfaces are
 * intf1 and intf2 at 0x6b800 and 0x6c000 in the display block; yupik has its one elsewhere), so it is
 * the board's data: its soc.dtsi, clocks { } and display { } intf1.
 */
struct display_layout {
	uint32_t core_gdscr, pclk0_cbcr, mdp_cbcr, ahb_cbcr;
	uint32_t intf_page, intf_at;                    /* the interface's page, and its registers within it */
};
/* the board's (board/board.h: clocks { } and display { } of its SoC's file), once display_layout_known() has said yes */
static struct display_layout display_of_board;
static const struct display_layout *display = &display_of_board;

static bool
display_layout_known(void)
{
	const struct hakios_board *board = hakios_board();

	if (board == NULL || board->display.intf == 0 || board->clocks.dispcc == 0) {
		return false;
	}
	gcc.phys = board->clocks.gcc;
	dispcc.phys = board->clocks.dispcc;
	display_of_board = (struct display_layout){
		.core_gdscr = board->clocks.dispcc_mdss_gdscr, .pclk0_cbcr = board->clocks.dispcc_mdss_pclk0_cbcr,
		.mdp_cbcr = board->clocks.dispcc_mdss_mdp_cbcr, .ahb_cbcr = board->clocks.dispcc_mdss_ahb_cbcr,
		.intf_page = board->display.intf & ~0xfffu, .intf_at = board->display.intf & 0xfffu,
	};
	return true;
}
#define DISPCC_MDSS_CORE_GDSCR  (display->core_gdscr)
#define DISPCC_MDSS_PCLK0_CBCR  (display->pclk0_cbcr)
#define DISPCC_MDSS_MDP_CBCR    (display->mdp_cbcr)
#define DISPCC_MDSS_AHB_CBCR    (display->ahb_cbcr)
#define INTF_TIMING_ENGINE_EN   (display->intf_at + 0x000)
#define INTF_HSYNC_CTL          (display->intf_at + 0x008)      /* clocks a line << 16 | of which the pulse */
#define INTF_VSYNC_PERIOD       (display->intf_at + 0x00c)      /* clocks a frame */
#define INTF_DISPLAY_V_START    (display->intf_at + 0x01c)      /* clocks before the first line shown, and */
#define INTF_DISPLAY_V_END      (display->intf_at + 0x024)      /* ... up to the last */
#define INTF_DISPLAY_HCTL       (display->intf_at + 0x03c)
#define INTF_FRAME_LINE_COUNT_EN (display->intf_at + 0x0a8)
#define INTF_FRAME_COUNT        (display->intf_at + 0x0ac)
#define INTF_LINE_COUNT         (display->intf_at + 0x0b0)

static void
display_probe(void)
{
	uint32_t saved_fine = fine, line, frame, shown, counting, frames[2], lines[2], bus;
	uint64_t times[2];

	step = newest_step = 0;
	fine = 1;
	disp_intf = (struct block){ "intf1", display->intf_page, 0x1000 };
	announce("the display: has its clock controller its bus clock (gcc 0x127004; GCC answers always)");
	if (get(&gcc, "disp_ahb_cbcr", GCC_DISP_AHB_CBCR) & CBCR_OFF) {
		announce("turn the bus clock of the display's clock controller on (gcc 0x127004 bit 0: THE ONE WRITE)");
		put(&gcc, "disp_ahb_cbcr", GCC_DISP_AHB_CBCR, rd(gcc.base + GCC_DISP_AHB_CBCR) | CBCR_ENABLE);
		sleep_ms(10);
	}
	/*
	 * Turned on, the register still says the clock is off (seen: 0x8000000b). Its bit 1 is
	 * set as the firmware left it: the clock is gated by the hardware itself while nobody
	 * talks to the block, and that is what "off" then means. Linux turns the clock on the same
	 * way, never looks at this bit and reads the clock controller next; so does this, if the
	 * clock is at least asked for.
	 */
	if (!(get(&gcc, "disp_ahb_cbcr", GCC_DISP_AHB_CBCR) & CBCR_ENABLE)) {
		printf("adreno: 0: the display's clock controller has no bus clock, and does not get one: nothing more is read\n");
		goto out;
	}
	announce("the display block's power switch and clocks, in its clock controller (NOT READ BEFORE)");
	get(&dispcc, "mdss_mdp_cbcr", DISPCC_MDSS_MDP_CBCR);
	get(&dispcc, "mdss_pclk0_cbcr", DISPCC_MDSS_PCLK0_CBCR);
	if (!(get(&dispcc, "mdss_core_gdscr", DISPCC_MDSS_CORE_GDSCR) & GDSC_POWER_ON)) {
		printf("adreno: 0: the display block is without power: nothing more is read\n");
		goto out;
	}
	bus = get(&dispcc, "mdss_ahb_cbcr", DISPCC_MDSS_AHB_CBCR);
	if (bus & CBCR_OFF) {
		/* (seen: the power switch on, the display's own clock and the pixel clock running, this one off: 0x80000000) */
		announce("turn the bus clock of the display block's registers on (dispcc mdss_ahb_cbcr bit 0: THE ONE WRITE THERE)");
		put(&dispcc, "mdss_ahb_cbcr", DISPCC_MDSS_AHB_CBCR, bus | CBCR_ENABLE);
		sleep_ms(10);
		bus = get(&dispcc, "mdss_ahb_cbcr", DISPCC_MDSS_AHB_CBCR);
	}
	if (bus & CBCR_OFF) {
		/* (Linux waits for this bit to go, and gives up if it does not: there is no clock to read the block with) */
		printf("adreno: 0: the bus clock of the display block's registers does not run (%#x): nothing more is read\n", bus);
		goto out;
	}
	announce("the timing of the interface the panel hangs on (NOT READ BEFORE)");
	get(&disp_intf, "timing_engine_en", INTF_TIMING_ENGINE_EN);
	line = get(&disp_intf, "hsync_ctl", INTF_HSYNC_CTL) >> 16;
	frame = get(&disp_intf, "vsync_period", INTF_VSYNC_PERIOD);
	shown = get(&disp_intf, "display_v_end", INTF_DISPLAY_V_END) - get(&disp_intf, "display_v_start", INTF_DISPLAY_V_START);
	get(&disp_intf, "display_hctl", INTF_DISPLAY_HCTL);
	counting = get(&disp_intf, "frame_line_count_en", INTF_FRAME_LINE_COUNT_EN);
	frames[0] = get(&disp_intf, "frame_count", INTF_FRAME_COUNT);
	lines[0] = get(&disp_intf, "line_count", INTF_LINE_COUNT);
	/* the two counters together, twice, a second apart by our own clock */
	quiet = true;
	for (int i = 0, again = 0; i < 2; i++) {
		frames[i] = rd(disp_intf.base + INTF_FRAME_COUNT);
		lines[i] = rd(disp_intf.base + INTF_LINE_COUNT);
		absolutetime_to_nanoseconds(mach_absolute_time(), &times[i]);
		/* (a frame began between the two reads: once more; but not for ever, for a counter that never holds still) */
		if (rd(disp_intf.base + INTF_FRAME_COUNT) != frames[i] && again++ < 16) {
			i--;
			continue;
		}
		if (i == 0) {
			sleep_ms(1000);
		}
	}
	quiet = false;
	if (line != 0) {
		printf("adreno: 0: THE DISPLAY: %u lines a frame, of which %u shown, %u clocks a line (the device tree's timing "
		    "for 120 frames a second has 2432 lines; for 60, about twice that)\n", frame / line, (shown + 1) / line, line);
	}
	printf("adreno: 0: the interface's counters (frame_line_count_en %#x): frame %u line %u, then frame %u line %u %llu us "
	    "later\n", counting, frames[0], lines[0], frames[1], lines[1], (times[1] - times[0]) / 1000);
	if (line != 0 && frame >= line && frames[1] != frames[0] && times[1] > times[0]) {
		/* in thousandths of a frame a second: the frames gone by, and the part of one that the lines say */
		uint64_t per_frame = frame / line;
		uint64_t gone = (uint64_t)(frames[1] - frames[0]) * per_frame + lines[1] - lines[0];
		uint64_t rate = gone * 1000000000ull / per_frame * 1000 / (times[1] - times[0]);

		printf("adreno: 0: THE PANEL IS SENT %llu.%03llu FRAMES A SECOND (%llu lines in that time)\n", rate / 1000, rate % 1000,
		    gone);
	}
	/* where the scan is, read eight times a millisecond and a bit apart: how fast it goes down the panel */
	for (int i = 0; i < 8; i++) {
		uint64_t nanos;

		absolutetime_to_nanoseconds(mach_absolute_time(), &nanos);
		printf("adreno: 0: the scan: at %llu us line %u of frame %u\n", nanos / 1000 % 1000000, rd(disp_intf.base + INTF_LINE_COUNT),
		    rd(disp_intf.base + INTF_FRAME_COUNT));
		sleep_us(1300);
	}
	/*
	 * Who reads the framebuffer: the source pipes' fetch (their address, sizes, format, stride), the control path's
	 * layer and flush registers and the first mixer's stages -- for showing a frame by its address (flipping) rather
	 * than by writing it into the one buffer the firmware set going. The blocks as the device tree's sde node gives
	 * them, from the display block at 0xae00000: sspp vig0 0x5000, dma0-2 0x25000 0x27000 0x29000; ctl0 0x16000;
	 * mixer0 0x45000. Reads only.
	 */
	{
		/* (a pipe that is not fetching has its clock gated by the hardware, and a read of it hangs the bus -- dma1 in
		 * 202436-run.log, dma0 in 204350-run.log, which had answered once: the gating follows the pipe's idling. So each
		 * pipe's clock is forced on first, as Linux's dpu_hw_top setup_clk_force_ctrl does it -- the device tree's
		 * qcom,sde-sspp-clk-ctrl: vig0 0x2ac bit 0, dma0 0x2ac bit 8, dma1 0x2b4 bit 8, dma2 0x2c4 bit 8 in the top
		 * block at 0xae01000; its clk-status beside them -- and put back as it was after.) */
		static struct block pipes[4] = { { "sspp_vig0", 0x0ae05000, 0x1000 }, { "sspp_dma0", 0x0ae25000, 0x1000 },
						 { "sspp_dma1", 0x0ae27000, 0x1000 }, { "sspp_dma2", 0x0ae29000, 0x1000 } };
		static struct block mdp_top = { "mdp_top", 0x0ae01000, 0x1000 };
		static const uint32_t clk_ctrl[4] = { 0x2ac, 0x2ac, 0x2b4, 0x2c4 }, clk_bit[4] = { 0, 8, 8, 8 };
		static const uint32_t clk_status[4] = { 0x2b0, 0x2b0, 0x2b8, 0x2c8 }, status_bit[4] = { 0, 12, 12, 12 };
		static struct block ctl0 = { "ctl0", 0x0ae16000, 0x1000 }, lm0 = { "lm0", 0x0ae45000, 0x1000 };
		static const struct { const char *name; uint32_t at; } pipe_regs[] = {
			{ "src_size", 0x00 }, { "src_img_size", 0x04 }, { "src_xy", 0x08 }, { "out_size", 0x0c }, { "out_xy", 0x10 },
			{ "src0_addr", 0x14 }, { "src1_addr", 0x18 }, { "src_ystride0", 0x24 }, { "src_ystride1", 0x28 },
			{ "src_format", 0x30 }, { "src_unpack", 0x34 }, { "src_op_mode", 0x38 }, { "src_constant_color", 0x3c },
			{ "fetch_config", 0x48 }, { "danger_lut", 0x60 }, { "safe_lut", 0x64 }, { "sw_pix_ext_c0_lr", 0x100 },
			{ "traffic_shaper", 0x80 }, { "ubwc_static", 0x144 }, { "cdp_cntl", 0x134 }, { "multirect_opmode", 0x170 },
		};
		static const struct { const char *name; uint32_t at; } ctl_regs[] = {
			{ "layer0", 0x00 }, { "layer1", 0x04 }, { "layer2", 0x08 }, { "top", 0x14 }, { "flush", 0x18 }, { "start", 0x1c },
			{ "prepare", 0xd0 }, { "sw_reset", 0x30 }, { "layer0_ext", 0x40 }, { "layer0_ext2", 0x70 }, { "layer0_ext3", 0xa0 },
			{ "intf_active", 0xf4 }, { "cdm_active", 0xf8 }, { "fetch_pipe_active", 0xfc }, { "merge_3d_active", 0xe4 },
			{ "dsc_active", 0xe8 }, { "wb_active", 0xec }, { "intf_flush", 0x110 }, { "dsc_flush", 0x114 }, { "periph_flush", 0x128 },
		};
		announce("who reads the framebuffer: the source pipes, ctl0 and mixer 0 (0xae05000..0xae45000: NOT READ BEFORE)");
		for (int i = 0; i < 4; i++) {
			const uint32_t was = get(&mdp_top, "clk_ctrl", clk_ctrl[i]);

			get(&mdp_top, "clk_status", clk_status[i]);
			if (!(was & (1u << clk_bit[i]))) {
				put(&mdp_top, "clk_ctrl (the pipe's clock forced on)", clk_ctrl[i], was | (1u << clk_bit[i]));
				sleep_us(50);
			}
			printf("adreno: 0: %s: clock status %#x (bit %u)\n", pipes[i].name, get(&mdp_top, "clk_status", clk_status[i]), status_bit[i]);
			for (unsigned r = 0; r < sizeof(pipe_regs) / sizeof(pipe_regs[0]); r++) {
				get(&pipes[i], pipe_regs[r].name, pipe_regs[r].at);
			}
			if (!(was & (1u << clk_bit[i]))) {
				put(&mdp_top, "clk_ctrl (as it was)", clk_ctrl[i], was);
			}
		}
		/* (vig0's scaler, QSEED3lite at 0xa00, answers its version, 0x3000, and the word after it; the third read hung
		 * the bus: 203000-run.log -- not read) */
		for (unsigned r = 0; r < sizeof(ctl_regs) / sizeof(ctl_regs[0]); r++) {
			get(&ctl0, ctl_regs[r].name, ctl_regs[r].at);
		}
		get(&lm0, "op_mode", 0x00);
		get(&lm0, "out_size", 0x04);
		get(&lm0, "border_color_0", 0x08);
		for (int stage = 0; stage < 3; stage++) {
			get(&lm0, "stage_op", 0x20 + 0x18 * stage);
			get(&lm0, "stage_fg_alpha", 0x24 + 0x18 * stage);
			get(&lm0, "stage_bg_alpha", 0x28 + 0x18 * stage);
		}
	}
out:
	fine = saved_fine;
	newest_step = 0;
}

/*
 * Where the panel's own refresh is, for the display driver (iokit/Kernel/MiniIOMobileFramebuffer.cpp,
 * boot-arg fb_scan). Renoir's panel is a command-mode one (redwood's a video one: hakios_display_scan_video() below) (display_probe() there, 30 October: intf1's
 * timing engine off, its frame counter counting 60.0 a second): at every tearing-effect edge of the
 * panel the display controller reads the framebuffer out to it, about 8.6 ms, its line counter going
 * 1 to 2400, and stands still at line 1 in between. The same chain of checks as display_probe() comes
 * first, quietly: the clock controller's bus clock (GCC), the display block's power switch, the bus
 * clock of its registers -- turned on where off, exactly the two writes display_probe() makes, nothing
 * else written -- and every read after that looks again that the last of them still runs.
 */
static bool scan_ready, scan_video;

/*
 * A video panel (redwood's, display_probe() there: intf1's timing engine on, 476 clocks a line, 2432 lines a refresh at
 * 119.93 Hz, the picture's rows on lines 12 to 2411) is read out without pause: the line counter goes 0 to 2431 and
 * round again, a row read 12 lines after its number. What follows is the same -- a band of rows written between two
 * readouts of it -- with the readouts back to back.
 */
bool
hakios_display_scan_video(void)
{
	return scan_ready && scan_video;
}

extern bool hakios_display_hold(void) __attribute__((weak));
extern void hakios_display_release(void) __attribute__((weak));
static bool display_scan_start_held(void);

/* (the display powered down is not touched: its clock controller then has no rail, MMCX at 0) */
bool
hakios_display_scan_start(void)
{
	bool ok;

	if (scan_ready) {
		return true;
	}
	if (hakios_display_hold != NULL && !hakios_display_hold()) {
		return false;
	}
	ok = display_scan_start_held();
	if (hakios_display_hold != NULL) {
		hakios_display_release();
	}
	return ok;
}

static bool
display_scan_start_held(void)
{
	uint32_t clock;

	if (!hakios_board_has(HAKIOS_HAS_DISPLAY_SCAN) || !display_layout_known()) {
		return false;                   /* (the board does not say where) */
	}
	need(&gcc);
	need(&dispcc);
	if (gcc.base == 0 || dispcc.base == 0) {
		return false;
	}
	clock = rd(gcc.base + GCC_DISP_AHB_CBCR);
	if (!(clock & CBCR_ENABLE)) {
		wr(gcc.base + GCC_DISP_AHB_CBCR, clock | CBCR_ENABLE);
		sleep_ms(10);
		if (!(rd(gcc.base + GCC_DISP_AHB_CBCR) & CBCR_ENABLE)) {
			return false;
		}
	}
	if (!(rd(dispcc.base + DISPCC_MDSS_CORE_GDSCR) & GDSC_POWER_ON)) {
		return false;
	}
	clock = rd(dispcc.base + DISPCC_MDSS_AHB_CBCR);
	if (clock & CBCR_OFF) {
		wr(dispcc.base + DISPCC_MDSS_AHB_CBCR, clock | CBCR_ENABLE);
		sleep_ms(10);
		if (rd(dispcc.base + DISPCC_MDSS_AHB_CBCR) & CBCR_OFF) {
			return false;
		}
	}
	disp_intf = (struct block){ "intf1", display->intf_page, 0x1000 };
	need(&disp_intf);
	scan_ready = disp_intf.base != 0;
	scan_video = scan_ready && rd(disp_intf.base + INTF_TIMING_ENGINE_EN) != 0;   /* (its own timing: a video panel) */
	return scan_ready;
}

/* The panel interface's frame counter and the line it is reading out now (1 between frames). */
bool
hakios_display_scan(uint32_t *frame, uint32_t *line)
{
	bool held;

	if (!scan_ready) {
		return false;
	}
	/* the display powered down (its clock controller then has no rail: MMCX at 0) is not read at all */
	held = hakios_display_hold == NULL || hakios_display_hold();
	if (!held) {
		return false;
	}
	if (dispcc.base == 0 || (rd(dispcc.base + DISPCC_MDSS_AHB_CBCR) & CBCR_OFF)) {
		scan_ready = false;             /* somebody took the registers' clock: never read them again */
		if (hakios_display_hold != NULL) {
			hakios_display_release();
		}
		return false;
	}
	*line = rd(disp_intf.base + INTF_LINE_COUNT);
	*frame = rd(disp_intf.base + INTF_FRAME_COUNT);
	if (hakios_display_hold != NULL) {
		hakios_display_release();
	}
	return true;
}

/*
 * Boot-arg gpu=1: is this the phone, and is its GPU's firmware in the small image? Then the
 * GPU is started and kept for the system to draw with, which is what
 * "adreno=21 adreno_skip=0x1c00 adreno_pause=0 adreno_keep=1" asks for at length: the steps
 * that only look (10 to 12) left out, no pauses, no watch. On a board without a GPU profile -- QEMU,
 * a phone whose board file lists no "gpu-a660" -- this is not reached, and not one register of the
 * above is touched.
 */
static bool
start_by_itself(void)
{
	static const char *const files[][4] = {
		{ "a660_gmu.bin", "a660_sqe.fw", "a660_zap.mdt", "a660_zap.b02" },
		{ "gmu_gen70000.bin", "a730_sqe.fw", "a730_zap.mdt", "a730_zap.b01" },
	};
	const char *const *required = files[adreno_gen7()];
	/* where the steps read it from: the profile's firmware directory (gpu { } firmware) */
	const char *directory = gpu_profile ? gpu_profile->firmware_directory : "fw";
	const char *missing = NULL;
	uint64_t size;

	if (gpu_profile == NULL) {
		printf("adreno: THE GPU IS NOT STARTED: this board has no GPU profile\n");
		return false;
	}
	image_asked_quietly = true;
	for (unsigned i = 0; i < sizeof(files[0]) / sizeof(files[0][0]) && missing == NULL; i++) {
		if (image_file(directory, required[i], &size) == NULL) {
			missing = required[i];
		}
	}
	image_asked_quietly = false;
	if (missing != NULL) {
		printf("adreno: THE GPU IS NOT STARTED: the small image has no %s/%s (the phone's /vendor/firmware/%s goes into "
		    "fw-gpu/); the system draws with its software renderer\n", directory, missing, missing);
		return false;
	}
	return true;
}

/*
 * Called while the system starts, before there is a root file system, and the start waits: for
 * as long as the steps and the watch after them last, nothing else writes to the log, so that
 * its end -- all that the loader's notes keep -- is about what is being done here.
 */
/*
 * Where the blocks are: the SoC file's adreno { } (and clocks { } for the global clock controller, rpmh { }
 * for the command database), of the board this kernel runs on. False when one is not given: nothing of
 * the GPU is touched at an address somebody guessed.
 */
static bool
blocks_of_board(void)
{
	const struct hakios_board *board = hakios_board();

	if (board == NULL || board->adreno.gpu == 0 || board->adreno.gmu == 0 || board->adreno.gpucc == 0 ||
	    board->adreno.cx_misc == 0 || board->adreno.rscc == 0 || board->adreno.smmu == 0 || board->adreno.pdc == 0 ||
	    board->adreno.qfprom == 0 || board->clocks.gcc == 0 || board->rpmh.cmd_db == 0 || board->rpmh.cmd_db_size == 0) {
		return false;
	}
	if (board->adreno.clock_layout >= sizeof(gpu_clocks_of) / sizeof(gpu_clocks_of[0])) {
		return false;
	}
	clk = &gpu_clocks_of[board->adreno.clock_layout];
	gcc.size = clk->gcc_size;
	gpucc.size = clk->gpucc_size;
	smmu.size = board->adreno.smmu_size != 0 ? board->adreno.smmu_size : 0x20000;
	gcc.phys = board->clocks.gcc;
	dispcc.phys = board->clocks.dispcc;     /* (0 without a display block described: display_layout_known() says) */
	qfprom.phys = board->adreno.qfprom;
	gpucc.phys = board->adreno.gpucc;
	gmu.phys = board->adreno.gmu;
	gpu.phys = board->adreno.gpu;
	gbif.phys = board->adreno.gpu + 4 * 0x3c00;
	cx_misc.phys = board->adreno.cx_misc;
	rscc.phys = board->adreno.rscc;
	smmu.phys = board->adreno.smmu;
	pdc.phys = board->adreno.pdc;
	tsens.phys = board->adreno.tsens;
	if (board->adreno.tsens_sensors[0] != 0 || board->adreno.tsens_sensors[1] != 0) {
		tsens_sensor[0] = board->adreno.tsens_sensors[0];
		tsens_sensor[1] = board->adreno.tsens_sensors[1];
	}
	return true;
}

void
hakios_adreno_init(void)
{
	static const char *const what[] = {
		"", "the clocks outside", "the fuses", "the clock controller", "the CX half's power", "the clocks", "the first words",
		"the GMU's RPMh sequencer", "the SMMU", "an SMMU context", "the GMU's memory", "TrustZone", "the zap shader's header",
		"the GMU's address space", "the GMU's firmware", "the GMU's start", "the GMU's message queues", "the 3D core's power",
		"the 3D core's address space", "the zap shader", "the 3D core's start", "the 3D core's first commands", "a frame"
	};
	uint32_t only = 0, done = 0, failed = 0, keep = 0;
	bool by_itself = false;

	if (!hakios_board_has(HAKIOS_HAS_GPU_A660) && !hakios_board_has(HAKIOS_HAS_GPU_A730)) {
		return;                 /* no Adreno on this board: nothing to say */
	}
	gpu_profile = adreno_profile_for_board();
	if (gpu_profile == NULL) {
		printf("adreno: disabled: the board lists \"gpu-a660\" or \"gpu-a730\" but its board.dts has no usable gpu { } "
		    "section\n");
		return;
	}
	if (!blocks_of_board()) {
		printf("adreno: disabled: the SoC file does not say where the GPU's blocks are (adreno { }, clocks { }, rpmh { })\n");
		gpu_profile = NULL;
		return;
	}
	printf("adreno: %s: %s (chip %#x), %u speeds up to %u MHz, default %u MHz\n", gpu_profile->board, gpu_profile->model,
	    gpu_profile->chip_id, gpu_profile->speed_count - 1, gpu_profile->speeds[gpu_profile->speed_count - 1].khz / 1000,
	    gpu_profile->speeds[gpu_profile->default_speed].khz / 1000);

	/* display_clocks=1: an opt-in, read-only look at the display clocks' state. MDP itself is deliberately not touched. */
	uint32_t display_clock_probe = 0;
	if (PE_parse_boot_argn("display_clocks", &display_clock_probe, sizeof(display_clock_probe)) && display_clock_probe &&
	    display_layout_known()) {
		const struct hakios_board *board = hakios_board();

		need(&gcc);
		if (gcc.base) {
			uint32_t cfg = rd(gcc.base + board->clocks.gcc_disp_ahb_cbcr);
			printf("display-clocks: gcc display ahb %#x\n", cfg);
			if (cfg & 1) {
				vm_offset_t cc = ml_io_map(board->clocks.dispcc, 0x20000);
				if (cc) {
					uint32_t gdsc = rd(cc + board->clocks.dispcc_mdss_gdscr), ahb = rd(cc + board->clocks.dispcc_mdss_ahb_cbcr);
					printf("display-clocks: gdsc %#x mdss ahb %#x\n", gdsc, ahb);
				}
			} else printf("display-clocks: upstream clock disabled; not reading DISPCC\n");
		}
	}
	if (PE_parse_boot_argn("display_probe", &only, sizeof(only)) && only) {
		if (display_layout_known()) {
			display_probe();
		} else {
			printf("adreno: display_probe=1: this board's SoC file has no display { } intf1 and clocks { }: nothing read\n");
		}
	}
	if (!PE_parse_boot_argn("adreno", &last_step, sizeof(last_step))) {
		if (!(PE_parse_boot_argn("gpu", &only, sizeof(only)) && only)) {
			return;
		}
		if (!start_by_itself()) {
			return;
		}
		by_itself = true;
		last_step = 21;
		skip_steps = 1u << 10 | 1u << 11 | 1u << 12;
		pause_ms = 0;
		watch_seconds = 0;
		keep = 1;
	}
	PE_parse_boot_argn("adreno_skip", &skip_steps, sizeof(skip_steps));
	if (PE_parse_boot_argn("adreno_only", &only, sizeof(only)) && only > 0 && only <= STEPS) {
		last_step = only;
		skip_steps = ~(1u << only);
	}
	PE_parse_boot_argn("adreno_pause", &pause_ms, sizeof(pause_ms));
	PE_parse_boot_argn("adreno_fine", &fine, sizeof(fine));
	if (last_step == 0) {
		return;                                 /* (adreno=0: the GPU is left alone) */
	}
	if (last_step > STEPS) {
		last_step = STEPS;
	}
	PE_parse_boot_argn("adreno_watch", &watch_seconds, sizeof(watch_seconds));
	for (newest_step = last_step; newest_step > 0 && (skip_steps & 1u << newest_step); newest_step--) {
	}
	PE_parse_boot_argn("adreno_keep", &keep, sizeof(keep));
	gpu_keep_asked = keep != 0;             /* (for step 17: gpu-ifpc only for a GPU that is kept) */

	printf("adreno: steps up to %u, without those in mask %#x; step %u is the new one and waits %u ms %s\n", last_step,
	    skip_steps, newest_step, pause_ms, fine ? "before every access" : "after each announcement");
	for (step = 1; step <= last_step; step++) {
		if (skip_steps & 1u << step) {
			continue;
		}
		if (!steps[step - 1]()) {
			printf("adreno: step %u: FAILED; the steps after it are not attempted\n", step);
			failed = step;
			break;
		}
		printf("adreno: step %u: done\n", step);
		done = step;
	}
	PE_parse_boot_argn("adreno_keep", &keep, sizeof(keep));
	if (keep) {
		if (done >= 21 && failed == 0 && core_runs) {        /* (step 22 asked for and failed: a core not to be kept) */
			gpu_free[0].start = GPU_ADDRESSES_START;
			gpu_free[0].size = GPU_ADDRESSES_SIZE;
			gpu_free_count = 1;
			bzero((void *)core_scratch.memory, 4096);
			to_memory(core_scratch.memory, 4096);
			PE_parse_boot_argn("gpu_exact", &gpu_exact, sizeof(gpu_exact));
			PE_parse_boot_argn("gpu_log", &gpu_log, sizeof(gpu_log));
			if (!PE_parse_boot_argn("gpu_recover", &gpu_recover, sizeof(gpu_recover))) {
				gpu_recover = adreno_gen7();    /* (the A730's: on; gpu_recover=0 turns it off) */
			}
			/* before any client exists: gpu_address_span() must not change under a live buffer */
			PE_parse_boot_argn("gpu_va", &gpu_va, sizeof(gpu_va));
			gpu_kept = true;
			gpu_irq_start();
			gpu_ifpc_handover();
			quiet = true;
			printf("adreno: THE GPU STAYS ON for the system to draw with: the service HakiosGPU\n");
			if (gpu_va != 0) {
				printf("adreno: the 3D core's addresses: %#llx..%#llx are the kernel's to give, "
				    "%llu KB a time%s (gpu_va=%u)\n", GPU_ADDRESSES_START,
				    GPU_ADDRESSES_START + GPU_ADDRESSES_SIZE - 1, GPU_ADDRESS_GRANULE >> 10,
				    gpu_va >= 2 ? ", with that much again left unmapped after every buffer" : "",
				    gpu_va);
			}
			HakiosGPUStart();
			return;
		}
		if (!by_itself) {
			printf("adreno: not kept: the steps did not get as far as a 3D core that takes commands\n");
		}
	}
	if (by_itself) {
		/* (one line for whoever wonders why the picture is drawn slowly; the steps' own lines are above it) */
		printf("adreno: THE GPU IS NOT STARTED: step %u (%s) failed; the system draws with its software renderer\n",
		    failed != 0 ? failed : 21, what[failed != 0 && failed <= STEPS ? failed : 21]);
	}
	/*
	 * Punishment for a write may come late (a reset some 17 seconds after it has been seen):
	 * keep the end of the log saying where things stand.
	 */
	for (uint32_t second = 1; second <= watch_seconds; second++) {
		sleep_ms(1000);
		printf("adreno: alive %u s after step %u; %s\n", second, done, last_write);
	}
	/*
	 * (a run that stopped where adreno=N asked, no step failed, leaves CX and its clocks as they are for the next kernel's
	 * adreno_only=N+1; the CX of one whose step failed is switched off again, as is everything after step 13's)
	 */
	if (failed == 0) {
		cx_ours = false;
	}
	gpu_block_stop();
	if (PE_parse_boot_argn("adreno_return", &only, sizeof(only)) && only) {
		printf("adreno: over; back to the loader (adreno_return)\n");
		loader_return();
	}
	printf("adreno: over; the system goes on starting\n");
}
