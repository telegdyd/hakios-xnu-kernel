#ifndef _SYS_HAKIOS_CARVEOUT_H_
#define _SYS_HAKIOS_CARVEOUT_H_

/*
 * Writes into a firmware carveout or DMA buffer mapped write-combined (VM_WIMG_WCOMB, Device-GRE on arm64 XNU):
 * plain naturally-aligned stores only, as adsp.c writes its image. The kernel's bzero zeroes with dc zva and its
 * memcpy stores with stnp or unaligned wide stores, all of which take an alignment data abort (ESR 0x96000061) on
 * Device memory. dst may have any alignment (ELF load segments such as CAMERA_ICP.mbn at +0x1f003c are 4-byte
 * aligned): leading and trailing bytes are stored a byte at a time, the aligned middle with 64-bit stores.
 */
#include <stdint.h>
#include <string.h>

static inline void
hakios_carveout_clear(volatile void *dst, uint64_t size)
{
	volatile uint8_t *out = (volatile uint8_t *)dst;
	uint64_t i = 0;

	while (i < size && (((uintptr_t)(out + i)) & 7u) != 0) {
		out[i++] = 0;
	}
	for (; i + 8 <= size; i += 8) {
		*(volatile uint64_t *)(out + i) = 0;
	}
	for (; i < size; i++) {
		out[i] = 0;
	}
}

static inline void
hakios_carveout_copy(volatile void *dst, const void *src, uint64_t size)
{
	volatile uint8_t *out = (volatile uint8_t *)dst;
	const uint8_t *from = (const uint8_t *)src;
	uint64_t i = 0;

	while (i < size && (((uintptr_t)(out + i)) & 7u) != 0) {
		out[i] = from[i];
		i++;
	}
	for (; i + 8 <= size; i += 8) {
		uint64_t word;
		memcpy(&word, from + i, sizeof(word));  /* (a source of any alignment, read from cached memory) */
		*(volatile uint64_t *)(out + i) = word;
	}
	for (; i < size; i++) {
		out[i] = from[i];
	}
}

#endif
