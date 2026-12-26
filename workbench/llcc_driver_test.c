/*
 * The SM8450's system cache (drivers/board/llcc.c), run as a host program against a model of its broadcast block. What is
 * tested first is what must never happen: an access to the page of one of the modem's slices, a read of which resets the
 * phone, and a read of anything but a slice's status.
 *
 *   llcc_driver_test SCENARIO     one scenario a process: the driver keeps its state in statics
 */
#include "fakekernel.h"

#define BLOCK   0x19a00000u
#define SIZE    0x80000u

extern char log_text[];

static uint32_t words[SIZE / 4], active, wrong, writes;
static int stuck = -1;                  /* a slice that never answers */

static bool
modems(uint32_t slice)
{
	return slice == 7 || slice == 9 || slice == 21 || slice == 29;
}

uint32_t
hakios_test_rd(vm_offset_t address)
{
	const uint32_t at = (uint32_t)(address - BLOCK), slice = at >> 12;

	if (slice < 32 && (at & 0xfff) == 4 && !modems(slice)) {
		return active >> slice & 1 ? 0x12340001 : 2;
	}
	wrong++;
	fprintf(stderr, "MODEL: a read at %#x\n", at);
	return 0;
}

void
hakios_test_wr(vm_offset_t address, uint32_t value)
{
	const uint32_t at = (uint32_t)(address - BLOCK), slice = at >> 12;

	writes++;
	if (slice < 32) {
		if ((at & 0xfff) != 0 || modems(slice)) {
			wrong++;
			fprintf(stderr, "MODEL: a write of %#x at %#x\n", value, at);
		} else if ((words[at / 4] & 1) && !(value & 1) && (int)slice != stuck) {        /* (the trigger let go) */
			active = value >> 1 == 1 ? active | 1u << slice : active & ~(1u << slice);
		}
	} else if (at < 0x21000 || at >= 0x22000) {
		wrong++;
		fprintf(stderr, "MODEL: a write of %#x at %#x\n", value, at);
	}
	words[at / 4] = value;
}

vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size __unused) { return phys; }

#pragma GCC diagnostic ignored "-Wformat"
#define KERNEL 1
#define HAKIOS_MMIO_TEST 1
#include "board/board.h"

static struct hakios_board phone;
const struct hakios_board *hakios_board(void) { return &phone; }

#include "board/llcc.c"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

#define AT_START        (1u << 1 | 1u << 5 | 1u << 13 | 1u << 23 | 1u << 31)

/* on an SM8450 without a word: Linux's table, its slices of the start on, and off again for the loader */
static void
on_by_default(void)
{
	phone.soc = "sm8450";
	boot_args = "";
	hakios_llcc_start();
	CHECK(active == AT_START && llcc_active == AT_START, "slices %#x", active);
	CHECK(words[0x2100c / 4] == 0x30000010 && words[0x21008 / 4] == 0xffff0000, "the processors' row: %#x %#x", words[0x2100c / 4],
	    words[0x21008 / 4]);
	CHECK(words[0x21064 / 4] == 0x20000018, "the GPU's: %#x", words[0x21064 / 4]);
	CHECK(words[0x210f4 / 4] == 0x10000039 && words[0x210f0 / 4] == 0xf0, "the tightly coupled one: %#x %#x", words[0x210f4 / 4],
	    words[0x210f0 / 4]);
	CHECK(words[0x21f20 / 4] == 1u << 12 && words[0x21f04 / 4] == 0x78231ebe, "writes %#x, kept %#x", words[0x21f20 / 4],
	    words[0x21f04 / 4]);
	hakios_llcc_quiesce();
	CHECK(active == 0 && llcc_active == 0, "off for the loader: %#x", active);
}

/* off for the system's sleep and on after it; not on after it when it was off before */
static void
off_while_asleep(void)
{
	phone.soc = "sm8450";
	boot_args = "";
	hakios_llcc_start();
	hakios_llcc_sleep(true);
	CHECK(active == 0, "asleep: %#x", active);
	hakios_llcc_sleep(false);
	CHECK(active == AT_START, "awake: %#x", active);
	(void)llcc_switch(false);
	hakios_llcc_sleep(true);
	hakios_llcc_sleep(false);
	CHECK(active == 0, "it was off: %#x", active);
}

static void
off_when_told(void)
{
	phone.soc = "sm8450";
	boot_args = "llcc=0";
	hakios_llcc_start();
	hakios_llcc_quiesce();
	CHECK(writes == 0 && active == 0, "%u writes", writes);
}

static void
another_chip(void)
{
	phone.soc = "sm7325";
	boot_args = "";
	hakios_llcc_start();
	phone.soc = NULL;
	hakios_llcc_start();
	hakios_llcc_quiesce();
	CHECK(writes == 0, "%u writes", writes);
}

/* a slice that does not answer is said, is not counted on, and holds up none of the others */
static void
one_does_not_answer(void)
{
	phone.soc = "sm8450";
	boot_args = "";
	stuck = 13;
	hakios_llcc_start();
	CHECK(active == (AT_START & ~(1u << 13)) && llcc_active == active, "slices %#x", active);
	CHECK(logged("1 not answering"), "said: %s", log_text);
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "on_by_default", on_by_default }, { "off_while_asleep", off_while_asleep },
		{ "off_when_told", off_when_told }, { "another_chip", another_chip },
		{ "one_does_not_answer", one_does_not_answer },
	};

	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (argc < 2) {
			printf("%s\n", scenarios[i].name);
		} else if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenarios[i].run();
			CHECK(wrong == 0, "%u accesses that must not be", wrong);
			printf("%s: %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures != 0;
		}
	}
	return argc >= 2;
}
