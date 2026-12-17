/*
 * The loader's choice of the kernel's memory (arch/arm64/boot/src/window.c), compiled as it is into a host
 * program and given memory maps a firmware might report. The kernel gets one block of RAM, the
 * largest free one, clear of the payload that sits in memory the firmware calls free; the loader
 * claims it from the firmware, which stays resident. A phone with another memory map is the first
 * thing a port meets: this is where its map can be tried.
 *
 *   loader_window_test SCENARIO      one scenario a process: the window is chosen once
 */
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "efi.h"

#define memset loader_memset
#define memcpy loader_memcpy
#define memcmp loader_memcmp
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-variable"

static char said[8192];
static void
print(const char *format, ...)
{
	snprintf(said + strlen(said), sizeof(said) - strlen(said), "%s", format);
}

#include "src/conventions.h"
#include "src/xnu.h"
#include "src/base.c"
#include "src/payload.c"
#include "src/window.c"

#undef memset
#undef memcpy
#undef memcmp

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

#define MB              (1ULL << 20)
#define GB              (1ULL << 30)

/* ---- a firmware -------------------------------------------------------------------------------- */

static struct { uint32_t type; uint64_t from, to; } ranges[16];
static unsigned range_count, descriptor_size = sizeof(efi_memory_descriptor);
static unsigned maps_asked;
static efi_status map_status, claim_status, low_status;
static struct { int how, kind; uint64_t pages, at; } claims[8];
static unsigned claim_count, refuse_claim, freed_count;
static uint64_t freed[4];

static void
range(uint32_t type, uint64_t from, uint64_t to)
{
	ranges[range_count].type = type;
	ranges[range_count].from = from;
	ranges[range_count++].to = to;
}

static efi_status EFIAPI
get_memory_map(uint64_t *size, void *map, uint64_t *key, uint64_t *desc_size, uint32_t *desc_ver)
{
	maps_asked++;
	if (EFI_ERROR(map_status)) {
		return map_status;
	}
	if (*size < range_count * descriptor_size) {
		return EFI_BUFFER_TOO_SMALL;
	}
	memset(map, 0xff, range_count * descriptor_size);      /* (what a larger descriptor has after the fields known) */
	for (unsigned i = 0; i < range_count; i++) {
		efi_memory_descriptor d = { .type = ranges[i].type, .phys_start = ranges[i].from, .pages = (ranges[i].to - ranges[i].from) >> 12 };

		memcpy((uint8_t *)map + i * descriptor_size, &d, sizeof(d));
	}
	*size = range_count * descriptor_size;
	*desc_size = descriptor_size;
	*desc_ver = 1;
	*key = 7;
	return 0;
}

static efi_status EFIAPI
allocate_pages(int how, int kind, uint64_t pages, uint64_t *at)
{
	if (claim_count < 8) {
		claims[claim_count].how = how;
		claims[claim_count].kind = kind;
		claims[claim_count].pages = pages;
		claims[claim_count].at = *at;
	}
	claim_count++;
	if (how == AllocateMaxAddress) {
		if (!EFI_ERROR(low_status)) {
			*at = 0x90000000ULL;            /* somewhere under the limit it gave */
		}
		return low_status;
	}
	if (refuse_claim != 0 && claim_count == refuse_claim) {
		return EFI_ERROR_BIT | 14;
	}
	return claim_status;            /* (also for a claim of nothing: firmwares differ) */
}

static efi_status EFIAPI
free_pages(uint64_t at, uint64_t pages)
{
	(void)pages;
	freed[freed_count++ & 3] = at;
	return 0;
}

static efi_boot_services services = { .get_memory_map = get_memory_map, .allocate_pages = allocate_pages, .free_pages = free_pages };
static struct payload_info payload;

static int
choose(void)
{
	BS = &services;
	return choose_window(&payload);
}

/* what holds for every window that is chosen: whole blocks of 32 MB in one free range, clear of the payload, claimed as it is */
static void
sound(void)
{
	bool inside = false;

	CHECK(win_size != 0 && (win_base & (BASE_ALIGN - 1)) == 0 && (win_size & (BASE_ALIGN - 1)) == 0, "the window %#llx + %#llx is whole blocks of 32 MB",
	    (unsigned long long)win_base, (unsigned long long)win_size);
	CHECK(win_size <= MAX_MEM_SIZE, "no more than the kernel's first page tables cover: %#llx", (unsigned long long)win_size);
	CHECK(win_base + win_size <= PAYLOAD_BASE || win_base >= PAYLOAD_BASE + PAYLOAD_MAX_SIZE, "the window is clear of the payload");
	for (unsigned i = 0; i < range_count; i++) {
		inside |= ranges[i].type == EfiConventionalMemory && win_base >= ranges[i].from && win_base + win_size <= ranges[i].to;
	}
	CHECK(inside || payload.forced_base != 0, "the window lies in one range the firmware calls free");
	CHECK(claims[0].how == AllocateAddress && claims[0].kind == EfiLoaderData && claims[0].at == win_base && claims[0].pages == win_size >> 12,
	    "the firmware was asked for exactly the window: %#llx, %llu pages", (unsigned long long)claims[0].at, (unsigned long long)claims[0].pages);
}

/* ---- scenarios ---------------------------------------------------------------------------------- */

/* a phone of 8 GB: the payload lies in the largest free range, nearer its start -- the window is what follows it */
static void
phone_8gb(void)
{
	range(EfiConventionalMemory, 0x80000000ULL, 0x9fe00000ULL);
	range(0, 0x9fe00000ULL, 0xc0000000ULL);                 /* the firmware's own, the other processors' */
	range(EfiConventionalMemory, 0xc0000000ULL, 0x27fe00000ULL);
	range(4, 0x27fe00000ULL, 0x280000000ULL);               /* boot services' data at the top */
	CHECK(choose() == 1, "a window is found");
	CHECK(win_base == 0xf4000000ULL && win_size == 0x27e000000ULL - 0xf4000000ULL, "from the payload's end to the last whole 32 MB: %#llx + %#llx",
	    (unsigned long long)win_base, (unsigned long long)win_size);
	sound();
	CHECK(claim_count == 2 && claims[1].how == AllocateMaxAddress && claims[1].at == 0xffffffffULL && claims[1].pages == LOW_DMA_SIZE >> 12,
	    "memory under 4 GB is asked for as well, once");
	CHECK(low_dma == 0x90000000ULL, "and kept: %#llx", (unsigned long long)low_dma);
	/* asked again (the next run of a kernel): the same window, the firmware is not asked */
	CHECK(choose() == 1 && maps_asked == 1 && claim_count == 2, "the window is chosen once");
}

/* the payload nearer the range's end: the window is what precedes it */
static void
payload_near_the_end(void)
{
	range(EfiConventionalMemory, 0x80000000ULL, 0xf8000000ULL);
	CHECK(choose() == 1 && win_base == 0x80000000ULL && win_size == 0x70000000ULL, "up to the payload: %#llx + %#llx", (unsigned long long)win_base,
	    (unsigned long long)win_size);
	sound();
}

/* a free range that ends where the payload begins is not in it: taken whole */
static void
up_to_the_payload(void)
{
	range(EfiConventionalMemory, 0xc0000000ULL, PAYLOAD_BASE);
	CHECK(choose() == 1 && win_base == 0xc0000000ULL && win_size == PAYLOAD_BASE - 0xc0000000ULL, "%#llx + %#llx",
	    (unsigned long long)win_base, (unsigned long long)win_size);
	sound();
}

/* the payload in the middle of a range, as much before it as after: the window is what follows it */
static void
payload_in_the_middle(void)
{
	range(EfiConventionalMemory, PAYLOAD_BASE - 0x10000000ULL, PAYLOAD_BASE + PAYLOAD_MAX_SIZE + 0x10000000ULL);
	CHECK(choose() == 1 && win_base == PAYLOAD_BASE + PAYLOAD_MAX_SIZE && win_size == 0x10000000ULL, "after it: %#llx + %#llx",
	    (unsigned long long)win_base, (unsigned long long)win_size);
	sound();
}

/* a free block that ends inside the payload's place: what is below it kept, not the whole block dropped */
static void
ends_in_the_payload(void)
{
	range(EfiConventionalMemory, PAYLOAD_BASE - 0x8000000ULL, PAYLOAD_BASE + 0x1000000ULL);
	CHECK(choose() == 1 && win_base == PAYLOAD_BASE - 0x8000000ULL && win_size == 0x8000000ULL, "below it: %#llx + %#llx",
	    (unsigned long long)win_base, (unsigned long long)win_size);
}

/* how many times `text' is in what was said */
static unsigned
said_times(const char *text)
{
	unsigned n = 0;

	for (const char *at = said; (at = strstr(at, text)) != NULL; at++) {
		n++;
	}
	return n;
}

/* the memory map said: each range of 1 MB or more (not one less), and a total for each type there is of the sixteen */
static void
memory_map_said(void)
{
	range(EfiConventionalMemory, 0x80000000ULL, 0x80100000ULL);    /* 256 pages: said */
	range(0, 0x80100000ULL, 0x801ff000ULL);                         /* 255: not */
	range(16, 0x80200000ULL, 0x80400000ULL);                        /* a type past the sixteen: said, in no total */
	BS = &services;
	print_memory_map();
	CHECK(said_times("  %x - %x  type") == 2, "two ranges said: %u", said_times("  %x - %x  type"));
	CHECK(said_times("  total of type") == 2, "two totals, of types 0 and 7: %u", said_times("  total of type"));
}

/* a free range the payload is not in is taken whole; ends that are not on 32 MB are cut to it */
static void
ends_are_cut(void)
{
	range(EfiConventionalMemory, 0x100001000ULL, 0x17ffff000ULL);
	range(EfiConventionalMemory, 0x40000000ULL, 0x48000000ULL);
	CHECK(choose() == 1 && win_base == 0x102000000ULL && win_size == 0x17e000000ULL - 0x102000000ULL, "%#llx + %#llx", (unsigned long long)win_base,
	    (unsigned long long)win_size);
	sound();
}

/* more RAM than the kernel's first page tables cover: the window is that much, from the range's start */
static void
more_than_the_kernel_takes(void)
{
	range(EfiConventionalMemory, 0x100000000ULL, 0x400000000ULL);  /* 12 GB */
	CHECK(choose() == 1 && win_base == 0x100000000ULL && win_size == MAX_MEM_SIZE, "%#llx + %#llx", (unsigned long long)win_base,
	    (unsigned long long)win_size);
	sound();
}

/* the largest of several, whatever their order; memory that is not free does not count however large */
static void
largest_free_range(void)
{
	range(EfiConventionalMemory, 0x40000000ULL, 0x60000000ULL);
	range(3, 0x100000000ULL, 0x300000000ULL);               /* boot services' code: not free */
	range(EfiConventionalMemory, 0x300000000ULL, 0x340000000ULL);
	range(EfiConventionalMemory, 0x60000000ULL, 0x70000000ULL);
	CHECK(choose() == 1 && win_base == 0x300000000ULL && win_size == 1 * GB, "%#llx + %#llx", (unsigned long long)win_base,
	    (unsigned long long)win_size);
	sound();
}

/* a firmware whose descriptors are longer than the fields known here (they are: the map says how long) */
static void
longer_descriptors(void)
{
	descriptor_size = sizeof(efi_memory_descriptor) + 8;
	range(EfiConventionalMemory, 0x40000000ULL, 0x60000000ULL);
	range(EfiConventionalMemory, 0x100000000ULL, 0x180000000ULL);
	range(EfiConventionalMemory, 0x60000000ULL, 0x70000000ULL);
	CHECK(choose() == 1 && win_base == 0x100000000ULL && win_size == 2 * GB, "%#llx + %#llx", (unsigned long long)win_base,
	    (unsigned long long)win_size);
	sound();
}

/* no free range of 32 MB anywhere: no window, and the kernel is not run */
static void
nothing_free(void)
{
	range(4, 0x80000000ULL, 0x280000000ULL);
	range(EfiConventionalMemory, 0x40001000ULL, 0x41fff000ULL);     /* (31.99 MB) */
	CHECK(choose() == 0 && win_size == 0, "no window: %#llx + %#llx", (unsigned long long)win_base, (unsigned long long)win_size);
	CHECK(claim_count == 0, "the firmware is not asked for a window of nothing");
	CHECK(strstr(said, "no free range of 32 MB") != NULL, "and why is said: %s", said);
}

/* the firmware refuses the claim (the range is not free after all), or has no map: no window */
static void
firmware_says_no(void)
{
	range(EfiConventionalMemory, 0x100000000ULL, 0x180000000ULL);
	claim_status = EFI_ERROR_BIT | 14;
	CHECK(choose() == 0 && win_size == 0, "a claim that is refused is no window");
	CHECK(claim_count == 1, "and no other memory is asked for after it");
	claim_status = 0;
	map_status = EFI_ERROR_BIT | 2;
	CHECK(choose() == 0 && win_size == 0 && strstr(said, "GetMemoryMap failed") != NULL, "nor is there one without a map: %s", said);
	map_status = 0;
	CHECK(choose() == 1 && win_base == 0x100000000ULL, "once both work, there is");
}

/* no memory under 4 GB to be had: the window stands, the kernel is told there is none */
static void
no_low_memory(void)
{
	range(EfiConventionalMemory, 0x100000000ULL, 0x180000000ULL);
	low_status = EFI_ERROR_BIT | 9;
	CHECK(choose() == 1 && win_size == 2 * GB && low_dma == 0, "the window without it: low memory at %#llx", (unsigned long long)low_dma);
	sound();
}

/* ---- free RAM below the window, where the board names it ------------------------------------------- */

#define LOW_BASE        0x800000000ULL
#define LOW_GAP         0x830000000ULL
#define LOW_GAP_SIZE    0x10000000ULL

/* the OnePlus 10 Pro's free RAM above 4 GB: 768 MB, a hole of 256 MB, 32 MB in two ranges, then the large block */
static void
split_ram(void)
{
	range(EfiConventionalMemory, LOW_BASE, LOW_GAP);
	range(0, LOW_GAP, LOW_GAP + LOW_GAP_SIZE);
	range(EfiConventionalMemory, 0x840000000ULL, 0x841000000ULL);
	range(EfiConventionalMemory, 0x841000000ULL, 0x842000000ULL);
	range(0, 0x97e000000ULL, 0x980000000ULL);
	range(EfiConventionalMemory, 0x842000000ULL, 0x97e000000ULL);
}

/* all of it free: claimed range by range, once, after the window, which is where it always was */
static void
low_ram(void)
{
	split_ram();
	CHECK(choose() == 1 && win_base == 0x842000000ULL && win_size == 0x13c000000ULL, "%#llx + %#llx", (unsigned long long)win_base,
	    (unsigned long long)win_size);
	sound();
	CHECK(claim_low_ram(LOW_BASE, LOW_GAP, LOW_GAP_SIZE) == 1, "taken: %s", said);
	CHECK(low_ram_base == LOW_BASE && low_ram_gap == LOW_GAP && low_ram_gap_size == LOW_GAP_SIZE, "and kept");
	CHECK(claim_count == 5 && claims[2].at == LOW_BASE && claims[2].pages == 0x30000 && claims[3].at == 0x840000000ULL &&
	    claims[3].pages == 0x1000 && claims[4].at == 0x841000000ULL && claims[4].pages == 0x1000, "three claims: %u", claim_count);
	for (unsigned i = 2; i < 5; i++) {
		CHECK(claims[i].how == AllocateAddress && claims[i].kind == EfiLoaderData, "claim %u is for that address", i);
	}
	CHECK(claim_low_ram(LOW_BASE, LOW_GAP, LOW_GAP_SIZE) == 1 && claim_count == 5, "the next run has it without another claim");
}

/*
 * The hole as the RAM bank has it (IOS27-RAM-PLAN.md task 2): the firmware no longer reserves 0x830000000-0x83af00000,
 * and only the 81 MB past the bank's end is not RAM. A hole in 16 KB pages, not 32 MB blocks: claimed all the same.
 */
static void
low_ram_with_a_page_hole(void)
{
	range(EfiConventionalMemory, LOW_BASE, 0x83af00000ULL);
	range(EfiConventionalMemory, 0x840000000ULL, 0x841000000ULL);
	range(EfiConventionalMemory, 0x841000000ULL, 0x842000000ULL);
	range(0, 0x97e000000ULL, 0x980000000ULL);
	range(EfiConventionalMemory, 0x842000000ULL, 0x97e000000ULL);
	CHECK(choose() == 1 && win_base == 0x842000000ULL, "%#llx", (unsigned long long)win_base);
	sound();
	CHECK(claim_low_ram(LOW_BASE, 0x83af00000ULL, 0x5100000ULL) == 1, "taken: %s", said);
	CHECK((win_base - LOW_BASE - low_ram_gap_size) >> 20 == 975, "975 MB of it for the kernel");
	CHECK(low_ram_gap == 0x83af00000ULL && low_ram_gap_size == 0x5100000ULL, "and kept");
	CHECK(claim_count == 5 && claims[2].at == LOW_BASE && claims[2].pages == 0x3af00 && claims[3].at == 0x840000000ULL,
	    "three claims: %u", claim_count);
}

/* no hole named: one range up to the window */
static void
low_ram_without_a_gap(void)
{
	range(EfiConventionalMemory, 0x100000000ULL, 0x110000000ULL);
	range(EfiConventionalMemory, 0x110000000ULL, 0x180000000ULL);
	CHECK(choose() == 1 && win_base == 0x110000000ULL, "%#llx", (unsigned long long)win_base);
	CHECK(claim_low_ram(0x100000000ULL, 0, 0) == 1 && low_ram_gap_size == 0, "taken: %s", said);
	CHECK(claim_count == 3 && claims[2].at == 0x100000000ULL && claims[2].pages == 0x10000, "in one claim");
}

/* a board that names none; one whose numbers do not go with this firmware's window: nothing claimed, the window stands */
static void
low_ram_that_does_not_fit(void)
{
	static const uint64_t odd[][3] = {
		{ 0, 0, 0 }, { LOW_BASE + 0x1000, LOW_GAP, LOW_GAP_SIZE }, { LOW_GAP, LOW_BASE, LOW_GAP_SIZE },
		{ LOW_BASE, LOW_GAP, 0x20000000ULL }, { LOW_BASE, 0x850000000ULL, LOW_GAP_SIZE }, { 0x700000000ULL, LOW_GAP, LOW_GAP_SIZE },
		{ LOW_BASE, LOW_GAP, ~0ULL & ~(BASE_ALIGN - 1) }, { 0x842000000ULL, 0, 0 }, { LOW_BASE + 0x4000, LOW_GAP, LOW_GAP_SIZE },
		{ LOW_BASE, LOW_GAP + 0x1000, LOW_GAP_SIZE }, { LOW_BASE, LOW_GAP, LOW_GAP_SIZE - 0x1000 },
	};

	split_ram();
	CHECK(claim_low_ram(LOW_BASE, LOW_GAP, LOW_GAP_SIZE) == 0 && claim_count == 0, "not before there is a window");
	CHECK(choose() == 1, "a window");
	for (unsigned i = 0; i < sizeof(odd) / sizeof(odd[0]); i++) {
		CHECK(claim_low_ram(odd[i][0], odd[i][1], odd[i][2]) == 0 && claim_count == 2 && low_ram_base == 0, "row %u", i);
	}
	CHECK(win_base == 0x842000000ULL && win_size == 0x13c000000ULL, "the window is as it was");
}

/* the firmware has something of its own in it, or has no map: none of it is taken */
static void
low_ram_in_use(void)
{
	split_ram();
	ranges[3].type = 4;
	CHECK(choose() == 1 && claim_low_ram(LOW_BASE, LOW_GAP, LOW_GAP_SIZE) == 0, "not used");
	CHECK(claim_count == 2 && low_ram_base == 0 && strstr(said, "is not free") != NULL, "no claim, and it is said: %s", said);
	ranges[3].type = EfiConventionalMemory;
	map_status = EFI_ERROR_BIT | 2;
	CHECK(claim_low_ram(LOW_BASE, LOW_GAP, LOW_GAP_SIZE) == 0 && claim_count == 2, "nor without a map");
}

/* a claim refused halfway: what was claimed before it is given back */
static void
low_ram_claim_refused(void)
{
	split_ram();
	CHECK(choose() == 1, "a window");
	refuse_claim = 5;
	CHECK(claim_low_ram(LOW_BASE, LOW_GAP, LOW_GAP_SIZE) == 0 && low_ram_base == 0, "not used");
	CHECK(freed_count == 2 && freed[0] == 0x840000000ULL && freed[1] == LOW_BASE, "the two before it given back: %u", freed_count);
}

/* ---- free RAM below 4 GB, ranges of their own (loader { low-ram }) ------------------------------------- */

/* the phone's: 0xBAB00000 free since boot, 0xBB000000 on to 0xE0600000 freed by the firmware's table, in two descriptors */
static void
ram_below_4g_map(void)
{
	split_ram();
	range(EfiConventionalMemory, 0xBAB00000ULL, 0xBB000000ULL);
	range(EfiConventionalMemory, 0xBB000000ULL, 0xE0600000ULL);
	range(0, 0xE0600000ULL, 0xE5700000ULL);                 /* the trusted VMs' */
}

/* all of it free: one range, claimed piece by piece after the window and the low DMA memory, once */
static void
ram_below_4g(void)
{
	static const uint64_t board[][2] = { { 0xBAB00000ULL, 0x25B00000ULL } };

	ram_below_4g_map();
	CHECK(choose() == 1 && claim_low_ram(LOW_BASE, LOW_GAP, LOW_GAP_SIZE) == 1 && claim_count == 5, "the window and the RAM below it");
	CHECK(claim_low_4g(1, board) == 1 && low4g[0].base == 0xBAB00000ULL && low4g[0].size == 0x25B00000ULL, "taken: %s", said);
	CHECK(claim_count == 7 && claims[5].at == 0xBAB00000ULL && claims[5].pages == 0x500 && claims[6].at == 0xBB000000ULL &&
	    claims[6].pages == 0x25600, "in two claims, one a descriptor: %u", claim_count);
	CHECK(claims[5].how == AllocateAddress && claims[5].kind == EfiLoaderData && claims[6].how == AllocateAddress, "at those addresses");
	CHECK(said_times(": claimed") == 1, "one line says so: %s", said);
	CHECK(claim_low_4g(1, board) == 1 && claim_count == 7 && maps_asked == 3, "the next run has it without another claim");
	CHECK(in_low4g(0xBAB00000ULL, 0x25B00000ULL, 1) && in_low4g(0xE05FC000ULL, 0x4000, 1) && !in_low4g(0xE05FC000ULL, 0x4001, 1) &&
	    !in_low4g(0xBAAFC000ULL, 0x8000, 1) && !in_low4g(0xBAB00000ULL, 0x4000, 0), "what lies in it");
}

/* ranges that meet become one; each of the others is left out for its own reason, and said */
static void
ram_below_4g_some_left_out(void)
{
	static const uint64_t board[][2] = {
		{ 0x40000000ULL, 0x1000ULL },                   /* not in 16 KB pages */
		{ 0x50000000ULL, 0x4000000ULL },                /* not free */
		{ 0x90000000ULL, 0x4000000ULL },                /* the low DMA memory's */
		{ PAYLOAD_BASE - 0x4000000ULL, 0x8000000ULL },  /* over the payload */
		{ 0xBAB00000ULL, 0x500000ULL }, { 0xBB000000ULL, 0x25600000ULL },
		{ 0xE0600000ULL, 0x4000ULL },                   /* the firmware's own */
		{ 0xFFFFC000ULL, 0x8000ULL },                   /* past 4 GB */
	};

	ram_below_4g_map();
	range(0, 0x50000000ULL, 0x54000000ULL);
	range(EfiConventionalMemory, 0x90000000ULL, 0x98000000ULL);
	range(EfiConventionalMemory, 0xA8000000ULL, 0xB8000000ULL);
	CHECK(choose() == 1 && low_dma == 0x90000000ULL, "low DMA memory at %#llx", (unsigned long long)low_dma);
	CHECK(claim_low_4g(8, board) == 1 && low4g[0].base == 0xBAB00000ULL && low4g[0].size == 0x25B00000ULL, "the two that meet, one: %s", said);
	CHECK(claim_count == 4 && said_times(": claimed") == 2, "a claim each: %u", claim_count);
	CHECK(said_times("16 KB pages below the kernel's") == 2 && said_times("not free at") == 2 && said_times("over the low DMA") == 1 &&
	    said_times("over the payload") == 1, "and why the others are not: %s", said);
}

/* the firmware refuses a piece: the pieces before it are given back, that range is not the kernel's */
static void
ram_below_4g_claim_refused(void)
{
	static const uint64_t board[][2] = { { 0xBAB00000ULL, 0x25B00000ULL } };

	ram_below_4g_map();
	CHECK(choose() == 1, "a window");
	refuse_claim = 4;
	CHECK(claim_low_4g(1, board) == 0 && low4g_count == 0, "not used");
	CHECK(freed_count == 1 && freed[0] == 0xBAB00000ULL && strstr(said, "failed") != NULL, "the first given back: %u", freed_count);
}

/* a board that names none, or a firmware with no map: nothing */
static void
ram_below_4g_none(void)
{
	static const uint64_t board[][2] = { { 0xBAB00000ULL, 0x25B00000ULL } };

	ram_below_4g_map();
	CHECK(choose() == 1 && claim_low_4g(0, board) == 0 && claim_count == 2, "none named, none claimed");
	low4g_count = -1;
	map_status = EFI_ERROR_BIT | 2;
	CHECK(claim_low_4g(1, board) == 0 && claim_count == 2 && strstr(said, "GetMemoryMap failed") != NULL, "nor without a map");
}

/* "physbase" in the payload (a testing aid): the window is put there, whatever the map says */
static void
forced_base(void)
{
	range(EfiConventionalMemory, 0x100000000ULL, 0x180000000ULL);
	payload.forced_base = 0x200000000ULL;
	CHECK(choose() == 1 && win_base == 0x200000000ULL && win_size == MAX_MEM_SIZE, "%#llx + %#llx", (unsigned long long)win_base,
	    (unsigned long long)win_size);
	sound();
}

/*
 * "getvar result": the last command's line, formatted apart from the log -- a run leaves the log full, and a line taken
 * from it came back empty ("result: "), which bench took for a run that had ended -- and at most 63 letters of it
 */
static void
result_line(void)
{
	static char what[100];

	log_len = 5;
	set_result("running", 1, 2);
	CHECK(strcmp(last_result, "running 1 2") == 0 && log_len == 5, "\"%s\", log %u", last_result, log_len);
	log_len = sizeof(log_buf) - 1;          /* (full: what print() would put there is dropped) */
	set_result("hung", 1234, 0xabc);
	CHECK(strcmp(last_result, "hung 1234 abc") == 0, "with the log full: \"%s\"", last_result);
	CHECK(log_len == sizeof(log_buf) - 1, "and the log is as it was: %u", log_len);
	for (size_t length = 1; length < sizeof(what); length++) {
		size_t kept = length + 4 < 63 ? length + 4 : 63;        /* (" 0 0" after it) */

		memset(what, 'a', length);
		what[length] = 0;
		memset(last_result, '#', sizeof(last_result));
		set_result(what, 0, 0);
		CHECK(strlen(last_result) == kept && memcmp(last_result, what, kept < length ? kept : length) == 0,
		    "a word of %zu letters: %zu kept, %zu are", length, kept, strlen(last_result));
	}
}

/* "getvar screen", and every line format_into() makes: the loader's %s %d %x of 64-bit values, cut to fit and ended */
static void
format_lines(void)
{
	char text[16];

	format_into(text, sizeof(text), "%d %d %d", (uint64_t)1080, (uint64_t)2400, (uint64_t)4352);
	CHECK(strcmp(text, "1080 2400 4352") == 0, "\"%s\"", text);
	format_into(text, sizeof(text), "%x|%s|%%|%d", (uint64_t)0xdeadbeefULL, "ab", (uint64_t)0);
	CHECK(strcmp(text, "deadbeef|ab|%|0") == 0, "\"%s\"", text);
	format_into(text, sizeof(text), "%d", (uint64_t)18446744073709551615ULL);
	CHECK(strcmp(text, "184467440737095") == 0, "cut to 15 letters and ended: \"%s\"", text);
	format_into(text, 1, "%s", "anything");
	CHECK(text[0] == 0, "no room but for its end");
	memset(text, '#', sizeof(text));
	format_into(text, 0, "%s", "anything");
	CHECK(text[0] == '#', "no room at all: nothing written");
	format_into(text, sizeof(text), "ab%");
	CHECK(strcmp(text, "ab") == 0, "a '%%' at the end: nothing read after it: \"%s\"", text);
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "result_line", result_line }, { "format_lines", format_lines },
		{ "phone_8gb", phone_8gb }, { "payload_near_the_end", payload_near_the_end }, { "ends_are_cut", ends_are_cut },
		{ "more_than_the_kernel_takes", more_than_the_kernel_takes }, { "largest_free_range", largest_free_range },
		{ "longer_descriptors", longer_descriptors }, { "nothing_free", nothing_free }, { "firmware_says_no", firmware_says_no },
		{ "no_low_memory", no_low_memory }, { "forced_base", forced_base }, { "up_to_the_payload", up_to_the_payload },
		{ "payload_in_the_middle", payload_in_the_middle }, { "ends_in_the_payload", ends_in_the_payload }, { "memory_map_said", memory_map_said },
		{ "low_ram", low_ram }, { "low_ram_with_a_page_hole", low_ram_with_a_page_hole },
		{ "low_ram_without_a_gap", low_ram_without_a_gap }, { "low_ram_in_use", low_ram_in_use },
		{ "low_ram_that_does_not_fit", low_ram_that_does_not_fit }, { "low_ram_claim_refused", low_ram_claim_refused },
		{ "ram_below_4g", ram_below_4g }, { "ram_below_4g_some_left_out", ram_below_4g_some_left_out },
		{ "ram_below_4g_claim_refused", ram_below_4g_claim_refused }, { "ram_below_4g_none", ram_below_4g_none },
	};

	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			printf("%s\n", scenarios[i].name);
		}
		return 0;
	}
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenarios[i].run();
			fprintf(stderr, "%-30s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
