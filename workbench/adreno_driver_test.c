/*
 * The GPU's driver (drivers/board/adreno.c), compiled as it is, its pieces called one at a time
 * against a model of the registers they touch: the clock controllers' (a power switch that follows
 * its collapse bit, the frequency counter counting what is selected onto it), the SMMU's, the
 * GMU's message queues in memory of the test's, and the display interface's counters. The steps
 * as a whole, the GMU's firmware and the 3D core are not modelled; what is tested is the way back
 * (a panic's quiesce, the stop at the end of a run, the next kernel's stop of what an earlier one
 * left running) and the parts that read what the GPU block or a file hands them.
 *
 *   adreno_driver_test SCENARIO      one scenario a process: the driver keeps its state in statics
 */
#include <unistd.h>

#include "fakekernel.h"

extern char log_text[];

/* ---- the registers: every address a word, 0 until written; what writing some of them does ----------- */

#define REGS            8192
static struct {
	vm_offset_t address;
	uint32_t value;
	bool used;
} regs[REGS];

static uint32_t *
reg(vm_offset_t address)
{
	unsigned at = (unsigned)(address >> 2) % REGS;

	while (regs[at].used && regs[at].address != address) {
		at = (at + 1) % REGS;
	}
	if (!regs[at].used) {
		regs[at].used = true;
		regs[at].address = address;
		regs[at].value = 0;
	}
	return &regs[at].value;
}

/* every write, in order */
#define WRITES          8192
static struct {
	vm_offset_t address;
	uint32_t value;
} writes[WRITES];
static unsigned write_count;

/* the first write of `value` to `address` from write number `from` on; -1: none */
static int
written(vm_offset_t address, uint32_t value, unsigned from)
{
	for (unsigned i = from; i < write_count && i < WRITES; i++) {
		if (writes[i].address == address && writes[i].value == value) {
			return (int)i;
		}
	}
	return -1;
}

static unsigned
writes_to(vm_offset_t from, vm_offset_t to)
{
	unsigned n = 0;

	for (unsigned i = 0; i < write_count && i < WRITES; i++) {
		n += writes[i].address >= from && writes[i].address < to;
	}
	return n;
}

/* where the model's blocks are: the test's phone's SoC file, as blocks_of_board() takes them */
#define GCC             0x00100000ul
#define GPUCC           0x03d90000ul
#define GMU             0x03d6a000ul
#define SMMU            0x03da0000ul
#define DISPCC          0x0af00000ul
#define INTF            0x0ae36000ul

static bool clock_runs[256];            /* which of the GPU clock controller's debug selections has a running clock */
static bool frames_run;                 /* the display interface's frame counter moves between any two reads */
static unsigned frame_reads;

uint32_t
hakios_test_rd(vm_offset_t address)
{
	if (address == INTF + 0xac) {           /* INTF_FRAME_COUNT */
		frame_reads++;
		if (frames_run && frame_reads < 100000) {
			(*reg(address))++;
		}
	}
	return *reg(address);
}

void
hakios_test_wr(vm_offset_t address, uint32_t value)
{
	if (write_count < WRITES) {
		writes[write_count].address = address;
		writes[write_count].value = value;
	}
	write_count++;
	/* a power switch (CX, GX): on while its collapse bit is clear, at once */
	if (address == GPUCC + 0x106c || address == GPUCC + 0x100c) {
		value = value & 1 ? value & ~(1u << 31) : value | 1u << 31;
	}
	/* the frequency counter: started, it is done at once with a count of the ticks it ran for, 10 a tick of a clock that runs */
	if (address == GCC + 0x62038 && (value & 1u << 20)) {
		uint32_t select = *reg(GPUCC + 0x1568) & 0xff;

		*reg(GCC + 0x6203c) = 1u << 25 | (clock_runs[select] ? (value & 0xfffff) * 10 : 0);
	}
	/* the 3D core's SMMU context (0, 16 pages of 4K in) forgets the faults written back to it */
	if (address == SMMU + 0x10058) {
		value = *reg(address) & ~value;
	}
	*reg(address) = value;
}

/* ---- what the driver has of the kernel and the rest of the system --------------------------------------- */

static unsigned io_maps;
vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size __unused) { io_maps++; return phys; }
vm_offset_t ml_io_map_wcomb(vm_offset_t phys, vm_size_t size __unused) { return phys; }
boolean_t ml_set_interrupts_enabled(boolean_t e) { (void)e; return FALSE; }
uint64_t kvtophys(vm_offset_t va) { return va; }
void flush_dcache64(addr64_t address __unused, unsigned count __unused, int phys __unused) {}
void bcopy_phys(addr64_t from, addr64_t to, vm_size_t count) { memcpy((void *)(uintptr_t)to, (const void *)(uintptr_t)from, count); }
void loader_return(void) {}
void MiniIOMobileFramebufferShow(const uint8_t *pixels __unused, uint32_t width __unused, uint32_t height __unused,
    uint32_t row_bytes __unused) {}
void MiniIOMobileFramebufferPanel(uint32_t *width, uint32_t *height) { *width = 1080; *height = 2412; }
void HakiosGPUStart(void) {}
void HakiosGPUStop(void) {}
/* what the GPU's user clients hold, from BoardGPU.cpp (for the log at a fault): none here */
int hakios_gpu_memory_report(char *out, size_t room) { if (room > 0) { out[0] = 0; } return 0; }
void hakios_tl(const char *format __unused, ...) {}
void hakios_gpu_say_whose(void) {}
uint32_t hakios_frame_times;            /* (fb_times, MiniIOMobileFramebuffer.cpp: off) */
void hakios_frame_times_done(uint32_t fence __unused, uint32_t khz __unused, uint64_t given __unused, uint64_t begin __unused,
    uint64_t end __unused) {}
int pmap_valid_page(uint32_t page __unused) { return 1; }

/* the small image's files: none, unless a scenario puts one there */
static const uint8_t *image_data;
static uint64_t image_size;

const uint8_t *
hakios_image_file(const char *dir __unused, const char *name __unused, uint64_t *size, int *disk_out)
{
	*disk_out = 1;
	*size = image_size;
	return image_data;
}

/* allocations of the kernel's memory, of which the one numbered fail_allocation (from 1) is refused */
static unsigned allocations, fail_allocation;

int
kmem_alloc(void *map, vm_offset_t *address, vm_size_t size, int flags, int tag)
{
	if (++allocations == fail_allocation) {
		return KERN_FAILURE;
	}
	return kmem_alloc_contig(map, address, size, PAGE_MASK, 0, 0, flags, tag);
}

/* TrustZone: no call is answered, and none is made on the host (an SMC there is not ours to make) */
#include "board/scm.h"
static unsigned scm_calls;
static int
test_scm_call(uint64_t function __unused, uint64_t arguments __unused, uint64_t first __unused, uint64_t second __unused,
    uint64_t third __unused, uint64_t *answer)
{
	scm_calls++;
	*answer = ~0ull;
	return -1;
}
#define hakios_scm_call test_scm_call

/*
 * Memory as the SMMU sees it: what this processor's cache held of a 4K page when it was last written
 * out (to_memory()). A page never written out holds, for the SMMU, whatever it held before.
 */
#include "board/cache.h"
#define SNAPSHOTS       64
static struct {
	vm_offset_t address;
	uint8_t bytes[4096];
} snapshots[SNAPSHOTS];
static unsigned snapshot_count;

static void
test_cache_flush(uintptr_t start, uintptr_t end)
{
	for (uintptr_t page = (start + 4095) & ~(uintptr_t)4095; page + 4096 <= end; page += 4096) {
		unsigned i;

		for (i = 0; i < snapshot_count && snapshots[i].address != page; i++) {
		}
		if (i == SNAPSHOTS) {
			continue;
		}
		snapshot_count += i == snapshot_count;
		snapshots[i].address = page;
		memcpy(snapshots[i].bytes, (const void *)page, 4096);
	}
}
#define hakios_cache_flush test_cache_flush

static bool
in_memory(const void *table)
{
	for (unsigned i = 0; i < snapshot_count; i++) {
		if (snapshots[i].address == (vm_offset_t)table) {
			return memcmp(snapshots[i].bytes, table, 4096) == 0;
		}
	}
	return false;
}

#pragma GCC diagnostic ignored "-Wformat"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#define KERNEL 1
#define HAKIOS_MMIO_TEST 1
#define GENERIC_GIC_V3_IRQ 1
#define get adreno_get
#define set adreno_set
#include "board/board.c"

static uint32_t gic_attached_intid, gic_masks, gic_detaches;
static void (*gic_attached_handler)(void *, uint32_t);
static void *gic_attached_context;
kern_return_t
gic_v3_spi_attach(uint32_t intid, bool edge __unused, void (*handler)(void *, uint32_t), void *context)
{
	gic_attached_intid = intid;
	gic_attached_handler = handler;
	gic_attached_context = context;
	return KERN_SUCCESS;
}
void gic_v3_spi_mask(uint32_t intid __unused) { gic_masks++; }
void gic_v3_spi_detach(uint32_t intid __unused) { gic_detaches++; }

static unsigned fence_wakeups;
static void *fence_event_ptr;
static void
test_thread_wakeup(void *event)
{
	if (event == fence_event_ptr) {
		fence_wakeups++;
	}
	thread_wakeup(event);
}
uint64_t hakios_pieces_asked, hakios_pieces_without, hakios_pieces_pages[8], hakios_pieces_left, hakios_pieces_ticks;
#define thread_wakeup(event) test_thread_wakeup(event)
#include "board/adreno.c"
#undef thread_wakeup
#undef get
#undef set

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

/* the test's phone with a GPU: its blocks where its SoC file has them, nothing said aloud waited for */
static void
phone(void)
{
	board = "phone-video";
	fake_delay_divisor = 100;
	gpu_profile = adreno_profile_for_board();
	CHECK(gpu_profile != NULL && blocks_of_board(), "the test's phone has a GPU and says where its blocks are");
	CHECK(gcc.phys == GCC && gpucc.phys == GPUCC && gmu.phys == GMU && smmu.phys == SMMU,
	    "the model is where the phone's SoC file puts the blocks");
	pause_ms = 0;
	*reg(GCC + GCC_GPU_CFG_AHB_CBCR) = CBCR_ENABLE;         /* (step 3: the clock controller's registers answer) */
	*reg(SMMU + SMMU_IDR0) = 16;                            /* 16 stream match registers */
	*reg(SMMU + SMMU_IDR1) = 3u << 28 | 7;                  /* 16 pages of 4K before the contexts, 7 contexts */
}

/* ---- scenarios ---------------------------------------------------------------------------------- */

/*
 * A panic's quiesce with the core's second stream sent through context 0 (adreno_stream1=1, the
 * default): that stream is sent to fault too, before context 0 stops translating
 */
static void
quiesce_second_stream(void)
{
	phone();
	need(&smmu);
	smmu_page = 0x1000;
	smmu_pages = 16;
	core_space_is_on = second_stream_is_on = true;
	*reg(SMMU + SMMU_SMR(CORE_MATCH)) = SMMU_SMR_VALID | SMMU_STREAM_MASK << 16 | CORE_STREAM;
	*reg(SMMU + SMMU_SMR(SECOND_MATCH)) = SMMU_SMR_VALID | SMMU_STREAM_MASK << 16 | 1;
	*reg(SMMU + SMMU_S2CR(SECOND_MATCH)) = core_space.context;
	*reg(SMMU + smmu_context(&core_space) + SMMU_CB_SCTLR) = SMMU_SCTLR_ON | core_space.control;
	hakios_adreno_quiesce();

	int smr = written(SMMU + SMMU_SMR(SECOND_MATCH), 0, 0), s2cr = written(SMMU + SMMU_S2CR(SECOND_MATCH), SMMU_S2CR_FAULT, 0);
	int sctlr = written(SMMU + smmu_context(&core_space) + SMMU_CB_SCTLR, 0, 0);

	CHECK(*reg(SMMU + SMMU_SMR(SECOND_MATCH)) == 0 && *reg(SMMU + SMMU_S2CR(SECOND_MATCH)) == SMMU_S2CR_FAULT,
	    "the second stream matches nothing and faults: smr %#x, s2cr %#x", *reg(SMMU + SMMU_SMR(SECOND_MATCH)),
	    *reg(SMMU + SMMU_S2CR(SECOND_MATCH)));
	CHECK(sctlr >= 0 && smr >= 0 && s2cr >= 0 && smr < sctlr && s2cr < sctlr,
	    "before context 0's translation is off (writes %d, %d; sctlr %d)", smr, s2cr, sctlr);
	CHECK(*reg(SMMU + SMMU_SMR(CORE_MATCH)) == 0 && *reg(SMMU + SMMU_S2CR(CORE_MATCH)) == SMMU_S2CR_FAULT,
	    "and the core's own stream as before");
}

/* every table the SMMU can reach from the root is in memory as it is here, or is marked to go there with the next commit */
static unsigned
tables_not_in_memory(const struct gpu_space *space)
{
	unsigned missing = 0;

	for (uint32_t i = 0; i < space->table_count; i++) {
		const uint64_t *table = space->tables[i].table;
		bool reachable = table == space->root;

		for (uint32_t j = 0; j < space->table_count && !reachable; j++) {
			if (j != i && space->tables[j].table != NULL) {
				for (unsigned e = 0; e < 512; e++) {
					if ((space->tables[j].table[e] & 1) && (space->tables[j].table[e] & PTE_ADDRESS) == space->tables[i].phys) {
						reachable = true;
					}
				}
			}
		}
		if (reachable && !space->tables[i].changed && !in_memory(table)) {
			fprintf(stderr, "table %u (%p) is reached and neither in memory nor marked changed\n", i, (const void *)table);
			missing++;
		}
	}
	return missing;
}

/*
 * A mapping whose table at the last level cannot be made, after the one above it has been made and
 * linked into the root: that table, empty here, is not empty in memory until it is written out
 */
static void
map_fails_between_levels(void)
{
	static struct gpu_space space = { .name = "the test's", .context = 0 };

	phone();
	/* a page of the kernel's holds four tables: the root and two below it for the first page mapped, one more for the next */
	CHECK(space_map(&space, 0x01000000, 0x80000000, PTE_CORE), "the first page is mapped");
	CHECK(space.table_count == 3 && allocations == 1, "with three tables of one page (%u, %u)", space.table_count, allocations);
	space_commit(&space);
	CHECK(tables_not_in_memory(&space) == 0, "all three in memory");
	fail_allocation = 2;
	CHECK(!space_map(&space, 0x40000000, 0x80001000, PTE_CORE), "a page a gigabyte on is not, there being no memory");
	CHECK(space.table_count == 4, "a table below the root was made before (%u)", space.table_count);
	CHECK(tables_not_in_memory(&space) == 0, "what the SMMU can reach is in memory or goes there with the next commit");
	space_commit(&space);
	CHECK(tables_not_in_memory(&space) == 0 && in_memory(space.tables[3].table), "and after that commit, in memory");
}

/* hakios_gpu_unmap() of addresses nothing was mapped at: no tables are made for them */
static void
unmap_makes_no_tables(void)
{
	phone();
	CHECK(hakios_gpu_map(0x01000000, 0x80000000, false, false), "a page is mapped");
	CHECK(core_space.table_count == 3, "with three tables (%u)", core_space.table_count);
	hakios_gpu_unmap(0x40000000, 0x10000);
	CHECK(core_space.table_count == 3, "an unmap where nothing was mapped makes none (%u tables)", core_space.table_count);
	CHECK(core_space.root[1] == 0, "nor an entry in the root for them: %#llx", (unsigned long long)core_space.root[1]);
	hakios_gpu_unmap(0x01200000, 0x1000);
	CHECK(core_space.table_count == 3, "nor where the level above has a table and the level below none (%u)",
	    core_space.table_count);
	hakios_gpu_unmap(0x01000000, 0x1000);
	CHECK(core_space.table_count == 3 && core_space.tables[2].table[0] == 0, "the page mapped is unmapped (%#llx)",
	    (unsigned long long)core_space.tables[2].table[0]);
	allocations = 0;
	fail_allocation = 0;
	hakios_gpu_unmap(0x7f00000000ull, 0x4000);
	CHECK(allocations == 0, "and no memory was asked for (%u)", allocations);
}

/*
 * The next kernel's step 4 finds CX on with the GMU's clocks running: the register bus's clock reads
 * 0 in its control register, as on the phone, but measures running. The whole of the stop is done
 */
static void
stale_stop_measures_ahb(void)
{
	phone();
	step = newest_step = 4;
	*reg(GPUCC + GPUCC_CX_GDSCR) = GDSC_POWER_ON;
	*reg(GPUCC + GPUCC_CX_GMU_CBCR) = CBCR_ENABLE;
	*reg(GPUCC + GPUCC_HUB_AON_CBCR) = CBCR_ENABLE;
	*reg(GPUCC + GPUCC_AHB_CBCR) = 0;
	clock_runs[GPUCC_DEBUG_AHB] = true;
	*reg(SMMU + SMMU_SMR(0)) = SMMU_SMR_VALID | SMMU_STREAM_MASK << 16;
	*reg(SMMU + SMMU_SMR(1)) = SMMU_SMR_VALID | SMMU_STREAM_MASK << 16 | GMU_STREAM;
	*reg(SMMU + SMMU_SMR(2)) = SMMU_SMR_VALID | SMMU_STREAM_MASK << 16 | 1;
	CHECK(step_cx_power(), "step 4 goes on");
	CHECK(written(GMU + GMU_CM3_SYSRESET, 1, 0) >= 0, "the GMU's processor is put into reset: %s", log_text);
	for (uint32_t match = 0; match < 3; match++) {
		CHECK(written(SMMU + SMMU_SMR(match), 0, 0) >= 0 && written(SMMU + SMMU_S2CR(match), SMMU_S2CR_FAULT, 0) >= 0,
		    "stream table entry %u is taken away", match);
	}
	CHECK(!logged("the GMU's clocks are off"), "the clocks are not said to be off: %s", log_text);
	CHECK(*reg(GPUCC + GPUCC_CX_GDSCR) & GDSC_POWER_ON, "CX is on again for the steps");
}

/* ... and one whose register bus has no clock by measurement either: CX alone is switched off, nothing of the GMU touched */
static void
stale_stop_without_ahb(void)
{
	phone();
	step = newest_step = 4;
	*reg(GPUCC + GPUCC_CX_GDSCR) = GDSC_POWER_ON;
	*reg(GPUCC + GPUCC_CX_GMU_CBCR) = CBCR_ENABLE;
	*reg(GPUCC + GPUCC_HUB_AON_CBCR) = CBCR_ENABLE;
	CHECK(step_cx_power(), "step 4 goes on");
	CHECK(logged("the GMU's clocks are off"), "said: %s", log_text);
	CHECK(writes_to(GMU, GPUCC) == 0 && writes_to(SMMU, SMMU + 0x20000) == 0, "the GMU and the SMMU are not written");
	CHECK(written(GPUCC + GPUCC_CX_GDSCR, GDSC_POWER_ON | GDSC_SW_COLLAPSE, 0) >= 0, "CX is switched off first");
}

/*
 * The steps from 4 on (adreno_skip=0xe: the earlier ones read what the model does not have), on a phone whose GPU bus
 * clock does not come on: step 5 fails, after CX and the memory interconnect's clock were switched on by the run
 */
static void
steps_from_4(const char *arguments)
{
	phone();
	boot_args = arguments;
	*reg(GPUCC + GPUCC_CX_GDSCR) = GDSC_SW_COLLAPSE;
	*reg(GCC + GCC_GPU_SNOC_DVM_GFX_CBCR) = CBCR_OFF;      /* (stays off, and step 5 must have it) */
	hakios_adreno_init();
}

/* a step fails after CX was switched on (here 5; the same for 6 to 13): CX goes off again, and the clocks step 5 voted for */
static void
stop_after_cx(void)
{
	steps_from_4("adreno=5 adreno_skip=0xe adreno_watch=0 adreno_pause=0");
	CHECK(logged("step 5: FAILED") && written(GPUCC + GPUCC_CX_GDSCR, 0, 0) >= 0, "CX was switched on, and step 5 failed: %s",
	    log_text);
	CHECK(!(*reg(GPUCC + GPUCC_CX_GDSCR) & GDSC_POWER_ON), "CX is off at the end: %#x", *reg(GPUCC + GPUCC_CX_GDSCR));
	CHECK(!(*reg(GCC + GCC_GPU_MEMNOC_GFX_CBCR) & CBCR_ENABLE), "and the bus clock step 5 turned on");
}

/* a run that stops where adreno=N asked, before step 13, nothing failed: CX stays on, for the next kernel's adreno_only=N+1 */
static void
stop_as_asked_keeps_cx(void)
{
	steps_from_4("adreno=4 adreno_skip=0xe adreno_watch=0 adreno_pause=0");
	CHECK(logged("step 4: done") && !logged("FAILED"), "step 4 done: %s", log_text);
	CHECK(*reg(GPUCC + GPUCC_CX_GDSCR) & GDSC_POWER_ON, "CX is on at the end: %#x", *reg(GPUCC + GPUCC_CX_GDSCR));
}

/* ... and one that found CX on and could not switch it off: it is not switched off at the end either (it was not ours) */
static void
stop_with_cx_not_ours(void)
{
	phone();
	step = newest_step = 4;
	*reg(GPUCC + GPUCC_CX_GDSCR) = 0;
	*reg(GPUCC + GPUCC_CX_HW_CTRL) = GDSC_POWER_ON;         /* (on by the other register, which a collapse does not change here) */
	CHECK(step_cx_power(), "step 4 goes on with CX as it is");
	write_count = 0;
	gpu_block_stop();
	CHECK(writes_to(GPUCC, GPUCC + 0x9000) == 0, "nothing of the GPU's clock controller is written at the end");
}

/* the GMU's message queues, in memory of the test's */
static void
queues(void)
{
	phone();
	step = newest_step = 17;
	hfi = calloc(1, HFI_QUEUE_AT(HFI_QUEUES));
	for (unsigned i = 0; i < HFI_QUEUES; i++) {
		hfi->queue[i].words = HFI_QUEUE_WORDS;
	}
}

static void
answer(uint32_t *words, unsigned count)
{
	volatile uint32_t *data = (volatile uint32_t *)((vm_offset_t)hfi + HFI_QUEUE_AT(1));

	for (unsigned i = 0; i < count; i++) {
		data[hfi->queue[1].write % HFI_QUEUE_WORDS] = words[i];
		hfi->queue[1].write = (hfi->queue[1].write + 1) % HFI_QUEUE_WORDS;
	}
	hfi->queue[1].write = (hfi->queue[1].write + 3) / 4 * 4 % HFI_QUEUE_WORDS;
}

/* an answer of two words has no verdict: it is not a yes; one of three with a 0 in its third is */
static void
short_answer(void)
{
	uint32_t verdict = 0, two[2] = { HFI_ANSWER << 16 | 2 << 8 | HFI_PERF_TABLE, 5u << 20 },
	         three[3] = { HFI_ANSWER << 16 | 3 << 8 | HFI_PERF_TABLE, 6u << 20, 0 };
	bool answered;

	queues();
	answer(two, 2);
	answered = hfi_receive(1, 5, &verdict);
	CHECK(!(answered && verdict == 0), "an answer of two words is not taken for a yes (answered %d, verdict %#x)", answered,
	    verdict);
	CHECK(hfi->queue[1].read == hfi->queue[1].write, "it is read past");
	verdict = ~0u;
	answer(three, 3);
	CHECK(hfi_receive(1, 6, &verdict) && verdict == 0, "one of three words with a 0 is (verdict %#x)", verdict);
}

/* the GMU's report of an error: its text goes into the log without what is not a printable character */
static void
error_text(void)
{
	volatile uint32_t *data;
	uint32_t ignored = 0, message[8] = { HFI_ERROR | 8 << 8, 7u << 16 | 3 };

	queues();
	memcpy(&message[2], "\x1b[2Jbad\n\xff\x7fok", 13);
	data = (volatile uint32_t *)((vm_offset_t)hfi + HFI_QUEUE_AT(2));
	for (unsigned i = 0; i < 8; i++) {
		data[i] = message[i];
	}
	hfi->queue[2].write = 8;
	hfi_receive(2, ~0u, &ignored);
	CHECK(logged("THE GMU REPORTS AN ERROR: 7, 3, \"?[2Jbad???ok\""), "said, filtered: %s", log_text);
	CHECK(strchr(log_text, 0x1b) == NULL && strchr(log_text, 0x7f) == NULL && strchr(log_text, (char)0xff) == NULL,
	    "no escape, DEL or byte above 0x7e in the log");
}

/* a zap shader's header file of three bytes: refused, and no byte past its end is read (the sanitizers say so) */
static void
zap_header_short(void)
{
	uint8_t *file = malloc(3);
	uint64_t phys = 0;

	phone();
	memcpy(file, "\177EL", 3);
	image_data = file;
	image_size = 3;
	CHECK(!zap_header(&phys), "refused");
	CHECK(logged("that is not such a header"), "and said: %s", log_text);
	free(file);
}

/* display_probe=1 on an interface whose frame counter never holds still between two reads: it gives up, and does not hang */
static void
display_probe_bounded(void)
{
	phone();
	CHECK(display_layout_known(), "the test's phone has a display");
	*reg(GCC + GCC_DISP_AHB_CBCR) = CBCR_ENABLE;
	*reg(DISPCC + DISPCC_MDSS_CORE_GDSCR) = GDSC_POWER_ON;
	*reg(DISPCC + DISPCC_MDSS_AHB_CBCR) = CBCR_ENABLE;
	frames_run = true;
	display_probe();
	CHECK(frame_reads < 1000, "the frame counter was read %u times", frame_reads);
	CHECK(logged("the interface's counters"), "and the probe got to its end: %s", log_text);
}

/* The ring budget must cover a wrapped submission, with the IRQ only on the final BR event. */
static void
a730_submission(void)
{
	static uint32_t commands[RING_WORDS];
	const uint64_t address = 0x123456789ull;
	const uint32_t words = 16;
	const uint32_t start = RING_WORDS - 8;
	unsigned bv = 0, wait = 0, br = 0;

	core_ring.memory = (vm_offset_t)commands;
	ring_at = start;
	gpu_fence = 42;
	gpu_exact = 1;
	gpu_irq_state = 1;
	gpu_submit_a730(&address, &words, 1);
	CHECK(ring_at == (start + A730_SUBMIT_WORDS + 4) % RING_WORDS, "the ring budget covers the emitted words");
	for (unsigned i = 1; i < A730_SUBMIT_WORDS + 4; i++) {
		uint32_t word = commands[(start + i) % RING_WORDS];
		uint32_t previous = commands[(start + i - 1) % RING_WORDS];

		if (word == CORE_SCRATCH_ADDRESS + GPU_BV_FENCE_AT && previous == (EVENT_CACHE_CLEAN | EVENT_WRITE_ENABLED)) {
			bv = i;
		} else if (word == CORE_SCRATCH_ADDRESS + GPU_BV_FENCE_AT && previous == 0) {
			wait = i;
		} else if (word == CORE_SCRATCH_ADDRESS + GPU_FENCE_AT &&
		    previous == (EVENT_CACHE_CLEAN | EVENT_WRITE_ENABLED | GPU_EVENT_IRQ)) {
			br = i;
		}
	}
	CHECK(bv != 0 && bv < wait && wait < br, "BV fence, BR wait and final BR IRQ were emitted in order");
}

/* The worker's hang rule: something outstanding, and 2 s with neither a fence written nor the command processor further on */
static void
a730_hang_due(void)
{
	struct adreno_hang h = { 0 };
	const uint64_t s = 1000000000ull;

	CHECK(!adreno_hang_due(10, 10, 0, 1 * s, &h) && h.since == 0, "nothing outstanding: no hang");
	CHECK(!adreno_hang_due(10, 12, 0, 2 * s, &h) && h.seen == 10 && h.since == 2 * s, "outstanding: the clock starts");
	CHECK(!adreno_hang_due(10, 12, 0, 3 * s, &h), "1 s on: not yet");
	CHECK(!adreno_hang_due(11, 12, 0, 3 * s + 1, &h) && h.since == 3 * s + 1, "a fence written: the clock starts again");
	CHECK(!adreno_hang_due(11, 13, 0, 5 * s, &h), "a new submission is not progress; 2 s less 1 ns is not yet");
	CHECK(adreno_hang_due(11, 13, 0, 5 * s + 1, &h), "2 s without a fence: a hang");
	CHECK(!adreno_hang_due(13, 13, 0, 6 * s, &h) && h.since == 0, "all done: the clock stops");
	CHECK(!adreno_hang_due(0xfffffffeu, 1, 0, 7 * s, &h) && h.since == 7 * s, "across the fence's wrap: outstanding");
	CHECK(!adreno_hang_due(1, 1, 0, 8 * s, &h) && h.since == 0, "and done");

	/* a core that stands: looked at from half a second on, always in the same place */
	CHECK(!adreno_hang_due(1, 2, 0, 10 * s, &h), "given");
	CHECK(!adreno_hang_due(1, 2, 77, 10 * s + s / 2, &h) && h.since == 10 * s, "the first look is no progress");
	CHECK(!adreno_hang_due(1, 2, 77, 12 * s - 1, &h), "the same place, 2 s less 1 ns");
	CHECK(adreno_hang_due(1, 2, 77, 12 * s, &h), "2 s in one place: a hang");
	CHECK(adreno_hang_due(1, 2, 0, 12 * s, &h), "and one that cannot be looked at any more is no better");

	/* one that works through thousands of dispatches: no hang while it goes on, and 10 s at most */
	h.since = 0;
	CHECK(!adreno_hang_due(2, 3, 0, 20 * s, &h), "given");
	for (uint64_t i = 1; i < 40; i++) {
		CHECK(!adreno_hang_due(2, 3, 100 + i, 20 * s + i * s / 4, &h), "%u/4 s on, and further each time", (unsigned)i);
	}
	CHECK(adreno_hang_due(2, 3, 200, 30 * s, &h), "10 s of one submission end it");
	CHECK(!adreno_hang_due(3, 4, 200, 30 * s, &h) && h.began == 30 * s, "the next has its own 10 s");
}

/* A look at a program's memory for the report of a hang: copied, a page at a time, with no mapping made of it */
static void
hang_dump_maps_nothing(void)
{
	static uint32_t pages[2][1024] __attribute__((aligned(4096)));
	bool mapped = false;

	phone();
	for (unsigned i = 0; i < 1024; i++) {
		pages[0][i] = 0x1000 + i;
		pages[1][i] = 0x2000 + i;
	}
	CHECK(space_map(&core_space, 0x20000000, (uint64_t)(uintptr_t)pages[0], PTE_CORE) &&
	    space_map(&core_space, 0x20001000, (uint64_t)(uintptr_t)pages[1], PTE_CORE), "two pages of a program's");
	const unsigned before = io_maps;
	CHECK(gpu_peek(0x20000000, &mapped) == 0x1000 && mapped, "the first word");
	CHECK(gpu_peek(0x20000ffc, &mapped) == 0x13ff && mapped, "the last of the page");
	CHECK(gpu_peek(0x20001008, &mapped) == 0x2002 && mapped, "one of the next");
	CHECK(gpu_peek(0x20002000, &mapped) == ~0u && !mapped, "nothing where nothing is mapped");
	CHECK(gpu_peek(0x20000004, NULL) == 0x1001, "and back");
	CHECK(io_maps == before, "no mapping of the kernel's is left of it (%u made)", io_maps - before);
}

/*
 * The A730's recovery takes the block down by force (a6xx_gmu_force_off): the core's bus halted for good, the core reset
 * before the GMU's processor, no "slumber" asked of the GMU, CX switched off
 */
static void
a730_forced_suspend(void)
{
	int halt, reset, cm3;

	phone();
	need(&gpu);
	need(&gmu);
	need(&gbif);
	core_runs = core_is_on = gmu_runs = gmu_talks = cx_ours = true;
	*reg(GPUCC + GPUCC_CX_GDSCR) = GDSC_POWER_ON;
	core_stuck = gpu_forcing = true;
	(void)gpu_block_suspend(true);
	core_stuck = gpu_forcing = false;
	halt = written(gpu.base + RBBM_GBIF_HALT, 1, 0);
	reset = written(gpu.base + RBBM_SW_RESET_CMD, 1, 0);
	cm3 = written(GMU + GMU_CM3_SYSRESET, 1, 0);
	CHECK(halt >= 0 && reset > halt && cm3 > reset, "bus halted (%d), core reset (%d), then the GMU's processor (%d)", halt,
	    reset, cm3);
	CHECK(!logged("\"slumber\""), "no slumber asked for: %s", log_text);
	CHECK(!gmu_talks && !gmu_runs && !core_runs, "nothing of the GMU or the core is reached after it");
	CHECK(!(*reg(GPUCC + GPUCC_CX_GDSCR) & GDSC_POWER_ON), "CX is off: %#x", *reg(GPUCC + GPUCC_CX_GDSCR));
	CHECK(written(gbif.base + GBIF_HALT, 0, 0) < 0, "and the bus is not let go again before CX goes");
}

/* A core that has done everything it was given, about to be put into gpu-slumber; the GMU's queues in memory, unanswered */
static void
a730_before_slumber(void)
{
	static uint32_t ring[RING_WORDS], scratch[1024], queues[16384];
	static struct adreno_board_profile seven;

	phone();
	seven = *gpu_profile;                   /* (the test's phone has an A6xx; gpu-slumber is the A7xx's) */
	seven.generation = 7;
	gpu_profile = &seven;
	need(&gpu);
	need(&gmu);
	need(&gbif);
	need(&smmu);
	smmu_page = 0x1000;
	smmu_pages = 16;
	core_ring.memory = (vm_offset_t)ring;
	core_scratch.memory = (vm_offset_t)scratch;
	hfi = (void *)queues;
	post_mortem_done = true;                /* (the GMU's log is not modelled) */
	gpu_kept = core_runs = core_is_on = core_space_is_on = gmu_runs = cx_ours = true;
	slumber_config = slumber_on = 1;
	gpu_recover = 1;
	*reg(GPUCC + GPUCC_CX_GDSCR) = GDSC_POWER_ON;
	*reg(GPUCC + GPUCC_GX_GDSCR) = GDSC_POWER_ON;
}

/*
 * An address the SMMU refused the core is no hang: said once, forgotten, and the core that has done everything goes to
 * sleep as ever (left standing, it was taken for a stuck core and the GPU given up)
 */
static void
a730_slumber_after_fault(void)
{
	const vm_offset_t fsr = SMMU + 0x10058;

	a730_before_slumber();
	CHECK(smmu.base + smmu_context(&core_space) + SMMU_CB_FSR == fsr, "the model's fault register is the core's");
	CHECK(!gpu_fault_look() && gpu_faults == 0, "nothing refused: nothing said");
	*reg(fsr) = 0x80000402;
	CHECK(gpu_fault_look() && gpu_faults == 1 && (*reg(fsr) & SMMU_FSR_ALL) == 0, "a fault counted and forgotten: %#x", *reg(fsr));
	CHECK(logged("THE SMMU REFUSED the 3D core") && logged("fault 1 in this run"), "and said: %s", log_text);
	CHECK(!gpu_fault_look() && gpu_faults == 1, "once");
	*reg(fsr) = 0x80000402;
	CHECK(gpu_runtime_suspend() && slumber_asleep && !slumber_failed, "asleep after a fault: %s", log_text);
	CHECK(gpu_faults == 2 && gpu_recoveries == 0, "the fault counted (%u), nothing recovered (%u)", gpu_faults, gpu_recoveries);
	CHECK(written(gpu.base + RBBM_GBIF_HALT, 1, 0) < 0, "the core's bus not halted for good");
}

/* A suspend that fails (the core stuck, the GMU silent: kern.hakios.gpu_hang=3) takes the GPU down by force: not given up */
static void
a730_slumber_by_force(void)
{
	a730_before_slumber();
	gmu_talks = true;
	CHECK(hakios_gpu_hang_test(3) == 0 && slumber_test_stuck, "the next suspend is to find the core stuck");
	CHECK(gpu_runtime_suspend(), "down all the same: %s", log_text);
	CHECK(logged("does not answer") && logged("taken down by force"), "said: %s", log_text);
	CHECK(slumber_asleep && !slumber_failed && !core_stuck && !gpu_forcing && !slumber_test_stuck, "asleep, for the next "
	    "submission to wake");
	CHECK(gpu_recoveries == 1 && gpu_recover_failures == 0, "counted as a recovery (%u, failed %u)", gpu_recoveries,
	    gpu_recover_failures);
	CHECK(!(*reg(GPUCC + GPUCC_CX_GDSCR) & GDSC_POWER_ON), "CX is off");
}

/* ... and with gpu_recover=0 it is given up, as it was */
static void
a730_slumber_given_up(void)
{
	a730_before_slumber();
	gmu_talks = true;
	gpu_recover = 0;
	slumber_test_stuck = true;
	CHECK(!gpu_runtime_suspend() && slumber_failed && !slumber_asleep, "given up: %s", log_text);
	CHECK(logged("the GPU is given up") && gpu_recoveries == 0, "and said");
}

/*
 * A730 completion IRQ wakeups: completion wakes waiters, unexpected status masks and disables
 * while still waking waiters, panic quiesce masks without waking, and thread-context stop
 * detaches and wakes waiters.
 */
static void
a730_irq_wakeup(void)
{
	phone();
	need(&gpu);
	need(&gmu);
	need(&gpucc);
	fence_event_ptr = &hakios_gpu_fence_event;
	gpu_irq_second = NSEC_PER_SEC;
	gpu_irq_intid = 332;
	__atomic_store_n(&gpu_irq_state, 1, __ATOMIC_RELEASE);
	*reg(GPUCC + GPUCC_GX_GDSCR) = GDSC_POWER_ON;
	*reg(gmu.base + GMU_AO_AHB_FENCE_CTRL) = 0;

	/* 1. Completion interrupt clears status, counts completion, stays armed, and wakes waiters. */
	*reg(gpu.base + RBBM_INT_0_STATUS) = GPU_IRQ_COMPLETION;
	gpu_irq_arrived(NULL, 332);
	CHECK(written(gpu.base + RBBM_INT_CLEAR_CMD, GPU_IRQ_COMPLETION, 0) >= 0, "completion bit cleared");
	CHECK(gpu_irq_completions == 1 && hakios_gpu_irq_active(), "completion counted and IRQ stays active");
	CHECK(fence_wakeups == 1, "completion woke fence waiters (%u)", fence_wakeups);

	/* 2. Unexpected status masks the GIC line, disables IRQ, and wakes waiters to fall back. */
	*reg(gpu.base + RBBM_INT_0_STATUS) = 0;
	gpu_irq_arrived(NULL, 332);
	CHECK(gic_masks == 1 && gpu_irq_state == 2 && !hakios_gpu_irq_active(), "unexpected IRQ masked and disabled");
	CHECK(gpu_irq_unexpected == 1 && fence_wakeups == 2, "unexpected IRQ woke waiters (%u)", fence_wakeups);

	/* 3. Panic quiesce masks without calling thread_wakeup(). */
	__atomic_store_n(&gpu_irq_state, 1, __ATOMIC_RELEASE);
	gpu_irq_quiesce();
	CHECK(gic_masks == 2 && gpu_irq_state == 0 && fence_wakeups == 2, "quiesce masked without wakeup (%u)", fence_wakeups);

	/* 4. Thread-context stop detaches and wakes waiters. */
	__atomic_store_n(&gpu_irq_state, 1, __ATOMIC_RELEASE);
	gpu_irq_stop();
	CHECK(gic_detaches == 1 && gpu_irq_intid == 0 && gpu_irq_state == 0 && fence_wakeups == 3,
	    "stop detached and woke waiters (%u)", fence_wakeups);
}

/* Where the SMMU would find `address`, walking the tables as it does: the entry's bits with the page's own physical address; 0: nowhere */
static uint64_t
walk(uint64_t address)
{
	uint64_t entry = core_space.root[address >> 30 & 0x1ff];
	const uint64_t *table = NULL;

	for (int level = 2; level <= 3; level++) {
		if ((entry & 3) != PTE_TABLE) {
			return 0;
		}
		table = NULL;
		for (uint32_t i = 0; i < core_space.table_count; i++) {
			table = core_space.tables[i].phys == (entry & PTE_ADDRESS) ? core_space.tables[i].table : table;
		}
		if (table == NULL) {
			return 0;
		}
		entry = table[address >> (level == 2 ? 21 : 12) & 0x1ff];
		if (level == 2 && (entry & 3) == PTE_BLOCK) {
			CHECK((entry & PTE_ADDRESS & (SPACE_2M - 1)) == 0, "a block on a 2 MB of its own: %#llx", (unsigned long long)entry);
			return ((entry & ~3ull) | PTE_PAGE) + (address & (SPACE_2M - 1) & ~4095ull);
		}
	}
	if ((entry & 3) != PTE_PAGE) {
		return 0;
	}
	if (entry & PTE_CONTIGUOUS) {           /* the SMMU may take any of the 16 for all of them */
		const uint64_t *group = &table[address >> 12 & 0x1f0];

		CHECK((group[0] & PTE_ADDRESS & (SPACE_64K - 1)) == 0, "16 pages on a 64 KB of their own: %#llx", (unsigned long long)group[0]);
		for (unsigned k = 0; k < 16; k++) {
			CHECK(group[k] == group[0] + 4096ull * k, "all 16 marked and in one piece (%u: %#llx)", k, (unsigned long long)group[k]);
		}
	}
	return entry & ~PTE_CONTIGUOUS;
}

static unsigned
entries(bool blocks)
{
	unsigned n = 0;

	for (uint32_t i = 0; i < core_space.table_count; i++) {
		const struct gpu_table *t = &core_space.tables[i];

		if (t->level != 3) {
			continue;
		}
		if ((*t->entry & 3) == PTE_BLOCK) {
			n += blocks;
		} else if (!blocks) {
			for (unsigned p = 0; p < 512; p++) {
				n += (t->table[p] & PTE_CONTIGUOUS) != 0;
			}
		}
	}
	return n;
}

static unsigned
wrong(uint64_t address, uint64_t phys, uint64_t size, uint64_t bits)
{
	unsigned n = 0;

	for (uint64_t at = 0; at < size; at += 4096) {
		n += walk(address + at) != (phys != 0 ? (phys + at) | bits : 0);
	}
	return n;
}

/* Memory in one piece gets entries of 64 KB and 2 MB, and every page of it leads where it did: made, changed, switched off, given back */
static void
bigger_entries(void)
{
	const uint64_t phys = 0x880604000ull, size = 0x700000, core = PTE_CORE | PTE_PAGE;
	uint64_t a, b, c;

	phone();
	gpu_free_count = 1;
	gpu_free[0].start = GPU_ADDRESSES_START;
	gpu_free[0].size = GPU_ADDRESSES_SIZE;
	b = hakios_gpu_address(0x10000, 0x8a0000000ull, 0x4000);
	CHECK(b == GPU_ADDRESSES_START, "a small buffer where the addresses begin: %#llx", (unsigned long long)b);
	a = hakios_gpu_address(size, phys, size);
	CHECK((a & (SPACE_2M - 1)) == 0x4000, "the address in its 2 MB as the memory is: %#llx", (unsigned long long)a);
	CHECK(gpu_free_count == 2, "a hole before it, the rest after (%u)", gpu_free_count);
	for (uint64_t at = 0; at < size; at += 4096) {
		CHECK(hakios_gpu_map(a + at, phys + at, true, false), "mapped");
	}
	hakios_gpu_mapped(a, size);
	CHECK(entries(true) == 2, "two blocks of 2 MB (%u)", entries(true));
	CHECK(entries(false) == 496 + 256, "and the ends in 64 KB (%u pages)", entries(false));
	CHECK(wrong(a, phys, size, core | PTE_READ_ONLY) == 0, "every page leads to its memory, read only");
	CHECK(walk(a - 4096) == 0 && walk(a + size) == 0, "and nothing beside them");
	CHECK(tables_not_in_memory(&core_space) == 0, "all of it in memory");

	/* the switch: nothing big, 64 KB alone, all again */
	hakios_gpu_big_pages = 0;
	space_fold_again(&core_space);
	CHECK(entries(true) == 0 && entries(false) == 0 && wrong(a, phys, size, core | PTE_READ_ONLY) == 0, "all in 4 KB");
	hakios_gpu_big_pages = 1;
	space_fold_again(&core_space);
	CHECK(entries(true) == 0 && entries(false) == 1776 && wrong(a, phys, size, core | PTE_READ_ONLY) == 0, "in 64 KB (%u)", entries(false));
	hakios_gpu_big_pages = 7;
	space_fold_again(&core_space);
	CHECK(entries(true) == 2 && wrong(a, phys, size, core | PTE_READ_ONLY) == 0, "blocks again");

	/* one page of a block, and one of a 64 KB, lead elsewhere: the rest where they did */
	CHECK(space_map(&core_space, a + 0x300000, 0x900000000ull, PTE_CORE), "one page of a block changed");
	CHECK(space_map(&core_space, a + 0x20000, 0x900001000ull, PTE_CORE), "and one of 64 KB");
	space_commit(&core_space);
	CHECK(entries(true) == 1 && wrong(a, phys, size, core | PTE_READ_ONLY) == 2, "two pages lead elsewhere, no other (%u)",
	    wrong(a, phys, size, core | PTE_READ_ONLY));
	CHECK(tables_not_in_memory(&core_space) == 0, "in memory too");

	/* a neighbour in the same 2 MB, its memory in one piece beside its addresses' 64 KB: 4 KB each */
	c = hakios_gpu_address(0x20000, 0x910000000ull, 0x20000);
	for (uint64_t at = 0; at < 0x20000; at += 4096) {
		CHECK(hakios_gpu_map(c + at, 0x910004000ull + at, false, false), "mapped");
	}
	hakios_gpu_mapped(c, 0x20000);
	CHECK(wrong(c, 0x910004000ull, 0x20000, core) == 0 && wrong(a, phys, size, core | PTE_READ_ONLY) == 2, "both as they are");

	/* a program's own memory: its entries say to go by the processors' caches, in blocks and in pages, and no other's do */
	{
		uint64_t d = hakios_gpu_address(0x200000, 0x920000000ull, 0x200000), all = 0, own = 0;

		for (uint64_t at = 0; at < 0x200000; at += 4096) {
			CHECK(hakios_gpu_map(d + at, 0x920000000ull + at, false, true), "mapped");
		}
		hakios_gpu_mapped(d, 0x200000);
		CHECK(wrong(d, 0x920000000ull, 0x200000, core | PTE_CACHED | 3ull << 8) == 0, "write-back and inner shareable");
		for (uint64_t at = 0; at < 0x200000; at += 4096) {
			own += (walk(d + at) & (7ull << 2)) == 1ull << 2;       /* attribute 1 of SMMU_MAIR0: 0xff */
		}
		for (uint64_t at = 0; at < 0x20000; at += 4096) {
			all += (walk(c + at) & (7ull << 2)) != 0;
		}
		CHECK(own == 512 && all == 0 && (SMMU_MAIR0 >> 8 & 0xff) == 0xff, "%llu pages of its own, %llu of others",
		    (unsigned long long)own, (unsigned long long)all);
		CHECK(hakios_gpu_unmap(d, 0x200000), "unmapped");
		hakios_gpu_address_free(d, 0x200000);
	}

	/* given back: nothing leads there, the neighbour stays, and all addresses are one hole again */
	CHECK(hakios_gpu_unmap(a, size) && wrong(a, 0, size, 0) == 0, "unmapped");
	CHECK(wrong(c, 0x910004000ull, 0x20000, core) == 0, "the neighbour is not");
	CHECK(entries(true) == 0 && tables_not_in_memory(&core_space) == 0, "no block left, and in memory so");
	hakios_gpu_address_free(a, size);
	CHECK(hakios_gpu_unmap(c, 0x20000), "the neighbour too");
	hakios_gpu_address_free(c, 0x20000);
	hakios_gpu_address_free(b, 0x10000);
	CHECK(gpu_free_count == 1 && gpu_free[0].start == GPU_ADDRESSES_START && gpu_free[0].size == GPU_ADDRESSES_SIZE &&
	    gpu_va_used == 0 && gpu_va_live == 0, "one hole of all the addresses (%u, %#llx used)", gpu_free_count,
	    (unsigned long long)gpu_va_used);

	/* no room at such a place: anywhere, as before */
	gpu_free[0].start = GPU_ADDRESSES_START;
	gpu_free[0].size = 0x200000;
	a = hakios_gpu_address(0x200000, 0x880010000ull, 0x200000);
	CHECK(a == GPU_ADDRESSES_START && gpu_free_count == 0, "the only hole there is: %#llx", (unsigned long long)a);
}

/* The SMMU reads translations ahead as the board says; not touched where it says nothing; put back as it was when told so */
static void
read_ahead(void)
{
	static struct adreno_board_profile p;
	const vm_offset_t actlr = SMMU + 0x10004;

	phone();
	need(&smmu);
	smmu_page = 0x1000;
	smmu_pages = 16;
	p = *gpu_profile;
	gpu_profile = &p;
	CHECK(smmu.base + smmu_context(&core_space) + SMMU_CB_ACTLR == actlr, "the model's register is the core's");
	CHECK(space_map(&core_space, 0x01000000, 0x80000000, PTE_CORE), "a page is mapped");
	*reg(actlr) = 3;
	p.smmu_actlr = 0;
	(void)space_on(&core_space, CORE_MATCH, CORE_STREAM);
	CHECK(*reg(actlr) == 3 && written(actlr, 3, 0) < 0, "not written where the board says nothing: %#x", *reg(actlr));
	p.smmu_actlr = 0x32b;
	(void)space_on(&core_space, CORE_MATCH, CORE_STREAM);
	CHECK(*reg(actlr) == 0x32b, "the board's: %#x", *reg(actlr));
	gpu_smmu_actlr = 0;
	(void)space_on(&core_space, CORE_MATCH, CORE_STREAM);
	CHECK(*reg(actlr) == 3, "as it was: %#x", *reg(actlr));
}

/*
 * gpu-acd: the table is stock's (a bit for each speed that has a level, the levels one after another), sent only once the
 * always-on processor was told, and told again when it changes; a board without levels sends nothing
 */
static char aop_heard[4][64];
static unsigned aop_said;
static bool aop_answers;

bool
hakios_aop_message(const char *text)
{
	if (aop_answers && aop_said < 4) {
		snprintf(aop_heard[aop_said++], sizeof(aop_heard[0]), "%s", text);
	}
	return aop_answers;
}

static void
acd(void)
{
	static const uint32_t levels[13] = { 0, 0, 0x882f5ffd, 0, 0x882f5ffd, 0xa82e5ffd, 0x882e5ffd, 0x882e5ffd, 0x882e5ffd, 0xa82d5ffd,
	    0x882d5ffd, 0x882c5ffd, 0x882c5ffd };
	static struct adreno_board_profile p;
	struct hfi_acd_table table;

	phone();
	p = *gpu_profile;
	p.generation = 7;
	p.speed_count = 13;
	gpu_profile = &p;
	CHECK(gpu_acd_table(&p, &table) == 0 && table.by_level == 0, "a board without levels has no table");
	slumber_resuming = true;
	gpu_acd_tell();
	CHECK(aop_said == 0 && gpu_acd_told == -1, "and says nothing");

	memcpy(p.acd_levels, levels, sizeof(levels));
	CHECK(gpu_acd_table(&p, &table) == 10 && table.count == 10 && table.version == 1 && table.stride == 1, "ten levels: %u", table.count);
	CHECK(table.by_level == 0x1ff4, "speeds 2 and 4 to 12: %#x", table.by_level);
	CHECK(table.data[0] == 0x882f5ffd && table.data[2] == 0xa82e5ffd && table.data[9] == 0x882c5ffd && table.data[10] == 0,
	    "from the slowest up, without gaps");
	CHECK(sizeof(table) / 4 == 37, "the message is the vendor's 37 words: %zu", sizeof(table) / 4);

	/* the mailbox not up yet: asked again at the next start, and the GMU not given the table */
	gpu_acd_tell();
	gpu_acd_boot();
	CHECK(gpu_acd_told == -1 && gpu_acd_on == 0, "not without the always-on processor's word");
	aop_answers = true;
	gpu_acd_tell();
	gpu_acd_tell();
	CHECK(aop_said == 1 && strcmp(aop_heard[0], "{class: gpu, res: acd, val: 1}") == 0, "told once: %u, %s", aop_said, aop_heard[0]);
	gpu_acd = 0;
	gpu_acd_tell();
	gpu_acd_boot();
	CHECK(aop_said == 2 && strcmp(aop_heard[1], "{class: gpu, res: acd, val: 0}") == 0 && gpu_acd_on == 0, "and that it is off");
	/* one the GMU refused is not asked of it again, and the always-on processor hears so */
	gpu_acd = 1;
	gpu_acd_tell();
	gpu_acd_refused = 1;
	gpu_acd_tell();
	CHECK(aop_said == 4 && strcmp(aop_heard[3], "{class: gpu, res: acd, val: 0}") == 0, "off after a refusal: %u", aop_said);
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "quiesce_second_stream", quiesce_second_stream }, { "map_fails_between_levels", map_fails_between_levels },
		{ "unmap_makes_no_tables", unmap_makes_no_tables }, { "stale_stop_measures_ahb", stale_stop_measures_ahb },
		{ "stale_stop_without_ahb", stale_stop_without_ahb }, { "stop_after_cx", stop_after_cx },
		{ "stop_as_asked_keeps_cx", stop_as_asked_keeps_cx },
		{ "stop_with_cx_not_ours", stop_with_cx_not_ours }, { "short_answer", short_answer }, { "error_text", error_text },
		{ "zap_header_short", zap_header_short }, { "display_probe_bounded", display_probe_bounded },
		{ "a730_submission", a730_submission }, { "a730_hang_due", a730_hang_due },
		{ "hang_dump_maps_nothing", hang_dump_maps_nothing },
		{ "a730_forced_suspend", a730_forced_suspend }, { "a730_irq_wakeup", a730_irq_wakeup },
		{ "a730_slumber_after_fault", a730_slumber_after_fault }, { "a730_slumber_by_force", a730_slumber_by_force },
		{ "a730_slumber_given_up", a730_slumber_given_up }, { "bigger_entries", bigger_entries }, { "read_ahead", read_ahead },
		{ "acd", acd },
	};

	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			printf("%s\n", scenarios[i].name);
		}
		return 0;
	}
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			if (freopen("/dev/null", "w", stdout) == NULL) {
				return 2;
			}
			scenarios[i].run();
			fprintf(stderr, "%-24s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
