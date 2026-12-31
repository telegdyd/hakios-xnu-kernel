/*
 * A face's shape, from where its eyes, nose and mouth are in a picture. Portrait's Studio and Contour Light need it: they are painted
 * on a face, as a picture is on a mesh, and AppleCVA wants to be told how that lies before the camera. The iPhone's own tracking of
 * faces, which gives that there, is four networks that are in the system for the Neural Engine alone; what is here for any chip is
 * the face it begins with (camera_face.m), and Vision's network for a face's places.
 *
 * First that face is turned and moved, and made wider or longer by a little, until its places lie on those seen. Then it is bent so
 * that they lie there altogether, and its outline on the outline seen.
 */
#include <math.h>
#include <string.h>

#include "camera_fit.h"

#define UNKNOWN         8       /* turned about three axes, moved along three, wider, longer */
#define ROUNDS          14
#define SURE            0.05f   /* how far a place may be from where it is seen, of the distance between the eyes */
#define WIDER           0.06f   /* and how much wider or longer than the mean faces are */
#define FAR_OFF         2.0f    /* (so many times that, and it counts less: one that is wrong is not to turn all of it) */
#define NO_FACE         0.2f
#define EYES_APART      63.4f   /* the mesh's, mm */
#define EYES_TO_MOUTH   66.0f
#define REACH           38.0f   /* what is bent takes what is around it along, mm */
#define STIFF           0.12f
#define BENT_MOST       22.0f   /* mm */

/* The places seen that are places of the mesh's, too: how sure those are, and which (a mean of two, where it has none just there) */
struct pair {
	uint8_t first, second;
	float sure;
};
static const struct pair EYES[2][FIT_EYE] = {
	{ { 0, 0, 1 }, { 4, 4, 0.5f }, { 5, 5, 0.5f }, { 0, 0, 0 }, { 1, 1, 1 }, { 0, 0, 0 }, { 3, 3, 0.5f }, { 2, 2, 0.5f } },
	{ { 8, 8, 1 }, { 0, 0, 0 }, { 12, 12, 0.5f }, { 11, 11, 0.5f }, { 7, 7, 1 }, { 9, 9, 0.5f }, { 10, 10, 0.5f }, { 0, 0, 0 } },
};
static const struct pair BROWS[2][FIT_BROW] = {
	{ { 14, 14, 0.4f }, { 14, 15, 0.4f }, { 15, 16, 0.4f }, { 16, 16, 0.4f } },
	{ { 19, 19, 0.4f }, { 19, 18, 0.4f }, { 18, 17, 0.4f }, { 17, 17, 0.4f } },
};
static const struct pair NOSE[FIT_NOSE] = { { 0, 0, 0 }, { 0, 0, 0 }, { 50, 48, 0.6f }, { 48, 47, 0.6f }, { 46, 46, 0.8f }, { 45, 44, 0.6f },
					    { 44, 49, 0.6f }, { 0, 0, 0 }, { 0, 0, 0 } };
static const struct pair RIDGE[FIT_RIDGE] = { { 40, 40, 0.6f }, { 41, 42, 0.6f }, { 43, 43, 1 } };
static const struct pair LIPS[FIT_LIPS] = { { 21, 22, 0.6f }, { 23, 23, 0.7f }, { 24, 24, 0.7f }, { 25, 25, 0.7f }, { 26, 27, 0.6f }, { 28, 28, 0.8f },
					    { 30, 30, 0.4f }, { 31, 31, 0.4f }, { 32, 32, 0.4f }, { 20, 20, 0.8f } };

#define PLACES  (2 * FIT_EYE + 2 * FIT_BROW + FIT_NOSE + FIT_RIDGE + FIT_LIPS)
struct place {
	float on[3], seen[2], sure;
};
#define KNOTS   (PLACES + FIT_OUTLINE)

struct pose {
	float turned[3][3], at[3], wide, high;
};

static void
name_place(const struct fit_mesh *m, float corner[FIT_CORNERS][3], int name, float to[3])
{
	for (int k = 0; k < 3; k++) {
		to[k] = 0;
		for (int i = 0; i < 3; i++) {
			to[k] += m->part[name][i] * corner[m->of[name][i]][k];
		}
	}
}

static int
pair_up(const struct fit_mesh *m, const struct pair *with, const float (*seen)[2], int count, struct place *to)
{
	int made = 0;

	for (int i = 0; i < count; i++) {
		if (with[i].sure > 0) {
			float a[3], b[3];

			name_place(m, (float (*)[3])m->corner, with[i].first, a);
			name_place(m, (float (*)[3])m->corner, with[i].second, b);
			to[made] = (struct place) { .on = { (a[0] + b[0]) / 2, (a[1] + b[1]) / 2, (a[2] + b[2]) / 2 },
				.seen = { seen[i][0], seen[i][1] }, .sure = with[i].sure };
			made++;
		}
	}
	return made;
}

/* Where a place of the mesh is before the camera */
static void
before(const struct pose *p, const float on[3], float to[3])
{
	const float x = on[0] * p->wide, y = on[1] * p->high, z = on[2];

	for (int k = 0; k < 3; k++) {
		to[k] = p->turned[k][0] * x + p->turned[k][1] * y + p->turned[k][2] * z + p->at[k];
	}
}

/* A symmetric matrix times what is looked for is B: that into B. False: there is none, or many. */
static bool
solve(float *a, float *b, int n, int sides, int row)
{
	for (int j = 0; j < n; j++) {
		float d = a[j * row + j];

		for (int k = 0; k < j; k++) {
			d -= a[j * row + k] * a[j * row + k];
		}
		if (!(d > 1e-9f)) {
			return false;
		}
		a[j * row + j] = d = sqrtf(d);
		for (int i = j + 1; i < n; i++) {
			float s = a[i * row + j];

			for (int k = 0; k < j; k++) {
				s -= a[i * row + k] * a[j * row + k];
			}
			a[i * row + j] = s / d;
		}
	}
	for (int c = 0; c < sides; c++) {
		for (int i = 0; i < n; i++) {
			for (int k = 0; k < i; k++) {
				b[i * sides + c] -= a[i * row + k] * b[k * sides + c];
			}
			b[i * sides + c] /= a[i * row + i];
		}
		for (int i = n - 1; i >= 0; i--) {
			for (int k = i + 1; k < n; k++) {
				b[i * sides + c] -= a[k * row + i] * b[k * sides + c];
			}
			b[i * sides + c] /= a[i * row + i];
		}
	}
	return true;
}

static void
turn_by(float turned[3][3], const float by[3])
{
	const float a = sqrtf(by[0] * by[0] + by[1] * by[1] + by[2] * by[2]), s = a > 1e-6f ? sinf(a) / a : 1,
	    c = a > 1e-6f ? (1 - cosf(a)) / (a * a) : 0.5f, x = by[0], y = by[1], z = by[2];
	const float r[3][3] = { { 1 - c * (y * y + z * z), c * x * y - s * z, c * x * z + s * y },
				{ c * x * y + s * z, 1 - c * (x * x + z * z), c * y * z - s * x },
				{ c * x * z - s * y, c * y * z + s * x, 1 - c * (x * x + y * y) } };
	float was[3][3];

	memcpy(was, turned, sizeof(was));
	for (int i = 0; i < 3; i++) {
		for (int j = 0; j < 3; j++) {
			turned[i][j] = r[i][0] * was[0][j] + r[i][1] * was[1][j] + r[i][2] * was[2][j];
		}
	}
}

/* What is wrong with P, and, with A and B, which way to go from it (Gauss and Newton) */
static float
wrong(const struct pose *p, const struct place *place, int count, float unit, float *a, float *b)
{
	const float too[2] = { (p->wide - 1) / WIDER, (p->high - 1) / WIDER };
	float sum = too[0] * too[0] + too[1] * too[1];

	if (a != NULL) {
		memset(a, 0, UNKNOWN * UNKNOWN * sizeof(*a));
		memset(b, 0, UNKNOWN * sizeof(*b));
		for (int k = 0; k < 2; k++) {
			a[(6 + k) * UNKNOWN + 6 + k] = 1 / (WIDER * WIDER);
			b[6 + k] = -too[k] / WIDER;
		}
	}
	for (int i = 0; i < count; i++) {
		float at[3];

		before(p, place[i].on, at);
		const float z = fmaxf(at[2], 1), u = FIT_FAR * at[0] / z, v = FIT_FAR * at[1] / z, one = place[i].sure / (SURE * unit);
		const float off[2] = { (place[i].seen[0] - u) * one, (place[i].seen[1] - v) * one };
		const float all = sqrtf(off[0] * off[0] + off[1] * off[1]), less = all > FAR_OFF ? FAR_OFF / all : 1;

		sum += less * (2 - less) * all * all;
		if (a != NULL) {
			const float r[3] = { at[0] - p->at[0], at[1] - p->at[1], at[2] - p->at[2] };
			const float x = place[i].on[0], y = place[i].on[1];
			/* by how much it moves (x, y, z) for each of what is not known */
			const float d[UNKNOWN][3] = { { 0, -r[2], r[1] }, { r[2], 0, -r[0] }, { -r[1], r[0], 0 }, { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 },
				{ p->turned[0][0] * x, p->turned[1][0] * x, p->turned[2][0] * x },
				{ p->turned[0][1] * y, p->turned[1][1] * y, p->turned[2][1] * y } };
			float j[2][UNKNOWN];

			for (int k = 0; k < UNKNOWN; k++) {
				j[0][k] = one * (FIT_FAR * d[k][0] - u * d[k][2]) / z;
				j[1][k] = one * (FIT_FAR * d[k][1] - v * d[k][2]) / z;
			}
			for (int k = 0; k < UNKNOWN; k++) {
				b[k] += less * (j[0][k] * off[0] + j[1][k] * off[1]);
				for (int l = 0; l < UNKNOWN; l++) {
					a[k * UNKNOWN + l] += less * (j[0][k] * j[0][l] + j[1][k] * j[1][l]);
				}
			}
		}
	}
	return sum;
}

static float
settle(struct pose *p, const struct place *place, int count, float unit)
{
	float is = wrong(p, place, count, unit, NULL, NULL), hold = 1e-3f;

	for (int round = 0; round < ROUNDS; round++) {
		float a[UNKNOWN * UNKNOWN], b[UNKNOWN];
		struct pose next = *p;

		(void)wrong(p, place, count, unit, a, b);
		for (int k = 0; k < UNKNOWN; k++) {
			a[k * UNKNOWN + k] *= 1 + hold;
		}
		if (!solve(a, b, UNKNOWN, 1, UNKNOWN)) {
			hold *= 10;
			continue;
		}
		turn_by(next.turned, b);
		for (int k = 0; k < 3; k++) {
			next.at[k] += b[3 + k];
		}
		next.wide += b[6];
		next.high += b[7];
		const float then = next.at[2] > 50 ? wrong(&next, place, count, unit, NULL, NULL) : INFINITY;

		if (then < is) {
			const bool enough = is - then < 1e-4f * is;

			*p = next;
			is = then;
			hold = fmaxf(hold / 10, 1e-6f);
			if (enough) {
				break;
			}
		} else {
			hold *= 10;
		}
	}
	return is;
}

static void
middle(const float (*of)[2], int count, float to[2])
{
	to[0] = to[1] = 0;
	for (int i = 0; i < count; i++) {
		to[0] += of[i][0] / count;
		to[1] += of[i][1] / count;
	}
}

/* THERE: the mesh before the camera. By how much each of its corners is to go along and down, so that at the knots it goes by `by'. */
static void
bend(const struct fit_mesh *m, const struct pose *p, float there[FIT_CORNERS][3], float knot[][3], float by[][2], const float *sure, int count)
{
	float a[KNOTS * KNOTS], w[KNOTS][2];

	for (int i = 0; i < count; i++) {
		for (int j = 0; j <= i; j++) {
			const float x = knot[i][0] - knot[j][0], y = knot[i][1] - knot[j][1], z = knot[i][2] - knot[j][2];

			a[i * KNOTS + j] = a[j * KNOTS + i] = expf(-sqrtf(x * x + y * y + z * z) / REACH) + (i == j ? STIFF / sure[i] : 0);
		}
		memcpy(w[i], by[i], sizeof(w[i]));
	}
	if (count == 0 || !solve(a, w[0], count, 2, KNOTS)) {
		count = 0;
	}
	for (int c = 0; c < FIT_CORNERS; c++) {
		before(p, m->corner[c], there[c]);
		for (int i = 0; i < count; i++) {
			const float x = m->corner[c][0] - knot[i][0], y = m->corner[c][1] - knot[i][1], z = m->corner[c][2] - knot[i][2];
			const float near = expf(-sqrtf(x * x + y * y + z * z) / REACH);

			there[c][0] += near * w[i][0];
			there[c][1] += near * w[i][1];
		}
	}
}

bool
fit_face(const struct fit_mesh *m, const struct fit_places *seen, struct fit_face *made)
{
	struct place place[PLACES];
	int count = 0;

	for (int side = 0; side < 2; side++) {
		count += pair_up(m, EYES[side], seen->eye[side], FIT_EYE, place + count);
		count += pair_up(m, BROWS[side], seen->brow[side], FIT_BROW, place + count);
	}
	count += pair_up(m, NOSE, seen->nose, FIT_NOSE, place + count);
	count += pair_up(m, RIDGE, seen->ridge, FIT_RIDGE, place + count);
	count += pair_up(m, LIPS, seen->lips, FIT_LIPS, place + count);

	/* To begin with, as it is by its eyes and its mouth, looking at the camera, and to each side of it */
	float eye[2][2], mouth[2];

	middle(seen->eye[0], FIT_EYE, eye[0]);
	middle(seen->eye[1], FIT_EYE, eye[1]);
	middle(seen->lips, FIT_LIPS, mouth);
	const float along = eye[1][0] - eye[0][0], down = eye[1][1] - eye[0][1], apart = hypotf(along, down);
	const float between[2] = { (eye[0][0] + eye[1][0]) / 2, (eye[0][1] + eye[1][1]) / 2 };
	const float unit = fmaxf(apart, hypotf(mouth[0] - between[0], mouth[1] - between[1]) * EYES_APART / EYES_TO_MOUTH);
	const float tilt = atan2f(down, along), away = FIT_FAR * EYES_APART / unit;
	struct pose best = { .at = { 0 } };
	float least = INFINITY;

	if (!(apart > 1e-4f) || !(unit > 1e-3f)) {
		return false;
	}
	for (int way = -1; way <= 1; way++) {
		struct pose p = { .turned = { { 1, 0, 0 }, { 0, -1, 0 }, { 0, 0, -1 } }, .wide = 1, .high = 1 };
		const float about_y[3] = { 0, way * 0.6f, 0 }, about_z[3] = { 0, 0, tilt }, brow[3] = { 0, 24, 40 };

		turn_by(p.turned, about_y);
		turn_by(p.turned, about_z);
		float is[3];

		before(&p, brow, is);
		p.at[0] = between[0] / FIT_FAR * away - is[0];
		p.at[1] = between[1] / FIT_FAR * away - is[1];
		p.at[2] = away - is[2];
		const float off = settle(&p, place, count, unit);

		if (off < least) {
			least = off;
			best = p;
		}
	}
	/* (one seen from behind is none) */
	made->off = 0;
	float all = 0;

	for (int i = 0; i < count; i++) {
		float at[3];

		before(&best, place[i].on, at);
		made->off += place[i].sure * hypotf(FIT_FAR * at[0] / at[2] - place[i].seen[0], FIT_FAR * at[1] / at[2] - place[i].seen[1]) / unit;
		all += place[i].sure;
	}
	made->off /= all;
	if (!(least < INFINITY) || !(made->off < NO_FACE) || !(best.turned[2][2] < -0.1f)) {
		return false;
	}

	/* Then bent: its places first, and from there, twice, what is its outline as it is seen from here to the one seen */
	float knot[KNOTS][3], by[KNOTS][2], sure[KNOTS], there[FIT_CORNERS][3], centre[3], nose[3];
	int knots = count;

	for (int i = 0; i < count; i++) {
		float at[3];

		before(&best, place[i].on, at);
		memcpy(knot[i], place[i].on, sizeof(knot[i]));
		by[i][0] = fmaxf(-BENT_MOST, fminf(BENT_MOST, place[i].seen[0] * at[2] / FIT_FAR - at[0]));
		by[i][1] = fmaxf(-BENT_MOST, fminf(BENT_MOST, place[i].seen[1] * at[2] / FIT_FAR - at[1]));
		sure[i] = place[i].sure;
	}
	name_place(m, (float (*)[3])m->corner, 42, nose);
	nose[2] = 0;                    /* (from the middle of the head) */
	before(&best, nose, centre);
	for (int round = 0; round < 2; round++) {
		bend(m, &best, there, knot, by, sure, knots);
		int next = count;

		for (int o = 0; o < FIT_OUTLINE; o++) {
			const float cx = FIT_FAR * centre[0] / centre[2], cy = FIT_FAR * centre[1] / centre[2];
			const float x = seen->outline[o][0] - cx, y = seen->outline[o][1] - cy, long_ = hypotf(x, y);
			const float narrow = 0.1f * unit;
			float most = 0;
			int which = -1;

			if (!(long_ > 0)) {
				continue;
			}
			for (int c = 0; c < FIT_CORNERS; c++) {
				const float u = FIT_FAR * there[c][0] / there[c][2] - cx, v = FIT_FAR * there[c][1] / there[c][2] - cy;
				const float out = (u * x + v * y) / long_, beside = fabsf(u * y - v * x) / long_;

				if (beside < narrow && out > most) {
					most = out;
					which = c;
				}
			}
			if (which < 0) {
				continue;
			}
			float at[3];
			const float far = (long_ - most) * there[which][2] / FIT_FAR;

			before(&best, m->corner[which], at);
			memcpy(knot[next], m->corner[which], sizeof(knot[next]));
			by[next][0] = fmaxf(-BENT_MOST, fminf(BENT_MOST, there[which][0] - at[0] + far * x / long_));
			by[next][1] = fmaxf(-BENT_MOST, fminf(BENT_MOST, there[which][1] - at[1] + far * y / long_));
			sure[next++] = 0.5f;
		}
		knots = next;
	}
	bend(m, &best, there, knot, by, sure, knots);

	/* In its own frame again, as AppleCVA takes it, and its places in the picture */
	for (int c = 0; c < FIT_CORNERS; c++) {
		const float d[3] = { there[c][0] - best.at[0], there[c][1] - best.at[1], there[c][2] - best.at[2] };

		for (int k = 0; k < 3; k++) {
			made->corner[c][k] = best.turned[0][k] * d[0] + best.turned[1][k] * d[1] + best.turned[2][k] * d[2];
		}
	}
	memcpy(made->turned, best.turned, sizeof(made->turned));
	memcpy(made->at, best.at, sizeof(made->at));
	for (int n = 0; n < FIT_ON_IT; n++) {
		float at[3];

		name_place(m, there, n, at);
		made->name[n][0] = FIT_FAR * at[0] / at[2];
		made->name[n][1] = FIT_FAR * at[1] / at[2];
	}
	for (int n = FIT_ON_IT; n < FIT_NAMES; n++) {
		/* CheekRight0 to 5 down the left of the picture, the chin, CheekLeft0 to 5 down its right */
		const int i = n - FIT_ON_IT;
		const float o = i <= 6 ? i * 5 / 6.0f : 10 - (i - 7) * 5 / 6.0f, part = o - floorf(o);
		const int first = (int)o, second = first + (first < FIT_OUTLINE - 1);

		for (int k = 0; k < 2; k++) {
			made->name[n][k] = seen->outline[first][k] * (1 - part) + seen->outline[second][k] * part;
		}
	}
	return true;
}
