/*
 * The window server's frames compressed (UBWC), for the display controller to read as the GPU wrote them: where the parts
 * of such a frame of 4-byte pixels are. The flag data first (a byte for each 16 x 4 pixels, rows of 64 bytes at least and
 * 16 of them), then the tiled pixels, rows of 256 bytes at least, each part starting on 4 KB: the layout Linux's
 * dpu_formats.c gives DRM_FORMAT_MOD_QCOM_COMPRESSED and Mesa's fdl6_layout gives one level of a 2D picture
 * (graphics/arcturus/src/texture.cpp refuses a frame whose rows are not Mesa's). It saves traffic, not memory.
 */
#ifndef _HAKIOS_SCANOUT_UBWC_H
#define _HAKIOS_SCANOUT_UBWC_H

#include <stdint.h>

struct scanout_ubwc {
	uint32_t pitch;         /* bytes from one row of pixels to the next, as if they lay in rows */
	uint32_t flag_pitch;    /* ... of flag data */
	uint32_t data;          /* where the pixels start after the flag data */
	uint32_t bytes;         /* all of it */
};

static inline struct scanout_ubwc
scanout_ubwc_layout(uint32_t width, uint32_t height)
{
	struct scanout_ubwc l;

	l.pitch = (width * 4 + 255) & ~255u;
	l.flag_pitch = ((width + 15) / 16 + 63) & ~63u;
	l.data = (l.flag_pitch * (((height + 3) / 4 + 15) & ~15u) + 4095) & ~4095u;
	l.bytes = l.data + ((l.pitch * ((height + 15) & ~15u) + 4095) & ~4095u);
	return l;
}

/*
 * The display controller's side (SM8450, DPU 8.1; Linux's dpu_hw_sspp.c setup_format and msm_mdss.c
 * msm_mdss_setup_ubwc_dec_40): a pipe told the frame is compressed 4-byte pixels, red first -- UBWC keeps one order
 * whatever the texture's --, and the decoder told how the memory is laid out, which must be what the GPU was told
 * (board/adreno.c core_registers_a730: highest bank bit 16, macrotiles, swizzle of levels 2 and 3).
 */
#define UBWC_DECODER_4_0        0x40000000u             /* MDSS UBWC_DEC_HW_VERSION, its top nibble */
#define UBWC_DECODER_STATIC     (6u | 1u << 3 | 3u << 4 | 1u << 12)     /* swizzle 6, bank spread, bank bit 13 + 3, macrotiles */
#define UBWC_PIPE_FORMAT(home)  (((home) & ~(3u << 30)) | 2u << 30)     /* SSPP_SRC_FORMAT: the frame's kind, compressed */
#define UBWC_PIPE_UNPACK        (3u << 24 | 1u << 16 | 0u << 8 | 2u)    /* red, green, blue, alpha */
#define UBWC_PIPE_FETCH         (0x87u | 3u << 18)                      /* SSPP_FETCH_CONFIG: its reset value, the bank bit */
#define UBWC_PIPE_STATIC        (1u << 30)                              /* SSPP_UBWC_STATIC_CTRL for UBWC 4.0 */

#endif /* _HAKIOS_SCANOUT_UBWC_H */
