/*
 * iris_tiles.c: Camera.app's HEIC and HEVC on the phone's video encoder (Iris2, /dev/hakios-iris), inside the capture daemon
 * (mediaserverd on 16.5, cameracaptured on 27), and every other program's HEVC movies inside videocodecd.
 *
 * CMPhoto encodes a photo's 4032x3024 primary image through a VideoToolbox tile compression session:
 * 48 tiles of 512x512, each one encodeTile call on the encoder VideoToolbox picked, which is the
 * software HEVC encoder of VCPHEVC.videocodec (hevc_encoder.c). That takes
 * about two seconds of the shutter. Iris2 encodes the same grid in about 0.4 s plus its firmware start.
 *
 * The software encoder stays the encoder. Its class (the CMBaseObject vtable's VTVideoEncoderClass) is
 * copied with separate movie and tile methods. prepareToEncodeTiles notes the session and its size, and encodeTile,
 * at the first tile of a 4032x3024 NV12 image, gives the whole image to Iris2 once, then answers each tile
 * from that stream with VTEncoderSessionEmitEncodedTile. One of 5712x4284 (108 tiles) goes to it in three such grids. Each tile's sample carries a format description
 * made from Iris2's own VPS/SPS/PPS. Anything else (other sizes, the 320x240 thumbnail, other formats,
 * an Iris2 failure at the image's first tile) goes to the software encoder, image by image.
 *
 * VCPHEVC's class, unslid 20F66: +0x88 prepareToEncodeTiles(encoder, session, ?, tile dimensions,
 * specification), +0x98 encodeTile(encoder, request, pixels, origin, dimensions, properties, flags), with
 * each CMVideoDimensions-like pair as one 64-bit argument (width or x low, height or y high).
 */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <IOSurface/IOSurfaceRef.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include "../../../userland/userland/src/board/iris.h"
#include "camera_large.h"

#define CLASS_BYTES     0xb0    /* VCPHEVC's VTVideoEncoderClass, version 3, through completeTiles */
#define PREPARE_TILES   0x88
#define ENCODE_TILE     0x98
#define GRID_X          ((HAKIOS_IRIS_WIDTH + HAKIOS_IRIS_TILE - 1) / HAKIOS_IRIS_TILE)
#define GRID_Y          ((HAKIOS_IRIS_HEIGHT + HAKIOS_IRIS_TILE - 1) / HAKIOS_IRIS_TILE)
#define GRID            (GRID_X * GRID_Y)
/* a photograph of 24 megapixels (camera_large.h): more tiles than Iris2's grid has, so it has them in several */
#define LARGE_WIDTH     HAKIOS_STILL_LARGE_WIDTH
#define LARGE_HEIGHT    HAKIOS_STILL_LARGE_HEIGHT
#define TILES           (((LARGE_WIDTH + HAKIOS_IRIS_TILE - 1) / HAKIOS_IRIS_TILE) * ((LARGE_HEIGHT + HAKIOS_IRIS_TILE - 1) / HAKIOS_IRIS_TILE))
#define SESSIONS        8
#define ENCODER_MALFUNCTION (-12911) /* kVTVideoEncoderMalfunctionErr */

_Static_assert(GRID + 1 == HAKIOS_IRIS_PACKETS, "Iris2 grid");

typedef OSStatus (*prepare_fn)(void *, void *, uint64_t, uint64_t, CFTypeRef);
typedef OSStatus (*encode_fn)(void *, void *, CVPixelBufferRef, uint64_t, uint64_t, CFDictionaryRef, uint32_t *);
typedef OSStatus (*emit_fn)(void *, void *, OSStatus, uint32_t, CMSampleBufferRef);
typedef int (*code_point_fn)(CFStringRef);

struct vtable {
	void *reserved;
	const void *base;
	const void *derived;
};

/* An encoder we wrapped, and the image its session is on. */
struct session {
	void *encoder, *session;
	bool eligible;
	CVPixelBufferRef image;         /* the image whose tiles are being answered, retained */
	bool hardware;
	unsigned width, height, tiles_x, tiles; /* of it */
	unsigned emitted;
	bool done[TILES];
};

static void (*say)(const char *, ...);
extern bool hakios_save_trace;          /* inject_capture.c: cam_save_trace=1 */
static prepare_fn software_prepare;
static encode_fn software_encode;
static emit_fn emit_tile;
static code_point_fn primaries_code, transfer_code, matrix_code;
static struct vtable *wrapped_vtable;
static const void *software_vtable;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct session sessions[SESSIONS];
static unsigned next_session;
static uint8_t *stream;                 /* the last image's Annex B stream, HAKIOS_IRIS_OUTPUT_MAX */
static uint32_t header_bytes;           /* the parameter sets at its start */
static struct { uint32_t at, bytes; } packets[TILES];  /* the image's tiles in it */
static CMVideoFormatDescriptionRef format;
static uint8_t format_header[256];
static size_t format_header_bytes;
static uint32_t format_color;

static struct session *
find(void *encoder)
{
	for (unsigned i = 0; i < SESSIONS; i++) {
		if (sessions[i].encoder == encoder) {
			return &sessions[i];
		}
	}
	return NULL;
}

static OSStatus
wrapped_prepare(void *encoder, void *session, uint64_t codec, uint64_t dimensions, CFTypeRef specification)
{
	OSStatus status = software_prepare(encoder, session, codec, dimensions, specification);
	uint32_t width = (uint32_t)dimensions, height = (uint32_t)(dimensions >> 32);

	pthread_mutex_lock(&lock);
	struct session *s = find(encoder);
	if (s == NULL) {
		s = &sessions[next_session++ % SESSIONS];
	}
	if (s->image != NULL) {
		CFRelease(s->image);
	}
	memset(s, 0, sizeof(*s));
	s->encoder = encoder;
	s->session = session;
	/* The session's dimensions are its tiles'. The image's size is checked at its first tile. */
	s->eligible = status == noErr && width == HAKIOS_IRIS_TILE && height == HAKIOS_IRIS_TILE;
	pthread_mutex_unlock(&lock);
	say("hakios: iris2: tile session of %ux%u tiles: %s (%d)\n", width, height,
	    s->eligible ? "Iris2 when the image allows" : "software", (int)status);
	(void)codec;
	return status;
}

static int
attachment_code(CVPixelBufferRef pixels, CFStringRef key, code_point_fn convert, int otherwise)
{
	CFTypeRef value = CVBufferGetAttachment(pixels, key, NULL);
	int code = value != NULL && CFGetTypeID(value) == CFStringGetTypeID() && convert != NULL ? convert(value) : 0;
	return code > 0 && code < 256 ? code : otherwise;
}

/* A picture's colour as Iris2 signals it: full range or not, and the buffer's code points (HAKIOS_IRIS color_info). */
static uint32_t
signal_color(CVPixelBufferRef pixels, bool full)
{
	return (uint32_t)attachment_code(pixels, kCVImageBufferYCbCrMatrixKey, matrix_code, 2) |
	    (uint32_t)attachment_code(pixels, kCVImageBufferTransferFunctionKey, transfer_code, 2) << 8 |
	    (uint32_t)attachment_code(pixels, kCVImageBufferColorPrimariesKey, primaries_code, 2) << 16 |
	    1u << 24 | (full ? 1u : 0u) << 25 | 5u << 26 | 1u << 29;
}

/* Split Annex B into NAL units: start and length of each, at most max. */
static unsigned
nal_units(const uint8_t *data, size_t bytes, const uint8_t **starts, size_t *lengths, unsigned max)
{
	unsigned count = 0;
	size_t i = 0;

	while (i + 3 <= bytes) {
		if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) {
			if (count > 0) {
				size_t end = i;
				while (end > (size_t)(starts[count - 1] - data) && data[end - 1] == 0) {
					end--;
				}
				lengths[count - 1] = end - (size_t)(starts[count - 1] - data);
			}
			if (count == max) {
				return 0;
			}
			starts[count++] = data + i + 3;
			i += 3;
		} else {
			i++;
		}
	}
	if (count > 0) {
		lengths[count - 1] = bytes - (size_t)(starts[count - 1] - data);
	}
	return count;
}

static bool
make_format(CVPixelBufferRef pixels, uint32_t color)
{
	const uint8_t *header = stream;
	size_t bytes = header_bytes;

	if (format != NULL && bytes == format_header_bytes && color == format_color &&
	    memcmp(header, format_header, bytes) == 0) {
		return true;
	}
	const uint8_t *units[3];
	size_t lengths[3];
	if (bytes > sizeof(format_header) || nal_units(header, bytes, units, lengths, 3) != 3) {
		say("hakios: iris2: unexpected parameter sets (%zu bytes)\n", bytes);
		return false;
	}
	const void *keys[4];
	const void *values[4];
	CFIndex n = 0;
	CFStringRef names[][2] = {
		{ kCVImageBufferColorPrimariesKey, kCMFormatDescriptionExtension_ColorPrimaries },
		{ kCVImageBufferTransferFunctionKey, kCMFormatDescriptionExtension_TransferFunction },
		{ kCVImageBufferYCbCrMatrixKey, kCMFormatDescriptionExtension_YCbCrMatrix },
	};
	for (unsigned i = 0; i < 3; i++) {
		CFTypeRef value = CVBufferGetAttachment(pixels, names[i][0], NULL);
		if (value != NULL) {
			keys[n] = names[i][1];
			values[n++] = value;
		}
	}
	keys[n] = kCMFormatDescriptionExtension_FullRangeVideo;
	values[n++] = (color >> 25) & 1 ? kCFBooleanTrue : kCFBooleanFalse;
	CFDictionaryRef extensions = CFDictionaryCreate(NULL, keys, values, n, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	CMVideoFormatDescriptionRef made = NULL;
	OSStatus status = CMVideoFormatDescriptionCreateFromHEVCParameterSets(NULL, 3, units, lengths, 4, extensions, &made);
	CFRelease(extensions);
	if (status != noErr) {
		say("hakios: iris2: no format description from its parameter sets (%d)\n", (int)status);
		return false;
	}
	if (format != NULL) {
		CFRelease(format);
	}
	format = made;
	memcpy(format_header, header, bytes);
	format_header_bytes = bytes;
	format_color = color;
	return true;
}

/*
 * Tiles from `first' on of a larger image, a grid of them laid side by side: a tile knows nothing of its neighbours, so where
 * it is in the grid does not matter. What the image has not is drawn on from its edge, as Iris2 has it of its own pictures.
 */
static void
lay_grid(uint8_t *grid, unsigned first, const uint8_t *luma, size_t stride, const uint8_t *chroma, size_t stride_uv, unsigned width,
    unsigned height)
{
	const unsigned across = GRID_X * HAKIOS_IRIS_TILE, tiles_x = (width + HAKIOS_IRIS_TILE - 1) / HAKIOS_IRIS_TILE;
	uint8_t *grid_uv = grid + (size_t)across * GRID_Y * HAKIOS_IRIS_TILE;

	for (unsigned i = 0; i < GRID; i++) {
		const unsigned x = (first + i) % tiles_x * HAKIOS_IRIS_TILE, y = (first + i) / tiles_x * HAKIOS_IRIS_TILE;
		const unsigned to_x = i % GRID_X * HAKIOS_IRIS_TILE, to_y = i / GRID_X * HAKIOS_IRIS_TILE;

		if (y >= height) {
			break;          /* (after the last: whatever was there) */
		}
		const unsigned have = width - x < HAKIOS_IRIS_TILE ? width - x : HAKIOS_IRIS_TILE;
		for (unsigned plane = 0; plane < 2; plane++) {
			for (unsigned row = 0; row < HAKIOS_IRIS_TILE >> plane; row++) {
				const unsigned from = (y >> plane) + row < height >> plane ? (y >> plane) + row : (height >> plane) - 1;
				const uint8_t *in = (plane ? chroma + from * stride_uv : luma + from * stride) + x;
				uint8_t *out = (plane ? grid_uv : grid) + ((size_t)(to_y >> plane) + row) * across + to_x;

				memcpy(out, in, have);
				for (unsigned at = have; at < HAKIOS_IRIS_TILE; at++) {
					out[at] = out[at - 1 - plane];
				}
			}
		}
	}
}

/* The whole image to Iris2. Called with the lock held. */
static bool
encode_image(CVPixelBufferRef pixels, unsigned width, unsigned height)
{
	static int device = -1;
	OSType type = CVPixelBufferGetPixelFormatType(pixels);
	bool full = type == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange;

	if ((!full && type != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange) ||
	    CVPixelBufferGetPlaneCount(pixels) != 2) {
		say("hakios: iris2: software for a %zux%zu '%c%c%c%c' image\n", CVPixelBufferGetWidth(pixels),
		    CVPixelBufferGetHeight(pixels), (char)(type >> 24), (char)(type >> 16), (char)(type >> 8), (char)type);
		return false;
	}
	if (stream == NULL && (stream = malloc(HAKIOS_IRIS_OUTPUT_MAX)) == NULL) {
		return false;
	}
	if (device < 0 && (device = open(HAKIOS_IRIS_DEVICE, O_RDWR)) < 0) {
		say("hakios: iris2: software, no %s (%d)\n", HAKIOS_IRIS_DEVICE, errno);
		return false;
	}
	/* Iris2 signals the same colour as the HEIF's colr box. */
	uint32_t color = signal_color(pixels, full);
	if (CVPixelBufferLockBaseAddress(pixels, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) {
		return false;
	}
	const uint8_t *luma = CVPixelBufferGetBaseAddressOfPlane(pixels, 0), *chroma = CVPixelBufferGetBaseAddressOfPlane(pixels, 1);
	const uint32_t stride = (uint32_t)CVPixelBufferGetBytesPerRowOfPlane(pixels, 0);
	const uint32_t stride_uv = (uint32_t)CVPixelBufferGetBytesPerRowOfPlane(pixels, 1);
	const uint64_t started = mach_absolute_time();
	uint64_t on_iris = 0;
	uint32_t total = 0;
	bool made = true;

	const bool large = width != HAKIOS_IRIS_WIDTH;
	const unsigned tiles = ((width + HAKIOS_IRIS_TILE - 1) / HAKIOS_IRIS_TILE) * ((height + HAKIOS_IRIS_TILE - 1) / HAKIOS_IRIS_TILE);
	const unsigned grid_w = GRID_X * HAKIOS_IRIS_TILE, grid_h = GRID_Y * HAKIOS_IRIS_TILE;
	uint8_t *grid = large ? malloc((size_t)grid_w * grid_h * 3 / 2) : NULL;

	made = !large || grid != NULL;
	for (unsigned first = 0; made && first < tiles; first += GRID) {
		struct hakios_iris_still still = {
			.input = (uintptr_t)luma, .input_uv = (uintptr_t)chroma, .stride = stride, .stride_uv = stride_uv, .color_info = color,
			.output = (uintptr_t)stream + total, .capacity = HAKIOS_IRIS_OUTPUT_MAX - total,
		};

		if (large) {
			lay_grid(grid, first, luma, stride, chroma, stride_uv, width, height);
			still.input = (uintptr_t)grid;
			still.input_uv = (uintptr_t)grid + (size_t)grid_w * grid_h;
			still.stride = still.stride_uv = grid_w;
			still.size = grid_w | grid_h << 16;
		}
		if (ioctl(device, HAKIOS_IRIS_ENCODE_STILL, &still) != 0) {
			say("hakios: iris2: software, the encode failed (%d)\n", errno);
			made = false;
			break;
		}
		on_iris += still.elapsed_us;
		uint32_t at = 0;
		for (unsigned i = 0; i < HAKIOS_IRIS_PACKETS; i++) {
			if (still.packet_bytes[i] == 0 || still.packet_bytes[i] > still.bytes - at) {
				say("hakios: iris2: software, packet %u is invalid\n", i);
				made = false;
				break;
			}
			if (i > 0 && first + i - 1 < tiles) {
				packets[first + i - 1].at = total + at;
				packets[first + i - 1].bytes = still.packet_bytes[i];
			}
			at += still.packet_bytes[i];
		}
		if (first == 0) {
			header_bytes = still.packet_bytes[0];
		} else if (made && (still.packet_bytes[0] != header_bytes || memcmp(stream, stream + total, header_bytes) != 0)) {
			/* (one description is for all the picture's tiles) */
			say("hakios: iris2: software, a grid of other parameter sets\n");
			made = false;
		}
		made = made && at == still.bytes;
		total += still.bytes;
	}
	free(grid);
	CVPixelBufferUnlockBaseAddress(pixels, kCVPixelBufferLock_ReadOnly);
	if (!made || !make_format(pixels, color)) {
		return false;
	}
	mach_timebase_info_data_t base;
	mach_timebase_info(&base);
	say("hakios: iris2: %u-byte stream of %ux%u in %u ms (%llu us on Iris2), colour %#x, strides %u/%u\n", total, width, height,
	    (unsigned)((mach_absolute_time() - started) * base.numer / base.denom / 1000000), (unsigned long long)on_iris, color,
	    stride, stride_uv);
	return true;
}

/* VCPHEVC v3: movie prepare, encode and complete precede the tile methods.
 * Keep its pixel buffer negotiation, then choose one codec for the entire movie. */
typedef OSStatus (*movie_prepare_fn)(void *, void *, uint64_t, CFTypeRef);
typedef OSStatus (*movie_encode_fn)(void *, void *, CVPixelBufferRef, CMTime, CMTime, CFDictionaryRef, uint32_t *);
typedef OSStatus (*movie_complete_fn)(void *, void *);
static movie_prepare_fn sw_movie_prepare;
static movie_encode_fn sw_movie_encode;
static movie_complete_fn sw_movie_complete;
static emit_fn emit_frame;
static int device = -1;
static volatile uint32_t movie_active_flag;
extern uint32_t hakios_camera_target_fps(void);         /* (0: not the capture daemon; what the session was told) */

bool
hakios_iris_movie_active(void)
{
	return __atomic_load_n(&movie_active_flag, __ATOMIC_ACQUIRE) != 0;
}
/*
 * Iris2 has up to HAKIOS_IRIS_MOVIE_DEPTH frames at a time and reads each from the picture's own memory. movie_encode
 * hands a picture over and goes back to VideoToolbox at once; movie_collector takes the streams out in order and gives
 * them to the session. The picture is kept until its stream is out, so that its pool does not give the memory again.
 * All of it with the lock held, but for the wait in the kernel and the giving.
 */
static struct {
	void *encoder, *session;
	uint32_t id, frames, whole, width, height;      /* whole: of those frames, the ones that need no other */
	uint32_t fps, bitrate;          /* the session's ExpectedFrameRate and AverageBitRate, 0 not said */
	uint64_t enc_us, enc_max_us;
	unsigned in, taken, done;       /* pictures handed over, streams taken out, streams given to the session */
	bool failed, said_copied;
	uint8_t *data;                  /* the collector's, as `format' */
	CMVideoFormatDescriptionRef format;
	struct movie_picture {
		void *request;
		CVPixelBufferRef pixels;
		CMTime pts, duration;
	} pictures[HAKIOS_IRIS_MOVIE_DEPTH];
} movie;
static pthread_cond_t movie_changed = PTHREAD_COND_INITIALIZER;

/* The kernel's session and the stream's state let go, every frame of it given first. The encoder stays known: a Live
 * Photo's is prepared once, with the camera, and completes its frames after every photograph. */
static void
movie_close(void)
{
	while (movie.done != movie.in) {
		pthread_cond_wait(&movie_changed, &lock);
	}
	if (movie.id) {
		ioctl(device, HAKIOS_IRIS_MOVIE_CLOSE, &movie.id);
		double avg_ms = movie.frames ? (double)movie.enc_us / (double)movie.frames / 1e3 : 0.0;
		double max_ms = (double)movie.enc_max_us / 1e3;
		say("hakios: iris2: movie closed after %u frames, %u of them whole (%ux%u, a frame out avg %.1f ms max %.1f ms after it went in)\n",
		    movie.frames, movie.whole, movie.width, movie.height, avg_ms, max_ms);
	}
	if (movie.format) {
		CFRelease(movie.format);
	}
	free(movie.data);
	movie.data = NULL;
	movie.format = NULL;
	movie.id = movie.frames = movie.whole = 0;
	movie.enc_us = movie.enc_max_us = 0;
	movie.in = movie.taken = movie.done = 0;
	movie.failed = movie.said_copied = false;
	__atomic_store_n(&movie_active_flag, 0, __ATOMIC_RELEASE);
}

static void
movie_release(void)
{
	movie_close();
	memset(&movie, 0, sizeof(movie));
}

static OSStatus
movie_prepare(void *encoder, void *session, uint64_t dimensions, CFTypeRef spec)
{
	OSStatus status = sw_movie_prepare(encoder, session, dimensions, spec);
	uint32_t width = (uint32_t)dimensions, height = (uint32_t)(dimensions >> 32);
	pthread_mutex_lock(&lock);
	if (movie.encoder == encoder) {
		movie_release();
	}
	/* (one movie at a time: while another's pictures are being coded, this one is the software encoder's) */
	if (!status && movie.in == 0 && width >= 640 && width <= 3840 && !(width & 1) &&
	    height >= 480 && height <= 2160 && !(height & 1)) {
		if (movie.encoder) {
			/* Previous encoder was cancelled/invalidated without calling completeFrames. */
			movie_release();
		}
		movie.encoder = encoder;
		movie.session = session;
		movie.width = width;
		movie.height = height;
	}
	pthread_mutex_unlock(&lock);
	say("hakios: iris2: movie prepare %ux%u status %d\n", width, height, (int)status);
	return status;
}

/* A picture to Iris2. */
static bool
movie_hand_over(void *request, CVPixelBufferRef pixels, CMTime pts, CMTime duration, bool key)
{
	OSType type = CVPixelBufferGetPixelFormatType(pixels);
	bool full = type == '420f';             /* (Live Photo's; a recording's are '420v', in HDR 'x420') */
	const bool ten = type == 'x420';
	IOSurfaceRef surface = CVPixelBufferGetIOSurface(pixels);
	if ((type != '420v' && !full && !ten) || surface == NULL || CVPixelBufferGetWidth(pixels) != movie.width ||
	    CVPixelBufferGetHeight(pixels) != movie.height || CVPixelBufferGetPlaneCount(pixels) != 2) {
		say("hakios: iris2: unsupported movie input %#x %zux%zu (expected %ux%u)%s\n", (unsigned)type,
		    CVPixelBufferGetWidth(pixels), CVPixelBufferGetHeight(pixels), movie.width, movie.height,
		    surface == NULL ? ", no surface" : "");
		return false;
	}
	if (device < 0 && (device = open(HAKIOS_IRIS_DEVICE, O_RDWR)) < 0) {
		return false;
	}
	if (movie.data == NULL && (movie.data = malloc(HAKIOS_IRIS_MOVIE_MAX)) == NULL) {
		return false;
	}
	/* (locked: the GPU done with it) */
	if (CVPixelBufferLockBaseAddress(pixels, kCVPixelBufferLock_ReadOnly)) {
		return false;
	}
	__atomic_store_n(&movie_active_flag, 1, __ATOMIC_RELEASE);
	const uint32_t camera_fps = hakios_camera_target_fps();
	struct hakios_iris_movie_in in = {
		.tag = movie.in, .surface = IOSurfaceGetID(surface), .session_id = movie.id,
		.width = movie.width, .height = movie.height, .fps = camera_fps ? camera_fps : movie.fps ? movie.fps : 30u,
		/* (a Live Photo's movie is kept with every photograph: about 3 MB of it, not a recording's rate) */
		.bitrate = camera_fps == 0 ? movie.bitrate : full ? 8000000u : 0, .color_info = full || ten ? signal_color(pixels, full) : 0,
		.key = key,
	};
	int result = ioctl(device, HAKIOS_IRIS_MOVIE_IN, &in);
	int error = errno;
	CVPixelBufferUnlockBaseAddress(pixels, kCVPixelBufferLock_ReadOnly);
	if (result) {
		say("hakios: iris2: movie picture %u (%ux%u) not taken (%d)\n", movie.in, movie.width, movie.height, error);
		return false;
	}
	if (in.copied == HAKIOS_IRIS_MOVIE_COPIED && !movie.said_copied) {
		movie.said_copied = true;
		say("hakios: iris2: %ux%u movie pictures are copied for Iris2 (rows of %zu and %zu bytes)\n", movie.width, movie.height,
		    CVPixelBufferGetBytesPerRowOfPlane(pixels, 0), CVPixelBufferGetBytesPerRowOfPlane(pixels, 1));
	}
	movie.id = in.session_id;
	movie.pictures[movie.in++ % HAKIOS_IRIS_MOVIE_DEPTH] = (struct movie_picture){ request,
	    (CVPixelBufferRef)CFRetain(pixels), pts, duration };
	pthread_cond_broadcast(&movie_changed);
	return true;
}

/* The oldest picture's stream, waited for, as a sample. Only the collector's, without the lock: nothing it reads changes
 * while a picture is out. */
static CMSampleBufferRef
movie_sample(uint32_t tag, CMTime pts, CMTime duration, uint32_t *elapsed_us)
{
	struct hakios_iris_movie_out req = { .session_id = movie.id, .output = (uintptr_t)movie.data,
	    .capacity = HAKIOS_IRIS_MOVIE_MAX };
	if (ioctl(device, HAKIOS_IRIS_MOVIE_OUT, &req) || req.tag != tag) {
		say("hakios: iris2: movie frame %u (%ux%u) failed (%d)\n", tag, movie.width, movie.height, errno);
		return NULL;
	}
	*elapsed_us = req.elapsed_us;
	const uint8_t *units[64], *sets[3] = { NULL };
	size_t lengths[64], sizes[3], bytes = 0;
	unsigned count = nal_units(movie.data, req.bytes, units, lengths, 64);
	bool picture = false, whole = false;
	for (unsigned i = 0; i < count; i++) {
		if (lengths[i] < 2) {
			return NULL;
		}
		unsigned kind = units[i][0] >> 1 & 63;
		if (kind >= 32 && kind <= 34) {
			sets[kind - 32] = units[i];
			sizes[kind - 32] = lengths[i];
			continue;
		}
		picture |= kind <= 31;
		whole |= kind >= 16 && kind <= 23;      /* (IDR, or CRA: with no frames out of order one can begin at either) */
		bytes += 4 + lengths[i];
	}
	if (!picture || count == 64) {
		say("hakios: iris2: movie frame %u (%ux%u): %u units and %s picture in %u bytes\n", tag, movie.width, movie.height,
		    count, picture ? "a" : "no", req.bytes);
		return NULL;
	}
	if (!movie.format && (!sets[0] || !sets[1] || !sets[2] ||
	    CMVideoFormatDescriptionCreateFromHEVCParameterSets(NULL, 3, sets, sizes, 4, NULL, &movie.format))) {
		return NULL;
	}
	if (!tag) {
		CMVideoDimensions size = CMVideoFormatDescriptionGetDimensions(movie.format);
		if (size.width != (int32_t)movie.width || size.height != (int32_t)movie.height) {
			say("hakios: iris2: unexpected HEVC dimensions %dx%d (expected %ux%u)\n",
			    size.width, size.height, movie.width, movie.height);
			return NULL;
		}
	}
	CMBlockBufferRef block = NULL;
	CMSampleBufferRef sample = NULL;
	if (CMBlockBufferCreateWithMemoryBlock(NULL, NULL, bytes, NULL, NULL, 0, bytes,
	    kCMBlockBufferAssureMemoryNowFlag, &block)) {
		return NULL;
	}
	size_t at = 0;
	for (unsigned i = 0; i < count; i++) {
		unsigned kind = units[i][0] >> 1 & 63;
		if (kind >= 32 && kind <= 34) {
			continue;
		}
		uint32_t prefix = CFSwapInt32HostToBig((uint32_t)lengths[i]);
		if (CMBlockBufferReplaceDataBytes(&prefix, block, at, 4) ||
		    CMBlockBufferReplaceDataBytes(units[i], block, at + 4, lengths[i])) {
			CFRelease(block);
			return NULL;
		}
		at += 4 + lengths[i];
	}
	CMSampleTimingInfo timing = { duration, pts, pts };
	OSStatus status = CMSampleBufferCreateReady(NULL, block, movie.format, 1, 1, &timing, 1, &bytes, &sample);
	CFRelease(block);
	if (status) {
		return NULL;
	}
	/* What players, scrubbing and trimming begin at: the whole frames. */
	CFArrayRef all = CMSampleBufferGetSampleAttachmentsArray(sample, true);
	if (all != NULL && CFArrayGetCount(all) == 1) {
		CFMutableDictionaryRef one = (CFMutableDictionaryRef)CFArrayGetValueAtIndex(all, 0);

		if (!whole) {
			CFDictionarySetValue(one, kCMSampleAttachmentKey_NotSync, kCFBooleanTrue);
		}
		CFDictionarySetValue(one, kCMSampleAttachmentKey_DependsOnOthers, whole ? kCFBooleanFalse : kCFBooleanTrue);
	}
	movie.whole += whole;
	return sample;
}

static void *
movie_collector(__attribute__((unused)) void *arg)
{
	pthread_setname_np("hakios.iris2.movie");
	pthread_mutex_lock(&lock);
	for (;;) {
		while (movie.taken == movie.in) {
			pthread_cond_wait(&movie_changed, &lock);
		}
		const uint32_t tag = movie.taken;
		const struct movie_picture p = movie.pictures[tag % HAKIOS_IRIS_MOVIE_DEPTH];
		void *session = movie.session;
		uint32_t us = 0;
		pthread_mutex_unlock(&lock);
		CMSampleBufferRef sample = movie_sample(tag, p.pts, p.duration, &us);
		pthread_mutex_lock(&lock);
		movie.taken++;
		if (sample != NULL) {
			movie.enc_us += us;
			movie.enc_max_us = us > movie.enc_max_us ? us : movie.enc_max_us;
			if (!movie.frames++) {
				say("hakios: iris2: first hardware movie frame\n");
			}
		} else {
			movie.failed = true;
		}
		/* (a movie's first picture that failed is movie_encode's to give to the software encoder) */
		const bool give = sample != NULL || tag != 0;
		pthread_cond_broadcast(&movie_changed);
		pthread_mutex_unlock(&lock);
		if (give) {
			OSStatus status = emit_frame(session, p.request, sample != NULL ? noErr : ENCODER_MALFUNCTION, 0, sample);
			if (status) {
				say("hakios: iris2: movie frame %u not taken by its session (%d)\n", tag, (int)status);
			}
		}
		if (sample != NULL) {
			CFRelease(sample);
		}
		CFRelease(p.pixels);
		pthread_mutex_lock(&lock);
		movie.done++;
		pthread_cond_broadcast(&movie_changed);
	}
	return NULL;
}

static bool
movie_collecting(void)
{
	static bool started;
	pthread_attr_t attr;
	pthread_t thread;

	if (!started && pthread_attr_init(&attr) == 0) {
		pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
		pthread_attr_set_qos_class_np(&attr, QOS_CLASS_USER_INTERACTIVE, 0);
		started = pthread_create(&thread, &attr, movie_collector, NULL) == 0;
		pthread_attr_destroy(&attr);
	}
	return started;
}

/* kVTEncodeFrameOptionKey_ForceKeyFrame */
static bool
wants_key(CFDictionaryRef props)
{
	return props != NULL && CFDictionaryGetValue(props, CFSTR("ForceKeyFrame")) == kCFBooleanTrue;
}

static OSStatus
movie_encode(void *encoder, void *request, CVPixelBufferRef pixels, CMTime pts, CMTime duration,
    CFDictionaryRef props, uint32_t *flags)
{
	pthread_mutex_lock(&lock);
	while (movie.encoder == encoder && !movie.failed && movie.in - movie.taken == HAKIOS_IRIS_MOVIE_DEPTH) {
		pthread_cond_wait(&movie_changed, &lock);
	}
	if (movie.encoder == encoder) {
		const bool first = movie.in == 0;
		if (!movie.failed && pixels && movie_collecting() && movie_hand_over(request, pixels, pts, duration, wants_key(props))) {
			/* (the first is waited for: a movie Iris2 cannot code goes to the software encoder whole) */
			while (first && !movie.frames && !movie.failed) {
				pthread_cond_wait(&movie_changed, &lock);
			}
			if (!first || !movie.failed) {
				pthread_mutex_unlock(&lock);
				if (flags != NULL) {
					*flags = 1;     /* kVTEncodeInfo_Asynchronous */
				}
				return noErr;
			}
		}
		const bool begun = movie.frames != 0;
		movie_release();
		if (begun) {
			pthread_mutex_unlock(&lock);
			return ENCODER_MALFUNCTION;
		}
	}
	pthread_mutex_unlock(&lock);
	return sw_movie_encode(encoder, request, pixels, pts, duration, props, flags);
}

static OSStatus
movie_complete(void *encoder, void *until)
{
	pthread_mutex_lock(&lock);
	if (movie.encoder == encoder) {
		movie_close();
	}
	pthread_mutex_unlock(&lock);
	return sw_movie_complete(encoder, until);
}

/* An encoder that goes, its frames completed or not: none may be given to its session after that. (CMBaseClass: version,
 * storage size, equal, invalidate, finalize, copy description, copy and set property, notification barrier, more.) */
#define BASE_WORDS      10
#define BASE_INVALIDATE 3
#define BASE_FINALIZE   4
static OSStatus (*sw_invalidate)(void *);
static void (*sw_finalize)(void *);

static void
movie_gone(void *encoder)
{
	pthread_mutex_lock(&lock);
	if (movie.encoder == encoder) {
		movie_release();
	}
	pthread_mutex_unlock(&lock);
}

static OSStatus
wrapped_invalidate(void *encoder)
{
	movie_gone(encoder);
	return sw_invalidate(encoder);
}

static void
wrapped_finalize(void *encoder)
{
	movie_gone(encoder);
	if (sw_finalize != NULL) {
		sw_finalize(encoder);
	}
}

/*
 * Properties Apple's hardware encoders have and the software one has not. AVAssetWriterInput refuses a property the encoder
 * does not list, and a program written for an iPhone sets these (a Time-lapse's clip: all four). Listed and taken here;
 * neither encoder does anything with them: how long the movie will be, and limits for the quantizer, which Iris2's rate
 * control keeps in a range of its own.
 */
#define BASE_SET        7
#define COPY_SUPPORTED  4       /* (words of VTVideoEncoderClass) */
#define SET_PROPERTIES  5
static CFStringRef const hardware_only[] = {
	CFSTR("ExpectedDuration"), CFSTR("SourceFrameCount"), CFSTR("MinAllowedFrameQP"), CFSTR("MaxAllowedFrameQP"),
};
#define HARDWARE_ONLY   (sizeof(hardware_only) / sizeof(hardware_only[0]))
static OSStatus (*sw_copy_supported)(void *, CFDictionaryRef *);
static OSStatus (*sw_set_properties)(void *, CFDictionaryRef);
static OSStatus (*sw_set)(void *, CFStringRef, CFTypeRef);

/* one of them that the software encoder does not list itself */
static bool
only_listed(void *encoder, CFStringRef key)
{
	for (unsigned i = 0; key != NULL && i < HARDWARE_ONLY; i++) {
		if (CFEqual(key, hardware_only[i])) {
			CFDictionaryRef supported = NULL;
			const bool lacks = sw_copy_supported != NULL && sw_copy_supported(encoder, &supported) == noErr &&
			    supported != NULL && !CFDictionaryContainsKey(supported, key);

			if (supported != NULL) {
				CFRelease(supported);
			}
			return lacks;
		}
	}
	return false;
}

static OSStatus
wrapped_copy_supported(void *encoder, CFDictionaryRef *supported)
{
	OSStatus status = sw_copy_supported(encoder, supported);

	if (status != noErr || supported == NULL || *supported == NULL) {
		return status;
	}
	const void *keys[] = { CFSTR("PropertyType"), CFSTR("ReadWriteStatus") };
	const void *values[] = { CFSTR("Number"), CFSTR("ReadWrite") };
	CFDictionaryRef about = CFDictionaryCreate(NULL, keys, values, 2, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	CFMutableDictionaryRef more = CFDictionaryCreateMutableCopy(NULL, 0, *supported);

	if (about != NULL && more != NULL) {
		for (unsigned i = 0; i < HARDWARE_ONLY; i++) {
			CFDictionaryAddValue(more, hardware_only[i], about);    /* (not over the encoder's own) */
		}
		CFRelease(*supported);
		*supported = more;
	} else if (more != NULL) {
		CFRelease(more);
	}
	if (about != NULL) {
		CFRelease(about);
	}
	return status;
}

/* What a session is told of its movie, for Iris2. */
static void
movie_told(void *encoder, CFStringRef key, CFTypeRef value)
{
	double n = 0;

	if (key == NULL || value == NULL || CFGetTypeID(value) != CFNumberGetTypeID() ||
	    !CFNumberGetValue(value, kCFNumberDoubleType, &n) || !(n > 0)) {
		return;
	}
	pthread_mutex_lock(&lock);
	if (movie.encoder == encoder && CFEqual(key, CFSTR("ExpectedFrameRate"))) {
		movie.fps = n < 1 ? 1u : n > 240 ? 240u : (uint32_t)(n + 0.5);
	} else if (movie.encoder == encoder && CFEqual(key, CFSTR("AverageBitRate"))) {
		movie.bitrate = n < 500000 ? 500000u : n > 100000000 ? 100000000u : (uint32_t)n;
	}
	pthread_mutex_unlock(&lock);
}

static OSStatus
wrapped_set(void *encoder, CFStringRef key, CFTypeRef value)
{
	movie_told(encoder, key, value);
	return only_listed(encoder, key) ? noErr : sw_set(encoder, key, value);
}

static OSStatus
wrapped_set_properties(void *encoder, CFDictionaryRef properties)
{
	if (properties != NULL) {
		movie_told(encoder, CFSTR("ExpectedFrameRate"), CFDictionaryGetValue(properties, CFSTR("ExpectedFrameRate")));
		movie_told(encoder, CFSTR("AverageBitRate"), CFDictionaryGetValue(properties, CFSTR("AverageBitRate")));
	}
	CFMutableDictionaryRef rest = properties != NULL ? CFDictionaryCreateMutableCopy(NULL, 0, properties) : NULL;

	if (rest == NULL) {
		return sw_set_properties(encoder, properties);
	}
	for (unsigned i = 0; i < HARDWARE_ONLY; i++) {
		if (CFDictionaryContainsKey(rest, hardware_only[i]) && only_listed(encoder, hardware_only[i])) {
			CFDictionaryRemoveValue(rest, hardware_only[i]);
		}
	}
	OSStatus status = sw_set_properties(encoder, rest);
	CFRelease(rest);
	return status;
}

/* One tile of the stream as a sample with four-byte NAL lengths. */
static CMSampleBufferRef
tile_sample(unsigned tile)
{
	const uint8_t *data = stream + packets[tile].at;
	size_t bytes = packets[tile].bytes;
	const uint8_t *units[16];
	size_t lengths[16];
	unsigned count = nal_units(data, bytes, units, lengths, 16);
	size_t size = 0;

	for (unsigned i = 0; i < count; i++) {
		size += 4 + lengths[i];
	}
	CMBlockBufferRef block = NULL;
	CMSampleBufferRef sample = NULL;
	if (count == 0 || CMBlockBufferCreateWithMemoryBlock(NULL, NULL, size, NULL, NULL, 0, size,
	    kCMBlockBufferAssureMemoryNowFlag, &block) != kCMBlockBufferNoErr) {
		return NULL;
	}
	size_t at = 0;
	for (unsigned i = 0; i < count; i++) {
		uint8_t prefix[4] = { (uint8_t)(lengths[i] >> 24), (uint8_t)(lengths[i] >> 16), (uint8_t)(lengths[i] >> 8),
			(uint8_t)lengths[i] };
		CMBlockBufferReplaceDataBytes(prefix, block, at, 4);
		CMBlockBufferReplaceDataBytes(units[i], block, at + 4, lengths[i]);
		at += 4 + lengths[i];
	}
	OSStatus status = CMSampleBufferCreateReady(NULL, block, format, 1, 0, NULL, 1, &size, &sample);
	CFRelease(block);
	return status == noErr ? sample : NULL;
}

/* The valid part of tile t in the image: where it starts and how much of it the image covers. */
static void
tile_area(const struct session *s, unsigned t, unsigned *x, unsigned *y, unsigned *width, unsigned *height)
{
	*x = t % s->tiles_x * HAKIOS_IRIS_TILE;
	*y = t / s->tiles_x * HAKIOS_IRIS_TILE;
	*width = s->width - *x < HAKIOS_IRIS_TILE ? s->width - *x : HAKIOS_IRIS_TILE;
	*height = s->height - *y < HAKIOS_IRIS_TILE ? s->height - *y : HAKIOS_IRIS_TILE;
}

static bool
same_rows(const uint8_t *a, size_t a_stride, const uint8_t *b, size_t b_stride, unsigned width, unsigned height)
{
	const unsigned rows[] = { 0, height / 3, height / 2, height - 1 };
	for (unsigned i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
		if (memcmp(a + rows[i] * a_stride, b + rows[i] * b_stride, width) != 0) {
			return false;
		}
	}
	return true;
}

/*
 * CMPhoto gives an edge tile, which the image covers only in part, as its own padded tile-sized buffer.
 * Which tile it is: the outstanding one whose part of the image it holds. Called with the lock held.
 */
static int
find_padded_tile(struct session *s, CVPixelBufferRef tile)
{
	int found = -1;

	if (CVPixelBufferGetPixelFormatType(tile) != CVPixelBufferGetPixelFormatType(s->image) ||
	    CVPixelBufferGetPlaneCount(tile) != 2 ||
	    CVPixelBufferLockBaseAddress(tile, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) {
		return -1;
	}
	if (CVPixelBufferLockBaseAddress(s->image, kCVPixelBufferLock_ReadOnly) == kCVReturnSuccess) {
		const uint8_t *image[2], *small[2];
		size_t image_stride[2], small_stride[2];
		for (unsigned p = 0; p < 2; p++) {
			image[p] = CVPixelBufferGetBaseAddressOfPlane(s->image, p);
			image_stride[p] = CVPixelBufferGetBytesPerRowOfPlane(s->image, p);
			small[p] = CVPixelBufferGetBaseAddressOfPlane(tile, p);
			small_stride[p] = CVPixelBufferGetBytesPerRowOfPlane(tile, p);
		}
		for (unsigned t = 0; t < s->tiles && found < 0; t++) {
			unsigned x, y, width, height;
			tile_area(s, t, &x, &y, &width, &height);
			if (s->done[t] || (width == HAKIOS_IRIS_TILE && height == HAKIOS_IRIS_TILE)) {
				continue;
			}
			if (same_rows(image[0] + y * image_stride[0] + x, image_stride[0], small[0], small_stride[0], width, height) &&
			    same_rows(image[1] + y / 2 * image_stride[1] + x, image_stride[1], small[1], small_stride[1], width,
			    height / 2)) {
				found = (int)t;
			}
		}
		CVPixelBufferUnlockBaseAddress(s->image, kCVPixelBufferLock_ReadOnly);
	}
	CVPixelBufferUnlockBaseAddress(tile, kCVPixelBufferLock_ReadOnly);
	return found;
}

static void
end_image(struct session *s)
{
	if (s->image != NULL) {
		CFRelease(s->image);
	}
	s->image = NULL;
	s->hardware = false;
	s->emitted = 0;
	memset(s->done, 0, sizeof(s->done));
}

static OSStatus
wrapped_encode(void *encoder, void *request, CVPixelBufferRef pixels, uint64_t origin, uint64_t dimensions,
    CFDictionaryRef properties, uint32_t *flags)
{
	uint32_t x = (uint32_t)origin, y = (uint32_t)(origin >> 32);
	uint32_t width = (uint32_t)dimensions, height = (uint32_t)(dimensions >> 32);
	int tile = -1;

	pthread_mutex_lock(&lock);
	struct session *s = find(encoder);
	if (s == NULL || !s->eligible || pixels == NULL) {
		pthread_mutex_unlock(&lock);
		if (!hakios_save_trace) {
			return software_encode(encoder, request, pixels, origin, dimensions, properties, flags);
		}
		/* cam_save_trace=1: how long software takes over what is left to it (the thumbnail) */
		uint64_t started = mach_absolute_time();
		OSStatus status = software_encode(encoder, request, pixels, origin, dimensions, properties, flags);
		mach_timebase_info_data_t base;
		mach_timebase_info(&base);
		say("hakios: iris2: software tile at %u,%u size %ux%u of a %zux%zu buffer in %llu us (%d)\n", x, y, width, height,
		    pixels != NULL ? CVPixelBufferGetWidth(pixels) : 0, pixels != NULL ? CVPixelBufferGetHeight(pixels) : 0,
		    (unsigned long long)((mach_absolute_time() - started) * base.numer / base.denom / 1000), (int)status);
		return status;
	}
	const size_t across = CVPixelBufferGetWidth(pixels), down = CVPixelBufferGetHeight(pixels);
	bool whole = (across == HAKIOS_IRIS_WIDTH && down == HAKIOS_IRIS_HEIGHT) || (across == LARGE_WIDTH && down == LARGE_HEIGHT);
	if (whole && pixels != s->image) {
		end_image(s);
		s->image = (CVPixelBufferRef)CFRetain(pixels);
		s->width = (unsigned)across;
		s->height = (unsigned)down;
		s->tiles_x = (s->width + HAKIOS_IRIS_TILE - 1) / HAKIOS_IRIS_TILE;
		s->tiles = s->tiles_x * ((s->height + HAKIOS_IRIS_TILE - 1) / HAKIOS_IRIS_TILE);
		s->hardware = encode_image(pixels, s->width, s->height);
	}
	if (s->hardware && pixels == s->image) {
		/* A tile inside the image. */
		unsigned t = y / HAKIOS_IRIS_TILE * s->tiles_x + x / HAKIOS_IRIS_TILE;
		if (x % HAKIOS_IRIS_TILE == 0 && y % HAKIOS_IRIS_TILE == 0 && x < s->width && y < s->height &&
		    width == HAKIOS_IRIS_TILE && height == HAKIOS_IRIS_TILE && !s->done[t]) {
			tile = (int)t;
		}
	} else if (s->hardware && x == 0 && y == 0 && width == HAKIOS_IRIS_TILE && height == HAKIOS_IRIS_TILE &&
	    CVPixelBufferGetWidth(pixels) == HAKIOS_IRIS_TILE && CVPixelBufferGetHeight(pixels) == HAKIOS_IRIS_TILE) {
		tile = find_padded_tile(s, pixels);
	}
	if (tile < 0) {
		if (s->hardware) {
			say("hakios: iris2: software for a tile at %u,%u size %ux%u of a %zux%zu buffer\n", x, y, width, height,
			    CVPixelBufferGetWidth(pixels), CVPixelBufferGetHeight(pixels));
		}
		pthread_mutex_unlock(&lock);
		return software_encode(encoder, request, pixels, origin, dimensions, properties, flags);
	}
	CMSampleBufferRef sample = tile_sample((unsigned)tile);
	s->done[tile] = true;
	if (++s->emitted == s->tiles) {
		say("hakios: iris2: all %u tiles of image %p from Iris2\n", s->tiles, (void *)s->image);
		end_image(s);
	}
	void *session = s->session;
	pthread_mutex_unlock(&lock);
	if (sample == NULL) {
		say("hakios: iris2: no sample for tile %d\n", tile);
		emit_tile(session, request, ENCODER_MALFUNCTION, 0, NULL);
		return noErr;
	}
	if (flags != NULL) {
		*flags = 0;
	}
	OSStatus status = emit_tile(session, request, noErr, 0, sample);
	CFRelease(sample);
	return status;
}

/*
 * Wrap a software encoder from VCPHEVC's factory before VideoToolbox sees it. Anything unexpected
 * leaves the encoder as it is.
 */
void
hakios_iris_wrap_encoder(void *encoder, void (*log)(const char *, ...))
{
	struct vtable **slot = (struct vtable **)((uint8_t *)encoder + 0x18);
	static bool ready, failed;

	pthread_mutex_lock(&lock);
	if (!ready && !failed) {
		say = log;
		failed = true;
		void *vt = dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", RTLD_NOW | RTLD_GLOBAL);
		void *cv = dlopen("/System/Library/Frameworks/CoreVideo.framework/CoreVideo", RTLD_NOW | RTLD_GLOBAL);
		emit_tile = vt != NULL ? (emit_fn)dlsym(vt, "VTEncoderSessionEmitEncodedTile") : NULL;
		primaries_code = cv != NULL ? (code_point_fn)dlsym(cv, "CVColorPrimariesGetIntegerCodePointForString") : NULL;
		transfer_code = cv != NULL ? (code_point_fn)dlsym(cv, "CVTransferFunctionGetIntegerCodePointForString") : NULL;
		matrix_code = cv != NULL ? (code_point_fn)dlsym(cv, "CVYCbCrMatrixGetIntegerCodePointForString") : NULL;
		const struct vtable *original = *slot;
		const uint64_t *derived = original != NULL ? original->derived : NULL;
		if (emit_tile != NULL && derived != NULL && derived[0] == 3 && derived[PREPARE_TILES / 8] != 0 &&
		    derived[ENCODE_TILE / 8] != 0 && access(HAKIOS_IRIS_DEVICE, F_OK) == 0) {
			uint64_t *copy = malloc(CLASS_BYTES);
			wrapped_vtable = malloc(sizeof(*wrapped_vtable));
			if (copy != NULL && wrapped_vtable != NULL) {
				memcpy(copy, derived, CLASS_BYTES);
				emit_frame = (emit_fn)dlsym(vt, "VTEncoderSessionEmitEncodedFrame");
				if (emit_frame && derived[1] && derived[2] && derived[3]) {
					sw_movie_prepare = (movie_prepare_fn)derived[1];
					sw_movie_encode = (movie_encode_fn)derived[2];
					sw_movie_complete = (movie_complete_fn)derived[3];
					copy[1] = (uintptr_t)movie_prepare;
					copy[2] = (uintptr_t)movie_encode;
					copy[3] = (uintptr_t)movie_complete;
				}
				if (derived[COPY_SUPPORTED] != 0) {
					sw_copy_supported = (OSStatus (*)(void *, CFDictionaryRef *))derived[COPY_SUPPORTED];
					copy[COPY_SUPPORTED] = (uintptr_t)wrapped_copy_supported;
				}
				if (derived[SET_PROPERTIES] != 0) {
					sw_set_properties = (OSStatus (*)(void *, CFDictionaryRef))derived[SET_PROPERTIES];
					copy[SET_PROPERTIES] = (uintptr_t)wrapped_set_properties;
				}
				software_prepare = (prepare_fn)derived[PREPARE_TILES / 8];
				software_encode = (encode_fn)derived[ENCODE_TILE / 8];
				copy[PREPARE_TILES / 8] = (uint64_t)(uintptr_t)wrapped_prepare;
				copy[ENCODE_TILE / 8] = (uint64_t)(uintptr_t)wrapped_encode;
				*wrapped_vtable = *original;
				wrapped_vtable->derived = copy;
				uint64_t *base = malloc(BASE_WORDS * sizeof(uint64_t));
				if (base != NULL && original->base != NULL) {
					memcpy(base, original->base, BASE_WORDS * sizeof(uint64_t));
					say("hakios: iris2: the encoder's base class: version %llu, %llu bytes, invalidate %#llx finalize %#llx\n",
					    base[0], base[1], base[BASE_INVALIDATE], base[BASE_FINALIZE]);
					sw_invalidate = (OSStatus (*)(void *))base[BASE_INVALIDATE];
					sw_finalize = (void (*)(void *))base[BASE_FINALIZE];
					if (sw_invalidate != NULL) {
						base[BASE_INVALIDATE] = (uintptr_t)wrapped_invalidate;
					}
					base[BASE_FINALIZE] = (uintptr_t)wrapped_finalize;
					sw_set = (OSStatus (*)(void *, CFStringRef, CFTypeRef))base[BASE_SET];
					if (sw_set != NULL) {
						base[BASE_SET] = (uintptr_t)wrapped_set;
					}
					wrapped_vtable->base = base;
				}
				software_vtable = original;
				ready = true;
				failed = false;
			}
		}
		say("hakios: iris2: HEIC tiles %s\n", ready ? "on Iris2, software as the fallback" :
		    "software only (no encoder class, emit function or /dev/hakios-iris)");
	}
	if (ready && *slot == software_vtable) {
		*slot = wrapped_vtable;
	}
	pthread_mutex_unlock(&lock);
}
