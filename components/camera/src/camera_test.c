/*
 * camera_test: the cameras' frames as a program gets them (cam=5).
 *
 * usage: camera_test raw [FRAMES] [noae] [noawb] [keepraw|full] [ccm M] [sensor N]
 *        camera_test cycle [FRAMES]
       camera_test focus [STEP]
 *        camera_test focus [STEP]
 *        camera_test noise [SENSOR|all]
 *        camera_test exposure [FPS] [FRAMES] [SENSOR]      (FPS 0: as for photographs)
 *        camera_test light [FPS] [CHANGES] [SENSOR]
 *        camera_test lenses [CHANGES] [SENSOR] [SENSOR]
 *   raw: reads FRAMES frames (default 150) from the kernel's /dev/hakios-camera, with src/camera_isp.c's
 *   exposure (unless noae: the kernel's, boot-args cam_shutter and cam_gain) and white balance working
 *   on them, says what came and how fast, and leaves the last one as a picture for the host (xl
 *   camera: logs/, never the repository): one pixel a cell, NV12, or with full every pixel (bilinear
 *   demosaic, at the sensor's size), or with keepraw the frame itself.
 *   With sensor N, another sensor first (its number among the board's camera { } sensor@N); with
 *   noawb, no white balance (gains of 1: for colour bars, whose colours are known); with ccm M, the
 *   colour matrix M (nine numbers, row by row, separated by commas: a check of the matrix's path).
 *   cycle: each of the board's sensors in turn, FRAMES frames each (default 30), the kernel's exposure:
 *   what came of each, and how long the change from one to the next took.
 *   focus: the lens walked from 0 (the furthest) to 1023 in steps of STEP (default 64) and back to the
 *   sharpest, with the exposure working: at each place, two frames later, the frame's focus and the
 *   middle's sharpness (camera_isp.c's isp_sharpness, the middle fifth); a lens that moves changes it.
 *   noise: the sensor's black level and noise in the dark (the lens covered, or a dark room): at the
 *   longest exposure of its usual frame and 1x, 2x, 4x, 8x and its most gain, two frames each: per
 *   site of the 2x2 cell the mean (the black level), the temporal noise (the two frames' difference,
 *   over the square root of 2), the fixed pattern (what is left of the two frames' mean), the rows'
 *   noise (how much whole lines move together); for one sensor or all of them.
 *   exposure: does the back camera keep its pace while its exposure changes? FRAMES frames (default 300) of its 16:9 mode
 *   for FPS (default 60) left alone, then as many with another gain each time the last one arrived: no frame may be
 *   longer than the mode's. Then, by the noise (in the dark) or the light, whether a frame's header tells its own gain.
 *   light: does the digital gain come with the frame that has its exposure? CHANGES times (default 20), a quarter of the gain
 *   and four times the digital gain, and back: the IFE's picture must stay as bright in every frame, and after another mode and back. Needs steady light.
 *   lenses: does a lens that ran beside another begin with the exposure its frames say? CHANGES times (default 8) from one
 *   sensor to the other (0 and 2), another exposure each time: its first frames against others with that same one set anew.
 */
#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdbool.h>
#include <mach/mach_time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include "camera_isp.h"

static double
ms_since(uint64_t then)
{
	static mach_timebase_info_data_t tb;

	if (tb.denom == 0) {
		mach_timebase_info(&tb);
	}
	return (double)(mach_absolute_time() - then) * tb.numer / tb.denom / 1e6;
}

static double
ticks_ms(uint64_t ticks)
{
	static mach_timebase_info_data_t tb;

	if (tb.denom == 0) {
		mach_timebase_info(&tb);
	}
	return (double)ticks * tb.numer / tb.denom / 1e6;
}

/* HAKIOS_CAMERA_SENSOR: the kernel changes to that sensor (its usual mode) before the next frames */
static bool
choose_sensor(int device, unsigned n)
{
	struct hakios_camera_command c = { .command = HAKIOS_CAMERA_SENSOR, .a = n, .b = ~0u };

	if (write(device, &c, sizeof(c)) != (ssize_t)sizeof(c)) {
		if (errno != EINVAL) {
			printf("camera_test: sensor %u cannot be chosen: %s\n", n, strerror(errno));
		}
		return false;
	}
	return true;
}

/* past the board's last sensor: the kernel refuses its number */
static bool
no_such_sensor(void)
{
	return errno == EINVAL;
}

static int
focus_sweep(unsigned step)
{
	struct hakios_camera_frame head, *f;
	struct isp isp;
	struct isp_stats s;
	int device = open(HAKIOS_CAMERA_DEVICE, O_RDWR);
	float best_sharpness = -1, low = 1e30f, high = 0;
	uint32_t best = 0, reported_mismatch = 0;
	ssize_t n;

	if (device < 0) {
		perror("camera_test: " HAKIOS_CAMERA_DEVICE);
		return 1;
	}
	for (int tries = 0; (n = read(device, &head, sizeof(head))) < 0 && errno == EAGAIN && tries < 3; tries++) {
	}
	if (n != (ssize_t)sizeof(head) || memcmp(head.magic, HAKIOS_CAMERA_MAGIC, 8) != 0) {
		perror("camera_test: the first frame's header");
		return 1;
	}
	if (head.focus == HAKIOS_CAMERA_NO_FOCUS) {
		printf("camera_test: focus: the frames say there is no lens motor\n");
		close(device);
		return 1;
	}
	printf("camera_test: focus: the lens starts at %u\n", head.focus);
	size_t bytes = sizeof(head) + (size_t)head.stride * head.height;
	f = malloc(bytes);
	isp_init(&isp);
	/* the exposure first: 30 frames */
	for (int i = 0; i < 30; i++) {
		struct hakios_camera_command c;
		if (read(device, f, bytes) != (ssize_t)bytes) {
			continue;
		}
		isp_measure(&isp, f, (const uint8_t *)f + f->header_bytes, NULL, &s);
		isp_exposed(&isp, f);
		if (isp_ae(&isp, f, &s, &c)) {
			(void)write(device, &c, sizeof(c));
		}
	}
	step = step ? step : 64;
	for (uint32_t at = 0;; at = at + step > 1023 && at != 1023 ? 1023 : at + step) {
		struct hakios_camera_command c = { .command = HAKIOS_CAMERA_FOCUS, .a = at };
		float level = 0, sharpness = 0;
		uint32_t said = 0;

		(void)write(device, &c, sizeof(c));
		for (int i = 0; i < 4; i++) {
			if (read(device, f, bytes) != (ssize_t)bytes) {
				continue;
			}
			said = f->focus;
			if (i >= 2) {
				sharpness += isp_sharpness(f, (const uint8_t *)f + f->header_bytes, 0.4f, 0.4f, 0.6f, 0.6f, &level) / 2;
			}
		}
		if (said != at && reported_mismatch++ < 3) {
			printf("camera_test: focus: asked for %u, the frame says %u\n", at, said);
		}
		printf("camera_test: focus: %4u sharpness %.4f level %.1f\n", at, sharpness, level);
		if (sharpness > best_sharpness) {
			best_sharpness = sharpness;
			best = at;
		}
		low = sharpness < low ? sharpness : low;
		high = sharpness > high ? sharpness : high;
		if (at >= 1023) {
			break;
		}
	}
	/* back down to the sharpest a step at a time */
	for (uint32_t at = 1023; at > best;) {
		at = at - best > step ? at - step : best;
		struct hakios_camera_command c = { .command = HAKIOS_CAMERA_FOCUS, .a = at };
		(void)write(device, &c, sizeof(c));
		(void)read(device, f, bytes);
	}
	for (int i = 0; i < 3; i++) {
		(void)read(device, f, bytes);
	}
	printf("camera_test: focus: sharpest at %u (%.4f; least %.4f, %.1fx), the lens now at %u\n", best, best_sharpness, low,
	    low > 0 ? high / low : 0.0, f->focus);
	free(f);
	close(device);
	return high > low * 1.3f ? 0 : 1;
}

static int
cycle(int frames)
{
	int device = open(HAKIOS_CAMERA_DEVICE, O_RDWR), failures = 0;
	uint8_t *buffer = NULL;
	size_t size = 0;

	if (device < 0) {
		perror("camera_test: " HAKIOS_CAMERA_DEVICE);
		return 1;
	}
	for (unsigned n = 0;; n++) {
		struct hakios_camera_frame head, *f = &head;
		uint64_t asked = mach_absolute_time(), first = 0, last_seq = 0, first_seq = 0;
		int got = 0;
		ssize_t r;

		if (!choose_sensor(device, n)) {
			if (no_such_sensor()) {
				printf("camera_test: %u sensors\n", n);
				break;
			}
			failures++;
			continue;
		}
		for (int tries = 0; (r = read(device, &head, sizeof(head))) < 0 && errno == EAGAIN && tries < 3; tries++) {
		}
		if (r != (ssize_t)sizeof(head) || memcmp(head.magic, HAKIOS_CAMERA_MAGIC, 8) != 0 || head.sensor != n) {
			printf("camera_test: sensor %u: no frames (%s, header of sensor %u)\n", n,
			    r < 0 ? strerror(errno) : "short", r == (ssize_t)sizeof(head) ? head.sensor : 99);
			failures++;
			if (r < 0 && errno == EIO) {
				break;
			}
			continue;
		}
		size_t want = sizeof(head) + (size_t)head.stride * head.height;

		if (head.stride == 0 || head.height == 0 || want <= sizeof(head) || head.height > SIZE_MAX / head.stride) {
			printf("camera_test: sensor %u: a header of %u rows of %u bytes: no picture in that\n", n, head.height, head.stride);
			failures++;
			continue;
		}
		if (want > size) {
			free(buffer);
			buffer = malloc(want);
			size = buffer != NULL ? want : 0;
			if (buffer == NULL) {
				printf("camera_test: no memory for a frame of %zu bytes\n", want);
				failures++;
				break;
			}
		}
		double changed_ms = ms_since(asked);
		struct isp_stats s;

		for (int i = 0; i < frames; i++) {
			r = read(device, buffer, want);
			if (r != (ssize_t)want) {
				printf("camera_test: sensor %u (%.12s): a read gave %zd of %zu bytes (%s)\n", n, head.chip, r, want,
				    r < 0 ? strerror(errno) : "short");
				break;
			}
			f = (struct hakios_camera_frame *)buffer;
			got++;
			first = first ? first : f->time;
			first_seq = first_seq ? first_seq : f->sequence;
			last_seq = f->sequence;
		}
		if (got == 0) {
			failures++;
			continue;
		}
		isp_measure(NULL, f, buffer + f->header_bytes, NULL, &s);
		printf("camera_test: sensor %u (%.12s): %ux%u, stride %u, Bayer %u; the first frame %.0f ms after it was asked "
		    "for; %d frames of %llu in %.2f s (%.1f a second); R %.1f G %.1f B %.1f above black\n", f->sensor, f->chip,
		    f->width, f->height, f->stride, f->bayer, changed_ms, got, last_seq - first_seq + 1, ticks_ms(f->time - first) / 1000,
		    got > 1 ? (got - 1) * 1000.0 / ticks_ms(f->time - first) : 0.0, s.mean[0], s.mean[1], s.mean[2]);
	}
	free(buffer);
	close(device);
	return failures == 0 ? 0 : 1;
}

/* the value of pixel x of line y of a RAW10 frame */
static inline int
raw10(const struct hakios_camera_frame *f, const uint8_t *raw, uint32_t x, uint32_t y)
{
	const uint8_t *g = raw + (size_t)y * f->stride + (size_t)(x >> 2) * 5;

	return g[x & 3] << 2 | (g[4] >> ((x & 3) * 2) & 3);
}

/* the next frame whose exposure is the one asked for (up to 12 tries) */
static bool
read_settled(int device, uint8_t *buffer, size_t bytes, uint32_t lines, uint32_t gain)
{
	for (int tries = 0; tries < 12; tries++) {
		const struct hakios_camera_frame *f = (const void *)buffer;

		if (read(device, buffer, bytes) != (ssize_t)bytes) {
			return false;
		}
		if (f->exposure_lines == lines && f->gain == gain) {
			return true;
		}
	}
	return false;
}

static int
noise_one(int device, unsigned n)
{
	struct hakios_camera_frame head;
	uint8_t *a, *b;
	size_t bytes;
	ssize_t r;

	if (!choose_sensor(device, n)) {
		return no_such_sensor() ? -1 : 1;
	}
	for (int tries = 0; (r = read(device, &head, sizeof(head))) < 0 && errno == EAGAIN && tries < 3; tries++) {
	}
	if (r != (ssize_t)sizeof(head) || head.sensor != n) {
		printf("camera_test: noise: no frames from sensor %u\n", n);
		return 1;
	}
	bytes = sizeof(head) + (size_t)head.stride * head.height;
	a = malloc(bytes);
	b = malloc(bytes);
	uint32_t lines = head.frame_lines_min - head.margin, gains[5] = { 1, 2, 4, 8, 0 };

	printf("camera_test: noise of sensor %u (%.12s): %ux%u, black %u, exposure %.1f ms (%u lines); per site of the cell (R, G1, "
	    "G2, B in its order) the mean, temporal noise, fixed pattern, and the rows' noise, in 10-bit steps\n", n, head.chip,
	    head.width, head.height, head.black, lines * (double)head.line_ns / 1e6, lines);
	for (int k = 0; k < 5; k++) {
		uint32_t gain = gains[k] ? gains[k] * head.gain_unity : head.gain_max;
		struct hakios_camera_command c = { .command = HAKIOS_CAMERA_EXPOSURE, .a = lines, .b = gain, .c = 0 };

		if (gain > head.gain_max) {
			continue;
		}
		if (write(device, &c, sizeof(c)) != (ssize_t)sizeof(c) || !read_settled(device, a, bytes, lines, gain) ||
		    read(device, b, bytes) != (ssize_t)bytes) {
			printf("camera_test: noise: sensor %u at gain %u: no frames with that exposure\n", n, gain);
			continue;
		}
		const struct hakios_camera_frame *f = (const void *)a;
		const uint8_t *ra = a + f->header_bytes, *rb = b + f->header_bytes;
		double sum[4] = { 0 }, sumd2[4] = { 0 }, sumd[4] = { 0 }, summ2[4] = { 0 }, cnt[4] = { 0 };
		double rows = 0, rows2 = 0, nrows = 0;

		for (uint32_t y = 0; y + 1 < f->height; y += 2) {
			double row = 0, rn = 0;

			for (uint32_t x = 0; x + 1 < f->width; x += 8) {
				for (int site = 0; site < 4; site++) {
					uint32_t xx = x + (site & 1), yy = y + (site >> 1);
					int va = raw10(f, ra, xx, yy), vb = raw10(f, rb, xx, yy);
					double m = (va + vb) / 2.0, d = va - vb;

					sum[site] += m;
					summ2[site] += m * m;
					sumd[site] += d;
					sumd2[site] += d * d;
					cnt[site]++;
					row += m;
					rn++;
				}
			}
			row /= rn;
			rows += row;
			rows2 += row * row;
			nrows++;
		}
		char line[300];
		int at = snprintf(line, sizeof(line), "camera_test:   gain %5.2fx:", (double)gain / f->gain_unity);

		for (int site = 0; site < 4; site++) {
			double mean = sum[site] / cnt[site], dmean = sumd[site] / cnt[site];
			double temporal = sqrt(sumd2[site] / cnt[site] - dmean * dmean) / sqrt(2.0);
			double spread = summ2[site] / cnt[site] - mean * mean;      /* the two frames' mean: fixed pattern and temporal / 2 */
			double fixed = spread > temporal * temporal / 2 ? sqrt(spread - temporal * temporal / 2) : 0;

			at += snprintf(line + at, sizeof(line) - (size_t)at, " %.2f/%.2f/%.2f", mean, temporal, fixed);
		}
		double rmean = rows / nrows;

		snprintf(line + at, sizeof(line) - (size_t)at, "; rows %.3f", sqrt(rows2 / nrows - rmean * rmean));
		printf("%s\n", line);
	}
	free(a);
	free(b);
	return 0;
}

static int
noise(const char *which)
{
	int device = open(HAKIOS_CAMERA_DEVICE, O_RDWR), failures = 0;

	if (device < 0) {
		perror("camera_test: " HAKIOS_CAMERA_DEVICE);
		return 1;
	}
	if (strcmp(which, "all") != 0) {
		unsigned n = (unsigned)atoi(which);

		if (noise_one(device, n) != 0) {
			printf("camera_test: noise: sensor %u failed, or the board has none of that number\n", n);
			failures++;
		}
	} else {
		/* every sensor, until the kernel refuses the next number (-1) */
		for (unsigned n = 0;; n++) {
			int result = noise_one(device, n);

			if (result < 0) {
				break;
			}
			failures += result;
		}
	}
	close(device);
	return failures ? 1 : 0;
}

/* A frame's sum of signal and noise above the black level, over some of its pixels: more with a higher gain, light or not. */
static double
frame_level(const struct hakios_camera_frame *f, const uint8_t *raw)
{
	double sum2 = 0, n = 0;

	for (uint32_t y = 0; y + 1 < f->height; y += 32) {
		for (uint32_t x = 0; x + 1 < f->width; x += 16) {
			double v = raw10(f, raw, x, y) - (double)f->black;

			sum2 += v * v;
			n++;
		}
	}
	return sqrt(sum2 / n);
}

/* The next frame's header alone. */
static bool
next_header(int device, struct hakios_camera_frame *f)
{
	struct hakios_camera_read r = { .header = (uintptr_t)f, .header_size = sizeof(*f) };

	return ioctl(device, HAKIOS_CAMERA_READ, &r) == 0;
}

static int
exposure_pace(unsigned fps, int frames, int sensor)
{
	int device = open(HAKIOS_CAMERA_DEVICE, O_RDWR), failures = 0;
	struct hakios_camera_frame head;
	struct hakios_camera_command c = { .command = HAKIOS_CAMERA_FPS, .a = fps, .b = 1 };

	if (device < 0) {
		perror("camera_test: " HAKIOS_CAMERA_DEVICE);
		return 1;
	}
	if (!next_header(device, &head) || !choose_sensor(device, sensor < 0 ? head.darwin_back : (unsigned)sensor) ||
	    (fps != 0 && write(device, &c, sizeof(c)) != (ssize_t)sizeof(c))) {
		printf("camera_test: exposure: no camera, or no mode for %u fps\n", fps);
		close(device);
		return 1;
	}
	/* (the sensor starts again for the mode, and has its own frames' length then) */
	for (int i = 0; i < 90; i++) {
		(void)next_header(device, &head);
	}
	c = (struct hakios_camera_command){ .command = HAKIOS_CAMERA_EXPOSURE, .a = head.frame_lines_min - head.margin,
		.b = 4 * head.gain_unity, .c = head.frame_lines_min };
	(void)write(device, &c, sizeof(c));
	for (int i = 0; i < 10; i++) {
		(void)next_header(device, &head);
	}
	const double usual = (double)head.frame_lines_min * head.line_ns / 1e6;
	const uint32_t lines = head.frame_lines_min - head.margin;

	printf("camera_test: exposure: %.12s %ux%u, frames of %u lines of %u ns, %.3f ms\n", head.chip, head.width, head.height,
	    head.frame_lines_min, head.line_ns, usual);
	for (int changing = 0; changing < 2; changing++) {
		uint64_t first = 0, first_time = 0, last = 0, last_time = 0;
		uint32_t gain = head.gain, asked = 0, step = 0, late = 0, whole = 0, counts[7] = { 0 };
		double longest = 0;

		for (int i = 0; i < frames; i++) {
			if (!next_header(device, &head)) {
				printf("camera_test: exposure: no frame: %s\n", strerror(errno));
				close(device);
				return 1;
			}
			if (first == 0) {
				first = head.sequence;
				first_time = head.time;
			} else {
				double ms = ticks_ms(head.time - last_time), over = ms - (double)(head.sequence - last) * usual;

				longest = ms > longest ? ms : longest;
				late += over > 1;
				counts[over < 0.1 ? 0 : over < 0.5 ? 1 : over < 1 ? 2 : over < 4 ? 3 : over < 10 ? 4 : over < usual ? 5 : 6]++;
				whole += head.sequence - last > 1;
			}
			last = head.sequence;
			last_time = head.time;
			if (changing && (asked == 0 || head.gain == gain)) {
				gain = head.gain_unity * (4 + step++ % 8);
				gain = gain < head.gain_max ? gain : head.gain_max;
				c = (struct hakios_camera_command){ .command = HAKIOS_CAMERA_EXPOSURE, .a = lines, .b = gain, .c = head.frame_lines_min };
				if (write(device, &c, sizeof(c)) == (ssize_t)sizeof(c)) {
					asked++;
				}
			}
		}
		const double mean = ticks_ms(last_time - first_time) / (double)(last - first);
		const bool good = mean < usual * 1.002 && late == 0;

		failures += !good;
		printf("camera_test: exposure: %s: %.3f ms a frame (%.2f fps), %u changes; longer than the mode's by under 0.1 ms: %u, "
		    "0.5: %u, 1: %u, 4: %u, 10: %u, a frame: %u, more: %u; the longest %.1f ms; %u times one not read: %s\n",
		    changing ? "the gain changing" : "left alone", mean, 1000 / mean, asked, counts[0], counts[1], counts[2], counts[3],
		    counts[4], counts[5], counts[6], longest, whole, good ? "PASS" : "FAIL");
	}

	/* which frame is the first with a new gain: its own header's, or another's */
	const size_t bytes = (size_t)head.stride * head.height;
	uint8_t *raw = malloc(bytes);
	int early = 0, late = 0, right = 0;

	for (int round = 0; round < 10 && raw != NULL; round++) {
		const uint32_t to = round & 1 ? head.gain_unity : head.gain_max;
		uint64_t at = 0;
		double level[HAKIOS_CAMERA_PAST_FRAMES];
		uint32_t told[HAKIOS_CAMERA_PAST_FRAMES];
		bool all = true;

		c = (struct hakios_camera_command){ .command = HAKIOS_CAMERA_EXPOSURE, .a = lines, .b = to, .c = head.frame_lines_min };
		if (write(device, &c, sizeof(c)) != (ssize_t)sizeof(c)) {
			break;
		}
		for (int i = 0; i < 20 && at == 0; i++) {
			if (next_header(device, &head) && head.gain == to) {
				at = head.sequence;
			}
		}
		/* (two before it and two after) */
		while (at != 0 && head.sequence < at + 2 && next_header(device, &head)) {
		}
		for (int i = 0; i < HAKIOS_CAMERA_PAST_FRAMES; i++) {
			struct hakios_camera_frame h;
			struct hakios_camera_past past = { .sequence = at - 2 + (uint64_t)i, .header = (uintptr_t)&h,
				.raw = (uintptr_t)raw, .header_size = sizeof(h), .raw_size = (uint32_t)bytes };

			all = all && at != 0 && ioctl(device, HAKIOS_CAMERA_PAST, &past) == 0;
			if (all) {
				level[i] = frame_level(&h, raw);
				told[i] = h.gain;
			}
		}
		if (round > 0 && all) {
			const double middle = sqrt(level[0] * level[4]);
			int first = 0;

			while (first < 4 && (level[first] > middle) != (level[4] > middle)) {
				first++;
			}
			first < 2 ? early++ : first > 2 ? late++ : right++;
			printf("camera_test: exposure: gain %u: headers %u %u %u %u %u, levels %.1f %.1f %.1f %.1f %.1f\n", to, told[0], told[1],
			    told[2], told[3], told[4], level[0], level[1], level[2], level[3], level[4]);
		}
		for (int i = 0; i < 6; i++) {
			(void)next_header(device, &head);
		}
	}
	free(raw);
	failures += early + late != 0 || right == 0;
	printf("camera_test: exposure: the headers' gain is the frame's own %d times, the frame had it earlier %d times, later %d times: %s\n",
	    right, early, late, early + late == 0 && right != 0 ? "PASS" : "FAIL");
	close(device);
	return failures ? 1 : 0;
}

/* The IFE's picture alone: its mean light, gamma undone (959 is white). Under 0: none. */
static double
preview_light(int device, const struct isp *isp, struct hakios_camera_frame *f, uint8_t *picture, size_t bytes)
{
	struct hakios_camera_read r = { .header = (uintptr_t)f, .header_size = sizeof(*f), .preview = (uintptr_t)picture,
		.preview_size = (uint32_t)bytes };
	double sum = 0, n = 0;

	if (ioctl(device, HAKIOS_CAMERA_READ, &r) != 0 || f->preview_width == 0 ||
	    (size_t)f->preview_stride * f->preview_height > bytes || f->preview_format != 0) {
		return -1;
	}
	for (uint32_t y = 0; y < f->preview_height; y += 8) {
		for (uint32_t x = 0; x < f->preview_width; x += 8) {
			sum += isp->preview_linear[picture[(size_t)y * f->preview_stride + x]];
			n++;
		}
	}
	return sum / n;
}

static int
light_pace(unsigned fps, int changes, int sensor)
{
	int device = open(HAKIOS_CAMERA_DEVICE, O_RDWR), seen = 0, wrong = 0, moved = 0;
	const size_t bytes = 4096 * 3072 * 2;
	uint8_t *picture = malloc(bytes);
	struct hakios_camera_command c = { .command = HAKIOS_CAMERA_FPS, .a = fps, .b = 1 };
	struct hakios_camera_frame f;
	struct isp isp;
	double light = 0, worst = 1;
	uint32_t lines, gain;

	if (device < 0 || picture == NULL) {
		perror("camera_test: " HAKIOS_CAMERA_DEVICE);
		return 1;
	}
	isp_init(&isp);
	if (!next_header(device, &f) || !choose_sensor(device, sensor < 0 ? f.darwin_back : (unsigned)sensor) ||
	    (fps != 0 && write(device, &c, sizeof(c)) != (ssize_t)sizeof(c))) {
		printf("camera_test: light: no camera, or no mode for %u fps\n", fps);
		close(device);
		return 1;
	}
	for (int i = 0; i < 60; i++) {
		(void)next_header(device, &f);
	}
	/* an exposure with the picture well between black and white, and a gain that can be had by quarters */
	lines = f.frame_lines_min - f.margin;
	gain = 16 * f.gain_unity < f.gain_max ? 16 * f.gain_unity : f.gain_max;
	for (int i = 0; i < 12; i++) {
		c = (struct hakios_camera_command){ .command = HAKIOS_CAMERA_EXPOSURE, .a = lines, .b = gain, .c = f.frame_lines_min, .d = 4096 };
		(void)write(device, &c, sizeof(c));
		for (int k = 0; k < 8; k++) {
			light = preview_light(device, &isp, &f, picture, bytes);
		}
		if (light < 250) {
			break;
		}
		if (gain > 4 * f.gain_unity) {
			gain /= 2;
		} else {
			lines /= 2;
		}
	}
	printf("camera_test: light: %.12s %ux%u, frames of %u lines of %u ns (%u between two), %u lines at %.1fx: %.1f of 959\n", f.chip,
	    f.width, f.height, f.frame_lines, f.line_ns, f.frame_lines - (f.frame_lines < f.height ? f.frame_lines : f.height), lines,
	    (double)gain / f.gain_unity, light);
	if (light < 5) {
		printf("camera_test: light: FAIL: %s\n", light < 0 ? "no picture of the IFE's" : "too dark to tell");
		close(device);
		return 1;
	}
	for (int change = 0; change < changes; change++) {
		const uint32_t digital = change & 1 ? 4096 : 4 * 4096;
		const double before = light;
		double level[16], around;
		uint32_t has[16];
		int n = 0, after = 0;

		c = (struct hakios_camera_command){ .command = HAKIOS_CAMERA_EXPOSURE, .a = lines, .b = gain * 4096 / digital,
			.c = f.frame_lines_min, .d = digital };
		if (write(device, &c, sizeof(c)) != (ssize_t)sizeof(c)) {
			break;
		}
		while (n < 16 && after < 6) {
			level[n] = preview_light(device, &isp, &f, picture, bytes);
			has[n] = f.digital;
			after += f.digital == digital && f.gain == c.b;
			if (level[n++] < 0) {
				break;
			}
		}
		moved += after == 6;
		light = level[n - 1];
		around = sqrt(before * light);
		for (int i = 0; i < n; i++) {
			const double by = level[i] / around;

			seen++;
			worst = fabs(log(by)) > fabs(log(worst)) ? by : worst;
			if (by < 0.8 || by > 1.25) {
				wrong++;
				printf("camera_test: light: change %d, frame %d of %d (its header: digital %.0fx): %.1f, the others' is %.1f\n", change, i,
				    n, has[i] / 4096.0, level[i], around);
			}
		}
	}
	/* to another mode of the sensor and back: it runs on, and has the digital gain it was given */
	const struct hakios_camera_command other = { .command = HAKIOS_CAMERA_FPS, .a = 30, .b = fps != 30 },
	    back = { .command = HAKIOS_CAMERA_FPS, .a = fps != 0 ? fps : 30, .b = fps != 0 };
	bool kept = true;

	c = (struct hakios_camera_command){ .command = HAKIOS_CAMERA_EXPOSURE, .a = lines, .b = gain / 4, .c = f.frame_lines_min, .d = 4 * 4096 };
	(void)write(device, &c, sizeof(c));
	for (int i = 0; i < 10; i++) {
		light = preview_light(device, &isp, &f, picture, bytes);
	}
	(void)write(device, &other, sizeof(other));
	for (int i = 0; i < 10; i++) {
		(void)next_header(device, &f);
	}
	(void)write(device, &back, sizeof(back));
	for (int i = 0; i < 12; i++) {
		const double now = preview_light(device, &isp, &f, picture, bytes);

		/* (the first ones are still the other mode's) */
		if (i >= 6 && (f.digital != 4 * 4096 || f.gain != c.b || now < 0.9 * light || now > 1.1 * light)) {
			kept = false;
			printf("camera_test: light: back from another mode, its header: %u lines at %.1fx, digital %.2fx: %.1f, before that %.1f: WRONG\n",
			    f.exposure_lines, (double)f.gain / f.gain_unity, f.digital / 4096.0, now, light);
			break;
		}
	}
	free(picture);
	close(device);
	const bool good = wrong == 0 && kept && moved == changes && seen > 6 * changes;
	printf("camera_test: light: %d of %d changes came, %d frames around them, %d not as bright as the others, the worst at %.2f: %s\n",
	    moved, changes, seen, wrong, worst, good ? "PASS" : "FAIL");
	return good ? 0 : 1;
}

static int
lens_pace(int changes, unsigned first, unsigned second)
{
	const unsigned sensors[2] = { first, second };
	const size_t bytes = 4096 * 3072 * 2;
	int device = open(HAKIOS_CAMERA_DEVICE, O_RDWR), wrong = 0, done = 0;
	uint8_t *picture = malloc(bytes);
	struct hakios_camera_command c = { .command = HAKIOS_CAMERA_BESIDE, .a = second };
	struct hakios_camera_frame f;
	struct isp isp;

	if (device < 0 || picture == NULL) {
		perror("camera_test: " HAKIOS_CAMERA_DEVICE);
		return 1;
	}
	isp_init(&isp);
	if (!next_header(device, &f) || !choose_sensor(device, first) || write(device, &c, sizeof(c)) != (ssize_t)sizeof(c)) {
		printf("camera_test: lenses: no camera, or none beside another\n");
		close(device);
		return 1;
	}
	/* an exposure to begin with, of a picture neither black nor white */
	(void)next_header(device, &f);
	c = (struct hakios_camera_command){ .command = HAKIOS_CAMERA_EXPOSURE, .a = f.frame_lines_min - f.margin, .b = 2 * f.gain_unity,
		.c = f.frame_lines_min, .d = 4096 };
	for (int i = 0; i < 12; i++) {
		double light = 0;

		(void)write(device, &c, sizeof(c));
		for (int k = 0; k < 8; k++) {
			light = preview_light(device, &isp, &f, picture, bytes);
		}
		if (light > 300 && c.b > f.gain_unity) {
			c.b /= 2;
		} else if (light > 300) {
			c.a /= 2;
		} else if (light < 80 && c.b < f.gain_max) {
			c.b *= 2;
		} else {
			break;
		}
	}
	for (int change = 0; change <= changes; change++) {
		double began[3], settled = 0;
		struct hakios_camera_frame start;

		for (int i = 0; i < 3; i++) {
			began[i] = preview_light(device, &isp, &f, picture, bytes);
		}
		start = f;
		/* what its frames say, for certain: half of it written, then all of it again */
		c = (struct hakios_camera_command){ .command = HAKIOS_CAMERA_EXPOSURE, .a = start.exposure_lines / 2, .b = start.gain,
			.c = start.frame_lines, .d = start.digital };
		for (int i = 0; i < 2; i++) {
			(void)write(device, &c, sizeof(c));
			c.a = start.exposure_lines;
			for (int k = 0; k < 7; k++) {
				settled = preview_light(device, &isp, &f, picture, bytes);
			}
		}
		if (settled < 5 || settled > 900) {
			printf("camera_test: lenses: FAIL: too %s to tell (%.1f of 959)\n", settled < 5 ? "dark" : "light", settled);
			break;
		}
		if (change > 0) {
			bool good = f.exposure_lines == start.exposure_lines && f.gain == start.gain && f.digital == start.digital;

			for (int i = 0; i < 3; i++) {
				good = good && began[i] > 0.93 * settled && began[i] < 1.07 * settled;
			}
			wrong += !good;
			done++;
			printf("camera_test: lenses: %.12s began with %u lines at %.1fx, digital %.2fx: its first frames %.1f %.1f %.1f, with that %.1f%s\n",
			    f.chip, start.exposure_lines, (double)start.gain / start.gain_unity, start.digital / 4096.0, began[0], began[1], began[2],
			    settled, good ? "" : ": WRONG");
		}
		/*
		 * Another exposure than it began with, for it to be told of when it is the one beside; and time for the other lens to get
		 * its own. (Under 60 frames in all: after those the kernel would learn from exposures that nobody measured.)
		 */
		if (settled < 150) {
			c.b = f.gain * 4 < f.gain_max ? f.gain * 4 : f.gain_max;
		} else if (f.gain >= 4 * f.gain_unity) {
			c.b = f.gain / 4;
		} else {
			c.a = f.exposure_lines / 4;
		}
		c.d = 4096;
		(void)write(device, &c, sizeof(c));
		for (int i = 0; i < 30; i++) {
			(void)next_header(device, &f);
		}
		if (change < changes && !choose_sensor(device, sensors[(change + 1) & 1])) {
			break;
		}
	}
	free(picture);
	close(device);
	printf("camera_test: lenses: %d of %d changes, %d began with another exposure than their frames say: %s\n", done, changes, wrong,
	    wrong == 0 && done == changes ? "PASS" : "FAIL");
	return wrong == 0 && done == changes ? 0 : 1;
}

/* a piece of a picture of every pixel (one of 8 bands of lines, each an even number of them) */
struct full_job {
	const struct isp *isp;
	const struct hakios_camera_frame *f;
	const uint8_t *raw;
	uint8_t *y, *uv;
	uint32_t width;
};

static void
full_piece(void *context, size_t i)
{
	struct full_job *j = context;
	uint32_t rows = (j->f->height / 8 + 1) & ~1u, first = (uint32_t)i * rows, end = i == 7 ? j->f->height : first + rows;

	isp_render_full_nv12(j->isp, j->f, j->raw, j->y, j->width, j->uv, j->width, first, end, false);
}

static float ccm[9] = { 1, 0, 0, 0, 1, 0, 0, 0, 1 };

static int
raw(int frames, bool ae, bool awb, bool keep_raw, bool full, int sensor)
{
	struct hakios_camera_frame head, *f;
	struct isp isp;
	struct isp_stats s;
	uint64_t started = mach_absolute_time(), previous = 0, first_seq = 0;
	size_t bytes;
	int device = open(HAKIOS_CAMERA_DEVICE, O_RDWR), got = 0, failures = 0;
	ssize_t n;

	if (device < 0) {
		perror("camera_test: " HAKIOS_CAMERA_DEVICE);
		return 1;
	}
	if (sensor >= 0 && !choose_sensor(device, (unsigned)sensor)) {
		return 1;
	}
	for (int tries = 0; (n = read(device, &head, sizeof(head))) < 0 && errno == EAGAIN && tries < 3; tries++) {
	}
	if (n != (ssize_t)sizeof(head) || memcmp(head.magic, HAKIOS_CAMERA_MAGIC, 8) != 0) {
		perror("camera_test: the first frame's header");
		return 1;
	}
	printf("camera_test: the first frame after %.0f ms: %ux%u, stride %u, Bayer %u, black %u, %u lines of %u ns a frame "
	    "(%.2f frames/s at the shortest), exposure %u lines, gain %u (%u is 1x)\n", ms_since(started), head.width, head.height,
	    head.stride, head.bayer, head.black, head.frame_lines_min, head.line_ns, 1e9 / ((double)head.frame_lines_min * head.line_ns),
	    head.exposure_lines, head.gain, head.gain_unity);
	bytes = sizeof(head) + (size_t)head.stride * head.height;
	f = malloc(bytes);
	if (f == NULL) {
		printf("camera_test: no memory for a frame of %zu bytes\n", bytes);
		close(device);
		return 1;
	}
	isp_init(&isp);
	isp_set_ccm(&isp, ccm);
	while (got < frames && failures < 5) {
		struct hakios_camera_command c;
		uint64_t t0 = mach_absolute_time();

		n = read(device, f, bytes);
		if (n != (ssize_t)bytes) {
			printf("camera_test: a read gave %zd of %zu bytes (%s)\n", n, bytes, n < 0 ? strerror(errno) : "short");
			failures++;
			continue;
		}
		double read_ms = ms_since(t0);
		const uint8_t *raw = (const uint8_t *)f + f->header_bytes;

		got++;
		first_seq = first_seq ? first_seq : f->sequence;
		isp_measure(&isp, f, raw, NULL, &s);
		if (awb) {
			isp_awb(&isp, &s, 0.1f);
		}
		isp_exposed(&isp, f);
		if (ae && isp_ae(&isp, f, &s, &c) && write(device, &c, sizeof(c)) != (ssize_t)sizeof(c)) {
			perror("camera_test: the exposure");
		}
		if (got <= 3 || got % 15 == 0) {
			printf("camera_test: frame %llu (%d read): %.1f ms after the last, read in %.1f ms; exposure %.2f ms (%u lines), gain "
			    "%.2fx, digital %.2fx, frame %.1f ms; R %.1f G %.1f B %.1f above black, 1 %% above %.0f; wb %.2f %.2f\n",
			    f->sequence, got, previous ? ticks_ms(f->time - previous) : 0.0, read_ms,
			    f->exposure_lines * (double)f->line_ns / 1e6, f->exposure_lines, (double)f->gain / f->gain_unity, isp.digital,
			    f->frame_lines * (double)f->line_ns / 1e6, s.mean[0], s.mean[1], s.mean[2], s.bright, isp.wb[0], isp.wb[2]);
		}
		previous = f->time;
	}
	if (got == 0) {
		free(f);
		close(device);
		return 1;
	}
	printf("camera_test: %d frames of %llu (%llu skipped) in %.1f s\n", got, f->sequence - first_seq + 1,
	    f->sequence - first_seq + 1 - got, ms_since(started) / 1000);

	if (keep_raw) {
		struct hakios_camera_command *k = (struct hakios_camera_command *)((uint8_t *)f + f->header_bytes) - 1;
		uint32_t frame_bytes = f->stride * f->height, w = f->width, h = f->height, stride = f->stride;

		/* (the command goes over the end of the header, just before the frame's bytes) */
		memset(k, 0, sizeof(*k));
		k->command = HAKIOS_CAMERA_KEEP;
		k->bytes = frame_bytes;
		k->a = w;
		k->b = h;
		k->c = stride;
		k->d = 1;
		if (write(device, k, sizeof(*k) + frame_bytes) != (ssize_t)(sizeof(*k) + frame_bytes)) {
			perror("camera_test: the frame for the host");
		} else {
			printf("camera_test: the frame (RAW10) is the host's (the first generation's xl camera)\n");
		}
		close(device);
		return 0;
	}
	/* the last one, as a picture for the host: one pixel per cell, or every pixel; NV12 */
	uint32_t w = full ? f->width : f->width / 2, h = full ? f->height : f->height / 2;
	size_t picture = (size_t)w * h * 3 / 2;
	struct hakios_camera_command *keep = malloc(sizeof(*keep) + picture);
	uint8_t *y = (uint8_t *)(keep + 1);
	uint64_t t0 = mach_absolute_time();

	if (full) {
		struct full_job job = { &isp, f, (const uint8_t *)f + f->header_bytes, y, y + (size_t)w * h, w };

		dispatch_apply_f(8, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), &job, full_piece);
	} else {
		isp_render_nv12(&isp, f, (const uint8_t *)f + f->header_bytes, y, w, y + (size_t)w * h, w, w, h, 0, h, false);
	}
	printf("camera_test: the picture (%ux%u NV12%s) made in %.1f ms\n", w, h, full ? ", every pixel" : "", ms_since(t0));
	memset(keep, 0, sizeof(*keep));
	keep->command = HAKIOS_CAMERA_KEEP;
	keep->bytes = (uint32_t)picture;
	keep->a = w;
	keep->b = h;
	keep->c = w;
	keep->d = 2;
	if (write(device, keep, sizeof(*keep) + picture) != (ssize_t)(sizeof(*keep) + picture)) {
		perror("camera_test: the picture for the host");
	} else {
		printf("camera_test: the picture is the host's (the first generation's xl camera)\n");
	}
	close(device);
	return 0;
}

int
main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (argc >= 2 && strcmp(argv[1], "raw") == 0) {
		bool ae = true, awb = true, keep_raw = false, full = false;
		int sensor = -1;

		for (int i = 3; i < argc; i++) {
			ae = ae && strcmp(argv[i], "noae") != 0;
			awb = awb && strcmp(argv[i], "noawb") != 0;
			keep_raw = keep_raw || strcmp(argv[i], "keepraw") == 0;
			full = full || strcmp(argv[i], "full") == 0;
			if (strcmp(argv[i], "ccm") == 0 && i + 1 < argc) {
				const char *at = argv[++i];

				for (int k = 0; k < 9 && at != NULL; k++) {
					ccm[k] = strtof(at, NULL);
					at = strchr(at, ',');
					at = at != NULL ? at + 1 : NULL;
				}
				printf("camera_test: the colour matrix %.2f %.2f %.2f / %.2f %.2f %.2f / %.2f %.2f %.2f\n", ccm[0], ccm[1],
				    ccm[2], ccm[3], ccm[4], ccm[5], ccm[6], ccm[7], ccm[8]);
			}
			if (strcmp(argv[i], "sensor") == 0 && i + 1 < argc) {
				sensor = atoi(argv[++i]);
			}
		}
		return raw(argc >= 3 ? atoi(argv[2]) : 150, ae, awb, keep_raw, full, sensor);
	}
	if (argc >= 2 && strcmp(argv[1], "noise") == 0) {
		return noise(argc >= 3 ? argv[2] : "all");
	}
	if (argc >= 2 && strcmp(argv[1], "exposure") == 0) {
		return exposure_pace(argc >= 3 ? (unsigned)atoi(argv[2]) : 60, argc >= 4 ? atoi(argv[3]) : 300,
		    argc >= 5 ? atoi(argv[4]) : -1);
	}
	if (argc >= 2 && strcmp(argv[1], "light") == 0) {
		return light_pace(argc >= 3 ? (unsigned)atoi(argv[2]) : 0, argc >= 4 ? atoi(argv[3]) : 20, argc >= 5 ? atoi(argv[4]) : -1);
	}
	if (argc >= 2 && strcmp(argv[1], "lenses") == 0) {
		return lens_pace(argc >= 3 ? atoi(argv[2]) : 8, argc >= 4 ? (unsigned)atoi(argv[3]) : 0, argc >= 5 ? (unsigned)atoi(argv[4]) : 2);
	}
	if (argc >= 2 && strcmp(argv[1], "focus") == 0) {
		return focus_sweep(argc >= 3 ? (unsigned)atoi(argv[2]) : 64);
	}
	if (argc >= 2 && strcmp(argv[1], "cycle") == 0) {
		return cycle(argc >= 3 ? atoi(argv[2]) : 30);
	}
	fprintf(stderr, "usage: camera_test raw [FRAMES] [noae] [noawb] [keepraw|full] [ccm M] [sensor N]\n       camera_test cycle [FRAMES]\n       camera_test noise [SENSOR|all]\n       camera_test exposure [FPS] [FRAMES] [SENSOR]\n       camera_test light [FPS] [CHANGES] [SENSOR]\n       camera_test lenses [CHANGES] [SENSOR] [SENSOR]\n");
	return 2;
}
