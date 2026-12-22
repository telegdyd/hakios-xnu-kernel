/* (a copy of the kernel's bsd/sys/board/iris.h, for /dev/hakios-iris) */
#ifndef HAKIOS_IRIS_H
#define HAKIOS_IRIS_H

#include <stdint.h>
#include <sys/ioccom.h>

#define HAKIOS_IRIS_DEVICE "/dev/hakios-iris"
#define HAKIOS_IRIS_WIDTH 4032u
#define HAKIOS_IRIS_HEIGHT 3024u
#define HAKIOS_IRIS_TILE 512u
#define HAKIOS_IRIS_INPUT_BYTES (HAKIOS_IRIS_WIDTH * HAKIOS_IRIS_HEIGHT * 3u / 2u)
#define HAKIOS_IRIS_PACKETS 49u /* VPS/SPS/PPS, followed by 48 raster-order tiles */
#define HAKIOS_IRIS_OUTPUT_MAX (HAKIOS_IRIS_PACKETS * 983040u)
#define HAKIOS_IRIS_MAX_STRIDE 16384u

/*
 * NV12 to an Annex B stream of 512x512 HEVC tiles. All addresses are in the calling process.
 * input is the luma plane. input_uv is the interleaved chroma plane, or 0 when it follows
 * packed luma. A stride of 0 means the image width. color_info is HFI_PROP_SIGNAL_COLOR_INFO
 * (matrix | transfer << 8 | primaries << 16 | description present << 24 | full range << 25 |
 * video format << 26 | signal type present << 29), or 0 for no colour signalling.
 */
struct hakios_iris_still {
	uint64_t input;
	uint64_t output;
	uint32_t capacity;
	uint32_t bytes;
	uint32_t packet_bytes[HAKIOS_IRIS_PACKETS];
	uint64_t elapsed_us;
	uint64_t input_uv;
	uint32_t stride;
	uint32_t stride_uv;
	uint32_t color_info;
	uint32_t reserved;
};

#define HAKIOS_IRIS_ENCODE_STILL _IOWR('I', 2, struct hakios_iris_still)

#define HAKIOS_IRIS_CODEC_AVC        1u
#define HAKIOS_IRIS_CODEC_HEVC       3u

#define HAKIOS_IRIS_DEC_DECODE_ORDER (1u << 0)

#define HAKIOS_IRIS_DEC_FLAG_DRAIN   (1u << 0)

#define HAKIOS_IRIS_DEC_OUT_FRAME    (1u << 0)
#define HAKIOS_IRIS_DEC_OUT_EOS      (1u << 1)
#define HAKIOS_IRIS_DEC_OUT_MORE     (1u << 2)

#define HAKIOS_IRIS_DEC_MAX_DIM      4096u
#define HAKIOS_IRIS_DEC_MAX_EXTRA    65536u
#define HAKIOS_IRIS_DEC_MAX_INPUT    (4u * 1024u * 1024u)

struct hakios_iris_dec_open {
	uint32_t codec;
	uint32_t width;
	uint32_t height;
	uint32_t flags;
	uint64_t extradata;
	uint32_t extradata_size;
	uint32_t session_id;
	uint32_t out_width;
	uint32_t out_height;
	uint32_t stride;
	uint32_t scanlines;
	uint32_t crop_left;
	uint32_t crop_top;
	uint32_t crop_width;
	uint32_t crop_height;
	uint32_t color_info;
	uint32_t reserved;
};

struct hakios_iris_dec_frame {
	uint32_t session_id;
	uint32_t flags;
	uint64_t input;
	uint32_t input_size;
	uint32_t reserved0;
	uint64_t timestamp;
	uint64_t output_y;
	uint64_t output_uv;
	uint32_t output_stride_y;
	uint32_t output_stride_uv;
	uint32_t output_max_height;
	uint32_t out_flags;
	uint32_t out_width;
	uint32_t out_height;
	uint64_t out_timestamp;
	uint64_t elapsed_us;
};

struct hakios_iris_dec_close {
	uint32_t session_id;
	uint32_t reserved;
};

#define HAKIOS_IRIS_DEC_OPEN  _IOWR('I', 3, struct hakios_iris_dec_open)
#define HAKIOS_IRIS_DEC_FRAME _IOWR('I', 4, struct hakios_iris_dec_frame)
#define HAKIOS_IRIS_DEC_CLOSE _IOW('I', 5, struct hakios_iris_dec_close)

/* Synchronous NV12 to HEVC Main. First frame opens the session (id 0).
 * Subsequent frames use the returned id. Each frame is independently coded.
 * width/height/fps/bitrate of 0 default to 1920x1080 @ 30 fps / auto bitrate. color_info as in
 * struct hakios_iris_still, read with the first frame (0: no colour signalling). */
struct hakios_iris_movie {
	uint64_t y, uv, output;
	uint32_t stride, stride_uv, capacity, bytes;
	uint32_t session_id, width, height, fps;
	uint32_t bitrate, color_info;
};
#define HAKIOS_IRIS_MOVIE_MAX (8u * 1024 * 1024)
#define HAKIOS_IRIS_MOVIE_FRAME _IOWR('I', 6, struct hakios_iris_movie)
#define HAKIOS_IRIS_MOVIE_CLOSE _IOW('I', 7, uint32_t)

#endif
