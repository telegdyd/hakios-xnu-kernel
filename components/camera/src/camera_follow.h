/* The mask of somebody in one picture, moved to where they are in a later one (camera_follow.c) */
#ifndef HAKIOS_CAMERA_FOLLOW_H
#define HAKIOS_CAMERA_FOLLOW_H

#include <stddef.h>
#include <stdint.h>

/*
 * A picture's light, small and upright: 96x128 or 128x96, then half and a quarter of that, each with its edge's dots repeated
 * around it as far as anything is looked for.
 */
#define FOLLOW_LEVELS   3
#define FOLLOW_LONG     128
#define FOLLOW_SHORT    96
#define FOLLOW_ROUND    56
#define FOLLOW_ROW      (FOLLOW_LONG + 2 * FOLLOW_ROUND)
struct follow_picture {
	uint32_t        wide, high;     /* of the largest */
	uint8_t         dot[FOLLOW_LEVELS][FOLLOW_ROW][FOLLOW_ROW];
};

/* By how much what is at a place has moved, in dots of the largest; one for each FOLLOW_BLOCK of them along and down */
#define FOLLOW_BLOCK    8
struct follow_moved {
	uint32_t        wide, high;
	float           x[FOLLOW_LONG / FOLLOW_BLOCK][FOLLOW_LONG / FOLLOW_BLOCK], y[FOLLOW_LONG / FOLLOW_BLOCK][FOLLOW_LONG / FOLLOW_BLOCK];
	float           most;           /* the longest of them; 0: nothing has moved */
	float           unlike;         /* how unlike what the mask has is to where it was found: its mean difference in light, of 255 */
};

/* LUMA, `turn' quarters clockwise from standing upright, as such a picture */
void follow_see(struct follow_picture *p, const uint8_t *luma, size_t row, uint32_t wide, uint32_t high, int turn);
/* Where what MASK has of FROM (upright, rows of `row') is in TO */
void follow_find(struct follow_moved *m, const struct follow_picture *from, const struct follow_picture *to, const uint8_t *mask,
    size_t row, uint32_t wide, uint32_t high);
/* MASK moved so, into MADE, which is as large */
void follow_move(const struct follow_moved *m, const uint8_t *mask, uint8_t *made, size_t row, uint32_t wide, uint32_t high);
/* By how much what was AT a place has, both in parts of the picture */
void follow_way(const struct follow_moved *m, const float at[2], float way[2]);

#endif
