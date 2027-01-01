#ifndef HAKIOS_CAMERA_BLEND_H
#define HAKIOS_CAMERA_BLEND_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* An NV12 picture as it lies in memory; or, wide, a P010 one: ten bits a sample, the upper ones of sixteen. All of a mix alike. */
struct blend_picture {
	uint8_t         *luma, *chroma;
	uint32_t        width, height, luma_stride, chroma_stride;
	bool            wide;
};

/*
 * How the last lens's picture lies in the next one's. Places are measured from the middle, in widths of the picture: what is
 * at x in the old one is at scale * x + (dx, dy) in the new one. `sure': seen in the pictures, not only reckoned.
 */
struct blend_place {
	float           scale, dx, dy;
	bool            sure;
	float           alike;          /* how well they agree there: 1 the same */
};

/*
 * From the reckoned scale (the lenses' focal lengths and the zoom): looked for around it, in some milliseconds, `apply' calling
 * its function for 0 to n - 1, in any order and at once where it can (NULL: one after another).
 */
typedef void (*blend_apply)(size_t n, void *context, void (*piece)(void *, size_t));
struct blend_place blend_find(const struct blend_picture *from, const struct blend_picture *to, float reckoned, blend_apply apply);

struct blend_mix {
	struct blend_place place;       /* now: with the zoom each of them has */
	float           crop_was, crop; /* what is taken from the middle of the old picture, and of the one made here, to be shown: 1 all */
	float           a, bx, by;      /* the picture made shows at x what the new one has at a * x + b */
	float           old;            /* how much of the old picture: 1 to 0 */
	float           light;          /* the new one's luma above black times this ... */
	float           cb, cr;         /* ... and this added to its chroma (both of 256) */
	int             black;          /* 16 for video range, 0 for full (of 256 as well) */
	bool            fill;           /* there is an old picture, for where the new one, moved over, has nothing */
};

/*
 * The mix for the moment: `t' 1 at the change, 0 when it is over. The new picture shows `more' (mostly 1 and up) than is wanted of it,
 * which leaves room to move it in; further only if `fill' is set, and the old one is there then until it is over. What is shown begins as the old lens last had it, and ends as the new
 * one is to have it, whatever part of the made picture is shown meanwhile.
 */
void blend_ease(struct blend_mix *m, float t, float old, float more);
/* The light and colour the new picture is to be given for what both show to look the same. */
void blend_match(struct blend_mix *m, const struct blend_picture *from, const struct blend_picture *to);
/* Rows [first, end) of the luma (and half as many of the chroma; first and end even). `from' NULL: none of it. */
void blend_rows(const struct blend_mix *m, const struct blend_picture *from, const struct blend_picture *to,
    const struct blend_picture *made, uint32_t first, uint32_t end);

#endif
