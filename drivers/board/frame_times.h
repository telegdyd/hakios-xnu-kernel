/*
 * kern.hakios.fb_times: where the time of each of the window server's frames went, and of the GPU work around it, for
 * telling why one was late (darwin/tools/late_frames.py reads it). Off (0) it costs a look at a word; 1 keeps the last
 * FRAME_TIMES_FRAMES frames and FRAME_TIMES_WORK submissions, given out as they are by fb_times_frames and fb_times_work.
 * Times are mach_absolute_time()'s but for those named gpu_, the GPU's always-on counter (19.2 MHz).
 */
#ifndef _BOARD_FRAME_TIMES_H_
#define _BOARD_FRAME_TIMES_H_

#include <stdint.h>

#define FRAME_TIMES_FRAMES      1024u
#define FRAME_TIMES_WORK        4096u

struct frame_times_frame {
	uint32_t        id;             /* the swap's */
	uint32_t        refresh;        /* the pictures the display had begun when it was told of this one (INTF_FRAME_COUNT) */
	uint32_t        line;           /* ... and the line it was at */
	uint32_t        layers;         /* the layers set; bit 31: shown as it is, not copied */
	uint32_t        drawn[4];       /* each layer's surface: the submission that drew it last */
	uint64_t        due;            /* the refresh told to the window server last before it began this frame */
	uint64_t        told;           /* ... when it was told */
	uint64_t        begun;          /* SwapBegin */
	uint64_t        came;           /* SwapEnd */
	uint64_t        taken;          /* the presenter took it up */
	uint64_t        ready;          /* the GPU done with it, as the presenter saw it */
	uint64_t        flipped;        /* the display told of it (0: asleep, or kept) */
};

struct frame_times_work {
	uint32_t        fence;
	uint32_t        khz;            /* the GPU's speed asked for when it was given */
	uint64_t        entered;        /* the program came with it (0: the kernel's own) */
	uint64_t        given;          /* it went into the ring */
	uint64_t        gpu_given, gpu_begin, gpu_end;
	char            name[16];       /* whose */
};

#ifdef __cplusplus
extern "C" {
#endif
extern uint32_t hakios_frame_times;
void hakios_frame_times_given(uint32_t fence, uint64_t entered, const char *name);
void hakios_frame_times_done(uint32_t fence, uint32_t khz, uint64_t given, uint64_t begin, uint64_t end);
#ifdef __cplusplus
}
#endif

#endif
