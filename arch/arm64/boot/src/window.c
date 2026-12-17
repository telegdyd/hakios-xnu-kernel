/* Part of the loader (included by loader.c, not compiled alone): the kernel's memory: the firmware's map and the block chosen from it. */
/* ------------------------------------------------------------------------ */
/* Running the kernel                                                       */

static efi_gop *GOP;
/* The display handed to the kernel: the firmware's, or one we set up ourselves (QEMU). base 0 = none. */
static struct {
	uint64_t base;
	uint32_t width, height, stride;
} SCREEN;
static uint64_t win_base, win_size; /* XNU's physical memory window, claimed once */
static uint64_t resident_rd_size;   /* root image kept at win_base + RESIDENT_RD_OFFSET, 0 if none */
static uint64_t download_ramdisk_patch; /* "oem ramdisk patch": where the next download goes in it */
#define RAMDISK_CRC_CHUNK (256ULL << 20)
static char last_result[64] = "idle";

/* "getvar result": what the last command that runs the kernel came to, WHAT A (decimal) B (hex), at most 63 letters */
static void
set_result(const char *what, uint64_t a, uint64_t b)
{
	format_into(last_result, sizeof(last_result), "%s %d %x", what, a, b);
}

/* Every range of the firmware's memory map of 1 MB or more, and the total of each type. */
static void
print_memory_map(void)
{
	static uint8_t map_buf[65536];
	uint64_t map_size = sizeof(map_buf), map_key, desc_size, totals[16];
	uint32_t desc_ver;

	if (EFI_ERROR(BS->get_memory_map(&map_size, map_buf, &map_key, &desc_size, &desc_ver))) {
		print("GetMemoryMap failed\n");
		return;
	}
	memset(totals, 0, sizeof(totals));
	print("memory map (type 7 = free, 1/2 = loader, 3/4 = boot services, 5/6 = runtime, 0 = reserved):\n");
	for (uint64_t off = 0; off < map_size; off += desc_size) {
		efi_memory_descriptor *d = (efi_memory_descriptor *)(map_buf + off);

		if (d->type < 16) {
			totals[d->type] += d->pages << 12;
		}
		if (d->pages >= 256) {
			print("  %x - %x  type %d  %d MB\n", d->phys_start, d->phys_start + (d->pages << 12), (uint64_t)d->type,
			    d->pages >> 8);
		}
	}
	for (int t = 0; t < 16; t++) {
		if (totals[t] != 0) {
			print("  total of type %d: %d MB\n", (uint64_t)t, totals[t] >> 20);
		}
	}
}

/*
 * The kernel's memory below its window, when the board file names it (loader { ram-base ... }) and the firmware calls all
 * of it free: from low_ram_base up to the window, but for the hole at low_ram_gap. Claimed once, like the window.
 */
static uint64_t low_ram_base, low_ram_gap, low_ram_gap_size;

#define LOW_DMA_SIZE        0x8000000ULL    /* 128 MB: the sound (64 KiB), the Wi-Fi chip's firmware, its memory and rings, the driver's buffers (124 MB from 4 MB on; 60 ran out before the first receive buffers: run wifi22) */
static uint64_t low_dma;

static int
choose_window(const struct payload_info *pi)
{
	static uint8_t map_buf[65536];
	uint64_t map_size = sizeof(map_buf), map_key, desc_size;
	uint32_t desc_ver;
	uint64_t best_base = 0, best_size = 0;
	uint64_t pay_lo = PAYLOAD_BASE, pay_hi = PAYLOAD_BASE + PAYLOAD_MAX_SIZE;

	if (win_size != 0) {
		return 1;
	}
	if (EFI_ERROR(BS->get_memory_map(&map_size, map_buf, &map_key, &desc_size, &desc_ver))) {
		print("GetMemoryMap failed\n");
		return 0;
	}
	for (uint64_t off = 0; off < map_size; off += desc_size) {
		efi_memory_descriptor *d = (efi_memory_descriptor *)(map_buf + off);
		if (d->type != EfiConventionalMemory) {
			continue;
		}
		uint64_t lo = d->phys_start, hi = d->phys_start + (d->pages << 12);
		/* the payload sits in RAM that UEFI may consider free: stay clear of it */
		if (lo < pay_hi && hi > pay_lo) {
			/* (the larger of what is left below it and above it; either may be nothing, and neither sum wraps) */
			uint64_t below = pay_lo > lo ? pay_lo - lo : 0, above = hi > pay_hi ? hi - pay_hi : 0;

			if (below > above) {           /* (the same: above it, as before) */
				hi = pay_lo;
			} else {
				lo = pay_hi;
			}
		}
		lo = (lo + BASE_ALIGN - 1) & ~(BASE_ALIGN - 1);
		hi &= ~(BASE_ALIGN - 1);
		if (hi > lo && hi - lo > best_size) {
			best_base = lo;
			best_size = hi - lo;
		}
	}
	print("largest free block %x size %x\n", best_base, best_size);
	if (pi->forced_base != 0 && (pi->forced_base & (BASE_ALIGN - 1)) != 0) {
		/* (the kernel maps its memory in blocks of that size from its base: a base between two is none it can take) */
		print("physbase %x is not a multiple of %x: not taken\n", pi->forced_base, (uint64_t)BASE_ALIGN);
	} else if (pi->forced_base != 0) {
		best_base = pi->forced_base;
		best_size = MAX_MEM_SIZE;
	}
	if (best_size > MAX_MEM_SIZE) {
		best_size = MAX_MEM_SIZE;
	}
	if (best_size == 0) {
		/* (said here: what a firmware answers to a claim of no pages at address 0 is its own affair) */
		print("no free range of 32 MB in the firmware's memory map: the kernel has nowhere to run (\"oem memmap\" shows the map)\n");
		return 0;
	}
	/* UEFI stays alive while the kernel runs, so the kernel must own all of its window. */
	uint64_t claim = best_base;
	efi_status s = BS->allocate_pages(AllocateAddress, EfiLoaderData, best_size >> 12, &claim);
	print("phys window %x size %x, claim status %x\n", best_base, best_size, s);
	if (EFI_ERROR(s)) {
		return 0;
	}
	win_base = best_base;
	win_size = best_size;
	/*
	 * Memory below 4 GB for devices that take only 32-bit addresses (the audio DSP's buffers): every
	 * page of the kernel's window is above. Once, kept for the kernel (UEFI stays alive), and handed to
	 * it as boot-arg lowdma=<address> (LOW_DMA_SIZE bytes).
	 */
	if (low_dma == 0) {
		uint64_t at = 0xFFFFFFFFULL;
		if (EFI_ERROR(BS->allocate_pages(AllocateMaxAddress, EfiLoaderData, LOW_DMA_SIZE >> 12, &at))) {
			at = 0;
		}
		if (at != 0 && at < pay_hi && at + LOW_DMA_SIZE > pay_lo) {
			/* (over the payload, which UEFI may count as free: the devices would write into the next run's) */
			BS->free_pages(at, LOW_DMA_SIZE >> 12);
			at = pay_lo - 1;
			if (pay_lo <= LOW_DMA_SIZE ||
			    EFI_ERROR(BS->allocate_pages(AllocateMaxAddress, EfiLoaderData, LOW_DMA_SIZE >> 12, &at))) {
				at = 0;
			}
		}
		low_dma = at;
		print("low DMA memory %x\n", low_dma);
	}
	return 1;
}

/*
 * The board's free RAM below the window (BASE up to it, but for the GAP_SIZE bytes at GAP), claimed for the kernel too. All
 * of it or none: a firmware that has something of its own there leaves the kernel with the window alone, as a board that
 * names none. A range may lie in several of the firmware's descriptors, each of which is claimed by itself. BASE starts a
 * 32 MB block, as the window does (the kernel's physical base); the hole is in 16 KB pages, the kernel's, which maps the
 * two sides by themselves.
 */
static int
claim_low_ram(uint64_t base, uint64_t gap, uint64_t gap_size)
{
	static uint8_t map_buf[65536];
	struct { uint64_t at, pages; } piece[16];
	uint64_t map_size = sizeof(map_buf), map_key, desc_size;
	uint32_t desc_ver;
	int pieces = 0, claimed;

	if (base == 0 || win_size == 0) {
		return 0;
	}
	if (low_ram_base != 0) {
		return 1;
	}
	if (gap_size == 0) {
		gap = win_base;
	}
	if ((base & (BASE_ALIGN - 1)) != 0 || ((gap | gap_size) & (LOW_RAM_PAGE - 1)) != 0 || base >= gap || gap > win_base || gap_size > win_base - gap ||
	    win_base + win_size - base > MAX_MEM_SIZE) {
		print("RAM from %x, but for %x bytes at %x, does not go with a window at %x: not used\n", base, gap_size, gap, win_base);
		return 0;
	}
	if (EFI_ERROR(BS->get_memory_map(&map_size, map_buf, &map_key, &desc_size, &desc_ver))) {
		print("GetMemoryMap failed\n");
		return 0;
	}
	for (uint64_t at = base; at < win_base;) {
		uint64_t end = at < gap ? gap : win_base, found = 0;

		if (at == gap && gap_size != 0) {
			at += gap_size;
			continue;
		}
		for (uint64_t off = 0; off < map_size; off += desc_size) {
			efi_memory_descriptor *d = (efi_memory_descriptor *)(map_buf + off);
			uint64_t hi = d->phys_start + (d->pages << 12);

			if (d->type == EfiConventionalMemory && d->phys_start <= at && hi > at) {
				found = (hi < end ? hi : end) - at;
				break;
			}
		}
		if (found == 0 || pieces == (int)(sizeof(piece) / sizeof(piece[0]))) {
			print("RAM below the window: %x is not free: not used\n", at);
			return 0;
		}
		piece[pieces].at = at;
		piece[pieces++].pages = found >> 12;
		at += found;
	}
	for (claimed = 0; claimed < pieces; claimed++) {
		uint64_t at = piece[claimed].at;
		efi_status s = BS->allocate_pages(AllocateAddress, EfiLoaderData, piece[claimed].pages, &at);

		if (EFI_ERROR(s)) {
			print("RAM below the window: the claim of %x failed (%x): not used\n", piece[claimed].at, s);
			while (claimed-- > 0) {
				BS->free_pages(piece[claimed].at, piece[claimed].pages);
			}
			return 0;
		}
	}
	low_ram_base = base;
	low_ram_gap = gap;
	low_ram_gap_size = gap_size;
	print("RAM below the window too: from %x, %d MB, but for %d MB at %x\n", base, (win_base - base - gap_size) >> 20, gap_size >> 20, gap);
	return 1;
}

/*
 * The board's RAM below 4 GB (loader { low-ram }, PLAT->low_ram): ranges far below the kernel's memory that the firmware
 * keeps nothing of its own in. Each is claimed all or none, and only when the firmware calls all of it free (one
 * descriptor or several) and it is clear of the payload and the low DMA memory, which go first; one line each says so.
 * Claimed once, like the window: what the next run finds is what was claimed. low4g[] has what was claimed, ranges that
 * meet made one, for /chosen hakios,low-ram (run.c); low4g_count -1: not yet tried.
 */
static struct {
	uint64_t base, size;
} low4g[LOW_RAM_MAX];
static int low4g_count = -1;

/*
 * The pieces of [at, end) in the firmware's descriptors of free memory (at most 16), or 0 with *not_free the first page
 * that is in none: each piece is claimed by itself, as claim_low_ram()'s.
 */
static int
low4g_pieces(const uint8_t *map, uint64_t map_size, uint64_t desc_size, uint64_t at, uint64_t end, uint64_t (*piece)[2],
    uint64_t *not_free)
{
	int pieces = 0;

	while (at < end) {
		uint64_t found = 0;

		for (uint64_t off = 0; off < map_size; off += desc_size) {
			const efi_memory_descriptor *d = (const efi_memory_descriptor *)(map + off);
			uint64_t hi = d->phys_start + (d->pages << 12);

			if (d->type == EfiConventionalMemory && d->phys_start <= at && hi > at) {
				found = hi < end ? hi : end;
				break;
			}
		}
		if (found == 0 || pieces == 16) {
			*not_free = at;
			return 0;
		}
		piece[pieces][0] = at;
		piece[pieces++][1] = (found - at) >> 12;
		at = found;
	}
	return pieces;
}

/* [pa, pa + n) lies all in one of the first `given` ranges below 4 GB that went to the kernel */
static int
in_low4g(uint64_t pa, uint64_t n, int given)
{
	for (int i = 0; i < given && i < low4g_count; i++) {
		if (pa >= low4g[i].base && n <= low4g[i].size && pa - low4g[i].base <= low4g[i].size - n) {
			return 1;
		}
	}
	return 0;
}

static int
claim_low_4g(int count, const uint64_t (*ranges)[2])
{
	static uint8_t map_buf[65536];
	uint64_t map_size = sizeof(map_buf), map_key, desc_size;
	uint32_t desc_ver;
	uint64_t pay_lo = PAYLOAD_BASE, pay_hi = PAYLOAD_BASE + PAYLOAD_MAX_SIZE;

	if (low4g_count >= 0) {
		return low4g_count;
	}
	low4g_count = 0;
	if (count <= 0) {
		return 0;
	}
	if (EFI_ERROR(BS->get_memory_map(&map_size, map_buf, &map_key, &desc_size, &desc_ver))) {
		print("GetMemoryMap failed: no RAM below 4 GB\n");
		return 0;
	}
	for (int i = 0; i < count && i < LOW_RAM_MAX; i++) {
		uint64_t base = ranges[i][0], size = ranges[i][1], end = base + size, at = 0, piece[16][2];
		efi_status s = 0;
		int pieces, claimed;

		if (size == 0 || ((base | size) & (LOW_RAM_PAGE - 1)) != 0 || end > 0x100000000ULL || end < base ||
		    (win_size != 0 && end > win_base) || (low_ram_base != 0 && end > low_ram_base)) {
			print("RAM below 4 GB: %x, %d MB: not a range of 16 KB pages below the kernel's: not used\n", base, size >> 20);
			continue;
		}
		if (base < pay_hi && end > pay_lo) {
			print("RAM below 4 GB: %x, %d MB: over the payload at %x: not used\n", base, size >> 20, pay_lo);
			continue;
		}
		if (low_dma != 0 && base < low_dma + LOW_DMA_SIZE && end > low_dma) {
			print("RAM below 4 GB: %x, %d MB: over the low DMA memory at %x: not used\n", base, size >> 20, low_dma);
			continue;
		}
		pieces = low4g_pieces(map_buf, map_size, desc_size, base, end, piece, &at);
		if (pieces == 0) {
			print("RAM below 4 GB: %x, %d MB: not free at %x: not used\n", base, size >> 20, at);
			continue;
		}
		for (claimed = 0; claimed < pieces; claimed++) {
			at = piece[claimed][0];
			s = BS->allocate_pages(AllocateAddress, EfiLoaderData, piece[claimed][1], &at);
			if (EFI_ERROR(s)) {
				break;
			}
		}
		if (claimed < pieces) {
			print("RAM below 4 GB: %x, %d MB: the claim of %x failed (%x): not used\n", base, size >> 20, piece[claimed][0], s);
			while (claimed-- > 0) {
				BS->free_pages(piece[claimed][0], piece[claimed][1]);
			}
			continue;
		}
		print("RAM below 4 GB: %x, %d MB: claimed\n", base, size >> 20);
		if (low4g_count > 0 && low4g[low4g_count - 1].base + low4g[low4g_count - 1].size == base) {
			low4g[low4g_count - 1].size += size;
		} else {
			low4g[low4g_count].base = base;
			low4g[low4g_count++].size = size;
		}
	}
	return low4g_count;
}
