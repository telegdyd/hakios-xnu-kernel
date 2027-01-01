/*
 * /dev/hakios-camera: the phone's cameras for Darwin (boot-arg cam=5; the kernel's bsd/dev/board/camera.c,
 * whose bsd/sys/board/camera.h this is a copy of).
 *
 *   open()   the first one powers the sensor up and starts its frames (the sensor's mode: boot-arg
 *            cam_mode, else the module file's 4000x3000 one); the last close puts everything down
 *            again, and so does a second without a read.
 *   read()   waits (at most a second) for the newest frame not read yet: a struct
 *            hakios_camera_frame, then as many of the frame's bytes as the buffer has room for.
 *            A buffer of the header's size learns the frame's size and nothing else is copied.
 *            EIO when the camera has had a fault: it stays off for the rest of the run.
 *   write()  commands: a struct hakios_camera_command, then what it says follows.
 */
#ifndef _SYS_HAKIOS_CAMERA_H_
#define _SYS_HAKIOS_CAMERA_H_

#include <stdint.h>
#include <sys/ioccom.h>

#define HAKIOS_CAMERA_DEVICE           "/dev/hakios-camera"
#define HAKIOS_CAMERA_MAGIC            "RWFRAME1"

struct hakios_camera_frame {
	char            magic[8];       /* HAKIOS_CAMERA_MAGIC */
	uint32_t        header_bytes;   /* this structure's size: the frame's bytes follow */
	uint32_t        width, height;  /* pixels */
	uint32_t        stride;         /* bytes from one line to the next */
	uint32_t        format;         /* 1: MIPI RAW10, four pixels in five bytes */
	uint32_t        bayer;          /* the order of a 2x2 cell: 0 RGGB, 1 GRBG, 2 GBRG, 3 BGGR */
	uint32_t        black;          /* the black level, in 10-bit steps */
	uint64_t        sequence;       /* the frame's number since the sensor started, from 1 */
	uint64_t        time;           /* when the frame was done, in mach_absolute_time()'s units */
	uint32_t        exposure_lines; /* the exposure it was taken with, in lines ... */
	uint32_t        line_ns;        /* ... of this many nanoseconds */
	uint32_t        gain;           /* the sensor's analog gain register ... */
	uint32_t        gain_unity;     /* ... which is this for 1x */
	uint32_t        gain_max;       /* the most it may be given */
	uint32_t        frame_lines;    /* the frame's length in lines (frames a second: 1e9 / (frame_lines * line_ns)) */
	uint32_t        frame_lines_min; /* the mode's own length: the shortest frame */
	uint32_t        frame_lines_max; /* the longest frame it may be given */
	uint32_t        margin;         /* exposure_lines is at most frame_lines - margin */
	uint32_t        sensor;         /* which: its number among the board's camera { } sensor@N */
	uint32_t        focus;          /* the lens's position as last set, 0 (the furthest) to 1023: HAKIOS_CAMERA_NO_FOCUS where it
	                                 * has no motor (or it does not answer) */
	char            chip[12];       /* the sensor's chip, as the board names it ("S5KHM2SD") */
	uint8_t         upside_down;    /* 1: its pictures are turned half round from the way Darwin has that camera's; 2: the
	                                 * sensor turned them back itself: right, but its maker's lens shading is not turned */
	uint8_t         darwin_back;       /* which sensors are Darwin's back camera ... */
	uint8_t         darwin_front;      /* ... and its front one (HAKIOS_CAMERA_NONE: the phone gives it none) */
	uint8_t         view;           /* (camera-sm8450) the struct hakios_camera_view its picture was made by: its id, 0 for none */
	uint32_t        exposure_lines_min; /* the shortest exposure it takes (0: not said) */
	/* (camera-sm8450) a full-range NV12 picture after the RAW10 bytes, Y then UV with the same stride; 0 x 0: none.
	 * The rest of the header is true of both. */
	uint32_t        preview_width, preview_height, preview_stride;
	uint32_t        surface[2];     /* the IOSurfaces a view's pictures were written into, of those offered; [0] 0: none, that
	                                 * picture follows as ever; [1] 0: there is no second picture with this frame */
	uint32_t        preview_format; /* 0: NV12, 1: P010 as of a HAKIOS_CAMERA_VIEW_HDR */
	/* (camera-sm8450) where the frame is on the sensor, in pixels of its usual mode, which is full_width by full_height: a mode
	 * for video reads a part of it, or a little more at the sides. full_width 0: the frame is all of it */
	int32_t         area_x, area_y;
	uint32_t        area_width, area_height, full_width, full_height;
	uint32_t        digital;        /* (camera-sm8450) the digital gain that goes with the exposure, 4096 for 1: the IFE's pictures
	                                 * have it, the RAW10 bytes do not. 0: not said */
	uint32_t        reserved;
};

#define HAKIOS_CAMERA_NO_FOCUS 0xffffffffu
#define HAKIOS_CAMERA_NONE     0xff

#define HAKIOS_CAMERA_IQ_GAINS (1u << 0)
#define HAKIOS_CAMERA_IQ_CCM   (1u << 1)

enum {
	HAKIOS_CAMERA_EXPOSURE = 1,    /* a: lines, b: gain, c: frame lines (0: the shortest that holds the exposure),
	                                 * d: the digital gain that goes with it, 4096 for 1 (0: as it is): the IFE has it for the same frame */
	HAKIOS_CAMERA_KEEP = 2,        /* a picture for the host: a width, b height, c stride, d format (1 the frame's RAW10, 2 NV12,
	                                 * 3 BGRA); bytes follow */
	HAKIOS_CAMERA_SENSOR = 3,      /* another sensor: a which (as in the frames' header), b its mode (~0: the usual one);
	                                 * the frames stop, everything goes down, and the next read starts the other one */
	HAKIOS_CAMERA_FOCUS = 4,       /* the lens to a: 0 (the furthest) to 1023, from the next frame or so */
	HAKIOS_CAMERA_IQ = 5,          /* live IFE0 IQ: a: flags (HAKIOS_CAMERA_IQ_*), b: 0 (the digital gain goes with the exposure),
	                                 * c: (wb_r_q12 & 0xffff) | (wb_b_q12 << 16), d: wb_g_q12;
	                                 * optional 18-byte int16_t ccm_q7[9] follows when HAKIOS_CAMERA_IQ_CCM is set */
	HAKIOS_CAMERA_IFE_SCALE = 6,   /* IFE FULL output size: a: width, b: height (0/0: boot default); fast-restarts session */
	HAKIOS_CAMERA_IFE_SHADING = 8, /* a struct hakios_camera_shading follows: with it that camera's sessions have a picture of the
	                                 * IFE's (the back camera's do without). a: 0: any light's, unless it has one already;
	                                 * 1: by the light there is, for the session that runs too, from the next frame or so */
	HAKIOS_CAMERA_IFE_VIEW = 9,    /* a struct hakios_camera_view follows: the IFE's picture from here on, in place of
	                                 * HAKIOS_CAMERA_IFE_SCALE's; another size, stride: fast-restarts session; the rest between two frames */
	HAKIOS_CAMERA_FPS = 7,         /* the sensor's mode: a: frames a second (30, 60, 120, 240), b: 1 for a 16:9 video, which may
	                                 * have a mode of that shape; the best there is of them; fast-restarts session */
	HAKIOS_CAMERA_STILL_LENS = 10, /* a: 1: the lens that moves against the hand's shaking is held in its middle (the picture is
	                                 * steadied by the phone's motion, which knows nothing of the lens's), 0: it moves */
	HAKIOS_CAMERA_BESIDE = 11,     /* another sensor to run beside the one in use, a which (HAKIOS_CAMERA_NONE: none), for
	                                 * HAKIOS_CAMERA_SENSOR to go over to it between two frames */
};

struct hakios_camera_command {
	uint32_t        command;
	uint32_t        bytes;          /* of what follows this structure */
	uint32_t        a, b, c, d;
};

/* a camera's lens shading: the gains of R, Gr, Gb and B, 1024 for 1, at 17 by 13 points from corner to corner of its frame */
#define HAKIOS_CAMERA_SHADING_W 17
#define HAKIOS_CAMERA_SHADING_H 13
struct hakios_camera_shading {
	char            chip[12];       /* as in the frames' header */
	uint16_t        gain[4][HAKIOS_CAMERA_SHADING_H][HAKIOS_CAMERA_SHADING_W];
};

/* A picture of the IFE's as its taker wants it: the sensor's whole frame made scaled_width by scaled_height (no more than it
 * has), and of that width by height from x, y on. */
struct hakios_camera_cut {
	uint32_t        width, height, stride;
	uint32_t        scaled_width, scaled_height, x, y;      /* all even */
};
/* The two it makes of a frame: [0] the larger; [1] another (a recording's preview), into surfaces only, or width 0. */
struct hakios_camera_view {
	struct hakios_camera_cut cut[2];
	uint32_t        flags;
	uint32_t        id;             /* 1 to 255, for the frames' headers */
};
#define HAKIOS_CAMERA_VIEW_VIDEO_RANGE (1u << 0) /* 16 to 235 and 16 to 240, else 0 to 255 */
/* for HDR video: ten bits a sample, the upper ones of sixteen (P010, and strides twice as long), 64 to 940 and 64 to 960; the
 * light by HLG's curve, 1 its brightest, and Y, Cb and Cr by BT.2020's matrix -- the colours are BT.2020's when the colour
 * matrix sent (HAKIOS_CAMERA_IQ) makes them so. The frames' header has preview_format 1 */
#define HAKIOS_CAMERA_VIEW_HDR         (1u << 1)

/*
 * An IOSurface of a cut's size and stride (NV12) for that picture of one of the next frames to be written into, without a
 * copy: the frame's header names it, and it is the taker's again. ESTALE: no such session yet, offer it again. surface 0:
 * those offered are taken back, none of them comes any more. held: how many the kernel has now for that cut.
 */
struct hakios_camera_offer {
	uint32_t        surface, held, cut;
};
#define HAKIOS_CAMERA_OFFER _IOWR('C', 2, struct hakios_camera_offer)

#define HAKIOS_CAMERA_READ_CROP_16_9 (1u << 0) /* copy only the center 16:9 rows of IFE NV12 */
#define HAKIOS_CAMERA_READ_SURFACE   (1u << 1) /* a picture in a surface offered stays there (header's surface), else it is copied */
#define HAKIOS_CAMERA_READ_IN_TURN   (1u << 2) /* the oldest frame not read yet, up to three behind the newest, if it is in a surface; else the newest */

struct hakios_camera_read {
	uint64_t        header;         /* user pointer to struct hakios_camera_frame */
	uint64_t        raw;            /* user pointer for RAW10, or 0 to skip RAW10 */
	uint64_t        preview;        /* user pointer for IFE NV12, or 0 to skip NV12 */
	uint32_t        header_size;
	uint32_t        raw_size;
	uint32_t        preview_size;
	uint32_t        flags;
	uint32_t        reserved;
};

#define HAKIOS_CAMERA_READ _IOWR('C', 1, struct hakios_camera_read)

/*
 * (camera-sm8450) One of the last few frames again, read before or not, by its sequence: its header and, unless raw is 0, its
 * RAW10. Some six are kept (HAKIOS_CAMERA_PAST_FRAMES at the least). ENOENT: it is gone, or there was none.
 */
struct hakios_camera_past {
	uint64_t        sequence;
	uint64_t        header;         /* user pointer to struct hakios_camera_frame, its picture 0 x 0 */
	uint64_t        raw;
	uint32_t        header_size, raw_size;
};
#define HAKIOS_CAMERA_PAST _IOW('C', 3, struct hakios_camera_past)
#define HAKIOS_CAMERA_PAST_FRAMES 5

/* (the kernel and the Darwin side are built apart: what they exchange keeps its size, or both change together) */
_Static_assert(sizeof(struct hakios_camera_frame) == 176, "a frame's header is 176 bytes");
_Static_assert(sizeof(struct hakios_camera_command) == 24, "a command is 24 bytes");

#endif /* _SYS_HAKIOS_CAMERA_H_ */
