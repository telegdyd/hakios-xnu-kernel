/*
 * Somebody's mask moved along with the picture (components/camera/src/camera_follow.c), against pictures made here of a
 * patterned head and shoulders over a patterned room, and the mask they really have in each.
 */
#include <assert.h>
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../components/camera/src/camera_follow.c"

/* the camera's picture lies, whatever stands in it; its mask is upright, four dots by three or three by four */
#define PICTURE_WIDE    1504
#define PICTURE_HIGH    1128
#define MASK_LONG       256
#define MASK_SHORT      192

struct view {
	float   x, y, size;     /* of the person: by how much of the picture's shorter side moved, and how large */
	float   room_x, room_y; /* of the room */
	float   light;
};

static float
pattern(float x, float y, int c)
{
	float v = 0;

	for (int i = 1; i <= 9; i++) {
		v += sinf(x * i * 7.3f + i * i * 1.7f + c) * cosf(y * i * 5.9f + i * 2.3f + c) / sqrtf((float)i);
	}
	return v;
}

/* X and Y are of the upright picture from its middle, its shorter side 1 */
static bool
person(const struct view *v, float *x, float *y)
{
	*x = (*x - v->x) / v->size;
	*y = (*y - 0.03f - v->y) / v->size;
	const float hx = *x / 0.16f, hy = (*y + 0.15f) / 0.2f;

	return hx * hx + hy * hy < 1 || (*y > 0.02f && fabsf(*x) < 0.12f + fminf(*y - 0.02f, 0.15f));
}

static uint8_t
light(const struct view *v, float x, float y)
{
	float px = x, py = y;
	const float l = person(v, &px, &py) ? 130 + 28 * pattern(px * 2, py * 2, 3) : 110 + 28 * pattern((x - v->room_x) * 1.5f, (y - v->room_y) * 1.5f, 0);

	return (uint8_t)fmaxf(0, fminf(255, l * v->light + rand() % 7 - 3));
}

/* as the camera has it, lying, TURN quarters clockwise from upright; and the mask of it, as many dots wide as returned */
static uint32_t
make(const struct view *v, int turn, struct follow_picture *p, uint8_t *mask)
{
	const uint32_t row = PICTURE_WIDE + 64, wide = turn & 1 ? MASK_SHORT : MASK_LONG, high = turn & 1 ? MASK_LONG : MASK_SHORT;
	uint8_t *luma = malloc((size_t)row * PICTURE_HIGH);

	for (uint32_t j = 0; j < PICTURE_HIGH; j++) {
		for (uint32_t i = 0; i < PICTURE_WIDE; i++) {
			const float a = (i + 0.5f - PICTURE_WIDE / 2) / PICTURE_HIGH, b = (j + 0.5f - PICTURE_HIGH / 2) / PICTURE_HIGH;

			luma[(size_t)j * row + i] = turn == 0 ? light(v, a, b) : turn == 1 ? light(v, -b, a) : turn == 2 ? light(v, -a, -b) : light(v, b, -a);
		}
	}
	follow_see(p, luma, row, PICTURE_WIDE, PICTURE_HIGH, turn);
	free(luma);
	for (uint32_t j = 0; mask != NULL && j < high; j++) {
		for (uint32_t i = 0; i < wide; i++) {
			float x = (i + 0.5f - wide / 2.0f) / MASK_SHORT, y = (j + 0.5f - high / 2.0f) / MASK_SHORT;

			mask[j * wide + i] = person(v, &x, &y) ? 255 : 0;
		}
	}
	return wide;
}

/* how much of two masks is the same */
static float
same(const uint8_t *a, const uint8_t *b)
{
	double both = 0, either = 0;

	for (int k = 0; k < MASK_LONG * MASK_SHORT; k++) {
		both += a[k] < b[k] ? a[k] : b[k];
		either += a[k] > b[k] ? a[k] : b[k];
	}
	return either > 0 ? (float)(both / either) : 1;
}

int
main(int argc, char **argv)
{
	static struct follow_picture key, now;
	static uint8_t mask[MASK_LONG * MASK_SHORT], truth[MASK_LONG * MASK_SHORT], made[MASK_LONG * MASK_SHORT];
	static const struct {
		const char      *name;
		struct view     to;
		float           least;  /* of the mask found is where it should be */
	} cases[] = {
		{ "still", { 0, 0, 1, 0, 0, 1 }, 0.999f },
		{ "walking", { 0.12f, 0, 1, 0, 0, 1 }, 0.95f },
		{ "the other way, darker", { -0.12f, 0.03f, 1, 0, 0, 0.9f }, 0.93f },
		{ "the camera turned", { 0.1f, -0.06f, 1, 0.1f, -0.06f, 1 }, 0.95f },
		{ "nearer", { 0, 0, 1.12f, 0, 0, 1 }, 0.92f },
		{ "half out of the picture", { 0.3f, 0, 1, 0, 0, 1 }, 0.85f },
	};
	const struct view from = { 0, 0, 1, 0, 0, 1 };

	static const char *const names[] = { "turned-0", "turned-1", "turned-2", "turned-3", "another-scene" };
	int which = 0;

	if (argc < 2) {
		for (size_t k = 0; k < sizeof(names) / sizeof(names[0]); k++) {
			puts(names[k]);
		}
		return 0;
	}
	while (which < 5 && strcmp(argv[1], names[which]) != 0) {
		which++;
	}
	if (which == 5) {
		fprintf(stderr, "no scenario %s\n", argv[1]);
		return 2;
	}
	if (which < 4) {
		const int turn = which;
		const uint32_t wide = make(&from, turn, &key, mask), high = MASK_LONG * MASK_SHORT / wide;

		assert(key.wide == (turn & 1 ? FOLLOW_SHORT : FOLLOW_LONG) && key.high == (turn & 1 ? FOLLOW_LONG : FOLLOW_SHORT));
		for (size_t k = 0; k < sizeof(cases) / sizeof(cases[0]); k++) {
			struct follow_moved m;

			make(&cases[k].to, turn, &now, truth);
			follow_find(&m, &key, &now, mask, wide, wide, high);
			memset(made, 0xaa, sizeof(made));
			follow_move(&m, mask, made, wide, wide, high);
			printf("turned %d, %s: %.3f of it where it is, %.3f if left; moved %.1f, unlike %.1f\n", turn, cases[k].name, same(made, truth),
			    same(mask, truth), m.most, m.unlike);
			assert(same(made, truth) >= cases[k].least && same(made, truth) >= same(mask, truth));
			assert(k != 0 || (m.most == 0 && memcmp(made, mask, sizeof(mask)) == 0));
			assert(k == 5 || m.unlike < 16);
		}
	}
	/* somebody else, elsewhere: not taken for the same */
	if (which == 4) {
		struct follow_moved m;

		make(&(struct view){ 40, 0, 1, 40, 9, 1 }, 0, &now, NULL);
		make(&from, 0, &key, mask);
		follow_find(&m, &key, &now, mask, MASK_LONG, MASK_LONG, MASK_SHORT);
		printf("another scene: unlike %.1f\n", m.unlike);
		assert(m.unlike > 16);
	}
	/* nobody: nothing moves */
	{
		struct follow_moved m;

		memset(mask, 0, sizeof(mask));
		follow_find(&m, &key, &now, mask, MASK_LONG, MASK_LONG, MASK_SHORT);
		follow_move(&m, mask, made, MASK_LONG, MASK_LONG, MASK_SHORT);
		assert(memcmp(made, mask, sizeof(mask)) == 0);
	}
	puts("camera_follow_test: all passed");
	return 0;
}
