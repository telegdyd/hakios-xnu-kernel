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
 * video format << 26 | signal type present << 29), or 0 for no colour signalling. size is width | height << 16, both even
 * and of as many tiles as HAKIOS_IRIS_WIDTH by HAKIOS_IRIS_HEIGHT (0: that): a grid of a larger picture's tiles is all full.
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
	uint32_t size;
};

#define HAKIOS_IRIS_ENCODE_STILL _IOWR('I', 2, struct hakios_iris_still)

#define HAKIOS_IRIS_CODEC_AVC        1u
#define HAKIOS_IRIS_CODEC_HEVC       3u

#define HAKIOS_IRIS_DEC_DECODE_ORDER (1u << 0)
#define HAKIOS_IRIS_DEC_SURFACES     (1u << 1)  /* fed by DEC_IN, its frames taken out by DEC_OUT */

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

/*
 * A session opened with HAKIOS_IRIS_DEC_SURFACES decodes several access units at a time into the caller's IOSurfaces. IN
 * hands over one access unit (input_size 0: none) and an empty surface (0: none), and comes back at once, or as soon as
 * there is room for the access unit; OUT waits wait_ms at most for the next frame, in decoding order, and says which it is
 * (the timestamp of its access unit) and in which of the surfaces. ETIMEDOUT: none yet. Of an access unit without a picture
 * nothing comes out, and the surface it came with serves a later one: with as many surfaces handed over as access units,
 * there is always one. Nobody may touch a surface from IN until it is out.
 *
 * The decoder writes the surface's own memory where the planes lie as it writes them: 'x420' for a stream of ten bits, else
 * '420v' or '420f'; rows of both planes alike, a multiple of 128 bytes (ten bits: 256); the chroma right after the luma's
 * rows made up to a multiple of 32 (kCVPixelBufferExtendedPixelsBottomKey). Into any other the frame is copied. IN and OUT
 * may be called by two threads at a time.
 */
struct hakios_iris_dec_in {
	uint64_t input, timestamp;
	uint32_t session_id, input_size, surface, reserved;
};
struct hakios_iris_dec_out {
	uint64_t timestamp;
	uint32_t session_id, wait_ms;
	uint32_t surface, copied;       /* out, as what follows */
	uint32_t width, height;
};
#define HAKIOS_IRIS_DEC_IN    _IOW('I', 10, struct hakios_iris_dec_in)
#define HAKIOS_IRIS_DEC_OUT   _IOWR('I', 11, struct hakios_iris_dec_out)

/*
 * NV12 to HEVC Main, several frames at a time. IN hands over a frame, by its IOSurface, and comes back at once; OUT waits
 * for the oldest frame handed over and gives its Annex B stream. Frames come out in the order they went in, each coded by
 * itself. The first IN opens the session (id 0) and gives its id for the rest. EAGAIN from IN: HAKIOS_IRIS_MOVIE_DEPTH
 * frames are with the encoder already, take one OUT first. ENOENT from OUT: none is.
 *
 * The encoder reads the surface's own memory where its layout allows (rows a multiple of 128 bytes; its chroma too when
 * it begins where in a page the encoder looks for it), so nobody may draw into it until its frame is out; any other is copied first. Processors' writes are pushed out
 * of the cache here; what the GPU draws the caller waits for (IOSurfaceLock).
 * fps and bitrate of 0 are 30 and one for the size. color_info as in struct hakios_iris_still, read with the first frame
 * (0: no colour signalling).
 */
struct hakios_iris_movie_in {
	uint64_t tag;                   /* given back with the frame */
	uint32_t surface;               /* IOSurfaceGetID */
	uint32_t session_id;
	uint32_t width, height, fps, bitrate, color_info;
	uint32_t copied;                /* out: what could not be read where it is */
	uint32_t key;                   /* 1: this one whole, not as what changed since the one before (every second's is) */
	uint32_t reserved;
};
#define HAKIOS_IRIS_MOVIE_COPIED 1u
#define HAKIOS_IRIS_MOVIE_COPIED_CHROMA 2u
struct hakios_iris_movie_out {
	uint64_t tag, output;
	uint32_t session_id, capacity, bytes;
	uint32_t elapsed_us;            /* since the frame was handed over */
};
#define HAKIOS_IRIS_MOVIE_DEPTH 3
#define HAKIOS_IRIS_MOVIE_MAX (8u * 1024 * 1024)
#define HAKIOS_IRIS_MOVIE_CLOSE _IOW('I', 7, uint32_t)
#define HAKIOS_IRIS_MOVIE_IN _IOWR('I', 8, struct hakios_iris_movie_in)
#define HAKIOS_IRIS_MOVIE_OUT _IOWR('I', 9, struct hakios_iris_movie_out)

#endif
