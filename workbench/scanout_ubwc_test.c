/* drivers/iokit/scanout_ubwc.h: where the parts of a compressed frame are, against what Linux's dpu_formats.c works out */
#include <assert.h>
#include <stdio.h>
#include "../drivers/iokit/scanout_ubwc.h"

int
main(void)
{
	/* the OnePlus 10 Pro's frame: what graphics/arcturus/validation/ubwc_test.cpp gives the engine */
	struct scanout_ubwc l = scanout_ubwc_layout(828, 1792);

	assert(l.pitch == 3328 && l.flag_pitch == 64 && l.data == 28672 && l.bytes == 28672 + 3328 * 1792);
	/* (it fits the piece MiniIOSurfaceSetScanout() puts aside: rows of 256 bytes, 64 KB to spare) */
	assert(l.bytes <= ((828u * 4 + 255) & ~255u) * 1792 + 65536);
	for (uint32_t w = 1; w <= 1500; w += 7) {
		for (uint32_t h = 1; h <= 3300; h += 13) {
			l = scanout_ubwc_layout(w, h);
			assert(l.pitch >= w * 4 && l.pitch % 256 == 0);
			assert(l.flag_pitch * 16 >= w && l.flag_pitch % 64 == 0);
			assert(l.data % 4096 == 0 && l.data >= l.flag_pitch * ((h + 3) / 4));
			assert(l.bytes % 4096 == 0 && l.bytes - l.data >= l.pitch * h);
		}
	}
	/* the decoder and the pipe: Linux's numbers for the SM8450 */
	assert(UBWC_DECODER_STATIC == 0x103e);
	assert(UBWC_PIPE_FORMAT(0x000236ffu) == 0x800236ffu && UBWC_PIPE_UNPACK == 0x03010002u && UBWC_PIPE_FETCH == 0x000c0087u);
	printf("scanout_ubwc_test: OK\n");
	return 0;
}
