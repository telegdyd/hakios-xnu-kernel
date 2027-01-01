/*
 * What the phone's ISP would do with the cameras' RAW10 frames, done by the processor instead
 * (src/camera_isp.c): the levels of a frame, the exposure for the next ones (AE), the white balance
 * (AWB), and a picture: each 2x2 Bayer cell one pixel of colour, scaled to the size asked for, or
 * every pixel (bilinear demosaic) at the sensor's own size; lens shading (a grid of gains per
 * colour), the white balance's and AE's gains, a colour matrix, a gamma; as 8-bit YCbCr 4:2:0 (NV12,
 * full range: CoreVideo's 420f, or video range: 420v) or BGRA.
 */
#ifndef CAMERA_ISP_H
#define CAMERA_ISP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../../../userland/userland/src/board/camera.h"

struct isp_stats {
	double          mean[3];        /* R, G, B above black, in 10-bit steps */
	double          spot_green;     /* mean green in the metering window */
	uint32_t        spot_cells;
	double          bright;         /* the level of green that 1 % of the cells are above */
	double          near_white;     /* fraction of samples near the top of the signal range */
	uint32_t        hist[64];       /* green above black, 16 steps a bin */
	uint32_t        cells;
	/*
	 * Red over green and blue over green, lens-shaded, each cell's counted once however bright it is:
	 * the mean of the cells none of whose colours is near white or near black, and of those of them
	 * that are grey or nearly with the white balance as it is.
	 */
	double          grey[2], neutral[2];
	uint32_t        grey_cells, neutral_cells;
	/*
	 * With a tuning's reference lights: how much of the picture is about the grey of each light on their line, by the
	 * light's place on it in steps of 10 mired (a million over the kelvin), whatever the white balance is now.
	 */
	float           light[64], light_all;
	uint32_t        light_cells, light_counted;     /* the cells looked at for it, and those of them near the line */
};

/*
 * Lens shading: a gain for each colour at each point of a grid laid over the sensor (corners on its
 * corners), between the points bilinear. Off until it is given one (isp_lsc_from_flat(), isp_tune()).
 */
#define LSC_W           17
#define LSC_H           13
struct isp_lsc {
	bool            on;
	float           gain[3][LSC_H][LSC_W];
};

/*
 * A camera's colour tuning, as components/camera/tools/camtuning.py makes it out of the camera's tuning file of Android's
 * camera stack: colour matrices and lens shading grids, each per range of the scene's light (a lux
 * index, Qualcomm's measure: higher is darker) and within that per range of the light's colour
 * temperature.
 */
#define TUNE_LIGHTS     6
#define TUNE_CCTS       6
struct isp_tune_set {
	uint32_t        lights;
	struct {
		float           lux_from, lux_to;
		uint32_t        ccts;
		float           cct_from[TUNE_CCTS], cct_to[TUNE_CCTS];
		const float     *v[TUNE_CCTS];  /* a matrix by rows (9), or R, Gr, Gb and B grids (4 x 13 x 17) */
	} light[TUNE_LIGHTS];
};
struct isp_tuning {
	struct isp_tune_set ccm, lsc;
	/*
	 * The white balance's reference lights, from the bluest to the reddest: each as the sensor sees a
	 * grey under it (red over green, blue over green), and the colour temperature its tables are
	 * picked by (components/camera/tools/camtuning.py). Between them, the line the white balance keeps to.
	 */
	uint32_t        refs;
	float           ref[16][3];
	void            *file;
};

struct isp {
	float           wb[3];          /* the white balance's gains, green 1 */
	bool            wb_settled;     /* the white balance is where the last measurement has it */
	float           lux;            /* the scene's lux index (0 and under: daylight; the darker the more); NAN: not known */
	bool            wb_locked;      /* ... and is to stay as it is (LockAWBNow) */
	/* after another lens: what that one last had of each light (isp_stats' light[], of 1 together), how much it counts beside this
	 * one's own 1 (0: there is none), and the lux index with it */
	float           around, around_light[64], around_lux;
	float           digital;        /* more gain, for what AE cannot reach with the sensor's: the one of the frame in hand (isp_exposed()) */
	float           zoom;           /* the picture is the middle 1/zoom of the sensor each way (1: the whole of it) */
	float           zoomed;         /* a photograph: so much of its zoom is made already, and is not in zoom (0: none) */
	float           area[4];        /* where the frame is on the sensor (a mode for video has a part of it): from u, v, by u, v */
	bool            shading_turned; /* the tuning's lens shading is for the picture half round (the sensor turns it itself) */
	bool            turned;         /* the picture turned half round (a sensor mounted the other way up) */
	bool            fit_preview;    /* preserve the sensor's aspect before the display scaler */
	float           ccm[3][3];      /* the colour matrix, camera RGB (white balanced) to linear sRGB; rows sum to 1 */
	struct isp_lsc  lsc;
	float           headroom;       /* how much brighter than SDR's white the picture's brightest is (HDR; 1: no more): so much less
	                                 * is every exposure, and HLG's curve has its white where it belongs */
	bool            anew;           /* it is another one than the frames in hand have: AE goes there at once */
	uint16_t        preview_linear[256]; /* full-range preview luma converted to the meter's linear scale */
	uint16_t        preview_hlg[256];       /* and the upper 8 bits of an HDR one */
	uint8_t         gamma[4096];    /* linear (959 above black is 3836) to 8 bits, sRGB's curve */
	uint32_t        asked_lines, asked_gain, asked_frame_lines, asked_digital;      /* what was asked for last (digital: 4096 for 1) */
	uint64_t        asked_sequence; /* which frame prompted the request */
	bool            asked;
	float           exposure_bias;  /* compensation in stops */
	uint32_t        max_frame_lines;        /* the longest frame AE may ask for (0: twice the shortest) */
	uint32_t        min_frame_lines;        /* the shortest (0, or less than the sensor's: the sensor's) */
	struct isp_tuning *tuning;              /* isp_load_tuning()'s, or none */
};

void isp_init(struct isp *isp);
/* the white balance for a light of that colour temperature (isp_cct()'s of another sensor under the same light) */
void isp_light(struct isp *isp, float cct);
/*
 * Whether a frame's header is one these functions can read within its lines: RAW10 (format 1), at least 4x4
 * pixels, and each line at least the five bytes of every four pixels long. What the kernel's header says is to
 * be checked with this before a frame is handed to any of them.
 */
bool isp_frame_readable(const struct hakios_camera_frame *f);
/*
 * How sharp the picture is in a part of the frame (fractions of it, x0 < x1, y0 < y1): the squares of
 * green's steps between neighbouring blocks of 4x4 cells, over green's level squared -- higher is sharper,
 * the same scene at any exposure the same; and green's mean level there (level, may be NULL).
 */
float isp_sharpness(const struct hakios_camera_frame *f, const uint8_t *raw, float x0, float y0, float x1, float y1, float *level);
/*
 * The same of the IFE's picture (its luma, made linear again; the kernel may have given the middle 16:9 of its lines
 * alone): about the same measure of the same scene, without the RAW10 frame.
 */
float isp_sharpness_preview(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *luma, float x0, float y0,
    float x1, float y1, float *level);
/* the levels, from every 8th cell of every 8th pair of lines (with the processor's lens shading and white balance, if isp) */
void isp_measure(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, const float window[4], struct isp_stats *s);
/* Sample the processed preview. Its levels depend on the IFE tuning. */
void isp_measure_preview(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *luma,
    const float window[4], struct isp_stats *s);
/* Detect overbright processed frames for which the RAW10 preview can retain detail. */
bool isp_preview_overbright(const struct isp_stats *raw, const struct isp_stats *preview, bool using_raw);
/* Each frame, before anything is made of it: the digital gain that goes with its exposure. */
void isp_exposed(struct isp *isp, const struct hakios_camera_frame *f);
/* whether the frame has what was asked for last */
bool isp_arrived(const struct isp *isp, const struct hakios_camera_frame *f);
/* The exposure kept as it is, but for its digital gain: as isp_ae(). */
bool isp_hold(struct isp *isp, const struct hakios_camera_frame *f, float digital, struct hakios_camera_command *c);
/* the exposure for the frames to come: true, and the command filled in, when it should change */
bool isp_ae(struct isp *isp, const struct hakios_camera_frame *f, const struct isp_stats *s, struct hakios_camera_command *c);
/*
 * The white balance: the middle one of the lights the picture's nearly grey parts could be seen under, on the
 * tuning's line of reference lights (daylight's part of it where it is as bright as day: isp->lux); without a tuning,
 * grey world of the nearly grey; `share' of the way there (0 to 1: isp_share()).
 */
void isp_awb(struct isp *isp, const struct isp_stats *s, float share);

/*
 * From one lens to another. The other's picture may be of one thing alone, a brown one as well as a grey one: it keeps to the
 * lights the last one saw, its own counting for 1 beside `weight', until the light is another (isp_around(): the last one's last
 * measurement). And a lamp's grey is not for both where the reference lights have it: the same parts of the scene in both of
 * them tell the other's own (isp_parts() of each; isp_match(): its reference lights by them, `light' being the colour
 * temperature and wb the white balance the last one had. 1: done; -1: the two do not agree on it; 0: too dark still to tell).
 */
#define ISP_PARTS       12
void isp_around(struct isp *isp, const struct isp_stats *s, float weight);
/* red over green and blue over green of the middle 1/narrower of the frame each way, in 4 by 3 parts; 0: too dark or too bright */
void isp_parts(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, float narrower, float parts[ISP_PARTS][2]);
int isp_match(struct isp *isp, float light, const float wb[3], const float last[ISP_PARTS][2], const float own[ISP_PARTS][2], float by[2]);
/* the share of the way a value kept level over `seconds' goes in ns nanoseconds: the same pace however often it is run */
float isp_share(uint64_t ns, float seconds);
/*
 * A picture of the frame, width x height, of the sensor's middle part with the picture's proportions
 * (rows from first_row to end_row only, for doing it in pieces). NV12: y and uv planes, full range (420f) or video
 * range (420v); BGRA: y only.
 */
void isp_render_nv12(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, uint8_t *y, size_t y_stride,
    uint8_t *uv, size_t uv_stride, uint32_t width, uint32_t height, uint32_t first_row, uint32_t end_row, bool video_range);
void isp_render_bgra(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, uint8_t *out, size_t stride,
    uint32_t width, uint32_t height, uint32_t first_row, uint32_t end_row);
/*
 * Every pixel at the sensor's own size (f->width x f->height): the two colours a site does not have
 * from the same colour's sites around it (bilinear); rows from first_row to end_row (even), NV12.
 */
/*
 * A photograph, width x height: every pixel of the sensor's part the picture shows (the zoom's, turned as the
 * moving pictures are) demosaiced as isp_render_full_nv12() does, and scaled to the picture between the
 * two nearest lines and pixels; rows from first_row to end_row (even), NV12.
 */
void isp_render_still_nv12(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, uint8_t *y,
    size_t y_stride, uint8_t *uv, size_t uv_stride, uint32_t width, uint32_t height, uint32_t first_row, uint32_t end_row,
    bool video_range);
void isp_render_full_nv12(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, uint8_t *y, size_t y_stride,
    uint8_t *uv, size_t uv_stride, uint32_t first_row, uint32_t end_row, bool video_range);
/*
 * Lens shading measured from a frame of a flat field (a white sheet held over the lens, evenly lit):
 * each colour's level at each grid point (a block's mean) over the brightest of its own; false if
 * the frame is too dark or clipped for it. min_ratio: the darkest point's level over the brightest's.
 */
bool isp_lsc_from_flat(struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, float *min_ratio);
void isp_set_ccm(struct isp *isp, const float m[9]);
/* the tuning in PATH (components/camera/tools/camtuning.py's) in place of the one there was: false, and none, if it is not one */
bool isp_load_tuning(struct isp *isp, const char *path);

/*
 * The tuning is a reference module's: its lights as this module sees them, red and blue over green each times
 * daylight[]'s (5100 K and bluer) to bulb[]'s (2850 K and redder)
 */
void isp_module_lights(struct isp *isp, const float daylight[2], const float bulb[2]);

/* a tuning's lens shading for a light, as the kernel takes it for the IFE; false: isp has no tuning */
bool isp_shading_table(const struct isp *isp, float lux_index, float cct,
    uint16_t gain[4][HAKIOS_CAMERA_SHADING_H][HAKIOS_CAMERA_SHADING_W]);
/* the colour matrix and lens shading for a scene of this lux index and colour temperature, from the tuning */
void isp_tune(struct isp *isp, float lux_index, float cct);
/* the lens shading made that of a part of the frame: from u, v, by u, v of it (0 to 1) */
void isp_lsc_part(struct isp *isp, const float part[4]);
/* the colour temperature the white balance is at, by the tuning's reference lights (0: there are none) */
float isp_cct(const struct isp *isp);

#endif
