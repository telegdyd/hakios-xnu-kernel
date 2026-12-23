/*
 * hevc_plugin.c: an encoder plug-in of VideoToolbox's, HEVC on the phone's video encoder (hevc_encoder.c).
 *
 * The first time a program asks VideoToolbox for an encoder, or for the list of them, it opens the plug-ins of a list of
 * its own and calls each one's register function. An iPhone's hardware encoders come in that way, and AVFoundation looks
 * for one in the program that writes the movie, not only in mediaplaybackd, which codes it: without one there nebulad
 * ended each time it made a Time-lapse's clip, and nobody could write HEVC. This one has the place of an encoder this
 * identity has not (H264H7): the system image links /System/Library/VideoEncoders/H264H7.videoencoder to it
 * (darwin/tools/mkimage26.py). cameracaptured registers the same encoder itself (inject_capture.c: its movies' frame rate
 * is the camera's).
 */
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern void hakios_register_hevc_encoder(const char *program, void (*log)(const char *, ...));

/* what iris_tiles.c asks of the capture daemon */
bool hakios_save_trace;

uint32_t
hakios_camera_target_fps(void)
{
	return 0;
}

static void
say(const char *format, ...)
{
	char line[320];
	va_list ap;

	va_start(ap, format);
	int n = vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	if (n > 0) {
		write(STDERR_FILENO, line, (size_t)(n < (int)sizeof(line) ? n : (int)sizeof(line) - 1));
	}
}

__attribute__((visibility("default"))) void
H264H7EncoderRegister(void)
{
	const char *program = getprogname();

	if (program == NULL || strcmp(program, "cameracaptured") != 0) {
		hakios_register_hevc_encoder(program != NULL ? program : "?", say);
	}
}
