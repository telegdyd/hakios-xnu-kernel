#ifndef HAKIOS_CAMERA_STILL_H
#define HAKIOS_CAMERA_STILL_H

#include "camera_isp.h"
#include "camera_merge.h"

/*
 * What a photograph needs to go through BPS and IPE (/dev/hakios-icp), whose programs are for one shape of frame, stock's for
 * the main camera: 4000 x 3008, blue first. Another sensor's frame is laid in the middle of one, its edges drawn out to that
 * one's, or its own middle is taken where it is larger.
 */
#define ICP_WIDTH       4000u
#define ICP_HEIGHT      3008u
#define ICP_STRIDE      5040u           /* BPS's own: the kernel copies it whole */
#define ICP_SHADING_W   17
#define ICP_SHADING_H   13

struct icp_place {
	uint32_t        from_x, from_y;         /* the first of the sensor's pixels taken */
	uint32_t        x, y, width, height;    /* where they are in the 4000 x 3008, and how many */
};

/* where f's frame goes; false: it is not one for this (not RAW10, or a mode of another shape than 4:3) */
bool icp_place(const struct hakios_camera_frame *f, struct icp_place *p);
/* the frame laid there: out is ICP_STRIDE by ICP_HEIGHT bytes */
void icp_lay(const struct hakios_camera_frame *f, const struct icp_place *p, const uint8_t *raw, uint8_t *out, merge_each each);
/* isp's lens shading at the points BPS wants it at: R, Gr, Gb and B, 1024 for 1 */
void icp_shading(const struct isp *isp, const struct hakios_camera_frame *f, const struct icp_place *p,
    uint16_t gain[4][ICP_SHADING_H][ICP_SHADING_W]);

/* An NV12 picture made width by height (even), between the four nearest pixels; planes stride apart. */
struct nv12_part {
	const uint8_t   *luma, *chroma;
	size_t          stride;
	uint32_t        width, height;
};
bool nv12_scale(const struct nv12_part *from, uint8_t *luma, uint8_t *chroma, size_t stride, uint32_t width, uint32_t height,
    merge_each each);
/*
 * A part of a picture laid into it as it is, its first pixel at x, y (even), what lies outside of the width by height left
 * out. Before right (below) of `left' (`top'), pixels of the picture, nothing of it is taken, and from there on it comes in
 * over `soft' pixels, over what earlier parts have laid there; 0: it begins there.
 */
struct nv12_seam {
	int32_t         x, y;
	uint32_t        left, top, soft;
};
void nv12_lay(const struct nv12_part *part, const struct nv12_seam *at, uint8_t *luma, uint8_t *chroma, size_t stride,
    uint32_t width, uint32_t height, merge_each each);

#endif
