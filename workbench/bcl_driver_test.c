/*
 * The battery's current limiter (drivers/board/bcl.c), run as a host program: the kernel's interfaces are
 * workbench/fakekernel, the registers a model of a version 7 arbiter (spmi_model.h) with the two monitors of
 * workbench/devices/phone-buses behind it, whose interrupts the model raises as the PMIC does: on a level's rising edge,
 * if it is on, once until it is cleared. The buttons' driver, which serves the arbiter's line, is the test's own few lines.
 *
 *   bcl_driver_test SCENARIO      one scenario a process: the driver keeps its state in statics
 */
#include <unistd.h>

#include "fakekernel.h"

extern char log_text[];

#include "spmi_model.h"

/* the board's monitors, at channels 3 and 9 of its bus */
static struct spmi_peripheral first, second, stranger;
#define FIRST           3
#define SECOND          9

/* a channel's interrupt registers (0x100 on), which spmi_model.h has not */
static uint32_t channel_on[SPMI_CHANNELS], channel_status[SPMI_CHANNELS];
static pthread_mutex_t irq_lock = PTHREAD_MUTEX_INITIALIZER;
static bool wrong_channel;

static bool
irq_register(vm_offset_t address, uint32_t *channel, uint32_t *reg)
{
	if (spmi.channels == 0 || address < spmi.channels || address >= spmi.channels + 0x1000ull * SPMI_CHANNELS) {
		return false;
	}
	*channel = (uint32_t)((address - spmi.channels) / 0x1000) - spmi_v7_first();
	*reg = (uint32_t)((address - spmi.channels) % 0x1000);
	return *reg >= 0x100;
}

uint32_t
hakios_test_rd(vm_offset_t address)
{
	uint32_t channel, reg, value = 0;

	if (!irq_register(address, &channel, &reg)) {
		return spmi_model_rd(address);
	}
	pthread_mutex_lock(&irq_lock);
	wrong_channel |= channel != FIRST && channel != SECOND;
	if (channel < SPMI_CHANNELS) {
		value = reg == 0x100 ? channel_on[channel] : reg == 0x104 ? channel_status[channel] : 0;
	}
	pthread_mutex_unlock(&irq_lock);
	return value;
}

void
hakios_test_wr(vm_offset_t address, uint32_t value)
{
	uint32_t channel, reg;

	if (!irq_register(address, &channel, &reg)) {
		spmi_model_wr(address, value);
		return;
	}
	pthread_mutex_lock(&irq_lock);
	wrong_channel |= channel != FIRST && channel != SECOND;
	if (channel < SPMI_CHANNELS && reg == 0x100) {
		channel_on[channel] = value;
	} else if (channel < SPMI_CHANNELS && reg == 0x108) {
		channel_status[channel] &= ~value;
	}
	pthread_mutex_unlock(&irq_lock);
}

vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size __unused) { return phys; }

#pragma GCC diagnostic ignored "-Wformat"
#define KERNEL 1
#define HAKIOS_MMIO_TEST 1
#include "board/board.c"
#include "board/bcl.c"

static pthread_mutex_t bus = PTHREAD_MUTEX_INITIALIZER;
static bool served = true;

void hakios_spmi_lock(void) { pthread_mutex_lock(&bus); }
void hakios_spmi_unlock(void) { pthread_mutex_unlock(&bus); }
bool hakios_spmi_interrupts(void) { return served; }

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)
#define WAIT_FOR(cond, ms) do { for (int waited = 0; !(cond) && waited < (ms); waited += 5) usleep(5000); } while (0)

/* ---- the monitors ---------------------------------------------------------------------------------- */

static uint8_t latched[2];      /* an interrupt sent and not cleared: no other of that level until it is */
static bool strange_write;

/* (the model's lock held) the registers the driver may write, and what a write to them does */
static void
monitor_written(struct spmi_peripheral *p, uint8_t reg, uint8_t value)
{
	uint8_t *sent = &latched[p == &second];

	switch (reg) {
	case 0x14: *sent &= (uint8_t)~value; break;
	case 0x15: p->reg[0x15] |= value; break;
	case 0x16: p->reg[0x15] &= (uint8_t)~value; break;
	case 0x11: case 0x12: case 0x13: case 0x46: p->reg[reg] = value; break;
	case 0x4b: case 0x4c:
		strange_write |= p != &first;
		p->reg[reg] = value;
		break;
	default:
		strange_write = true;
		fprintf(stderr, "MODEL: a write of %#x to register %#x of %#x\n", value, reg, p->id);
	}
}

/* the levels of that monitor as they are from now on; the interrupt of one that begins goes to the driver */
static void
levels(struct spmi_peripheral *p, uint8_t now)
{
	const uint32_t channel = p == &first ? FIRST : SECOND;
	uint8_t rose, *sent = &latched[p == &second];

	pthread_mutex_lock(&spmi.lock);
	rose = now & (uint8_t)~p->reg[0x08] & p->reg[0x15] & p->reg[0x11] & p->reg[0x12] & (uint8_t)~*sent;
	p->reg[0x08] = now;
	*sent |= rose;
	pthread_mutex_unlock(&spmi.lock);
	if (rose == 0 || !served) {
		return;
	}
	pthread_mutex_lock(&irq_lock);
	channel_status[channel] |= rose;
	rose = (uint8_t)channel_on[channel];
	pthread_mutex_unlock(&irq_lock);
	if (rose != 0) {
		CHECK(hakios_bcl_interrupt(channel), "channel %u is the driver's", channel);
	}
}

static void
phone(void)
{
	const struct hakios_board *b;

	board = "phone-buses";
	b = hakios_board();
	spmi.core = b->spmi.core;
	spmi.cnfg = b->spmi.cnfg;
	spmi.channels = b->spmi.channels;
	spmi.ee = b->spmi.ee;
	first.id = 0x647;
	second.id = 0x447;
	stranger.id = 0x3c0;
	first.written = second.written = monitor_written;
	spmi_channel(FIRST, &first, spmi.ee);
	spmi_channel(5, &stranger, spmi.ee);
	spmi_channel(SECOND, &second, spmi.ee);
	spmi_version_7(b->spmi.observer, 1, 24, 40);
	for (unsigned i = 0; i < 2; i++) {
		struct spmi_peripheral *p = i ? &second : &first;

		p->reg[0x46] = 0x80;
		p->reg[0x48] = 0x40;            /* 3188 mV */
		p->reg[0x49] = 0x20;            /* 3050 */
		p->reg[0x4a] = 0x14;            /* 2750 */
		p->reg[0x4b] = p->reg[0x4c] = 0x66;
		p->reg[0x11] = 0x80;            /* (a bit that is not a level's: left as it is) */
		p->reg[0x13] = 0x07;
		p->reg[0x76] = 0x52;            /* 4085 mV */
		p->reg[0x86] = 0xff;            /* -78 mA: charging */
	}
	fake_delay_divisor = 10;                /* (100 ms are 10) */
}

static bool
ready(void)
{
	return logged("slave 6 trips over") && logged("slave 4 trips under");
}

static void
start(const char *arguments)
{
	boot_args = arguments;
	hakios_bcl_init();
	WAIT_FOR(ready(), 3000);
	CHECK(ready(), "both monitors watched: %s", log_text);
	usleep(50 * 1000);
}

/* kern.hakios.bcl (longer than get_string() takes) */
static const char *
state(void)
{
	static char text[1024];
	struct sysctl_req req = { NULL, 0, text, sizeof(text), 0 };

	CHECK(bcl_sysctl(NULL, NULL, 0, &req) == 0, "an error");
	return text;
}

static bool
clean(void)
{
	return !strange_write && !wrong_channel && spmi.denied == 0 && spmi.elsewhere == 0 && stranger.writes == 0;
}

/* ---- scenarios ------------------------------------------------------------------------------------- */

/* the arithmetic: the registers' steps, and what is held for one level, for several */
static void
numbers(void)
{
	static const uint32_t cores[3] = { 0x20, 0xc0, 0 };
	static const uint8_t down[3] = { 2, 4, 7 };

	CHECK(bcl_mv(82) == 4085 && bcl_mv(0) == 0, "%u", bcl_mv(82));
	CHECK(bcl_compare_mv(0) == 2250 && bcl_compare_mv(20) == 2750 && bcl_compare_mv(54) == 3600 && bcl_compare_mv(255) == 3600, " ");
	CHECK(bcl_ma(0xff) == -78 && bcl_ma(0x7f) == 9922 && bcl_ma(0) == 0 && bcl_ma(0x80) == -10000, "%d", bcl_ma(0x80));
	CHECK(bcl_ma_code(9000) == 0x73 && bcl_ma_code(10000) == 0x7f && bcl_ma_code(60000) == 0x7f && bcl_ma_code(0) == 0, " ");
	CHECK(bcl_cores(0, cores) == 0 && bcl_cores(1, cores) == 0x20 && bcl_cores(2, cores) == 0xc0 && bcl_cores(7, cores) == 0xe0, " ");
	CHECK(bcl_gpu(0, down) == 0 && bcl_gpu(1, down) == 2 && bcl_gpu(3, down) == 4 && bcl_gpu(5, down) == 7, " ");
}

/* set up as the phone's own driver does it: the current's trips, the interrupts of the three levels; nothing held */
static void
set_up(void)
{
	phone();
	start("");
	CHECK(spmi_get(&first, 0x4b) == 0x73 && spmi_get(&first, 0x4c) == 0x7f, "the current's trips: %#x %#x", first.reg[0x4b], first.reg[0x4c]);
	CHECK(spmi_get(&second, 0x4b) == 0x66 && spmi_get(&second, 0x4c) == 0x66, "the other monitor sees no current");
	for (unsigned i = 0; i < 2; i++) {
		struct spmi_peripheral *p = i ? &second : &first;

		CHECK(spmi_get(p, 0x11) == 0x87 && spmi_get(p, 0x12) == 0x07 && spmi_get(p, 0x13) == 0x00 && spmi_get(p, 0x15) == 0x07,
		    "rising edges of the three levels: %#x %#x %#x %#x", p->reg[0x11], p->reg[0x12], p->reg[0x13], p->reg[0x15]);
		CHECK(spmi_get(p, 0x48) == 0x40 && spmi_get(p, 0x49) == 0x20 && spmi_get(p, 0x4a) == 0x14, "the firmware's voltages stay");
	}
	CHECK(channel_on[FIRST] == 1 && channel_on[SECOND] == 1, "their channels bring interrupts");
	CHECK(logged("trips under 3188, 3050 and 2750 mV a cell"), "%s", log_text);
	CHECK(hakios_bcl_paused_cores() == 0 && hakios_bcl_gpu_down() == 0, "nothing held");
	CHECK(!hakios_bcl_interrupt(5) && !hakios_bcl_interrupt(0), "another channel's interrupt is not the driver's");
	CHECK(clean(), "nothing written elsewhere");
}

/* a level trips: held at once, for as long as it lasts, and given back; and again the next time */
static void
trips_and_passes(void)
{
	phone();
	start("");
	for (unsigned round = 1; round <= 3; round++) {
		spmi_set(&first, 0x76, 0x3c);           /* 2989 mV */
		spmi_set(&first, 0x86, 0x70);           /* 8750 mA */
		levels(&first, 1);
		CHECK(hakios_bcl_paused_cores() == 0x20 && hakios_bcl_gpu_down() == 2, "held by the interrupt itself: %#x %u",
		    hakios_bcl_paused_cores(), hakios_bcl_gpu_down());
		usleep(100 * 1000);
		CHECK(hakios_bcl_paused_cores() == 0x20, "while it lasts");
		CHECK((spmi_get(&first, 0x15) & 7) == 6, "its interrupt off, the others' on: %#x", spmi_get(&first, 0x15));
		levels(&first, 0);
		WAIT_FOR(hakios_bcl_paused_cores() == 0, 1000);
		CHECK(hakios_bcl_paused_cores() == 0 && hakios_bcl_gpu_down() == 0, "given back");
		WAIT_FOR((spmi_get(&first, 0x15) & 7) == 7, 1000);
		CHECK((spmi_get(&first, 0x15) & 7) == 7, "its interrupt on again");
	}
	CHECK(strstr(state(), "tripped 3 0 0, at worst 2989 mV 8750 mA") != NULL, "%s", state());
	CHECK(clean(), "nothing written elsewhere");
}

/* deeper and deeper, on both PMICs: each level's own, the most of them for the GPU */
static void
levels_add_up(void)
{
	phone();
	start("");
	levels(&first, 1);
	levels(&second, 3);
	CHECK(hakios_bcl_paused_cores() == 0xe0 && hakios_bcl_gpu_down() == 4, "%#x %u", hakios_bcl_paused_cores(), hakios_bcl_gpu_down());
	levels(&first, 7);
	CHECK(hakios_bcl_paused_cores() == 0xe0 && hakios_bcl_gpu_down() == 7, "%#x %u", hakios_bcl_paused_cores(), hakios_bcl_gpu_down());
	levels(&first, 0);
	WAIT_FOR(hakios_bcl_gpu_down() == 4, 1000);
	CHECK(hakios_bcl_paused_cores() == 0xe0 && hakios_bcl_gpu_down() == 4, "the other PMIC's still: %#x %u",
	    hakios_bcl_paused_cores(), hakios_bcl_gpu_down());
	levels(&second, 0);
	WAIT_FOR(hakios_bcl_paused_cores() == 0, 1000);
	CHECK(hakios_bcl_paused_cores() == 0 && hakios_bcl_gpu_down() == 0, "none left");
	CHECK(clean(), "nothing written elsewhere");
}

/* under way when the driver starts: no edge says so, its first look does */
static void
tripped_at_the_start(void)
{
	phone();
	second.reg[0x08] = 2;
	start("");
	WAIT_FOR(hakios_bcl_paused_cores() == 0xc0, 1000);
	CHECK(hakios_bcl_paused_cores() == 0xc0 && hakios_bcl_gpu_down() == 4, "%#x", hakios_bcl_paused_cores());
	levels(&second, 0);
	WAIT_FOR(hakios_bcl_paused_cores() == 0, 1000);
	CHECK(hakios_bcl_paused_cores() == 0, "given back");
}

/* back between the look that found it over and its interrupt switched on again: no edge either */
static bool back_once;

static void
back_again(struct spmi_peripheral *p, uint8_t reg, uint8_t value)
{
	if (reg == 0x15 && back_once) {
		back_once = false;
		p->reg[0x08] = 1;
	}
	monitor_written(p, reg, value);
}

static void
back_before_its_interrupt(void)
{
	phone();
	start("");
	levels(&first, 1);
	pthread_mutex_lock(&spmi.lock);
	first.written = back_again;
	back_once = true;
	first.reg[0x08] = 0;
	pthread_mutex_unlock(&spmi.lock);
	WAIT_FOR(!back_once, 1000);
	usleep(100 * 1000);
	CHECK(hakios_bcl_paused_cores() == 0x20, "still held: %#x", hakios_bcl_paused_cores());
	levels(&first, 0);
	WAIT_FOR(hakios_bcl_paused_cores() == 0, 1000);
	CHECK(hakios_bcl_paused_cores() == 0, "given back");
}

/* the arbiter's line not served: found by looking */
static void
without_interrupts(void)
{
	served = false;
	phone();
	start("");
	levels(&first, 3);
	WAIT_FOR(hakios_bcl_paused_cores() == 0xe0, 1000);
	CHECK(hakios_bcl_paused_cores() == 0xe0, "%#x", hakios_bcl_paused_cores());
	levels(&first, 0);
	WAIT_FOR(hakios_bcl_paused_cores() == 0, 1000);
	CHECK(hakios_bcl_paused_cores() == 0, "given back");
	CHECK(strstr(state(), "not served: polled") != NULL, "%s", state());
}

/* a monitor that stops answering while it holds something: let go, not held for ever */
static void
stops_answering(void)
{
	phone();
	start("");
	levels(&first, 1);
	pthread_mutex_lock(&spmi.lock);
	first.silent = true;
	pthread_mutex_unlock(&spmi.lock);
	WAIT_FOR(hakios_bcl_paused_cores() == 0, 3000);
	CHECK(hakios_bcl_paused_cores() == 0 && logged("what it held is let go"), "%s", log_text);
	levels(&second, 1);
	CHECK(hakios_bcl_paused_cores() == 0x20, "the other still watches");
}

/* a few transfers dropped by the arbiter: asked for again */
static void
dropped_transfers(void)
{
	phone();
	spmi.drop_reads = 2;
	spmi.drop_writes = 2;
	start("");
	CHECK(spmi_get(&first, 0x4b) == 0x73 && (spmi_get(&first, 0x15) & 7) == 7, "set up all the same");
}

/* another system's peripheral is not written to; with the other monitor the phone is still watched */
static void
not_ours(void)
{
	phone();
	spmi.owner[24 + SECOND] = 3;
	boot_args = "";
	hakios_bcl_init();
	WAIT_FOR(logged("slave 6 trips over"), 3000);
	WAIT_FOR(logged("another system's to write"), 1000);
	CHECK(logged("slave 4, peripheral 0x47: its channel is another system's to write: not watched"), "%s", log_text);
	CHECK(second.writes == 0 && spmi.denied == 0 && channel_on[SECOND] == 0, "not touched");
	usleep(50 * 1000);
	levels(&first, 1);
	CHECK(hakios_bcl_paused_cores() == 0x20, "the first watches");
}

static void
switches(void)
{
	phone();
	start("");
	CHECK(try_as_root("bcl_test", 8) == EINVAL && try_as_root("bcl_test", -1) == EINVAL, "no such levels");
	set_as_root("bcl_test", 5);
	CHECK(hakios_bcl_paused_cores() == 0x20 && hakios_bcl_gpu_down() == 7, "as if they had tripped");
	usleep(100 * 1000);
	CHECK(hakios_bcl_gpu_down() == 7, "until told otherwise");
	set_as_root("bcl_test", 0);
	CHECK(hakios_bcl_paused_cores() == 0 && hakios_bcl_gpu_down() == 0, "and no more");
	CHECK(try_as_root("bcl_trip_ma", 9500) == EINVAL, "never over the board's");
	set_as_root("bcl_trip_ma", 200);
	CHECK(spmi_get(&first, 0x4b) == 2 && spmi_get(&first, 0x4c) == 0x7f, "level 0's trip alone: %#x", spmi_get(&first, 0x4b));
	set_as_root("bcl_trip_ma", 0);
	CHECK(spmi_get(&first, 0x4b) == 0x73, "the board's again");
	CHECK(clean(), "nothing written elsewhere");
}

/* kern.hakios.bcl_on: off is as it was found, and nothing is held; on is as at the start, a level under way seen */
static void
off_and_on(void)
{
	uint8_t before[2][256];

	phone();
	memcpy(before[0], first.reg, 256);
	memcpy(before[1], second.reg, 256);
	start("");
	levels(&first, 1);
	set_as_root("bcl_on", 0);
	CHECK(hakios_bcl_paused_cores() == 0 && hakios_bcl_gpu_down() == 0, "let go");
	CHECK(memcmp(&before[0][0x11], &first.reg[0x11], 5) == 0 && memcmp(&before[0][0x46], &first.reg[0x46], 7) == 0, "the first's");
	CHECK(memcmp(&before[1][0x11], &second.reg[0x11], 5) == 0 && channel_on[FIRST] == 0 && channel_on[SECOND] == 0, "the second's");
	usleep(200 * 1000);
	CHECK(hakios_bcl_paused_cores() == 0, "and not watched");
	CHECK(try_as_root("bcl_trip_ma", 200) == EINVAL && try_as_root("bcl_on", 2) == EINVAL, "refused");
	set_as_root("bcl_on", 1);
	WAIT_FOR(hakios_bcl_paused_cores() == 0x20, 1000);
	CHECK(hakios_bcl_paused_cores() == 0x20, "under way still: held again");
	levels(&first, 0);
	WAIT_FOR(hakios_bcl_paused_cores() == 0, 1000);
	WAIT_FOR((spmi_get(&first, 0x15) & 7) == 7, 1000);
	CHECK(spmi_get(&first, 0x4b) == 0x73 && (spmi_get(&first, 0x15) & 7) == 7 && channel_on[FIRST] == 1, "as at the start");
	levels(&second, 2);
	CHECK(hakios_bcl_paused_cores() == 0xc0, "by its interrupt: %#x", hakios_bcl_paused_cores());
	CHECK(clean(), "nothing written elsewhere");
}

/* the run's end: every register as it was found, nothing more from the driver */
static void
put_back(void)
{
	uint8_t before[2][256];
	unsigned writes;

	phone();
	memcpy(before[0], first.reg, 256);
	memcpy(before[1], second.reg, 256);
	start("");
	levels(&first, 1);
	hakios_bcl_quiesce();
	levels(&first, 0);
	CHECK(memcmp(&before[0][0x11], &first.reg[0x11], 5) == 0 && memcmp(&before[0][0x46], &first.reg[0x46], 7) == 0, "the first's");
	CHECK(memcmp(&before[1][0x11], &second.reg[0x11], 5) == 0 && memcmp(&before[1][0x46], &second.reg[0x46], 7) == 0, "the second's");
	CHECK(channel_on[FIRST] == 0 && channel_on[SECOND] == 0, "no interrupts");
	writes = first.writes + second.writes;
	usleep(200 * 1000);
	hakios_bcl_quiesce();
	CHECK(first.writes + second.writes == writes, "nothing written after it");
	CHECK(!hakios_bcl_interrupt(FIRST), "no interrupt taken after it");
	CHECK(clean(), "nothing written elsewhere");
}

static void
off_when_told(void)
{
	phone();
	boot_args = "bcl=0";
	hakios_bcl_init();
	usleep(100 * 1000);
	hakios_bcl_quiesce();
	CHECK(spmi.transfers == 0 && log_text[0] == 0, "bcl=0: not a read, not a word: %s", log_text);
	CHECK(try_as_root("bcl_test", 1) == EINVAL && hakios_bcl_paused_cores() == 0, "and no test");
}

/* a board that does not list it */
static void
not_listed(void)
{
	phone();
	board = "phone-keys";
	looked = false;                         /* (board.c: looked up again) */
	found = NULL;
	boot_args = "";
	hakios_bcl_init();
	usleep(100 * 1000);
	CHECK(spmi.transfers == 0 && !logged("bcl:"), "nothing: %s", log_text);
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "numbers", numbers }, { "set_up", set_up }, { "trips_and_passes", trips_and_passes }, { "levels_add_up", levels_add_up },
		{ "tripped_at_the_start", tripped_at_the_start }, { "back_before_its_interrupt", back_before_its_interrupt },
		{ "without_interrupts", without_interrupts }, { "stops_answering", stops_answering },
		{ "dropped_transfers", dropped_transfers }, { "not_ours", not_ours }, { "switches", switches }, { "off_and_on", off_and_on }, { "put_back", put_back },
		{ "off_when_told", off_when_told }, { "not_listed", not_listed },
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
