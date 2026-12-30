/*
 * The CPU frequency driver itself (drivers/board/cpufreq.c), run as a host program
 * against a model of the frequency block, EPSS's or the OSM's (board/cpufreq_hw.h): a frequency table, a
 * "row wanted" register and an enable bit for each group of cores, where the board's SoC file says they are
 * and laid out as it says. What is tested: every group that has a core of the
 * kernel's is asked for the top row of its own table, a group without one is left alone, and nothing
 * is written on a board that does not list the feature or without the boot argument.
 *
 *   cpufreq_driver_test SCENARIO     one scenario a process: the driver looks its board up once
 */
#include <unistd.h>

#include "fakekernel.h"

extern char log_text[];

/* ---- the hardware's model ----------------------------------------------------------------------- */

#define GROUPS          4
#define ROWS            40

static struct {
	uint32_t base[GROUPS], size;    /* where the test put each group's block: from the board the driver reads */
	uint32_t table_at, row_size, perf_at;   /* the layout: EPSS's 0x100, 4, 0x320; the OSM's 0x110, 32, 0x920 */
	uint32_t table[GROUPS][ROWS];   /* [31:30] the clock source, [7:0] the multiple of 19.2 MHz */
	uint32_t wanted[GROUPS];
	uint32_t enable[GROUPS];        /* [0]: the hardware is in charge of the group's clock */
	unsigned writes[GROUPS], elsewhere;
} epss;

/* the group whose block ADDRESS is in, and where in it; GROUPS for none */
static unsigned
group_at(vm_offset_t address, uint32_t *offset)
{
	for (unsigned g = 0; g < GROUPS; g++) {
		if (epss.size != 0 && epss.base[g] != 0 && address >= epss.base[g] && address < epss.base[g] + epss.size) {
			*offset = (uint32_t)(address - epss.base[g]);
			return g;
		}
	}
	return GROUPS;
}

/* a group's table: 300 MHz from the fixed source, then the multiples given, then the last repeated to the end */
static void
table(unsigned group, unsigned count, const uint8_t *multiples)
{
	epss.table[group][0] = 0;
	for (unsigned row = 1; row < ROWS; row++) {
		epss.table[group][row] = 1u << 30 | multiples[row - 1 < count ? row - 1 : count - 1];
	}
}

uint32_t
hakios_test_rd(vm_offset_t address)
{
	uint32_t offset = 0;
	unsigned group = group_at(address, &offset);

	if (group < GROUPS) {
		if (offset >= epss.table_at && offset < epss.table_at + epss.row_size * ROWS && (offset - epss.table_at) % epss.row_size == 0) {
			return epss.table[group][(offset - epss.table_at) / epss.row_size];
		}
		if (offset == epss.perf_at) {
			return epss.wanted[group];
		}
		/* (EPSS's voltage table beside it, Linux's reg_volt_lut: 560 mV at row 0, 30 mV more a row) */
		if (epss.table_at == 0x100 && offset >= 0x200 && offset < 0x200 + 4 * ROWS && offset % 4 == 0) {
			return 0xabcd000u | (560u + 30u * ((offset - 0x200) / 4));    /* (bits above 11: not the voltage) */
		}
		if (offset == 0) {
			return epss.enable[group];
		}
	}
	epss.elsewhere++;
	fprintf(stderr, "MODEL: a read at %#lx, where nothing of the frequency block is\n", (unsigned long)address);
	return 0;
}

void
hakios_test_wr(vm_offset_t address, uint32_t value)
{
	uint32_t offset = 0;
	unsigned group = group_at(address, &offset);

	if (group < GROUPS && offset == epss.perf_at) {
		epss.wanted[group] = value;
		epss.writes[group]++;
		return;
	}
	epss.elsewhere++;
	fprintf(stderr, "MODEL: a write of %#x at %#lx, which is not a group's row register\n", value, (unsigned long)address);
}

vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size __unused) { return phys; }

/* the driver's neighbours, which its start calls (bsd/dev/board/ddr.c, board/bench.c) */
static unsigned load_meters, memory_votes, benchmarks;
static bool vote_with_cpufreq;
void hakios_cpuload_start(void) { load_meters++; }
void hakios_ddr_init(bool with_cpufreq) { memory_votes++; vote_with_cpufreq = with_cpufreq; }
void hakios_membench(void) { benchmarks++; }
void hakios_cpufreq_init(void);

#pragma GCC diagnostic ignored "-Wformat"
#define KERNEL 1
#define HAKIOS_MMIO_TEST 1
/* the kernel's log beside the console (board/input.c): what the parking of the small cores says there is not looked at */
void hakios_tl(const char *format, ...) __printflike(1, 2);
void hakios_tl(const char *format __unused, ...) {}

/*
 * The scheduler's side of a performance controller (osfmk/arm/machine_routines.h): the callbacks registered go over
 * one thread group there is, and what that group was last told is kept.
 */
#include "perfcontrol_model.h"
static void (*frames_told)(perfcontrol_state_t, perfcontrol_work_interval_instance_t);
static int fake_cpu;                    /* the processor a frame's work ends on */
static int cpu_number(void) { return fake_cpu; }
static __thread boolean_t interrupts = TRUE;
static boolean_t ml_set_interrupts_enabled(boolean_t on) { boolean_t was = interrupts; interrupts = on; return was; }
static uint64_t a_group[1];             /* the group's machine data, which the scheduler finds the group by */
static _Atomic uint32_t told[PERFCONTROL_CLASS_MAX], told_times;

static void
sched_perfcontrol_thread_group_preferred_clusters_set(void *machine_data, uint32_t cluster, uint32_t *overrides, uint64_t options)
{
	if (machine_data != a_group || options != 3) {
		fprintf(stderr, "MODEL: not the group's machine data, or threads left where they are\n");
		abort();
	}
	for (int i = 0; i < PERFCONTROL_CLASS_MAX; i++) {
		told[i] = overrides[i] != UINT32_MAX ? overrides[i] : cluster;
	}
	told_times++;
}

static void
sched_perfcontrol_register_callbacks(struct sched_perfcontrol_callbacks *callbacks, unsigned long size_of_state)
{
	struct thread_group_data data = { .thread_group_id = 1, .thread_group_data = a_group };

	if (callbacks->version != 10 || size_of_state != 32 || callbacks->running_timer_expire == NULL || callbacks->work_interval_ctl == NULL || callbacks->csw == NULL ||
	    callbacks->state_update == NULL || callbacks->thread_group_deinit == NULL) {
		abort();
	}
	frames_told = callbacks->work_interval_ctl;
	callbacks->thread_group_init(&data);
}

/* the apps' loads (board/app_load.c, app_load_test.c): what the driver tells it of the cores and their speeds */
#include "board/app_load.h"
static struct {
	unsigned starts, groups_told;
	int8_t group_of[32];
	uint32_t khz[4], top_khz[4];
	uint16_t per_mhz[4];
} loads;
const uint32_t hakios_app_load_state_size = 32;
static bool loads_known = true, loads_ask;
static uint32_t runs_heavy = 99;                /* the processor where a heavy thread runs */
bool hakios_app_load_runs_heavy(uint32_t cpu) { return cpu == runs_heavy; }
static uint32_t is_full = 99;                   /* ... and one that many fill */
bool hakios_app_load_fills(uint32_t cpu) { return cpu == is_full; }
bool hakios_app_load_ask(bool on) { return loads_ask = on && loads_known; }
void hakios_app_load_timer(uint64_t now, uint32_t flags, uint32_t cpu, uint64_t *timeout) {}
/* (a frame's work, by the test) */
#define NEAR(a, b, by) ((a) < (b) + (by) && (b) < (a) + (by))
static uint64_t frame_work, frame_stalls, frame_until;
static uint32_t frame_need, frame_need_was;     /* (of the call; of the last frame's beginning) */
static unsigned apps_drew;
void hakios_app_load_draws(void) { apps_drew++; }
static bool frame_open;
struct hakios_app_load_work
hakios_app_load_frame(perfcontrol_state_t state, bool at_it, uint32_t need, uint64_t until)
{
	frame_until = until;
	frame_need_was = at_it ? need : frame_need_was;
	frame_need = need;
	frame_open = at_it;
	return (struct hakios_app_load_work){ frame_work, frame_stalls };
}

void
hakios_app_load_start(const int8_t *group_of, uint32_t cpus, const uint32_t *khz, const uint32_t *top_khz, const uint16_t *per_mhz,
    uint32_t groups)
{
	if (cpus != 32 || groups != 4) {
		abort();
	}
	loads.starts++;
	memcpy(loads.group_of, group_of, sizeof(loads.group_of));
	memcpy(loads.khz, khz, sizeof(loads.khz));
	memcpy(loads.top_khz, top_khz, sizeof(loads.top_khz));
	memcpy(loads.per_mhz, per_mhz, sizeof(loads.per_mhz));
}
void hakios_app_load_speed(uint32_t group, uint32_t khz) { loads.khz[group] = khz; }
void hakios_app_load_group_new(thread_group_data_t group) { loads.groups_told += group->thread_group_data == a_group; }
void hakios_app_load_group_gone(thread_group_data_t group) {}
void hakios_app_load_switch(perfcontrol_event event, uint32_t cpu, uint64_t now, uint32_t flags, struct perfcontrol_thread_data *off,
    struct perfcontrol_thread_data *on, struct perfcontrol_cpu_counters *counters, uint64_t *timeout) {}
void hakios_app_load_update(perfcontrol_event event, uint32_t cpu, uint64_t now, uint32_t flags, struct perfcontrol_thread_data *thread,
    uint64_t *timeout) {}

/*
 * (cpu_gov=0 in every scenario that raises the clocks: the governor board/cpufreq.c starts after them looks at the
 * cores' load in a thread of its own, and here, where no core is ever busy, would take the rows down while a
 * scenario reads them. What is checked is what the driver sets at its start.)
 */
#include "board/board.c"
/* the driver's clock: the test's own where that is set, or a busy machine's milliseconds would be the frames' work */
static uint64_t test_clock;

static uint64_t
test_time(void)
{
	return test_clock != 0 ? test_clock : mach_absolute_time();
}
#define mach_absolute_time test_time
#include "board/cpufreq.c"
#undef mach_absolute_time

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

static unsigned
all_writes(void)
{
	return epss.writes[0] + epss.writes[1] + epss.writes[2] + epss.writes[3];
}

/* a phone: the block where its SoC file has it, each group left at a low row by the boot loader */
static void
phone(const char *name, unsigned cores)
{
	static const uint8_t small[] = { 30, 40, 53, 65, 78, 89, 94 };         /* ... 1804 MHz */
	static const uint8_t big[] = { 37, 49, 63, 80, 94, 104, 114, 125 };    /* ... 2400 MHz */
	static const uint8_t prime[] = { 44, 62, 85, 109, 125, 141 };          /* ... 2707 MHz */
	const struct hakios_board *b;

	board = name;
	fake_cores = cores;
	fake_delay_divisor = 20;
	b = hakios_board();
	/* (the model's layout and places from the board, but written out here: not the driver's own arithmetic) */
	epss.table_at = 0x100, epss.row_size = 4, epss.perf_at = 0x320;
	if (b != NULL && b->cpufreq.block == HAKIOS_CPUFREQ_OSM) {
		epss.table_at = 0x110, epss.row_size = 32, epss.perf_at = 0x920;
	}
	if (b != NULL) {
		epss.size = b->cpufreq.epss_domain_size;
		for (unsigned g = 0; g < GROUPS && b->cpufreq.domain_cores[g] != 0; g++) {
			epss.base[g] = b->cpufreq.domains[g] ? b->cpufreq.domains[g] : b->cpufreq.epss + g * epss.size;
		}
	}
	for (unsigned g = 0; g < GROUPS; g++) {
		epss.enable[g] = 1;
	}
	table(0, sizeof(small), small);
	table(1, sizeof(big), big);
	table(2, sizeof(prime), prime);
	table(3, sizeof(small), small);
	epss.wanted[0] = 2;
	epss.wanted[1] = 1;
	epss.wanted[2] = 1;
	epss.wanted[3] = 3;
}

/* ---- scenarios ---------------------------------------------------------------------------------- */

/* cpufreq=1 on a phone with all eight cores: each of its three groups at the top of its own table */
static void
every_group(void)
{
	phone("phone-cmd", 8);
	boot_args = "cpufreq=1 cpu_gov=0";
	hakios_cpufreq_init();
	CHECK(epss.wanted[0] == 7 && epss.wanted[1] == 8 && epss.wanted[2] == 6, "rows %u %u %u", epss.wanted[0], epss.wanted[1],
	    epss.wanted[2]);
	CHECK(epss.writes[0] == 1 && epss.writes[1] == 1 && epss.writes[2] == 1 && epss.writes[3] == 0, "one write a group");
	CHECK(logged("cpufreq: group 0 (4 of our cores): row 2 -> 7 of the frequency table, 1804 MHz"), "the small cores: %s", log_text);
	CHECK(logged("cpufreq: group 1 (3 of our cores): row 1 -> 8 of the frequency table, 2400 MHz"), "the big cores");
	CHECK(logged("cpufreq: group 2 (1 of our cores): row 1 -> 6 of the frequency table, 2707 MHz"), "the biggest");
	CHECK(logged("cpufreq: on core 0 a loop ran at"), "the loop's speed before and after is said");
	CHECK(load_meters == 1 && memory_votes == 1 && vote_with_cpufreq && benchmarks == 1, "the neighbours are started: %u %u %u",
	    load_meters, memory_votes, benchmarks);
	CHECK(epss.elsewhere == 0, "%u accesses where nothing of the block is", epss.elsewhere);
}

/* cpus=1: the kernel has one core, and only that core's group is raised */
static void
one_core(void)
{
	phone("phone-cmd", 1);
	boot_args = "cpufreq=1 cpu_gov=0";
	hakios_cpufreq_init();
	CHECK(epss.wanted[0] == 7 && epss.writes[0] == 1, "the first group: row %u", epss.wanted[0]);
	CHECK(epss.wanted[1] == 1 && epss.wanted[2] == 1 && epss.writes[1] + epss.writes[2] == 0, "the groups without a core of ours "
	    "are as the boot loader left them (%u %u)", epss.wanted[1], epss.wanted[2]);
	CHECK(logged("group 0 (1 of our cores)") && !logged("group 1") && !logged("group 2"), "said for that group only");
	CHECK(epss.elsewhere == 0, "%u accesses where nothing of the block is", epss.elsewhere);
}

/* five cores: the four small ones and one big one */
static void
some_cores(void)
{
	phone("phone-cmd", 5);
	boot_args = "cpufreq=1 cpu_gov=0";
	hakios_cpufreq_init();
	CHECK(epss.wanted[0] == 7 && epss.wanted[1] == 8 && epss.wanted[2] == 1, "rows %u %u %u", epss.wanted[0], epss.wanted[1],
	    epss.wanted[2]);
	CHECK(logged("group 1 (1 of our cores)"), "the big group with the one core the kernel has of it");
}

/* a chip of before EPSS with two groups, six and two cores: the OSM's layout, its blocks elsewhere and not one size apart */
static void
another_soc(void)
{
	phone("phone-keys", 8);
	boot_args = "cpufreq=1 cpu_gov=0";
	hakios_cpufreq_init();
	CHECK(epss.base[0] == 0x05591000 && epss.base[1] == 0x05593800 && epss.size == 0x1400 && epss.perf_at == 0x920,
	    "the blocks are where that SoC file has them: %#x %#x, %#x", epss.base[0], epss.base[1], epss.size);
	CHECK(epss.wanted[0] == 7 && epss.wanted[1] == 8, "rows %u %u", epss.wanted[0], epss.wanted[1]);
	CHECK(epss.writes[2] + epss.writes[3] == 0, "it has no third group");
	CHECK(logged("group 0 (6 of our cores)") && logged("group 1 (2 of our cores)"), "six and two: %s", log_text);
	CHECK(epss.elsewhere == 0, "%u accesses where nothing of the block is", epss.elsewhere);
}

/* each group's rows' core counts said, and rows of count 1 (Linux's turbo rows) named as such; nothing else changes */
static void
core_counts_said(void)
{
	phone("phone-cmd", 8);
	for (unsigned row = 0; row < ROWS; row++) {
		epss.table[1][row] |= (row >= 6 ? 1u : 3u) << 16;      /* the big group's last rows: one core at a time */
		epss.table[0][row] |= 4u << 16;
	}
	boot_args = "cpufreq=1 cpu_gov=0";
	hakios_cpufreq_init();
	CHECK(logged("cpufreq: group 0: the rows' core counts 44444444\n"), "the small group: %s", log_text);
	CHECK(logged("cpufreq: group 1: the rows' core counts 333333111 (1: a row Linux leaves out as turbo)"), "the big one");
	CHECK(epss.wanted[0] == 7 && epss.wanted[1] == 8, "still the top rows: %u %u", epss.wanted[0], epss.wanted[1]);
}

/* a group whose hardware is not in charge of its clock (its enable bit clear) is left alone and said, as Linux leaves it */
static void
not_in_charge(void)
{
	phone("phone-cmd", 8);
	epss.enable[1] = 0;
	boot_args = "cpufreq=1 cpu_gov=0 park_small=0";
	hakios_cpufreq_init();
	CHECK(epss.wanted[1] == 1 && epss.writes[1] == 0, "the big group untouched: row %u, %u writes", epss.wanted[1], epss.writes[1]);
	CHECK(logged("cpufreq: group 1 (3 of our cores): the hardware is not in charge of its clock: left alone"), "said: %s", log_text);
	CHECK(epss.wanted[0] == 7 && epss.wanted[2] == 6, "the others raised: %u %u", epss.wanted[0], epss.wanted[2]);
	boot_args = "";
	gov_start();
	CHECK(gov[1].base == 0 && gov[0].base != 0, "and not governed");
	CHECK(epss.elsewhere == 0, "%u accesses where nothing of the block is", epss.elsewhere);
}

/* a table of one row above the fixed source, one that never repeats, and one of the fixed source alone: the top is still found */
static void
odd_tables(void)
{
	static const uint8_t one[] = { 50 };
	uint8_t rising[ROWS - 1];

	phone("phone-cmd", 8);
	table(0, sizeof(one), one);
	for (unsigned i = 0; i < ROWS - 1; i++) {
		rising[i] = (uint8_t)(20 + i);
	}
	table(1, sizeof(rising), rising);
	for (unsigned row = 0; row < ROWS; row++) {
		epss.table[2][row] = 0;         /* the third group has the fixed 300 MHz and nothing above it */
	}
	boot_args = "cpufreq=1 cpu_gov=0";
	hakios_cpufreq_init();
	CHECK(epss.wanted[0] == 1, "a table of one row: row %u", epss.wanted[0]);
	CHECK(logged("row 2 -> 1 of the frequency table, 960 MHz"), "... which is 50 x 19.2 MHz");
	CHECK(epss.wanted[1] == ROWS - 1, "a table that fills every row: row %u", epss.wanted[1]);
	CHECK(epss.wanted[2] == 0 && logged("-> 0 of the frequency table, 300 MHz"), "a table of the fixed source alone: row %u, said as 300 MHz: %s",
	    epss.wanted[2], log_text);
	CHECK(epss.elsewhere == 0, "the table is not read past its end (%u)", epss.elsewhere);
}

/* without the boot argument nothing is written; the memory vote is told that the cores are not raised */
static void
off_by_default(void)
{
	phone("phone-cmd", 8);
	boot_args = "";
	hakios_cpufreq_init();
	CHECK(all_writes() == 0 && !logged("cpufreq:"), "nothing written, nothing said: %s", log_text);
	CHECK(memory_votes == 1 && !vote_with_cpufreq && benchmarks == 0, "the memory is not asked for more either");
	boot_args = "cpufreq=0";
	hakios_cpufreq_init();
	CHECK(all_writes() == 0, "cpufreq=0 is off");
}

/* a board that does not list the feature: said, and nothing touched */
static void
not_listed(void)
{
	phone("qemu-virt", 8);
	for (unsigned g = 0; g < 3; g++) {
		epss.base[g] = 0x18591000 + g * 0x1000;
	}
	epss.size = 0x1000;
	boot_args = "cpufreq=1 cpu_gov=0";
	hakios_cpufreq_init();
	CHECK(logged("cpufreq: disabled: this board's board.dts lists no \"cpufreq-epss\""), "said: %s", log_text);
	CHECK(all_writes() == 0 && epss.elsewhere == 0, "nothing read or written");
}

/* a machine nobody described */
static void
unknown_board(void)
{
	phone("nobody-described-this", 8);
	boot_args = "cpufreq=1 cpu_gov=0";
	hakios_cpufreq_init();
	CHECK(logged("cpufreq: disabled"), "said: %s", log_text);
	CHECK(all_writes() == 0 && epss.elsewhere == 0, "nothing read or written");
}

/*
 * The governor (gov_start, gov_look), called here look by look rather than from its thread: the phone's eight
 * cores raised with cpu_gov=0, then the governor started on them as cpufreq=1 starts it. BUSY gives the share
 * of the last look of every core of the big group (cores 4 to 6), the others idle.
 */
static uint32_t busy_of[32];

static void
governed(void)
{
	phone("phone-cmd", 8);
	/* (park_small=0 as well: no thread that parks and looks, which would look too, between this test's looks, once
	 * gov_start() has put the governor on) */
	boot_args = "cpufreq=1 cpu_gov=0 park_small=0";
	hakios_cpufreq_init();
	boot_args = "";
	gov_start();
}

static void
look(uint32_t big_busy)
{
	for (unsigned i = 4; i < 7; i++) {
		busy_of[i] = big_busy;
	}
	gov_look(busy_of);
}

/* each group the kernel has all of is governed, said with its table */
static void
governor_starts(void)
{
	governed();
	CHECK(gov_on && gov[0].base != 0 && gov[1].base != 0 && gov[2].base != 0 && gov[3].base == 0, "the three groups");
	CHECK(gov[1].rows == 9 && gov[1].top == 8 && gov[1].row == 8 && gov[1].cores == 0x70, "the big group: %u rows, at %u, cores %#x",
	    gov[1].rows, gov[1].row, gov[1].cores);
	CHECK(gov[1].khz[0] == 300000 && gov[1].khz[8] == 2400000, "its table: %u to %u kHz", gov[1].khz[0], gov[1].khz[8]);
	CHECK(gov[1].mv[0] == 560 && gov[1].mv[8] == 800 && gov[1].mv[9] == 0, "its voltages, the word's low 12 bits, the table's rows "
	    "only: %u %u %u mV", gov[1].mv[0], gov[1].mv[8], gov[1].mv[9]);
}

/* the apps' loads are told which cores each group has, how fast they are and can be, what a MHz of each is worth, and each new speed */
static void
governor_tells_the_loads(void)
{
	governed();
	CHECK(loads.starts == 1 && loads.groups_told == 1 && told_times == 0, "started %u times, %u groups, %u placed", loads.starts,
	    loads.groups_told, told_times);
	CHECK(loads.group_of[0] == 0 && loads.group_of[3] == 0 && loads.group_of[4] == 1 && loads.group_of[6] == 1 && loads.group_of[7] == 2 &&
	    loads.group_of[8] == -1, "the processors' groups");
	CHECK(loads.top_khz[1] == 2400000 && loads.khz[1] == 2400000 && loads.top_khz[2] == 2707200 && loads.top_khz[3] == 0,
	    "the tops: %u %u %u, now %u", loads.top_khz[1], loads.top_khz[2], loads.top_khz[3], loads.khz[1]);
	CHECK(loads.per_mhz[0] == 1024 && loads.per_mhz[1] == 2253 && loads.per_mhz[2] == 2386 && loads.per_mhz[3] == 0, "a MHz: %u %u %u",
	    loads.per_mhz[0], loads.per_mhz[1], loads.per_mhz[2]);
	for (int i = 0; i < 4; i++) {
		look(10);
	}
	CHECK(loads.khz[1] == gov[1].khz[gov[1].row] && loads.khz[1] == 300000, "down: %u", loads.khz[1]);
	look(100);
	CHECK(loads.khz[1] == gov[1].khz[gov[1].row] && loads.khz[1] > 300000, "and up: %u", loads.khz[1]);
}

/* a row register that reads past the table (a domain not enabled, a value with other bits): the governor's row is the top, and its
 * looks are counted inside the table -- the row was an index into khz[] and looks_at[] as it was read */
static void
governor_row_past_the_table(void)
{
	phone("phone-cmd", 8);
	boot_args = "cpufreq=1 cpu_gov=0 park_small=0";
	hakios_cpufreq_init();
	boot_args = "";
	epss.wanted[1] = 0x80000037;            /* (what the register says, whatever the kernel wrote) */
	gov_start();
	CHECK(gov[1].row == gov[1].top, "the big group taken at its top row, not at %u", gov[1].row);
	look(5);
	CHECK(gov[1].row <= gov[1].top && gov[1].looks_at[gov[1].row] == 1, "a look counted at row %u", gov[1].row);
}

/* down only after four looks that want it, and then to the most any of them wanted */
static void
governor_goes_down_slowly(void)
{
	governed();
	look(10);                               /* 2400 MHz * 10% * 1.25 = 300 MHz: row 0 */
	look(27);                               /* 810 MHz: row 2 (940.8) */
	look(23);                               /* 690 MHz: row 1 (710.4) */
	CHECK(epss.wanted[1] == 8, "three looks: still at the top: %u", epss.wanted[1]);
	look(10);
	CHECK(epss.wanted[1] == 2, "the fourth: the most of the four, row 2: %u", epss.wanted[1]);
	CHECK(epss.wanted[0] == 0 && epss.wanted[2] == 0, "the idle groups after the same four looks: rows %u %u", epss.wanted[0],
	    epss.wanted[2]);
	look(10);
	look(10);
	look(10);
	CHECK(epss.wanted[1] == 2, "three more: %u", epss.wanted[1]);
	look(10);
	CHECK(epss.wanted[1] == 0, "and four: row 0: %u", epss.wanted[1]);
}

/* up at once: to the row that covers the load, or to the top from 90% */
static void
governor_goes_up_at_once(void)
{
	governed();
	for (int i = 0; i < 8; i++) {
		look(0);
	}
	CHECK(epss.wanted[1] == 0, "idle: row 0: %u", epss.wanted[1]);
	look(89);                               /* 300 MHz * 89% * 1.25 = 333.75 MHz: row 1 */
	CHECK(epss.wanted[1] == 1, "busy: the row that covers it, at once: %u", epss.wanted[1]);
	look(0);
	look(0);
	look(0);
	look(50);                               /* 710.4 MHz * 50% * 1.25 = 444 MHz, row 1 again: the looks down start again */
	look(0);
	look(0);
	look(0);
	CHECK(epss.wanted[1] == 1, "not down: a look at its row came between: %u", epss.wanted[1]);
	look(90);
	CHECK(epss.wanted[1] == 3, "90%% of 710.4 MHz: half as much again, 1209.6: %u", epss.wanted[1]);
	look(100);
	look(100);
	CHECK(epss.wanted[1] == 8, "still: the top: %u", epss.wanted[1]);
}

/* with the display off: one piece of work handed from thread to thread, a part of it on each small core, has the efficiency row
 * once it lasts; a burst does not, and with the display on the busiest core says it, as ever */
static void
governor_work_handed_on(void)
{
	fake_small_cores = 0xf;
	governed();
	CHECK(gov_small_group == 0 && gov[0].eff_row > 0 && gov[0].eff_row < gov[0].top, "the small group's row for the display off: %u of %u",
	    gov[0].eff_row, gov[0].top);
	for (int i = 0; i < 8; i++) {
		look(0);
	}
	for (unsigned i = 0; i < 4; i++) {
		busy_of[i] = 30;
	}
	for (int i = 0; i < 8; i++) {
		look(0);
	}
	CHECK(epss.wanted[0] == 0, "the display on: by the busiest core: %u", epss.wanted[0]);
	fake_screen_off = true;
	for (int i = 0; i < 12; i++) {
		for (unsigned c = 0; c < 4; c++) {
			busy_of[c] = i % 4 == 3 ? 5 : 30;
		}
		look(0);
		CHECK(epss.wanted[0] == 0, "the display off, a burst: the lowest: %u at look %d", epss.wanted[0], i);
	}
	for (unsigned c = 0; c < 4; c++) {
		busy_of[c] = 30;
	}
	for (int i = 0; i < 3; i++) {
		look(30);
	}
	CHECK(epss.wanted[0] == 0, "three full looks: not yet: %u", epss.wanted[0]);
	look(30);
	CHECK(epss.wanted[0] == gov[0].eff_row, "four: row %u, not %u", gov[0].eff_row, epss.wanted[0]);
	for (int i = 0; i < 20; i++) {
		look(30);
	}
	CHECK(epss.wanted[0] == gov[0].eff_row, "and it stays: row %u, not %u", gov[0].eff_row, epss.wanted[0]);
	CHECK(epss.wanted[1] == 0, "the fast cores by their busiest: %u", epss.wanted[1]);
	for (unsigned c = 0; c < 4; c++) {
		busy_of[c] = 15;
	}
	for (int i = 0; i < 4; i++) {
		look(0);
	}
	CHECK(epss.wanted[0] == 0, "a little on each core: the lowest again: %u", epss.wanted[0]);
	const typeof(gov_off_list[0]) last = gov_off_list[(gov_off_listed - 1) % GOV_LOOKS_KEPT];
	CHECK(last.busy[0] == 15 && last.busy[3] == 15 && last.full == 0 && last.khz == gov[0].khz[0], "the look is listed: %u %u, %u full, %u",
	    last.busy[0], last.busy[3], last.full, last.khz);
	gov_full_looks = 0;
	for (unsigned c = 0; c < 4; c++) {
		busy_of[c] = 30;
	}
	for (int i = 0; i < 8; i++) {
		look(0);
	}
	CHECK(epss.wanted[0] == 0, "asked not to: by the busiest core: %u", epss.wanted[0]);
}

/* what the window server's thread ran: all the time but what it waited */
static uint64_t fake_waited;

uint64_t
thread_get_runtime_self(void)
{
	return test_time() - fake_waited;
}

/* the big group's row while the last frame was worked on, and once it was done */
static uint32_t row_working, row_after;

/* a frame told: its work took USED of the HAD us left from its start on (AT_TOP: as long as that at the group's top speed), WAITED
 * of them waiting, and shown GAP us after the one before */
static void
frame_told(uint64_t used, bool at_top, uint64_t waited, uint64_t had, uint32_t gap)
{
	static uint64_t number;
	struct perfcontrol_work_interval_instance told_of = { .ctl = WORK_INTERVAL_START, .create_flags = 0x2u << 28 };

	told_of.instance_id = ++number;
	told_of.start = test_clock;
	told_of.deadline = test_clock + had * NSEC_PER_USEC;
	frames_told(NULL, &told_of);
	row_working = epss.wanted[1];
	if (at_top) {
		used = used * gov[1].khz[gov[1].top] / gov[1].khz[row_working];
	}
	test_clock += used * NSEC_PER_USEC;
	fake_waited += waited * NSEC_PER_USEC;
	told_of.ctl = WORK_INTERVAL_FINISH;
	frames_told(NULL, &told_of);
	row_after = epss.wanted[1];
	hakios_cpufreq_frame_shown(gap, 8333);
	test_clock += gap > used ? (gap - used) * NSEC_PER_USEC : 0;
}

static void
frame(uint64_t used, uint64_t had, uint32_t gap)
{
	frame_told(used, false, 0, had, gap);
}

/* the clocks by the frames' work: a movie's frames as fast as they need it, an interface in motion at the top */
static void
governor_goes_by_the_frames(void)
{
	governed();
	nanoseconds_to_absolutetime(GOV_HINT_MS * NSEC_PER_MSEC, &gov_hint_span);
	fake_cpu = 4;
	test_clock = NSEC_PER_SEC;
	CHECK(frames_told != NULL, "the frames' work asked for");
	for (int i = 0; i < 40; i++) {
		frame(200, 6000, i % 3 ? 16667 : 12000);
		look(20);
	}
	CHECK(epss.wanted[1] <= 1, "easy frames, one now and then early: as the load asks: %u", epss.wanted[1]);
	for (int i = 0; i < 12; i++) {
		frame_told(1000, true, 0, 4000, 16667);
		look(20);
	}
	CHECK(row_working >= 1 && row_working < 8, "never in time at the lowest row: faster, not the top: %u", row_working);
	CHECK(gov_frames_late == 1, "in time from the second one on: %llu late", (unsigned long long)gov_frames_late);
	CHECK(row_after <= 1 && epss.wanted[1] <= 1, "and as the load asks once it is done: %u, %u", row_after, epss.wanted[1]);
	CHECK(gov_memory_khz(1) > gov[1].khz[gov[1].row], "the memory stays with the frames: %u", gov_memory_khz(1));
	for (int i = 0; i < 12; i++) {
		frame(5000, 4000, 16667);
		look(20);
	}
	CHECK(row_working == 8 && gov_frames_late == 13, "never in time: up to the top: %u, %llu late", row_working,
	    (unsigned long long)gov_frames_late);
	CHECK(row_after <= 1, "but for its work alone: %u", row_after);
	for (int i = 0; i < 60; i++) {
		frame(200, 6000, 16667);
		look(20);
	}
	CHECK(row_working <= 1, "easy again: down: %u", row_working);
	for (int i = 0; i < 12; i++) {
		frame_told(5000, false, 4800, 4000, 16667);
	}
	CHECK(row_working <= 1 && gov_frames_late == 25, "late for what it waited for: no faster: %u, %llu late", row_working,
	    (unsigned long long)gov_frames_late);
	frame(200, 6000, 40000);
	look(20);
	/* one begun and never ended */
	os_atomic_store(&gov_frame_need, 1000, relaxed);
	os_atomic_store(&gov_frame_open, test_clock - gov_hint_span, relaxed);
	look(20);
	CHECK(epss.wanted[1] <= 1, "a frame that never ends is none: %u", epss.wanted[1]);
	os_atomic_store(&gov_frame_open, test_clock, relaxed);
	look(20);
	CHECK(epss.wanted[1] == 8, "a look in a frame's work leaves it its speed: %u", epss.wanted[1]);
	os_atomic_store(&gov_frame_open, 0, relaxed);
	look(20);
	CHECK(epss.wanted[1] <= 1, "done: %u", epss.wanted[1]);
	os_atomic_store(&gov_frame_need, 0, relaxed);
	frame(200, 6000, 8333);
	frame(200, 6000, 8333);
	look(20);
	CHECK(epss.wanted[1] <= 1, "two in a row: no motion yet: %u", epss.wanted[1]);
	frame(200, 6000, 8333);
	look(20);
	CHECK(epss.wanted[1] == 8, "three at the panel's rate: the interface moves: the top: %u", epss.wanted[1]);
	CHECK(gov_frames == 40 + 12 + 12 + 60 + 12 + 1 + 3, "counted: %llu", (unsigned long long)gov_frames);
}

/* ---- by the apps that run (gov_by_app) ---- */

static uint32_t by_app_said;                    /* as the kernel starts */
static void
by_app_unless_asked_not_to(void)
{
	CHECK(by_app_said == 1, "%u", by_app_said);
}

static void
by_app(void)
{
	governed();
	nanoseconds_to_absolutetime(GOV_HINT_MS * NSEC_PER_MSEC, &gov_hint_span);
	nanoseconds_to_absolutetime(GOV_ONSET_MS * NSEC_PER_MSEC, &gov_onset_span);
	gov_small_group = 0;                    /* (no core here says it is a small one) */
	test_clock = NSEC_PER_SEC;
	gov_by_app = 1;
	look(100);
}

/* a phone whose device tree does not say what its cores give in a MHz: by the other rule, unless asked for */
static void
starts_by_app(const char *name, const char *args)
{
	gov_by_app = 1;
	phone(name, 8);
	boot_args = "cpufreq=1 cpu_gov=0 park_small=0";
	hakios_cpufreq_init();
	boot_args = args;
	gov_start();
	CHECK(gov_on, "governed");
}

static void
by_app_not_without_the_figures(void)
{
	starts_by_app("phone-keys", "");
	CHECK(gov_by_app == 0, "%u", gov_by_app);
}

static void
by_app_without_the_figures_if_asked(void)
{
	starts_by_app("phone-keys", "gov_by_app=1");
	CHECK(gov_by_app == 1, "%u", gov_by_app);
}

static void
by_app_with_the_figures(void)
{
	starts_by_app("phone-cmd", "");
	CHECK(gov_by_app == 1, "%u", gov_by_app);
}

/* a speed asked for is the lowest row that has it, of the one scale all groups are on */
static void
by_app_rows(void)
{
	by_app();
	CHECK(gov_app_live && loads_ask, "on");
	CHECK(gov[2].gives[gov[2].top] == APP_LOAD_FULL, "the fastest core's top is all: %u", gov[2].gives[gov[2].top]);
	CHECK(gov[1].gives[gov[1].top] < APP_LOAD_FULL && gov[1].gives[gov[1].top] > APP_LOAD_FULL / 4 * 3 &&
	    gov[0].gives[gov[0].top] < APP_LOAD_FULL / 3, "a medium core's %u, a small one's %u", gov[1].gives[gov[1].top], gov[0].gives[gov[0].top]);
	for (uint32_t d = 0; d < 3; d++) {
		for (uint32_t asks = 1; asks <= APP_LOAD_FULL; asks += 997) {
			const uint32_t row = gov_app_row(&gov[d], asks);

			if ((row < gov[d].top && gov[d].gives[row] < asks) ||
			    (row > 0 && gov[d].gives[row - 1] >= asks + APP_LOAD_FULL / GOV_STEPS)) {
				CHECK(false, "group %u: %u asked for, row %u gives %u", d, asks, row, gov[d].gives[row]);
				return;
			}
		}
	}
	CHECK(hakios_cpufreq_ask(1, 5, 1, APP_LOAD_ASK_HELD) == gov[1].gives[0], "the least there is");
	CHECK(hakios_cpufreq_ask(1, 5, APP_LOAD_FULL, APP_LOAD_ASK_HELD) == gov[1].gives[gov[1].top], "more than a medium core has: its top");
	CHECK(hakios_cpufreq_ask(3, 5, 77, APP_LOAD_ASK_HELD) == 77 && hakios_cpufreq_ask(9, 5, 77, APP_LOAD_ASK_HELD) == 77 && epss.elsewhere == 0, "a group that is not governed");
}

/* up from the switch on; down at the looks, once two of them have passed without its being asked for */
static void
by_app_up_and_down(void)
{
	by_app();
	look(100);
	look(100);
	CHECK(epss.wanted[1] == 0 && epss.wanted[2] == 0, "nobody asks: the lowest, however busy: %u %u", epss.wanted[1], epss.wanted[2]);
	hakios_cpufreq_ask(1, 5, APP_LOAD_FULL / 2, APP_LOAD_ASK_HELD);
	CHECK(epss.wanted[1] == gov_app_row(&gov[1], APP_LOAD_FULL / 2) && epss.wanted[1] > 2, "at once: row %u", epss.wanted[1]);
	CHECK(epss.wanted[2] == 0 && epss.wanted[0] == 0, "its group alone");
	hakios_cpufreq_ask(1, 4, APP_LOAD_FULL / 8, APP_LOAD_ASK_HELD);
	hakios_cpufreq_ask(1, 5, 0, APP_LOAD_ASK_HELD);
	look(100);
	CHECK(epss.wanted[1] == gov_app_row(&gov[1], APP_LOAD_FULL / 2), "over a pause: %u", epss.wanted[1]);
	look(100);
	CHECK(epss.wanted[1] == gov_app_row(&gov[1], APP_LOAD_FULL / 2), "of less than two looks: %u", epss.wanted[1]);
	look(100);
	CHECK(epss.wanted[1] == gov_app_row(&gov[1], APP_LOAD_FULL / 8), "then what runs asks for: %u", epss.wanted[1]);
	for (int i = 0; i < 9; i++) {
		look(100);
	}
	CHECK(epss.wanted[1] == gov_app_row(&gov[1], APP_LOAD_FULL / 8), "as long as it runs: %u", epss.wanted[1]);
	hakios_cpufreq_ask(1, 4, 0, APP_LOAD_ASK_HELD);
	look(100);
	look(100);
	CHECK(epss.wanted[1] == 0, "idle: %u", epss.wanted[1]);
	CHECK(gov_memory_khz(1) == gov[1].khz[0], "and the memory with it");
	for (int i = 0; i < 6; i++) {
		hakios_cpufreq_frame_shown(8333, 8333);
		look(20);
	}
	CHECK(epss.wanted[1] == 0 && epss.wanted[2] == 0, "frames shown ask for nothing: %u %u", epss.wanted[1], epss.wanted[2]);
}

/* what the heat allows is the most, whoever asks */
static void
by_app_under_the_cap(void)
{
	by_app();
	hakios_cpufreq_ask(1, 5, APP_LOAD_FULL, APP_LOAD_ASK_HELD);
	CHECK(epss.wanted[1] == 8, "the top: %u", epss.wanted[1]);
	hakios_cpufreq_set_cap(1, 3);
	CHECK(epss.wanted[1] == 3, "down to the cap: %u", epss.wanted[1]);
	hakios_cpufreq_ask(1, 5, APP_LOAD_FULL, APP_LOAD_ASK_HELD);
	look(100);
	CHECK(epss.wanted[1] == 3, "and no further up: %u", epss.wanted[1]);
	hakios_cpufreq_set_cap(1, 8);
	look(100);
	CHECK(epss.wanted[1] == 8, "until it is lifted: %u", epss.wanted[1]);
}

/* a finger: the fast cores at the top while nobody has seen yet what it starts, not for as long as it stays */
static void
by_app_touched(void)
{
	by_app();
	look(0);
	look(0);
	hakios_cpufreq_touch_hint();
	CHECK(epss.wanted[1] == 8 && epss.wanted[2] == 6 && epss.wanted[0] == 0, "at once: %u %u %u", epss.wanted[0], epss.wanted[1], epss.wanted[2]);
	for (int ms = 0; ms < 96; ms += 8) {
		test_clock += 8 * NSEC_PER_MSEC;
		hakios_cpufreq_touch_hint();
		look(0);
	}
	CHECK(epss.wanted[1] == 8, "for its beginning: %u", epss.wanted[1]);
	for (int ms = 0; ms < 40; ms += 8) {
		test_clock += 8 * NSEC_PER_MSEC;
		hakios_cpufreq_touch_hint();
		look(0);
	}
	CHECK(epss.wanted[1] == 0 && epss.wanted[2] == 0, "a finger that stays: by what it moves: %u %u", epss.wanted[1], epss.wanted[2]);
	test_clock += 300 * NSEC_PER_MSEC;
	hakios_cpufreq_touch_hint();
	CHECK(epss.wanted[1] == 8, "the next one: %u", epss.wanted[1]);
}

/* one frame of the window server's drawing thread, on CPU: LEFT ms before its time is up it begins, and does DID ms of the fastest core's */
static void
a_frame(uint32_t cpu, uint32_t left, uint32_t did)
{
	static uint64_t number = 100;
	struct perfcontrol_work_interval_instance f = { .ctl = WORK_INTERVAL_START, .instance_id = ++number, .deadline = test_clock + left * NSEC_PER_MSEC };

	fake_cpu = (int)cpu;
	frames_told(NULL, &f);
	hakios_cpufreq_ask(cpu == 7 ? 2 : 1, cpu, MAX(frame_need, 1u), APP_LOAD_ASK_FRAME);    /* (what app_load.c does then) */
	test_clock += NSEC_PER_MSEC;
	frame_work += did * NSEC_PER_MSEC * APP_LOAD_FULL;
}

static void
frame_done(uint32_t cpu)
{
	static uint64_t number = 100;
	struct perfcontrol_work_interval_instance f = { .ctl = WORK_INTERVAL_FINISH, .instance_id = ++number };

	frames_told(NULL, &f);
	hakios_cpufreq_ask(cpu == 7 ? 2 : 1, cpu, 0, APP_LOAD_ASK_LOOSE);
}

/* each frame has the speed that its own time asks for: what the ones before did, in what is left when it begins */
static void
by_app_frames(void)
{
	uint32_t most, least;

	by_app();
	a_frame(7, 8, 2);
	CHECK(frame_open && frame_need == 0, "the first: nothing is known");
	frame_done(7);
	CHECK(!frame_open, "done");
	a_frame(7, 8, 2);
	CHECK(NEAR(frame_need, APP_LOAD_FULL / 4, APP_LOAD_FULL / 100), "2 ms in 8: %u of 1000", (unsigned)(frame_need * 1000ull >> 20));
	CHECK(frame_until == test_clock - NSEC_PER_MSEC + 68 * NSEC_PER_MSEC / 10, "the top after 85 %% of them");
	least = epss.wanted[2];
	CHECK(least == gov_app_row(&gov[2], frame_need), "at once: %u", least);
	frame_done(7);
	/* a film's: one begins 8 ms before its time is up, the next 3 */
	for (int i = 0; i < 6; i++) {
		a_frame(7, 3, 2);
		most = epss.wanted[2];
		CHECK(NEAR(frame_need, APP_LOAD_FULL / 3 * 2, APP_LOAD_FULL / 100) && most > least, "2 ms in 3: %u, row %u", frame_need, most);
		frame_done(7);
		look(0);
		CHECK(epss.wanted[2] == 0, "nothing of it is held: %u", epss.wanted[2]);
		a_frame(7, 3, 2);
		frame_done(7);
		a_frame(7, 8, 2);
		CHECK(epss.wanted[2] == least, "and the next goes down to its own, without a look: %u", epss.wanted[2]);
		frame_done(7);
	}
	for (int i = 0; i < 2; i++) {
		a_frame(7, 8, 0);
		frame_done(7);
	}
	a_frame(7, 8, 0);
	CHECK(NEAR(frame_need, APP_LOAD_FULL / 4, APP_LOAD_FULL / 100), "two with nothing to do: the heavier ones count: %u", frame_need);
	frame_done(7);
	{
		struct perfcontrol_work_interval_instance f = { .ctl = WORK_INTERVAL_START, .instance_id = 9999, .deadline = 0 };

		frame_need = 7;
		frames_told(NULL, &f);
		CHECK(frame_need == 0, "one without a time to be done: by its load");
	}
}

/* an app's own frame (UIKit tells of them) in the middle of the window server's changes nothing of that */
static void
by_app_frames_of_apps(void)
{
	struct perfcontrol_work_interval_instance theirs = { .ctl = WORK_INTERVAL_START, .create_flags = WORK_INTERVAL_TYPE_CA_CLIENT,
		.instance_id = 7777 };
	uint32_t need, known;

	by_app();
	a_frame(7, 8, 2);
	frame_done(7);
	a_frame(7, 8, 2);
	need = frame_need;
	known = gov_frames_known;
	theirs.deadline = test_clock + NSEC_PER_MSEC;
	frames_told(NULL, &theirs);
	CHECK(frame_open && frame_need == need, "the window server's is as it was: %u, %u", frame_need, need);
	theirs.ctl = WORK_INTERVAL_FINISH;
	frames_told(NULL, &theirs);
	CHECK(frame_open && gov_frames_known == known, "theirs is done, not that");
	frame_done(7);
	CHECK(apps_drew == 2, "the app's load is told of its begin and end alone: %u", apps_drew);
	CHECK(!frame_open && gov_frames_apps == 1, "that is told as it ends; theirs: %llu", (unsigned long long)gov_frames_apps);
}

/* of the late frames, the ones that the top speed would have had in time: not those with more work than time, or that waited for others */
static void
late_for_the_speed(void)
{
	static const struct { uint32_t had, took, did, waited; bool late, slow; } frames[] = {
		{ 4, 3, 2, 0, false, false }, { 4, 5, 2, 0, true, true }, { 4, 6, 5, 0, true, false }, { 4, 5, 2, 3, true, false },
		{ 4, 5, 3, 1, true, true },
	};

	governed();
	fake_cpu = 4;
	test_clock = NSEC_PER_SEC;
	for (uint32_t i = 0; i < sizeof(frames) / sizeof(frames[0]); i++) {
		const uint64_t late = gov_frames_late, slow = gov_frames_slow;
		struct perfcontrol_work_interval_instance f = { .ctl = WORK_INTERVAL_START, .instance_id = 5000 + i,
			.deadline = test_clock + frames[i].had * NSEC_PER_MSEC };

		frames_told(NULL, &f);
		test_clock += frames[i].took * NSEC_PER_MSEC;
		frame_work += frames[i].did * NSEC_PER_MSEC * APP_LOAD_FULL;
		fake_waited += frames[i].waited * NSEC_PER_MSEC;
		f.ctl = WORK_INTERVAL_FINISH;
		frames_told(NULL, &f);
		CHECK(gov_frames_late - late == frames[i].late && gov_frames_slow - slow == frames[i].slow, "frame %u: %llu late, %llu for the speed", i,
		    (unsigned long long)(gov_frames_late - late), (unsigned long long)(gov_frames_slow - slow));
	}
}

/* what a frame waits for the memory takes from its time, and is no work; believed for half of its time at most */
static void
by_app_frames_that_wait(void)
{
	by_app();
	a_frame(7, 8, 2);
	frame_stalls += 2 * NSEC_PER_MSEC;
	frame_done(7);
	a_frame(7, 8, 2);
	CHECK(NEAR(frame_need, APP_LOAD_FULL / 3, APP_LOAD_FULL / 100), "2 ms of work and 2 of waiting in 8: %u of 1000",
	    (unsigned)(frame_need * 1000ull >> 20));
	for (int i = 0; i < 60; i++) {
		frame_stalls += 9 * NSEC_PER_MSEC;
		frame_done(7);
		CHECK(frame_until == 0, "done");
		a_frame(7, 8, 2);
	}
	CHECK(NEAR(frame_need, APP_LOAD_FULL / 2, APP_LOAD_FULL / 100), "all wait for longer than there is: 2 ms of work in half of 8: %u of 1000",
	    (unsigned)(frame_need * 1000ull >> 20));
	frame_done(7);
}

/* a frame of the window server's with DID tenths of a millisecond of work, 6 ms before its time is up; the speed it asked for, of 1000 */
static uint32_t
a_frame_of(uint32_t did)
{
	a_frame(7, 6, 0);
	const uint32_t need = frame_need;

	frame_work += did * (NSEC_PER_MSEC / 10) * APP_LOAD_FULL;
	frame_done(7);
	return (uint32_t)(need * 1000ull >> 20);
}

/* a film of 30 pictures a second on a panel of 120: 4 ms of work in every fourth frame, next to none in the others: each has the picture's */
static void
by_app_film(void)
{
	by_app();
	for (int i = 0; i < 400; i++) {
		const uint32_t need = a_frame_of(i % 4 == 3 ? 40 : 3);

		if (i > 60) {
			CHECK(need >= 666 && need < 670, "4 ms in 6, frame %d: %u", i, need);
		}
	}
}

/* the heaviest that 15 in 16 of the last 128 stayed within: a few do not speed up the others, many do, and they are forgotten */
static void
by_app_heavy_frames(void)
{
	uint32_t need = 0, times = 0;
	uint64_t plan;

	by_app();
	(void)a_frame_of(20);
	CHECK(a_frame_of(50) == 333, "one is known, 2 ms");
	CHECK(a_frame_of(20) == 833, "two: the heavier");
	for (int i = 0; i < 200; i++) {
		(void)a_frame_of(20);
	}
	for (int i = 0; i < 8; i++) {
		(void)a_frame_of(50);
	}
	CHECK(a_frame_of(20) == 333, "8 heavy ones of 128");
	(void)a_frame_of(50);
	CHECK(a_frame_of(20) == 833, "9 of them");
	for (; times < 300 && need != 333; times++) {
		need = a_frame_of(20);
	}
	CHECK(times == 119, "until the first of them is 128 frames old: %u more", times);
	/* any numbers: the ninth of the last 128, as counted slowly */
	for (uint32_t i = 0, x = 1; i < 2000; i++) {
		static uint32_t did[2000];
		uint32_t over = 0, as_much = 0;

		x = x * 1103515245 + 12345;
		did[i] = x >> 16 & 63;
		(void)a_frame_of(did[i]);
		for (uint32_t k = i < 128 ? 0 : i - 127; i >= 128 && k <= i; k++) {
			over += did[k] * (NSEC_PER_MSEC / 10) > gov_frame_heavy;
			as_much += did[k] * (NSEC_PER_MSEC / 10) >= gov_frame_heavy;
		}
		CHECK(i < 128 || (over <= 8 && as_much >= 9), "frame %u: %u of the last 128 over it, %u with it", i, over, as_much);
	}
	/* and at the speed asked for such a one is done in its time */
	for (uint32_t left = 1; left <= 33; left++) {
		for (uint32_t heavy = 1; heavy <= left; heavy++) {
			gov_frame_heavy = heavy * NSEC_PER_MSEC;
			gov_frame_stalled = 0;
			need = gov_frame_speed(left * NSEC_PER_MSEC, &plan);
			CHECK((need * (uint64_t)left * NSEC_PER_MSEC >> 20) + NSEC_PER_USEC >= heavy * NSEC_PER_MSEC && plan == left * NSEC_PER_MSEC * 85 / 100,
			    "%u ms of work in %u: %u, the top after %llu", heavy, left, need, (unsigned long long)plan);
		}
	}
}

/* the memory has the frames' speed all along, from one to the next and at each look; without frames the load's */
static void
by_app_memory(void)
{
	by_app();
	a_frame(7, 8, 2);
	frame_done(7);
	for (int i = 0; i < 5; i++) {
		a_frame(7, 8, 2);
		frame_done(7);
		look(0);
		CHECK(epss.wanted[2] == 0 && gov_memory_khz(2) == gov[2].khz[gov_app_row(&gov[2], frame_need_was)] && gov_memory_khz(2) > gov[2].khz[0],
		    "between two: row %u, memory for %u", epss.wanted[2], gov_memory_khz(2));
	}
	CHECK(gov_memory_khz(0) == gov[0].khz[0], "the small cores' share is their own");
	a_frame(7, 1, 2);
	frame_done(7);
	look(0);
	CHECK(gov_memory_khz(2) == MIN(gov[2].khz[gov[2].top], GOV_FRAME_MEMORY_KHZ), "one in a hurry: %u", gov_memory_khz(2));
	a_frame(7, 8, 2);
	frame_done(7);
	CHECK(gov_memory_khz(2) > gov[2].khz[gov_app_row(&gov[2], frame_need_was)], "and it is not forgotten with the next: %u", gov_memory_khz(2));
	test_clock += 2 * gov_hint_span;
	CHECK(gov_memory_khz(2) == gov[2].khz[0], "none for a while: %u", gov_memory_khz(2));
}

/* the memory: up at once, down when several looks wanted less, and then to the most of theirs */
static void
by_app_memory_holds(void)
{
	uint32_t top, low, some;

	by_app();
	runs_heavy = 7;
	look(0);
	low = gov_memory_look(2);
	CHECK(low == gov[2].khz[0], "nothing runs: %u", low);
	gov[2].held_row = gov[2].top;
	top = gov_memory_look(2);
	CHECK(top == gov[2].khz[gov[2].top], "at once: %u", top);
	for (uint32_t i = 1; i < gov_memory_looks; i++) {
		gov[2].held_row = i == 2 ? 5 : 0;
		CHECK(gov_memory_look(2) == top, "held at look %u", i);
	}
	gov[2].held_row = 0;
	some = gov_memory_look(2);
	CHECK(some == gov[2].khz[5], "the most of them: %u", some);
	for (uint32_t i = 0; i < 10 * gov_memory_looks; i++) {
		gov[2].held_row = i % gov_memory_looks == 0 ? 5 : 0;
		CHECK(gov_memory_look(2) == some, "wanted now and then: it stays");
	}
	gov[2].held_row = 0;
	for (uint32_t i = 0; i < 2 * gov_memory_looks; i++) {
		(void)gov_memory_look(2);
	}
	CHECK(gov_memory_look(2) == low, "and down");
	/* its top speed is for what is heavy over time, on a core of the group */
	gov[2].held_row = gov[2].top;
	runs_heavy = 5;
	CHECK(gov_memory_look(2) == GOV_FRAME_MEMORY_KHZ, "the core at its top for a moment: %u", gov_memory_look(2));
	runs_heavy = 7;
	CHECK(gov_memory_look(2) == top, "heavy work");
	runs_heavy = 99;
	for (uint32_t i = 0; i < 2 * gov_memory_looks; i++) {
		(void)gov_memory_look(2);
	}
	CHECK(gov_memory_look(2) == GOV_FRAME_MEMORY_KHZ, "none of it any more: %u", gov_memory_look(2));
	is_full = 7;
	CHECK(gov_memory_look(2) == top, "the work of many");
	is_full = 99;
	runs_heavy = 99;
	(void)gov_memory_look(2);
	hakios_cpufreq_touch_hint();
	CHECK(gov_memory_look(2) == top, "a finger's first moment");
	gov_app_live = false;
	gov[2].load_row = gov[2].top;
	(void)gov_memory_look(2);
	gov[2].load_row = 0;
	CHECK(gov_memory_look(2) == gov_memory_khz(2) && gov_memory_look(2) < top, "without the switch as before");
}

/* a frame that needs little takes nothing from the others of its group, nor from a finger that has just landed */
static void
by_app_frames_and_others(void)
{
	by_app();
	a_frame(5, 8, 1);
	frame_done(5);
	hakios_cpufreq_ask(1, 4, APP_LOAD_FULL / 2, APP_LOAD_ASK_HELD);
	a_frame(5, 8, 1);
	CHECK(epss.wanted[1] == gov_app_row(&gov[1], APP_LOAD_FULL / 2), "one that runs: %u", epss.wanted[1]);
	frame_done(5);
	hakios_cpufreq_ask(1, 4, 0, APP_LOAD_ASK_LOOSE);
	a_frame(5, 8, 1);
	CHECK(epss.wanted[1] == gov_app_row(&gov[1], APP_LOAD_FULL / 2), "one that has just run: %u", epss.wanted[1]);
	frame_done(5);
	look(0);
	look(0);
	look(0);
	CHECK(epss.wanted[1] == 0, "and then not: %u", epss.wanted[1]);
	/* done with one the thread goes: down to the others', without a look */
	a_frame(5, 2, 1);
	CHECK(epss.wanted[1] > gov_app_row(&gov[1], APP_LOAD_FULL / 4), "one in a hurry: %u", epss.wanted[1]);
	hakios_cpufreq_ask(1, 4, APP_LOAD_FULL / 4, APP_LOAD_ASK_LOOSE);
	frame_done(5);
	hakios_cpufreq_settle(1);
	CHECK(epss.wanted[1] == gov_app_row(&gov[1], APP_LOAD_FULL / 4), "another's speed: %u", epss.wanted[1]);
	hakios_cpufreq_ask(1, 4, 0, APP_LOAD_ASK_LOOSE);
	hakios_cpufreq_settle(1);
	CHECK(epss.wanted[1] == 0, "none: %u", epss.wanted[1]);
	hakios_cpufreq_touch_hint();
	a_frame(5, 8, 1);
	CHECK(epss.wanted[1] == 8, "a finger: %u", epss.wanted[1]);
	frame_done(5);
	hakios_cpufreq_settle(1);
	CHECK(epss.wanted[1] == 8, "and that stays: %u", epss.wanted[1]);
	test_clock += 300 * NSEC_PER_MSEC;
	hakios_cpufreq_ask(1, 5, APP_LOAD_FULL, APP_LOAD_ASK_LOOSE);
	hakios_cpufreq_set_cap(1, 1);
	a_frame(5, 1, 1);
	CHECK(epss.wanted[1] == 1, "the heat's limit: %u", epss.wanted[1]);
}

/* back and forth in one boot; and without the loads the old rule goes on */
static void
by_app_on_and_off(void)
{
	loads_known = false;
	by_app();
	CHECK(!gov_app_live && epss.wanted[1] == 8, "without the loads: by the look's: %u", epss.wanted[1]);
	loads_known = true;
	look(100);
	CHECK(gov_app_live && epss.wanted[1] == 0, "by the apps: %u", epss.wanted[1]);
	hakios_cpufreq_ask(1, 5, APP_LOAD_FULL / 4, APP_LOAD_ASK_HELD);
	gov_by_app = 0;
	look(100);
	CHECK(!gov_app_live && !loads_ask && epss.wanted[1] > 0, "off again: %u", epss.wanted[1]);
	for (int i = 0; i < 6; i++) {
		look(100);
	}
	CHECK(epss.wanted[1] == 8, "the old rule goes up by the load: %u", epss.wanted[1]);
	hakios_cpufreq_ask(1, 5, APP_LOAD_FULL, APP_LOAD_ASK_HELD);
	for (int i = 0; i < 6; i++) {
		look(5);
	}
	CHECK(epss.wanted[1] == 0, "and down, whatever was asked: %u", epss.wanted[1]);
}

/* switches of threads on three processors while the looks lower the speed: who still runs is never left with less than it asked for */
static _Atomic uint32_t race_round, race_done;
static uint32_t race_asks[3];
static void *
race_asker(void *which)
{
	const uint32_t n = (uint32_t)(uintptr_t)which;

	for (uint32_t round = 1; round <= 20000; round++) {
		while (os_atomic_load(&race_round, relaxed) != round) {
		}
		hakios_cpufreq_ask(1, 4 + n, 0, APP_LOAD_ASK_HELD);
		hakios_cpufreq_ask(1, 4 + n, race_asks[n], APP_LOAD_ASK_HELD);
		os_atomic_inc(&race_done, relaxed);
	}
	return NULL;
}

static void
by_app_no_ask_is_lost(void)
{
	pthread_t t[3];
	unsigned short_of = 0;

	by_app();
	for (uintptr_t n = 0; n < 3; n++) {
		pthread_create(&t[n], NULL, race_asker, (void *)n);
	}
	for (uint32_t round = 1; round <= 20000; round++) {
		uint32_t most = 0;

		for (uint32_t n = 0; n < 3; n++) {
			race_asks[n] = (round * 2654435761u >> (n * 7)) % APP_LOAD_FULL + 1;
			most = race_asks[n] > most ? race_asks[n] : most;
		}
		os_atomic_store(&race_done, 0, relaxed);
		os_atomic_store(&race_round, round, relaxed);
		while (os_atomic_load(&race_done, relaxed) != 3) {
			gov_app_look(&gov[1], false);
		}
		short_of += epss.wanted[1] < gov_app_row(&gov[1], most);
		short_of += epss.wanted[1] != gov[1].row;
	}
	for (unsigned n = 0; n < 3; n++) {
		pthread_join(t[n], NULL);
	}
	CHECK(short_of == 0, "%u times", short_of);
}

/* the time at each row is counted when it changes, not at the look after */
static void
rows_are_timed(void)
{
	by_app();
	look(0);
	look(0);
	memset(gov[1].at, 0, sizeof(gov[1].at));
	gov[1].row_since = test_clock;
	test_clock += NSEC_PER_MSEC;
	hakios_cpufreq_ask(1, 5, APP_LOAD_FULL, APP_LOAD_ASK_HELD);
	test_clock += 3 * NSEC_PER_MSEC;
	cpupower_account(4 * NSEC_PER_MSEC, false);
	CHECK(gov[1].at[0][0] == NSEC_PER_MSEC && gov[1].at[0][8] == 3 * NSEC_PER_MSEC, "%llu %llu", (unsigned long long)gov[1].at[0][0],
	    (unsigned long long)gov[1].at[0][8]);
}

/* at the run's end the governed groups at their top rows, and no other written */
static void
governor_quiesced(void)
{
	governed();
	for (int i = 0; i < 8; i++) {
		look(0);
	}
	CHECK(epss.wanted[0] == 0 && epss.wanted[1] == 0 && epss.wanted[2] == 0, "low: %u %u %u", epss.wanted[0], epss.wanted[1],
	    epss.wanted[2]);
	hakios_cpufreq_quiesce();
	CHECK(epss.wanted[0] == 7 && epss.wanted[1] == 8 && epss.wanted[2] == 6 && !gov_on, "at the tops again: %u %u %u",
	    epss.wanted[0], epss.wanted[1], epss.wanted[2]);
	CHECK(epss.writes[3] == 0 && epss.elsewhere == 0, "the fourth group and nothing else: %u, %u", epss.writes[3], epss.elsewhere);
}

/* a group with a core the kernel has not got (the loader's) is not governed */
static void
governor_leaves_a_shared_group(void)
{
	phone("phone-cmd", 5);
	boot_args = "cpufreq=1 cpu_gov=0";
	hakios_cpufreq_init();
	boot_args = "";
	gov_start();
	CHECK(gov[0].base != 0 && gov[1].base == 0 && gov[2].base == 0, "only the small group, all of whose cores are ours");
	look(0);
	CHECK(loads.starts == 1 && loads.group_of[0] == 0 && loads.group_of[4] == -1, "what runs on a core of the other group is not known");
}

/* thermal=2 holds the rows back itself, and cpu_gov=0 asks for none: no governor */
static void
governor_not_with_thermal(void)
{
	phone("phone-cmd", 8);
	boot_args = "cpufreq=1 cpu_gov=0";
	hakios_cpufreq_init();
	boot_args = "thermal=2";
	gov_start();
	CHECK(!gov_on && gov[1].base == 0 && loads.starts == 0, "a group governed");
}

/*
 * The small cores parked (park_small, on by default): the eight-core phone with cores 0 to 3 small, each core
 * as busy as fake_busy_pct says, and the parking thread looking every 0.4 ms (fake_delay_divisor 20). Without
 * cpufreq=1: parking touches no clock.
 */
#define WAIT_FOR(cond, ms) do { for (int waited_ = 0; !(cond) && waited_ < (ms); waited_ += 5) usleep(5000); } while (0)

static uint32_t
recommended(void)
{
	return *(volatile uint32_t *)&fake_recommended_cores;
}

static void
big_cores_busy(unsigned pct)
{
	for (unsigned i = 4; i < 8; i++) {
		fake_busy_pct[i] = pct;
	}
}

static void
parking_phone(const char *arguments, unsigned small)
{
	phone("phone-cmd", 8);
	fake_small_cores = small;
	fake_idle_kept = true;
	big_cores_busy(10);
	boot_args = arguments;
	hakios_cpufreq_init();
}

/* parked from the start, given back when the least busy big core is busy, parked again once all are calm */
static void
small_cores_parked(void)
{
	parking_phone("", 0x0f);
	WAIT_FOR(recommended() == 0xf0, 1000);
	CHECK(recommended() == 0xf0, "the big ones only: %#x", recommended());
	big_cores_busy(95);
	WAIT_FOR(recommended() == 0xff, 1000);
	CHECK(recommended() == 0xff, "busy: every core: %#x", recommended());
	big_cores_busy(70);                     /* between calm (60) and busy (85): kept as it is */
	usleep(200000);
	CHECK(recommended() == 0xff, "not calm yet: %#x", recommended());
	big_cores_busy(30);
	WAIT_FOR(recommended() == 0xf0, 1000);
	CHECK(recommended() == 0xf0, "calm: parked again: %#x", recommended());
	CHECK(all_writes() == 0 && epss.elsewhere == 0, "no clock touched: %u", all_writes());
}

/* one big core idle is enough to keep them parked: it is the least busy that counts */
static void
small_cores_kept_parked(void)
{
	parking_phone("", 0x0f);
	WAIT_FOR(recommended() == 0xf0, 1000);
	big_cores_busy(95);
	fake_busy_pct[7] = 20;
	usleep(200000);
	CHECK(recommended() == 0xf0, "a big core has room: still parked: %#x", recommended());
}

/* park_small=0: never parked; and its sysctl */
static void
small_cores_not_parked(void)
{
	parking_phone("park_small=0", 0x0f);
	usleep(200000);
	CHECK(recommended() == ~0u, "the scheduler never told: %#x", recommended());
	park_wanted = 1;                        /* (its sysctl) */
	WAIT_FOR(recommended() == 0xf0, 1000);
	CHECK(recommended() == 0xf0, "asked for: parked: %#x", recommended());
	park_wanted = 0;
	WAIT_FOR(recommended() == 0xff, 1000);
	CHECK(recommended() == 0xff, "not any more: every core back: %#x", recommended());
}

/* the battery cannot give more (board/bcl.c): some fast cores not to be used, the small ones in their place, until it can */
static uint32_t battery_pauses;

uint32_t
hakios_bcl_paused_cores(void)
{
	return *(volatile uint32_t *)&battery_pauses;
}

static void
cores_paused_for_the_battery(void)
{
	parking_phone("", 0x0f);
	WAIT_FOR(recommended() == 0xf0, 1000);
	battery_pauses = 0x20;
	WAIT_FOR(recommended() == 0xdf, 1000);
	CHECK(recommended() == 0xdf, "level 0: core 5 not used, the small ones are: %#x", recommended());
	battery_pauses = 0xe0;
	WAIT_FOR(recommended() == 0x1f, 1000);
	CHECK(recommended() == 0x1f, "level 1 as well: %#x", recommended());
	big_cores_busy(95);
	usleep(100000);
	CHECK(recommended() == 0x1f, "however busy: %#x", recommended());
	battery_pauses = 0xf0;                  /* (every fast core: a board file's mistake) */
	WAIT_FOR(recommended() == 0xff, 1000);
	CHECK(recommended() == 0xff, "never all of them: %#x", recommended());
	battery_pauses = 0;
	big_cores_busy(10);
	WAIT_FOR(recommended() == 0xf0, 1000);
	CHECK(recommended() == 0xf0, "over: the small ones parked again: %#x", recommended());
	CHECK(all_writes() == 0 && epss.elsewhere == 0, "no clock touched: %u", all_writes());
}

/* ... with no core parked */
static void
cores_paused_without_parking(void)
{
	parking_phone("park_small=0", 0x0f);
	battery_pauses = 0xc0;
	WAIT_FOR(recommended() == 0x3f, 1000);
	CHECK(recommended() == 0x3f, "cores 6 and 7 not used: %#x", recommended());
	battery_pauses = 0;
	WAIT_FOR(recommended() == 0xff, 1000);
	CHECK(recommended() == 0xff, "and given back: %#x", recommended());
}

/* which cores each class of thread is for (qos_place), as it is by default and as its sysctl changes it */
static void
classes_placed(void)
{
	parking_phone("", 0x0f);
	WAIT_FOR(told_times == 1, 1000);
	CHECK(told[PERFCONTROL_CLASS_UI] == 1 && told[PERFCONTROL_CLASS_ABOVEUI] == 1 && told[PERFCONTROL_CLASS_USER_INITIATED] == 1 &&
	    told[PERFCONTROL_CLASS_NONUI] == 1, "the fast cores for the interface and the daemons");
	CHECK(told[PERFCONTROL_CLASS_UTILITY] == 0 && told[PERFCONTROL_CLASS_BACKGROUND] == 0, "the small ones for the rest");
	qos_place = 2;
	WAIT_FOR(told_times == 2, 1000);
	CHECK(told[PERFCONTROL_CLASS_UTILITY] == 1 && told[PERFCONTROL_CLASS_BACKGROUND] == 0, "2: background alone on the small ones");
	qos_place = 0;
	WAIT_FOR(told_times == 3, 1000);
	CHECK(told[PERFCONTROL_CLASS_UI] == 0 && told[PERFCONTROL_CLASS_NONUI] == 0, "0: the boot processor's, a small one, for all");
	usleep(100000);
	CHECK(told_times == 3, "told only when it changes: %u times", told_times);
}

/* cores all alike, and qos_place=0: the scheduler is told nothing */
static void
classes_not_placed(void)
{
	parking_phone("", 0);
	usleep(200000);
	CHECK(told_times == 0, "told %u times", told_times);
}

static void
classes_not_placed_if_asked(void)
{
	parking_phone("qos_place=0", 0x0f);
	usleep(200000);
	CHECK(told_times == 0, "told %u times", told_times);
}

/* a phone whose cores are all alike: nothing to park */
static void
nothing_to_park(void)
{
	parking_phone("", 0);
	usleep(200000);
	CHECK(recommended() == ~0u, "the scheduler never told: %#x", recommended());
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "every_group", every_group }, { "one_core", one_core }, { "some_cores", some_cores }, { "another_soc", another_soc },
		{ "not_in_charge", not_in_charge }, { "core_counts_said", core_counts_said }, { "odd_tables", odd_tables }, { "off_by_default", off_by_default }, { "not_listed", not_listed },
		{ "unknown_board", unknown_board }, { "governor_starts", governor_starts }, { "governor_tells_the_loads", governor_tells_the_loads }, { "governor_row_past_the_table", governor_row_past_the_table },
		{ "governor_goes_down_slowly", governor_goes_down_slowly }, { "governor_goes_up_at_once", governor_goes_up_at_once },
		{ "governor_work_handed_on", governor_work_handed_on },
		{ "governor_goes_by_the_frames", governor_goes_by_the_frames },
		{ "by_app_unless_asked_not_to", by_app_unless_asked_not_to },
		{ "by_app_not_without_the_figures", by_app_not_without_the_figures }, { "by_app_with_the_figures", by_app_with_the_figures },
		{ "by_app_without_the_figures_if_asked", by_app_without_the_figures_if_asked },
	 { "by_app_rows", by_app_rows }, { "by_app_up_and_down", by_app_up_and_down }, { "by_app_under_the_cap", by_app_under_the_cap },
		{ "by_app_touched", by_app_touched }, { "by_app_frames", by_app_frames },
		{ "by_app_frames_and_others", by_app_frames_and_others }, { "late_for_the_speed", late_for_the_speed }, { "by_app_frames_that_wait", by_app_frames_that_wait }, { "by_app_frames_of_apps", by_app_frames_of_apps },
		{ "by_app_heavy_frames", by_app_heavy_frames }, { "by_app_film", by_app_film }, { "by_app_memory", by_app_memory },
		{ "by_app_memory_holds", by_app_memory_holds }, { "by_app_on_and_off", by_app_on_and_off },
		{ "by_app_no_ask_is_lost", by_app_no_ask_is_lost }, { "rows_are_timed", rows_are_timed },
		{ "governor_quiesced", governor_quiesced }, { "governor_leaves_a_shared_group", governor_leaves_a_shared_group },
		{ "governor_not_with_thermal", governor_not_with_thermal }, { "small_cores_parked", small_cores_parked },
		{ "small_cores_kept_parked", small_cores_kept_parked }, { "small_cores_not_parked", small_cores_not_parked },
		{ "nothing_to_park", nothing_to_park }, { "classes_placed", classes_placed }, { "classes_not_placed", classes_not_placed },
		{ "classes_not_placed_if_asked", classes_not_placed_if_asked },
		{ "cores_paused_for_the_battery", cores_paused_for_the_battery },
		{ "cores_paused_without_parking", cores_paused_without_parking },
	};

	/* (the other rule is still there, for boards that do not say what their cores give, and with the display off) */
	by_app_said = gov_by_app;
	gov_by_app = 0;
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
			fprintf(stderr, "%-20s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
