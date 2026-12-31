/*
 * A face fitted to where its places are in a picture (components/camera/src/camera_fit.c): a made-up one, half an egg with a nose, turned
 * and moved in known ways, seen by a lens as the fit takes it, and what comes back.
 */
#include <assert.h>
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "../components/camera/src/camera_fit.c"

#define ROWS    40
#define COLUMNS (FIT_CORNERS / ROWS)

/* The place names the fit goes by, on the made-up face: millimetres, x to its own left, y up */
static const float NAMED[FIT_ON_IT][2] = {
	/* the eye at the left of the picture is the right one: its outer corner, its inner one, the lids; then the left one's */
	{ -46, 26 }, { -18, 26 }, { -24, 21 }, { -36, 21 }, { -38, 31 }, { -28, 31 }, { -32, 26 },
	{ 46, 26 }, { 18, 26 }, { 24, 21 }, { 36, 21 }, { 28, 31 }, { 38, 31 },
	{ 32, 26 }, { -52, 44 }, { -36, 49 }, { -16, 44 }, { 16, 44 }, { 36, 49 }, { 52, 44 },
	/* the mouth: its right corner, the upper lip's edge, the left corner, the lower lip's edge back */
	{ -24, -40 }, { -14, -34 }, { -10, -33 }, { -4, -31 }, { 0, -32 }, { 4, -31 }, { 10, -33 }, { 14, -34 }, { 24, -40 },
	{ 18, -46 }, { 12, -49 }, { 0, -52 }, { -12, -49 }, { -18, -46 }, { 0, -40 }, { 0, -41 }, { 0, -42 }, { 0, -43 }, { 0, -44 }, { 0, -45 },
	/* the nose: down its ridge, its base, its wings */
	{ 0, 26 }, { 0, 16 }, { 0, 8 }, { 0, -2 }, { 10, -14 }, { 6, -16 }, { 0, -17 }, { -6, -16 }, { -10, -14 }, { 15, -8 }, { -15, -8 },
	{ 16, -4 }, { -16, -4 },
};

static struct fit_mesh mesh;

static float
depth(float x, float y)
{
	const float r = 1 - x * x / (74 * 74) - y * y / (104 * 104), nose = y < 26 && y > -18 ? (26 - y) / 44 : 0;

	return 70 * sqrtf(fmaxf(r, 0)) + 26 * nose * fmaxf(0, 1 - fabsf(x) / 16);
}

static void
make_mesh(void)
{
	for (int c = 0; c < FIT_CORNERS; c++) {
		const float r = (c / COLUMNS + 0.5f) / ROWS, a = (c % COLUMNS) * 2 * (float)M_PI / COLUMNS + (c / COLUMNS % 2) * 0.1f;
		float *to = mesh.corner[c];

		to[0] = 73 * r * cosf(a);
		to[1] = 103 * r * sinf(a);
		to[2] = depth(to[0], to[1]);
	}
	/* each name by the corner nearest to it: the test sees what the mesh has, so where that is matters little */
	for (int n = 0; n < FIT_ON_IT; n++) {
		int nearest = 0;

		for (int c = 1; c < FIT_CORNERS; c++) {
			if (hypotf(mesh.corner[c][0] - NAMED[n][0], mesh.corner[c][1] - NAMED[n][1]) <
			    hypotf(mesh.corner[nearest][0] - NAMED[n][0], mesh.corner[nearest][1] - NAMED[n][1])) {
				nearest = c;
			}
		}
		for (int k = 0; k < 3; k++) {
			mesh.of[n][k] = nearest;
			mesh.part[n][k] = 1 / 3.0f;
		}
	}
}

static void
see(const struct pose *p, const float on[3], float to[2])
{
	float at[3];

	before(p, on, at);
	to[0] = FIT_FAR * at[0] / at[2];
	to[1] = FIT_FAR * at[1] / at[2];
}

static void
see_all(const struct pose *p, const struct pair *with, int count, float (*to)[2])
{
	/* (those the fit does not go by are between their neighbours) */
	for (int i = 0; i < count; i++) {
		const struct pair w = with[i].sure > 0 ? with[i] : with[i > 0 ? i - 1 : i + 1];
		float a[3], b[3], on[3];

		name_place(&mesh, mesh.corner, w.first, a);
		name_place(&mesh, mesh.corner, w.second, b);
		for (int k = 0; k < 3; k++) {
			on[k] = (a[k] + b[k]) / 2;
		}
		see(p, on, to[i]);
	}
}

/* What Vision would find of the face as P has it */
static void
look(const struct pose *p, struct fit_places *seen)
{
	const float centre[3] = { 0, 0, 40 };
	float middle_at[2];

	see_all(p, EYES[0], FIT_EYE, seen->eye[0]);
	see_all(p, EYES[1], FIT_EYE, seen->eye[1]);
	see_all(p, BROWS[0], FIT_BROW, seen->brow[0]);
	see_all(p, BROWS[1], FIT_BROW, seen->brow[1]);
	see_all(p, NOSE, FIT_NOSE, seen->nose);
	see_all(p, RIDGE, FIT_RIDGE, seen->ridge);
	see_all(p, LIPS, FIT_LIPS, seen->lips);
	/* from the temple at the left by the chin to the other, in the way the head is tilted */
	see(p, centre, middle_at);
	const float tilt = atan2f(p->turned[1][0], p->turned[0][0]);

	for (int o = 0; o < FIT_OUTLINE; o++) {
		const float a = tilt + (float)M_PI * (1 - o / (FIT_OUTLINE - 1.0f)), x = cosf(a), y = sinf(a);
		float most = 0;

		for (int c = 0; c < FIT_CORNERS; c++) {
			float at[2];

			see(p, mesh.corner[c], at);
			const float u = at[0] - middle_at[0], v = at[1] - middle_at[1], out = u * x + v * y;

			if (fabsf(u * y - v * x) < 0.1f * out && out > most) {
				most = out;
			}
		}
		seen->outline[o][0] = middle_at[0] + most * x;
		seen->outline[o][1] = middle_at[1] + most * y;
	}
}

int
main(int argc, char **argv)
{
	static const struct {
		const char *name;
		float       yaw, nod, tilt, at[3], wide, high;
	} cases[] = {
		{ "straight", 0, 0, 0, { 0, 0, 600 }, 1, 1 },
		{ "turned", 0.4f, 0.1f, 0, { 60, -40, 800 }, 1, 1 },
		{ "turned_back", -0.4f, -0.15f, 0.1f, { -120, 80, 1200 }, 1, 1 },
		{ "tilted", 0.2f, 0, 0.6f, { 0, 100, 700 }, 1, 1 },
		{ "lying", 0, 0.1f, 1.5f, { 50, 0, 900 }, 1, 1 },
		{ "far", 0.3f, 0, -0.2f, { 300, -400, 2500 }, 1, 1 },
		{ "near", -0.2f, 0.1f, 0, { 10, 20, 320 }, 1, 1 },
		{ "wide", 0.2f, 0, 0, { 0, 0, 700 }, 1.06f, 0.96f },
	};
	static struct fit_places seen;
	static struct fit_face made;

	if (argc < 2) {
		for (size_t k = 0; k < sizeof(cases) / sizeof(cases[0]); k++) {
			puts(cases[k].name);
		}
		puts("no_face");
		return 0;
	}
	make_mesh();
	if (strcmp(argv[1], "no_face") == 0) {
		/* all of it in one place; the mouth over the eyes; and nothing that is a number */
		assert(!fit_face(&mesh, &seen, &made));
		struct pose p = { .turned = { { 1, 0, 0 }, { 0, -1, 0 }, { 0, 0, -1 } }, .at = { 0, 0, 600 }, .wide = 1, .high = 1 };

		look(&p, &seen);
		assert(fit_face(&mesh, &seen, &made));
		for (int i = 0; i < FIT_LIPS; i++) {
			seen.lips[i][1] -= 0.3f;
		}
		assert(!fit_face(&mesh, &seen, &made));
		for (size_t i = 0; i < sizeof(seen) / sizeof(float); i++) {
			(&seen.outline[0][0])[i] = NAN;
		}
		assert(!fit_face(&mesh, &seen, &made));
		puts("camera_fit_test: no_face passed");
		return 0;
	}
	for (size_t k = 0; k < sizeof(cases) / sizeof(cases[0]); k++) {
		if (strcmp(argv[1], cases[k].name) != 0) {
			continue;
		}
		struct pose p = { .turned = { { 1, 0, 0 }, { 0, -1, 0 }, { 0, 0, -1 } }, .wide = cases[k].wide, .high = cases[k].high };
		float off = 0, bent = 0, outline = 0;

		memcpy(p.at, cases[k].at, sizeof(p.at));
		turn_by(p.turned, (float[]){ 0, cases[k].yaw, 0 });
		turn_by(p.turned, (float[]){ cases[k].nod, 0, 0 });
		turn_by(p.turned, (float[]){ 0, 0, cases[k].tilt });
		look(&p, &seen);
		assert(fit_face(&mesh, &seen, &made));

		/* how it is turned, by the angle between the two; how far away; where its places are, and the corners of the mesh */
		float along = 0;

		for (int i = 0; i < 3; i++) {
			for (int j = 0; j < 3; j++) {
				along += made.turned[i][j] * p.turned[i][j];
			}
		}
		const float angle = acosf(fmaxf(-1, fminf(1, (along - 1) / 2))) * 180 / (float)M_PI;
		const float eyes = FIT_FAR * EYES_APART / p.at[2];

		for (int n = 0; n < FIT_ON_IT; n++) {
			float on[3], at[2];

			name_place(&mesh, mesh.corner, n, on);
			see(&p, on, at);
			off = fmaxf(off, hypotf(at[0] - made.name[n][0], at[1] - made.name[n][1]) / eyes);
		}
		for (int c = 0; c < FIT_CORNERS; c++) {
			float at[3], is[2];

			for (int i = 0; i < 3; i++) {
				at[i] = made.at[i];
				for (int j = 0; j < 3; j++) {
					at[i] += made.turned[i][j] * made.corner[c][j];
				}
			}
			see(&p, mesh.corner[c], is);
			bent = fmaxf(bent, hypotf(FIT_FAR * at[0] / at[2] - is[0], FIT_FAR * at[1] / at[2] - is[1]) / eyes);
		}
		outline = hypotf(made.name[FIT_ON_IT + 6][0] - seen.outline[FIT_OUTLINE / 2][0], made.name[FIT_ON_IT + 6][1] - seen.outline[FIT_OUTLINE / 2][1]);
		printf("camera_fit_test: %s: turned %.1f degrees off, %.0f mm away for %.0f; places at most %.3f, corners %.3f of the eyes' distance off\n",
		    argv[1], angle, made.at[2], p.at[2], off, bent);
		assert(angle < 4 && fabsf(made.at[2] - p.at[2]) < 0.07f * p.at[2] && off < 0.05f && bent < 0.15f && outline < 1e-5f);
		return 0;
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 1;
}
