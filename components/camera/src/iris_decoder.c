/*
 * iris_decoder.c (libhakios-irisdec.dylib): native VideoToolbox hardware HEVC and H.264 decoder backed by
 * Qualcomm SM8450 Iris2 (/dev/hakios-iris), injected into videocodecd on iOS 27.
 *
 * Registers hardware-accelerated 'hvc1' (frame + tiled HEIC) and 'avc1' (frame) decoders via
 * VTRegisterVideoDecoderWithInfo with higher rating than Apple's software decoders. Unsupported streams
 * (e.g. > 4096 px, monochrome or 4:2:2/4:4:4 profiles, or a second concurrent session when Iris2 is
 * busy) fall back cleanly to Apple's software decoders (VCPHEVC / H264SW), and so does a session whose first access
 * unit Iris2 refuses.
 *
 * A movie's frames are decoded several at a time, straight into the IOSurfaces the player shows (HAKIOS_IRIS_DEC_SURFACES):
 * one after the other, each copied out, 4K HDR took 25 ms a frame, and 60 a second leave 16.7. An HEIC's tiles, small and
 * asked for one by one, take the simpler way.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <IOSurface/IOSurfaceRef.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include "../../../userland/userland/src/board/iris.h"

#define VT_CLASS_BYTES          0x60
#define VT_BASE_BYTES           0x40
#define VT_SLOT_BEGIN           1   /* +0x08 */
#define VT_SLOT_DECODE          2   /* +0x10 */
#define VT_SLOT_CAN_ACCEPT      6   /* +0x30 */
#define VT_SLOT_FINISH_DELAYED  7   /* +0x38 */
#define VT_SLOT_BEGIN_TILE      8   /* +0x40 */
#define VT_SLOT_DECODE_TILE     9   /* +0x48 */

#define VT_ERR_NOT_AVAILABLE    (-12906) /* kVTVideoDecoderNotAvailableNowErr */
#define VT_ERR_MALFUNCTION      (-12911)
#define VT_DECODE_ASYNC         (1u << 0) /* kVTDecodeFrame_EnableAsynchronousDecompression */
#define VT_INFO_ASYNC           (1u << 0) /* kVTDecodeInfo_Asynchronous */
#define VT_INFO_DROPPED         (1u << 1) /* kVTDecodeInfo_FrameDropped */
#define IRIS_USE_SOFTWARE       1         /* hand this session to the software decoder */
#define MAX_SESSIONS            16
#define FLIGHTS                 6         /* a movie's frames asked for and not handed on: four with Iris2, two on their way out */
#define NO_PICTURE_NS           1000000000ull /* an access unit's, when nothing has come out for so long */

typedef OSStatus (*create_fn)(const void *, CFAllocatorRef, void **);
typedef OSStatus (*begin_fn)(void *, void *, CMVideoFormatDescriptionRef);
typedef OSStatus (*decode_fn)(void *, void *, CMSampleBufferRef, uint32_t, uint32_t *);
typedef OSStatus (*finish_delayed_fn)(void *);
typedef OSStatus (*can_accept_fn)(void *, CMVideoFormatDescriptionRef);
typedef OSStatus (*decode_tile_fn)(void *, void *, CMSampleBufferRef, uint64_t, uint64_t, CVPixelBufferRef, uint64_t, uint32_t, uint32_t *);
typedef void (*finalize_fn)(void *);

typedef OSStatus (*emit_fn)(void *, void *, OSStatus, uint32_t, CVImageBufferRef);
typedef OSStatus (*set_pb_attrs_fn)(void *, CFDictionaryRef);
typedef CVPixelBufferPoolRef (*get_pb_pool_fn)(void *);
typedef OSStatus (*reg_dec_fn)(uint32_t, CFDictionaryRef, void *);

struct cm_vtable {
	void *reserved;
	const void *base;
	const void *derived;
};

/* A frame VideoToolbox asked a movie's session for. */
struct flight {
	uint64_t tag;           /* 0: a free place */
	void *request;
	bool done;              /* it is known what became of it: */
	CVPixelBufferRef picture; /* NULL: none came out of the access unit */
	bool handed;            /* VideoToolbox has the answer, or is being given it */
};

/* A pixel buffer that Iris2 has, to put any of them in. */
struct empty {
	CVPixelBufferRef buffer; /* NULL: a free place */
	uint32_t surface;
};

struct dec_session {
	void *decoder;
	uint64_t serial;        /* never the same again: what is queued for a session finds out whether it is still that one */
	void *vt_session;
	uint32_t codec;         /* HAKIOS_IRIS_CODEC_HEVC or HAKIOS_IRIS_CODEC_AVC */
	bool is_tile;
	bool hardware;
	bool failed, closing;   /* a movie's: Iris2 gave up on the stream; VideoToolbox is done with the decoder */
	bool sent_extradata;
	int fd;
	uint32_t iris_id;
	uint32_t width, height;
	int nal_len_size;
	OSType pixel_fmt;
	CMVideoFormatDescriptionRef fmt;  /* kept for a move to the software decoder */
	CFTypeRef primaries, transfer, matrix;
	uint8_t *extradata;
	size_t extradata_size;
	uint8_t *au_buf;
	size_t au_cap;
	uint64_t next_tag;
	struct flight flights[FLIGHTS];
	struct empty empties[FLIGHTS + 1];
	dispatch_queue_t emit_q; /* a movie's: takes the frames out, one after the other, and hands them to VideoToolbox */
	uint64_t frames_decoded;
};

static create_fn sw_hevc_create;
static begin_fn sw_begin, sw_begin_tile;
static decode_fn sw_decode;
static finish_delayed_fn sw_finish_delayed;
static can_accept_fn sw_can_accept;
static decode_tile_fn sw_decode_tile;
static finalize_fn sw_finalize;

static emit_fn vt_emit_frame, vt_emit_tile;
static set_pb_attrs_fn vt_set_pb_attrs;
static get_pb_pool_fn vt_get_pb_pool;

static struct cm_vtable *hevc_vtable, *avc_vtable;
static const void *sw_vtable;

/* The sessions'. Never held while a movie's frame is decoded or handed over. */
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_landed = PTHREAD_COND_INITIALIZER; /* a flight's place is free again */
static uint64_t g_serial;
static struct dec_session g_sessions[MAX_SESSIONS];

static void
say(const char *fmt, ...)
{
	char buf[384];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (n > 0) {
		(void)write(STDERR_FILENO, buf, (size_t)n < sizeof(buf) ? (size_t)n : sizeof(buf) - 1);
	}
}

static _Thread_local bool g_on_emit_q;

static void
noop_sync(void *ctx)
{
	(void)ctx;
}

static struct dec_session *
find_session(void *decoder)
{
	for (unsigned i = 0; i < MAX_SESSIONS; ++i) {
		if (g_sessions[i].decoder == decoder) {
			return &g_sessions[i];
		}
	}
	return NULL;
}

static struct dec_session *
alloc_session(void *decoder, uint32_t codec)
{
	struct dec_session *s = find_session(decoder);
	if (!s) {
		for (unsigned i = 0; i < MAX_SESSIONS; ++i) {
			if (g_sessions[i].decoder == NULL) {
				s = &g_sessions[i];
				break;
			}
		}
	}
	if (s) {
		memset(s, 0, sizeof(*s));
		s->decoder = decoder;
		s->serial = ++g_serial;
		s->codec = codec;
		s->fd = -1;
	}
	return s;
}

static void
close_iris(struct dec_session *s)
{
	if (s->fd >= 0) {
		if (s->iris_id) {
			struct hakios_iris_dec_close cl = { .session_id = s->iris_id };
			(void)ioctl(s->fd, HAKIOS_IRIS_DEC_CLOSE, &cl);
			s->iris_id = 0;
		}
		close(s->fd);
		s->fd = -1;
	}
	s->hardware = false;
}

/* With g_lock held; it is let go meanwhile. */
static void
free_session(struct dec_session *s)
{
	/* (what is queued comes to its end at once: frames that nobody took are answered as dropped) */
	s->closing = true;
	pthread_cond_broadcast(&g_landed);
	pthread_mutex_unlock(&g_lock);
	if (s->emit_q && !g_on_emit_q) {
		dispatch_sync_f(s->emit_q, NULL, noop_sync);
	}
	for (unsigned i = 0; i < FLIGHTS; ++i) {
		if (s->flights[i].tag && !s->flights[i].handed) {
			(void)vt_emit_frame(s->vt_session, s->flights[i].request, noErr, VT_INFO_DROPPED, NULL);
			if (s->flights[i].picture) CFRelease(s->flights[i].picture);
		}
	}
	close_iris(s);
	for (unsigned i = 0; i < FLIGHTS + 1; ++i) {
		if (s->empties[i].buffer) CFRelease(s->empties[i].buffer);
	}
	if (s->emit_q) dispatch_release(s->emit_q);
	if (s->fmt) CFRelease(s->fmt);
	if (s->primaries) CFRelease(s->primaries);
	if (s->transfer) CFRelease(s->transfer);
	if (s->matrix) CFRelease(s->matrix);
	free(s->extradata);
	free(s->au_buf);
	pthread_mutex_lock(&g_lock);
	memset(s, 0, sizeof(*s));
	s->fd = -1;
}

/* Extract Annex B parameter sets (VPS/SPS/PPS for HEVC, SPS/PPS for H.264) from format description. */
static bool
extract_extradata(CMVideoFormatDescriptionRef fmt, uint32_t codec, uint8_t **out_buf, size_t *out_sz, int *out_nal_len)
{
	size_t count = 0;
	int nal_len = 4;
	OSStatus st;
	if (codec == HAKIOS_IRIS_CODEC_HEVC) {
		st = CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(fmt, 0, NULL, NULL, &count, &nal_len);
	} else {
		st = CMVideoFormatDescriptionGetH264ParameterSetAtIndex(fmt, 0, NULL, NULL, &count, &nal_len);
	}
	if (st != noErr || count == 0 || count > 16 || (nal_len != 1 && nal_len != 2 && nal_len != 4)) {
		return false;
	}
	size_t total = 0;
	for (size_t i = 0; i < count; ++i) {
		const uint8_t *ps = NULL;
		size_t pslen = 0;
		st = (codec == HAKIOS_IRIS_CODEC_HEVC) ?
		    CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(fmt, i, &ps, &pslen, NULL, NULL) :
		    CMVideoFormatDescriptionGetH264ParameterSetAtIndex(fmt, i, &ps, &pslen, NULL, NULL);
		if (st != noErr || !ps || !pslen) {
			return false;
		}
		total += 4 + pslen;
	}
	if (total == 0 || total > HAKIOS_IRIS_DEC_MAX_EXTRA) {
		return false;
	}
	uint8_t *buf = malloc(total);
	if (!buf) {
		return false;
	}
	size_t at = 0;
	for (size_t i = 0; i < count; ++i) {
		const uint8_t *ps = NULL;
		size_t pslen = 0;
		if (codec == HAKIOS_IRIS_CODEC_HEVC) {
			CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(fmt, i, &ps, &pslen, NULL, NULL);
		} else {
			CMVideoFormatDescriptionGetH264ParameterSetAtIndex(fmt, i, &ps, &pslen, NULL, NULL);
		}
		buf[at++] = 0; buf[at++] = 0; buf[at++] = 0; buf[at++] = 1;
		memcpy(buf + at, ps, pslen);
		at += pslen;
	}
	*out_buf = buf;
	*out_sz = total;
	*out_nal_len = nal_len;
	return true;
}

/* A stream's bits a sample, as its hvcC says it. */
static unsigned
hevc_depth(CMVideoFormatDescriptionRef fmt)
{
	CFDictionaryRef atoms = CMFormatDescriptionGetExtension(fmt, kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms);
	CFDataRef cfg = atoms && CFGetTypeID(atoms) == CFDictionaryGetTypeID() ? CFDictionaryGetValue(atoms, CFSTR("hvcC")) : NULL;

	return cfg && CFGetTypeID(cfg) == CFDataGetTypeID() && CFDataGetLength(cfg) >= 23 ? (CFDataGetBytePtr(cfg)[17] & 7u) + 8u : 8u;
}

/* Eight bits, or HEVC's ten (HDR movies): what Iris2 gives as NV12 and P010. An HEIC's tiles are of eight. */
static bool
is_known_format(CMVideoFormatDescriptionRef fmt)
{
	if (CMFormatDescriptionGetMediaSubType(fmt) == kCMVideoCodecType_HEVC && hevc_depth(fmt) == 10) {
		return true;
	}
	CFNumberRef bpc = CMFormatDescriptionGetExtension(fmt, CFSTR("BitsPerComponent"));
	if (bpc && CFGetTypeID(bpc) == CFNumberGetTypeID()) {
		int v = 8;
		if (CFNumberGetValue(bpc, kCFNumberIntType, &v) && v > 8) {
			return false;
		}
	}
	CFStringRef tf = CMFormatDescriptionGetExtension(fmt, kCMFormatDescriptionExtension_TransferFunction);
	if (tf && CFGetTypeID(tf) == CFStringGetTypeID()) {
		if (CFEqual(tf, kCMFormatDescriptionTransferFunction_SMPTE_ST_2084_PQ) ||
		    CFEqual(tf, kCMFormatDescriptionTransferFunction_ITU_R_2100_HLG)) {
			return false;
		}
	}
	return true;
}

/*
 * Iris2 decodes 4:2:0 HEVC of 8 and 10 bits (Main, Main 10, Main Still Picture) and H.264 Baseline, Main and High. Anything else,
 * such as the monochrome Range Extensions stream an HEIC keeps its alpha in, the firmware refuses
 * (H265_SPS_UNSUPPORTED_PROFILE): those go to the software decoder before a session is opened.
 */
static bool
iris_supports_stream(CMVideoFormatDescriptionRef fmt, uint32_t codec, char *why, size_t why_len)
{
	CFDictionaryRef atoms = CMFormatDescriptionGetExtension(fmt,
	    kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms);
	if (!atoms || CFGetTypeID(atoms) != CFDictionaryGetTypeID()) {
		return true;
	}
	CFDataRef cfg = CFDictionaryGetValue(atoms, codec == HAKIOS_IRIS_CODEC_HEVC ? CFSTR("hvcC") : CFSTR("avcC"));
	if (!cfg || CFGetTypeID(cfg) != CFDataGetTypeID()) {
		return true;
	}
	const uint8_t *b = CFDataGetBytePtr(cfg);
	CFIndex n = CFDataGetLength(cfg);
	if (codec == HAKIOS_IRIS_CODEC_HEVC) {
		if (n < 23) {
			snprintf(why, why_len, "short hvcC");
			return false;
		}
		unsigned profile = b[1] & 0x1fu;
		uint32_t compat = (uint32_t)b[2] << 24 | (uint32_t)b[3] << 16 | (uint32_t)b[4] << 8 | b[5];
		unsigned chroma = b[16] & 3u, depth_y = (b[17] & 7u) + 8u, depth_c = (b[18] & 7u) + 8u;
		/* general_profile_compatibility_flag[j] is bit 31 - j */
		bool main_family = (profile >= 1 && profile <= 3) || (compat & (7u << 28)) != 0;
		if (!main_family || chroma != 1 || depth_y != depth_c || (depth_y != 8 && depth_y != 10)) {
			snprintf(why, why_len, "HEVC profile %u chroma %u depth %u/%u", profile, chroma, depth_y, depth_c);
			return false;
		}
		return true;
	}
	if (n < 2) {
		snprintf(why, why_len, "short avcC");
		return false;
	}
	if (b[1] != 66 && b[1] != 77 && b[1] != 100) {
		snprintf(why, why_len, "H.264 profile %u", b[1]);
		return false;
	}
	return true;
}

/*
 * Pixel buffers whose memory Iris2 can write a movie's frames into: rows a multiple of 128 samples, and as many more of
 * them below the picture as bring the luma's to a multiple of 32 (iris.h).
 */
static CFDictionaryRef
movie_pixels(const struct dec_session *s, uint32_t w, uint32_t h)
{
	const bool ten = s->pixel_fmt == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange ||
	    s->pixel_fmt == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange;
	const uint32_t is[] = { s->pixel_fmt, w, h, ten ? 256u : 128u, ((h + 31u) & ~31u) - h };
	const void *keys[] = { kCVPixelBufferPixelFormatTypeKey, kCVPixelBufferWidthKey, kCVPixelBufferHeightKey,
	    kCVPixelBufferBytesPerRowAlignmentKey, kCVPixelBufferExtendedPixelsBottomKey, kCVPixelBufferIOSurfacePropertiesKey };
	const void *vals[6];

	for (unsigned i = 0; i < 5; i++) {
		vals[i] = CFNumberCreate(NULL, kCFNumberSInt32Type, &is[i]);
	}
	vals[5] = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	CFDictionaryRef attrs = CFDictionaryCreate(NULL, keys, vals, 6, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	for (unsigned i = 0; i < 6; i++) {
		CFRelease(vals[i]);
	}
	return attrs;
}

static void
configure_pixel_attrs(struct dec_session *s, CMVideoFormatDescriptionRef fmt)
{
	CFBooleanRef full = CMFormatDescriptionGetExtension(fmt, kCMFormatDescriptionExtension_FullRangeVideo);
	const bool ten = CMFormatDescriptionGetMediaSubType(fmt) == kCMVideoCodecType_HEVC && hevc_depth(fmt) == 10;
	s->pixel_fmt = ten ? (full == kCFBooleanTrue ? kCVPixelFormatType_420YpCbCr10BiPlanarFullRange :
	    kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange) : (full == kCFBooleanTrue) ?
	    kCVPixelFormatType_420YpCbCr8BiPlanarFullRange :
	    kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
	CFTypeRef p = CMFormatDescriptionGetExtension(fmt, kCMFormatDescriptionExtension_ColorPrimaries);
	CFTypeRef t = CMFormatDescriptionGetExtension(fmt, kCMFormatDescriptionExtension_TransferFunction);
	CFTypeRef m = CMFormatDescriptionGetExtension(fmt, kCMFormatDescriptionExtension_YCbCrMatrix);
	if (p) s->primaries = CFRetain(p);
	if (t) s->transfer = CFRetain(t);
	if (m) s->matrix = CFRetain(m);
	if (!s->is_tile && vt_set_pb_attrs && s->vt_session) {
		CFDictionaryRef attrs = movie_pixels(s, s->width, s->height);
		if (attrs) {
			(void)vt_set_pb_attrs(s->vt_session, attrs);
			CFRelease(attrs);
		}
	}
}

/* two planes of as many bits as the stream's */
static bool
fits_stream(const struct dec_session *s, OSType format)
{
	const bool ten = s->pixel_fmt == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange ||
	    s->pixel_fmt == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange;

	return ten ? format == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange || format == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange :
	    format == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange || format == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange;
}

static CVPixelBufferRef
alloc_pixel_buffer(const struct dec_session *s, uint32_t w, uint32_t h)
{
	CVPixelBufferRef pb = NULL;
	if (!s->is_tile && vt_get_pb_pool && s->vt_session) {
		CVPixelBufferPoolRef pool = vt_get_pb_pool(s->vt_session);
		if (pool && CVPixelBufferPoolCreatePixelBuffer(NULL, pool, &pb) == kCVReturnSuccess && pb) {
			if (CVPixelBufferGetWidth(pb) == w && CVPixelBufferGetHeight(pb) == h &&
			    CVPixelBufferGetPlaneCount(pb) == 2 &&
			    fits_stream(s, CVPixelBufferGetPixelFormatType(pb))) {
				goto attach;
			}
			CFRelease(pb);
			pb = NULL;
		}
	}
	CFDictionaryRef attrs = movie_pixels(s, w, h);
	CVReturn cr = CVPixelBufferCreate(NULL, w, h, s->pixel_fmt, attrs, &pb);
	if (attrs) CFRelease(attrs);
	if (cr != kCVReturnSuccess) {
		return NULL;
	}
attach:
	if (s->primaries) CVBufferSetAttachment(pb, kCVImageBufferColorPrimariesKey, s->primaries, kCVAttachmentMode_ShouldPropagate);
	if (s->transfer) CVBufferSetAttachment(pb, kCVImageBufferTransferFunctionKey, s->transfer, kCVAttachmentMode_ShouldPropagate);
	if (s->matrix) CVBufferSetAttachment(pb, kCVImageBufferYCbCrMatrixKey, s->matrix, kCVAttachmentMode_ShouldPropagate);
	return pb;
}

/* Convert length-prefixed AVCC/HVCC sample buffer to Annex B in *AU (of *CAP bytes, made larger), optionally prepending
 * extradata. */
static bool
sample_to_annexb(const struct dec_session *s, CMSampleBufferRef sample, bool prepend_extra, uint8_t **au, size_t *cap,
    size_t *out_len)
{
	CMBlockBufferRef bb = CMSampleBufferGetDataBuffer(sample);
	if (!bb) {
		return false;
	}
	size_t src_len = CMBlockBufferGetDataLength(bb);
	if (src_len == 0 || src_len > HAKIOS_IRIS_DEC_MAX_INPUT - 65536) {
		return false;
	}
	size_t extra = (prepend_extra && s->extradata) ? s->extradata_size : 0;
	/* Worst-case expansion: 1-byte or 2-byte length prefixes expanded to 4-byte start codes */
	size_t need = extra + src_len + 4096;
	if (need > *cap) {
		uint8_t *nb = realloc(*au, need);
		if (!nb) {
			return false;
		}
		*au = nb;
		*cap = need;
	}
	uint8_t *dst = *au;
	size_t dst_at = 0;
	if (extra) {
		memcpy(dst, s->extradata, extra);
		dst_at = extra;
	}
	uint8_t *tmp = malloc(src_len);
	if (!tmp) {
		return false;
	}
	if (CMBlockBufferCopyDataBytes(bb, 0, src_len, tmp) != kCMBlockBufferNoErr) {
		free(tmp);
		return false;
	}
	size_t pos = 0;
	int nls = s->nal_len_size ? s->nal_len_size : 4;
	while (pos + (size_t)nls <= src_len) {
		uint32_t nlen = 0;
		for (int i = 0; i < nls; ++i) {
			nlen = (nlen << 8) | tmp[pos + (size_t)i];
		}
		pos += (size_t)nls;
		if (nlen == 0 || pos + nlen > src_len) {
			break;
		}
		if (dst_at + 4 + nlen > *cap) {
			size_t grow = dst_at + 4 + nlen + 4096;
			uint8_t *nb = realloc(*au, grow);
			if (!nb) {
				free(tmp);
				return false;
			}
			*au = nb;
			*cap = grow;
			dst = nb;
		}
		dst[dst_at++] = 0; dst[dst_at++] = 0; dst[dst_at++] = 0; dst[dst_at++] = 1;
		memcpy(dst + dst_at, tmp + pos, nlen);
		dst_at += nlen;
		pos += nlen;
	}
	free(tmp);
	if (dst_at == extra) {
		return false;
	}
	*out_len = dst_at;
	return true;
}

static bool
open_iris_session(struct dec_session *s, CMVideoFormatDescriptionRef fmt, bool is_tile)
{
	CMVideoDimensions dim = CMVideoFormatDescriptionGetDimensions(fmt);
	if (dim.width < 16 || dim.height < 16 || dim.width > (int)HAKIOS_IRIS_DEC_MAX_DIM ||
	    dim.height > (int)HAKIOS_IRIS_DEC_MAX_DIM || !is_known_format(fmt) || (is_tile && hevc_depth(fmt) != 8)) {
		return false;
	}
	char why[64];
	if (!iris_supports_stream(fmt, s->codec, why, sizeof(why))) {
		say("hakios: irisdec: %s %dx%d%s: using software\n", why, dim.width, dim.height, is_tile ? " tile" : "");
		return false;
	}
	uint8_t *extra = NULL;
	size_t extra_sz = 0;
	int nal_len = 4;
	if (!extract_extradata(fmt, s->codec, &extra, &extra_sz, &nal_len)) {
		return false;
	}
	int fd = open(HAKIOS_IRIS_DEVICE, O_RDWR);
	if (fd < 0) {
		free(extra);
		return false;
	}
	struct hakios_iris_dec_open op;
	memset(&op, 0, sizeof(op));
	op.codec = s->codec;
	op.width = (uint32_t)dim.width;
	op.height = (uint32_t)dim.height;
	op.flags = HAKIOS_IRIS_DEC_DECODE_ORDER | (is_tile ? 0 : HAKIOS_IRIS_DEC_SURFACES);
	/* Prepend parameter sets onto the first access unit rather than sending a header-only buffer at open. */
	op.extradata = 0;
	op.extradata_size = 0;
	if (ioctl(fd, HAKIOS_IRIS_DEC_OPEN, &op) != 0) {
		int err = errno;
		close(fd);
		free(extra);
		say("hakios: irisdec: DEC_OPEN(%s %dx%d%s) -> errno %d, using software\n",
		    s->codec == HAKIOS_IRIS_CODEC_HEVC ? "HEVC" : "AVC", dim.width, dim.height,
		    is_tile ? " tile" : "", err);
		return false;
	}
	s->fd = fd;
	s->iris_id = op.session_id;
	s->width = op.out_width ? op.out_width : (uint32_t)dim.width;
	s->height = op.out_height ? op.out_height : (uint32_t)dim.height;
	s->nal_len_size = nal_len;
	s->extradata = extra;
	s->extradata_size = extra_sz;
	s->is_tile = is_tile;
	s->hardware = true;
	s->fmt = (CMVideoFormatDescriptionRef)CFRetain(fmt);
	s->sent_extradata = (op.out_width != 0);
	if (!is_tile) {
		s->emit_q = dispatch_queue_create("com.hakios.irisdec.emit",
		    dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0));
	}
	configure_pixel_attrs(s, fmt);
	say("hakios: irisdec: session %u opened (%s %ux%u%s)\n",
	    s->iris_id, s->codec == HAKIOS_IRIS_CODEC_HEVC ? "HEVC" : "AVC",
	    s->width, s->height, is_tile ? " tile" : "");
	return true;
}

static OSStatus
iris_begin_common(void *dec, void *vt_session, CMVideoFormatDescriptionRef fmt, uint32_t codec, bool is_tile)
{
	pthread_mutex_lock(&g_lock);
	struct dec_session *s = alloc_session(dec, codec);
	pthread_mutex_unlock(&g_lock);
	if (s) {
		/* (nobody else's until it is open) */
		s->vt_session = vt_session;
		if (open_iris_session(s, fmt, is_tile)) {
			return noErr;
		}
	}
	return codec == HAKIOS_IRIS_CODEC_AVC ? VT_ERR_NOT_AVAILABLE : /* VideoToolbox falls back to H264SW */
	    (is_tile ? sw_begin_tile(dec, vt_session, fmt) : sw_begin(dec, vt_session, fmt));
}

static OSStatus
hevc_begin(void *dec, void *vt_session, CMVideoFormatDescriptionRef fmt)
{
	return iris_begin_common(dec, vt_session, fmt, HAKIOS_IRIS_CODEC_HEVC, false);
}

static OSStatus
hevc_begin_tile(void *dec, void *vt_session, CMVideoFormatDescriptionRef fmt)
{
	return iris_begin_common(dec, vt_session, fmt, HAKIOS_IRIS_CODEC_HEVC, true);
}

static OSStatus
avc_begin(void *dec, void *vt_session, CMVideoFormatDescriptionRef fmt)
{
	return iris_begin_common(dec, vt_session, fmt, HAKIOS_IRIS_CODEC_AVC, false);
}

static bool
is_usable_pb(const struct dec_session *s, CVPixelBufferRef pb, uint32_t w, uint32_t h)
{
	if (!pb || CFGetTypeID(pb) != CVPixelBufferGetTypeID()) {
		return false;
	}
	return fits_stream(s, CVPixelBufferGetPixelFormatType(pb)) &&
	       CVPixelBufferGetPlaneCount(pb) == 2 &&
	       CVPixelBufferGetWidth(pb) >= w && CVPixelBufferGetHeight(pb) >= h;
}

/* ---- A movie's frames ---- */

static struct flight *
find_flight(struct dec_session *s, uint64_t tag)
{
	for (unsigned i = 0; i < FLIGHTS; ++i) {
		if (s->flights[i].tag == tag) {
			return &s->flights[i];
		}
	}
	return NULL;
}

/* A frame came out of Iris2: whose it is. The flights before it, which got none, will get none any more. */
static void
frame_landed(struct dec_session *s, const struct hakios_iris_dec_out *out)
{
	CVPixelBufferRef buffer = NULL;

	for (unsigned i = 0; i < FLIGHTS + 1; ++i) {
		if (s->empties[i].buffer && s->empties[i].surface == out->surface) {
			buffer = s->empties[i].buffer;
			s->empties[i].buffer = NULL;
			break;
		}
	}
	for (unsigned i = 0; i < FLIGHTS; ++i) {
		struct flight *f = &s->flights[i];
		if (f->tag && !f->done && f->tag <= out->timestamp) {
			f->done = true;
			if (f->tag == out->timestamp) {
				f->picture = buffer;
				buffer = NULL;
			}
		}
	}
	if (buffer) CFRelease(buffer);
	if (++s->frames_decoded == 1) {
		say("hakios: irisdec: session %u first frame decoded (%ux%u%s)\n", s->iris_id, out->width, out->height,
		    out->copied ? ", copied into its surface" : "");
	}
}

/* Takes frames out of Iris2 until TAG's is there, or it is known that none comes. With g_lock held; it is let go meanwhile. */
static void
await_frame(struct dec_session *s, uint64_t tag)
{
	const uint64_t since = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
	struct flight *f;

	while ((f = find_flight(s, tag)) != NULL && !f->done) {
		struct hakios_iris_dec_out out = { .session_id = s->iris_id, .wait_ms = 100 };
		const int fd = s->fd;
		if (s->failed || s->closing) {
			f->done = true;
			break;
		}
		pthread_mutex_unlock(&g_lock);
		const int err = ioctl(fd, HAKIOS_IRIS_DEC_OUT, &out) == 0 ? 0 : errno;
		pthread_mutex_lock(&g_lock);
		if (err == 0) {
			frame_landed(s, &out);
		} else if (err == ETIMEDOUT) {
			if (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - since > NO_PICTURE_NS && (f = find_flight(s, tag)) != NULL) {
				f->done = true;
			}
		} else if (err != EINTR) {
			say("hakios: irisdec: session %u DEC_OUT err=%d after %llu frames\n", s->iris_id, err,
			    (unsigned long long)s->frames_decoded);
			s->failed = true;
		}
	}
}

/* TAG's frame, or that there is none, to VideoToolbox. With g_lock held; it is let go meanwhile, and the session may be gone
 * afterwards. */
static OSStatus
hand_over(struct dec_session *s, uint64_t tag)
{
	struct flight *at = find_flight(s, tag);
	const struct flight f = *at;
	void *vt_session = s->vt_session;
	const uint64_t serial = s->serial;
	const uint32_t id = s->iris_id;
	const OSStatus st = !f.picture && s->failed && !s->closing ? VT_ERR_MALFUNCTION : noErr;

	at->handed = true;
	at->picture = NULL;
	pthread_mutex_unlock(&g_lock);
	const OSStatus est = vt_emit_frame(vt_session, f.request, st, f.picture || st != noErr ? 0 : VT_INFO_DROPPED, f.picture);
	if (f.picture) CFRelease(f.picture);
	if (est != noErr) {
		say("hakios: irisdec: session %u emit -> %d\n", id, (int)est);
	}
	pthread_mutex_lock(&g_lock);
	at = s->serial == serial ? find_flight(s, tag) : NULL;
	if (at) {
		memset(at, 0, sizeof(*at));
		pthread_cond_broadcast(&g_landed);
	}
	return est;
}

struct emit_job {
	struct dec_session *s;
	uint64_t serial, tag;
};

static void
run_emit_job(void *ctx)
{
	const struct emit_job j = *(struct emit_job *)ctx;

	free(ctx);
	g_on_emit_q = true;
	pthread_mutex_lock(&g_lock);
	if (j.s->serial == j.serial) {
		await_frame(j.s, j.tag);
		if (find_flight(j.s, j.tag)) {
			(void)hand_over(j.s, j.tag);
		}
	}
	pthread_mutex_unlock(&g_lock);
	g_on_emit_q = false;
}

/*
 * One access unit of a movie to Iris2. A caller that allowed asynchronous decompression has it back at once, or as soon as
 * fewer than FLIGHTS are under way, and emit_q hands the frame over; any other gets the frame before this returns (an image
 * decode: CMPhoto takes whatever was emitted when DecodeFrame returns, and a frame emitted later came out black). A
 * session's first frame is waited for here either way: IRIS_USE_SOFTWARE when Iris2 cannot decode it. With g_lock held.
 */
static OSStatus
decode_movie_frame(struct dec_session *s, void *request, CMSampleBufferRef sample, uint32_t decode_flags, uint32_t *info_flags)
{
	const bool async = (decode_flags & VT_DECODE_ASYNC) != 0, first = s->frames_decoded == 0;
	unsigned busy, waiting, have;

	if (info_flags) {
		*info_flags = 0;
	}
	for (;;) {
		busy = waiting = 0;
		for (unsigned i = 0; i < FLIGHTS; ++i) {
			busy += s->flights[i].tag != 0;
			waiting += s->flights[i].tag != 0 && !s->flights[i].done;
		}
		/* (on emit_q itself, from a frame's callback, nothing would land while this waited) */
		if (busy == 0 || (busy < FLIGHTS && (g_on_emit_q || (async && !first))) || s->failed || s->closing) {
			break;
		}
		if (g_on_emit_q) {
			return VT_ERR_MALFUNCTION;
		}
		pthread_cond_wait(&g_landed, &g_lock);
	}
	if (s->failed || s->closing) {
		return VT_ERR_MALFUNCTION;
	}

	/* Iris2 puts a frame in any surface it has: as many as there are frames to come */
	have = 0;
	struct empty *place = NULL;
	for (unsigned i = 0; i < FLIGHTS + 1; ++i) {
		have += s->empties[i].buffer != NULL;
		place = s->empties[i].buffer ? place : &s->empties[i];
	}
	const uint64_t tag = ++s->next_tag;
	struct flight *f = find_flight(s, 0);
	*f = (struct flight){ .tag = tag, .request = request };
	uint8_t *au = s->au_buf;
	size_t cap = s->au_cap, au_len = 0;
	s->au_buf = NULL;
	s->au_cap = 0;
	const bool headers = !s->sent_extradata;
	struct hakios_iris_dec_in in = { .session_id = s->iris_id, .timestamp = tag };
	const int fd = s->fd;
	pthread_mutex_unlock(&g_lock);

	OSStatus st = noErr;
	CVPixelBufferRef buffer = have > waiting ? NULL : alloc_pixel_buffer(s, s->width, s->height);
	IOSurfaceRef surface = buffer ? CVPixelBufferGetIOSurface(buffer) : NULL;
	if ((have <= waiting && !surface) || !sample_to_annexb(s, sample, headers, &au, &cap, &au_len)) {
		st = VT_ERR_MALFUNCTION;
	}
	in.surface = surface ? IOSurfaceGetID(surface) : 0;
	in.input = (uintptr_t)au;
	in.input_size = (uint32_t)au_len;
	if (st == noErr && surface) {
		/* (known here before a frame can come out in it) */
		pthread_mutex_lock(&g_lock);
		*place = (struct empty){ .buffer = buffer, .surface = in.surface };
		buffer = NULL;
		pthread_mutex_unlock(&g_lock);
	}
	if (st == noErr && ioctl(fd, HAKIOS_IRIS_DEC_IN, &in) != 0) {
		say("hakios: irisdec: session %u DEC_IN err=%d au=%zu\n", s->iris_id, errno, au_len);
		st = VT_ERR_MALFUNCTION;
	}
	if (buffer) CFRelease(buffer);

	pthread_mutex_lock(&g_lock);
	free(s->au_buf);
	s->au_buf = au;
	s->au_cap = cap;
	if (st != noErr) {
		s->failed = s->failed || in.input_size != 0;    /* (an access unit without anything in it fails alone) */
		memset(f, 0, sizeof(*f));
		pthread_cond_broadcast(&g_landed);
		return first ? IRIS_USE_SOFTWARE : st;
	}
	s->sent_extradata = true;
	if (!async || first) {
		await_frame(s, tag);
		if (first && !f->picture && (s->failed || !async)) {
			memset(f, 0, sizeof(*f));
			return IRIS_USE_SOFTWARE;
		}
	}
	if (!async) {
		(void)hand_over(s, tag);
		return noErr;
	}
	struct emit_job *j = malloc(sizeof(*j));
	if (!j) {
		await_frame(s, tag);
		(void)hand_over(s, tag);
		return noErr;
	}
	*j = (struct emit_job){ .s = s, .serial = s->serial, .tag = tag };
	dispatch_async_f(s->emit_q, j, run_emit_job);
	if (info_flags) {
		*info_flags = VT_INFO_ASYNC;
	}
	return noErr;
}

/* ---- A picture's tiles ---- */

/*
 * One tile, decoded and handed to VideoToolbox before this returns. IRIS_USE_SOFTWARE when Iris2 cannot decode it, whichever
 * it is of its picture (each is decoded on its own, and the camera's movie encoder takes Iris2 from a decoder: a Live Photo's
 * movie starts while Photos decodes its picture): the caller hands the session to the software decoder, which decodes this
 * one and the rest. With g_lock held.
 */
static OSStatus
decode_tile(struct dec_session *s, void *request, CMSampleBufferRef sample, CVPixelBufferRef dst_pb, uint32_t *info_flags)
{
	if (info_flags) {
		*info_flags = 0;
	}
	size_t au_len = 0;
	if (!sample_to_annexb(s, sample, !s->sent_extradata, &s->au_buf, &s->au_cap, &au_len)) {
		return s->frames_decoded == 0 ? IRIS_USE_SOFTWARE : VT_ERR_MALFUNCTION;
	}
	const bool own_pb = !dst_pb || !is_usable_pb(s, dst_pb, s->width, s->height);
	CVPixelBufferRef pb = own_pb ? alloc_pixel_buffer(s, s->width, s->height) : dst_pb;
	if (!pb || CVPixelBufferLockBaseAddress(pb, 0) != kCVReturnSuccess) {
		if (own_pb && pb) CFRelease(pb);
		return VT_ERR_MALFUNCTION;
	}
	struct hakios_iris_dec_frame fr;
	memset(&fr, 0, sizeof(fr));
	fr.session_id = s->iris_id;
	fr.input = (uintptr_t)s->au_buf;
	fr.input_size = (uint32_t)au_len;
	fr.timestamp = ++s->next_tag;
	fr.output_y = (uintptr_t)CVPixelBufferGetBaseAddressOfPlane(pb, 0);
	fr.output_uv = (uintptr_t)CVPixelBufferGetBaseAddressOfPlane(pb, 1);
	fr.output_stride_y = (uint32_t)CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
	fr.output_stride_uv = (uint32_t)CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
	fr.output_max_height = (uint32_t)CVPixelBufferGetHeight(pb);

	const int fd = s->fd;
	pthread_mutex_unlock(&g_lock);
	const int io_err = ioctl(fd, HAKIOS_IRIS_DEC_FRAME, &fr) != 0 ? errno : 0;
	CVPixelBufferUnlockBaseAddress(pb, 0);
	pthread_mutex_lock(&g_lock);
	const bool frame = io_err == 0 && (fr.out_flags & HAKIOS_IRIS_DEC_OUT_FRAME) != 0;
	if (!frame) {
		say("hakios: irisdec: session %u: no picture from a tile (err=%d au=%zu us=%llu)\n", s->iris_id, io_err, au_len,
		    (unsigned long long)fr.elapsed_us);
	}
	if (io_err != 0 || (!frame && s->frames_decoded == 0)) {
		if (own_pb) CFRelease(pb);
		return IRIS_USE_SOFTWARE;
	}
	s->sent_extradata = true;
	if (frame && ++s->frames_decoded == 1) {
		say("hakios: irisdec: session %u first tile decoded (%ux%u, %llu us, own_pb=%d)\n", s->iris_id, fr.out_width,
		    fr.out_height, (unsigned long long)fr.elapsed_us, own_pb);
	}
	void *vt_session = s->vt_session;
	const uint32_t id = s->iris_id;
	const uint64_t count = s->frames_decoded;
	pthread_mutex_unlock(&g_lock);
	const OSStatus est = vt_emit_tile(vt_session, request, noErr, frame ? 0 : VT_INFO_DROPPED, frame ? pb : NULL);
	if (own_pb) CFRelease(pb);
	if (est != noErr && count <= 2) {
		say("hakios: irisdec: session %u emit(tile) -> %d\n", id, (int)est);
	}
	pthread_mutex_lock(&g_lock);
	return noErr;
}

/*
 * Iris2 refused a session's first access unit, or a tile: the session becomes a software one (VCPHEVC, whose instance
 * this decoder is) for good. Called with g_lock held; returns with it released.
 */
static CMVideoFormatDescriptionRef
iris_give_to_software(struct dec_session *s)
{
	say("hakios: irisdec: session %u: Iris2 refused access unit %llu, using software\n", s->iris_id,
	    (unsigned long long)s->frames_decoded + 1);
	CMVideoFormatDescriptionRef fmt = s->fmt;
	s->fmt = NULL;
	pthread_mutex_unlock(&g_lock);
	close_iris(s);
	return fmt;
}

static OSStatus
iris_decode_frame(void *dec, void *request, CMSampleBufferRef sample, uint32_t decode_flags, uint32_t *info_flags)
{
	pthread_mutex_lock(&g_lock);
	struct dec_session *s = find_session(dec);
	if (!s || !s->hardware) {
		pthread_mutex_unlock(&g_lock);
		return sw_decode(dec, request, sample, decode_flags, info_flags);
	}
	OSStatus st = s->is_tile ? decode_tile(s, request, sample, NULL, info_flags) :
	    decode_movie_frame(s, request, sample, decode_flags, info_flags);
	if (st == IRIS_USE_SOFTWARE && s->codec == HAKIOS_IRIS_CODEC_AVC) {
		st = VT_ERR_MALFUNCTION; /* the instance is VCPHEVC's: H.264 cannot change decoder within a session */
	}
	if (st != IRIS_USE_SOFTWARE) {
		pthread_mutex_unlock(&g_lock);
		return st;
	}
	void *vt_session = s->vt_session;
	CMVideoFormatDescriptionRef fmt = iris_give_to_software(s);
	st = fmt ? sw_begin(dec, vt_session, fmt) : VT_ERR_MALFUNCTION;
	if (fmt) CFRelease(fmt);
	return st == noErr ? sw_decode(dec, request, sample, decode_flags, info_flags) : st;
}

static OSStatus
iris_decode_tile(void *dec, void *request, CMSampleBufferRef sample,
    uint64_t a3, uint64_t a4, CVPixelBufferRef dst_pb, uint64_t tile_dims,
    uint32_t decode_flags, uint32_t *info_flags)
{
	pthread_mutex_lock(&g_lock);
	struct dec_session *s = find_session(dec);
	if (!s || !s->hardware || !sample || CFGetTypeID(sample) != CMSampleBufferGetTypeID()) {
		pthread_mutex_unlock(&g_lock);
		return sw_decode_tile(dec, request, sample, a3, a4, dst_pb, tile_dims, decode_flags, info_flags);
	}
	OSStatus st = s->is_tile ? decode_tile(s, request, sample, dst_pb, info_flags) : IRIS_USE_SOFTWARE;
	if (st != IRIS_USE_SOFTWARE) {
		pthread_mutex_unlock(&g_lock);
		return st;
	}
	void *vt_session = s->vt_session;
	CMVideoFormatDescriptionRef fmt = iris_give_to_software(s);
	st = fmt ? sw_begin_tile(dec, vt_session, fmt) : VT_ERR_MALFUNCTION;
	if (fmt) CFRelease(fmt);
	return st == noErr ? sw_decode_tile(dec, request, sample, a3, a4, dst_pb, tile_dims, decode_flags, info_flags) : st;
}

/*
 * "Hand over the frames held back": none is, each is emit_q's by the time its decode call returns, and VideoToolbox
 * waits for those itself. Never wait for emit_q here or in anything else VideoToolbox asks the decoder: the emission in it
 * waits for the pixel transfers of earlier frames, and their callbacks ask the decoder. (Until 2026-12-23 this waited, and
 * was in slot 3, CopySupportedPropertyDictionary: one movie in some thirty stopped after its first frame for good, its
 * decoder never closed.)
 */
static OSStatus
iris_finish_delayed(void *dec)
{
	pthread_mutex_lock(&g_lock);
	struct dec_session *s = find_session(dec);
	const bool hardware = s != NULL && s->hardware;
	pthread_mutex_unlock(&g_lock);
	return hardware || sw_finish_delayed == NULL ? noErr : sw_finish_delayed(dec);
}

static OSStatus
iris_can_accept_hevc(void *dec, CMVideoFormatDescriptionRef fmt)
{
	pthread_mutex_lock(&g_lock);
	struct dec_session *s = find_session(dec);
	if (!s || !s->hardware) {
		pthread_mutex_unlock(&g_lock);
		return sw_can_accept(dec, fmt);
	}
	CMVideoDimensions dim = CMVideoFormatDescriptionGetDimensions(fmt);
	bool ok = CMFormatDescriptionGetMediaSubType(fmt) == kCMVideoCodecType_HEVC &&
	    (uint32_t)dim.width == s->width && (uint32_t)dim.height == s->height && is_known_format(fmt);
	pthread_mutex_unlock(&g_lock);
	return ok ? noErr : VT_ERR_NOT_AVAILABLE;
}

static OSStatus
iris_can_accept_avc(void *dec, CMVideoFormatDescriptionRef fmt)
{
	pthread_mutex_lock(&g_lock);
	struct dec_session *s = find_session(dec);
	if (!s || !s->hardware) {
		pthread_mutex_unlock(&g_lock);
		return VT_ERR_NOT_AVAILABLE;
	}
	CMVideoDimensions dim = CMVideoFormatDescriptionGetDimensions(fmt);
	bool ok = CMFormatDescriptionGetMediaSubType(fmt) == kCMVideoCodecType_H264 &&
	    (uint32_t)dim.width == s->width && (uint32_t)dim.height == s->height && is_known_format(fmt);
	pthread_mutex_unlock(&g_lock);
	return ok ? noErr : VT_ERR_NOT_AVAILABLE;
}

static void
iris_finalize(void *dec)
{
	pthread_mutex_lock(&g_lock);
	struct dec_session *s = find_session(dec);
	if (s) {
		if (s->hardware) {
			say("hakios: irisdec: session %u finalized (%llu frames)\n",
			    s->iris_id, (unsigned long long)s->frames_decoded);
		}
		free_session(s);
	}
	pthread_mutex_unlock(&g_lock);
	if (sw_finalize) {
		sw_finalize(dec);
	}
}

static bool
init_vtables(void *dec)
{
	struct cm_vtable **slot = (struct cm_vtable **)((uint8_t *)dec + 0x18);
	const struct cm_vtable *orig = *slot;
	if (!orig || !orig->base || !orig->derived) {
		return false;
	}
	const uint64_t *d = orig->derived;
	const uint64_t *b = orig->base;
	if (d[0] != 3 || !d[VT_SLOT_BEGIN] || !d[VT_SLOT_DECODE]) {
		return false;
	}
	sw_vtable = orig;
	sw_begin = (begin_fn)(uintptr_t)d[VT_SLOT_BEGIN];
	sw_decode = (decode_fn)(uintptr_t)d[VT_SLOT_DECODE];
	sw_finish_delayed = (finish_delayed_fn)(uintptr_t)d[VT_SLOT_FINISH_DELAYED];
	sw_can_accept = (can_accept_fn)(uintptr_t)d[VT_SLOT_CAN_ACCEPT];
	sw_begin_tile = (begin_fn)(uintptr_t)d[VT_SLOT_BEGIN_TILE];
	sw_decode_tile = (decode_tile_fn)(uintptr_t)d[VT_SLOT_DECODE_TILE];
	sw_finalize = (finalize_fn)(uintptr_t)b[3];

	uint64_t *base_copy = malloc(VT_BASE_BYTES);
	uint64_t *hevc_der = malloc(VT_CLASS_BYTES);
	uint64_t *avc_der = malloc(VT_CLASS_BYTES);
	hevc_vtable = malloc(sizeof(*hevc_vtable));
	avc_vtable = malloc(sizeof(*avc_vtable));
	if (!base_copy || !hevc_der || !avc_der || !hevc_vtable || !avc_vtable) {
		return false;
	}
	memcpy(base_copy, b, VT_BASE_BYTES);
	base_copy[3] = (uint64_t)(uintptr_t)iris_finalize;

	memcpy(hevc_der, d, VT_CLASS_BYTES);
	hevc_der[VT_SLOT_BEGIN] = (uint64_t)(uintptr_t)hevc_begin;
	hevc_der[VT_SLOT_DECODE] = (uint64_t)(uintptr_t)iris_decode_frame;
	hevc_der[VT_SLOT_FINISH_DELAYED] = (uint64_t)(uintptr_t)iris_finish_delayed;
	hevc_der[VT_SLOT_CAN_ACCEPT] = (uint64_t)(uintptr_t)iris_can_accept_hevc;
	hevc_der[VT_SLOT_BEGIN_TILE] = (uint64_t)(uintptr_t)hevc_begin_tile;
	hevc_der[VT_SLOT_DECODE_TILE] = (uint64_t)(uintptr_t)iris_decode_tile;
	*hevc_vtable = *orig;
	hevc_vtable->base = base_copy;
	hevc_vtable->derived = hevc_der;

	memcpy(avc_der, d, VT_CLASS_BYTES);
	avc_der[VT_SLOT_BEGIN] = (uint64_t)(uintptr_t)avc_begin;
	avc_der[VT_SLOT_DECODE] = (uint64_t)(uintptr_t)iris_decode_frame;
	avc_der[VT_SLOT_FINISH_DELAYED] = (uint64_t)(uintptr_t)iris_finish_delayed;
	avc_der[VT_SLOT_CAN_ACCEPT] = (uint64_t)(uintptr_t)iris_can_accept_avc;
	avc_der[VT_SLOT_BEGIN_TILE] = 0;
	avc_der[VT_SLOT_DECODE_TILE] = 0;
	*avc_vtable = *orig;
	avc_vtable->base = base_copy;
	avc_vtable->derived = avc_der;
	return true;
}

static OSStatus
iris_create_common(const void *spec, CFAllocatorRef alloc, void **out, bool is_hevc)
{
	OSStatus st = sw_hevc_create(spec, alloc, out);
	if (st != noErr || !out || !*out) {
		say("hakios: irisdec: create(%s) sw failed (%d)\n", is_hevc ? "HEVC" : "AVC", (int)st);
		return st;
	}
	pthread_mutex_lock(&g_lock);
	if (!hevc_vtable) {
		(void)init_vtables(*out);
	}
	struct cm_vtable **slot = (struct cm_vtable **)((uint8_t *)(*out) + 0x18);
	if (hevc_vtable && *slot == sw_vtable) {
		*slot = is_hevc ? hevc_vtable : avc_vtable;
	}
	say("hakios: irisdec: create(%s) dec=%p\n", is_hevc ? "HEVC" : "AVC", *out);
	pthread_mutex_unlock(&g_lock);
	return noErr;
}

static OSStatus
iris_hevc_create(const void *spec, CFAllocatorRef alloc, void **out)
{
	return iris_create_common(spec, alloc, out, true);
}

static OSStatus
iris_avc_create(const void *spec, CFAllocatorRef alloc, void **out)
{
	return iris_create_common(spec, alloc, out, false);
}

/*
 * CoreVideo's descriptions of the pixel formats, by format: the dictionary DESCRIBE looks in first, found by how it loads
 * it (adrp, ldr).
 */
typedef CFDictionaryRef (*describe_fn)(OSType);
static CFMutableDictionaryRef
format_table(describe_fn describe)
{
	const uint32_t *at = (const uint32_t *)((uintptr_t)describe & 0x0000000fffffffffull);

	for (unsigned i = 0; i < 16; i++) {
		const uint32_t load = at[i + 1];
		if ((at[i] & 0x9f000000u) != 0x90000000u || (load & 0xffc00000u) != 0xf9400000u ||
		    ((load >> 5) & 31u) != (at[i] & 31u)) {
			continue;
		}
		const int64_t pages = (int64_t)((((uint64_t)(at[i] >> 5) & 0x7ffffu) << 2 | ((at[i] >> 29) & 3u)) << 43) >> 43;
		const uintptr_t page = ((uintptr_t)(at + i) & ~(uintptr_t)4095) + (uintptr_t)(pages * 4096);
		return *(CFMutableDictionaryRef *)(page + ((load >> 10) & 0xfffu) * 8u);
	}
	return NULL;
}

/*
 * What an HDR movie decodes to, CoreAnimation draws here as it is. CoreVideo's description of the format does not say so
 * (the iPhones' decoders give compressed ones instead), and VideoToolbox made a BGRA picture of eight bits of every frame
 * for a player that asked for pixel buffers CoreAnimation can show. A description registered for a format that has one is
 * not taken: the entry itself is replaced.
 */
static void
shown_by_coreanimation(OSType format)
{
	describe_fn describe = (describe_fn)dlsym(RTLD_DEFAULT, "CVPixelFormatDescriptionGetDescriptionWithPixelFormatType");
	CFDictionaryRef is = describe ? describe(format) : NULL;
	CFMutableDictionaryRef table = is ? format_table(describe) : NULL;

	if (!table || CFGetTypeID(table) != CFDictionaryGetTypeID() ||
	    CFDictionaryGetValue(table, (const void *)(uintptr_t)format) != is) {
		say("hakios: irisdec: CoreVideo's description of %#x not found: HDR frames are converted\n", format);
		return;
	}
	CFMutableDictionaryRef made = CFDictionaryCreateMutableCopy(NULL, 0, is);
	if (made) {
		CFDictionarySetValue(made, CFSTR("IOSurfaceCoreAnimationCompatibility"), kCFBooleanTrue);
		CFRetain(is);   /* (whoever has it already keeps it) */
		CFDictionarySetValue(table, (const void *)(uintptr_t)format, made);
		CFRelease(made);
	}
}

__attribute__((constructor))
static void
iris_decoder_init(void)
{
	if (access(HAKIOS_IRIS_DEVICE, F_OK) != 0) {
		return;
	}
	shown_by_coreanimation(kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange);
	shown_by_coreanimation(kCVPixelFormatType_420YpCbCr10BiPlanarFullRange);
	void *vt = dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", RTLD_NOW | RTLD_GLOBAL);
	void *vcp = dlopen("/System/Library/VideoCodecs/VCPHEVC.videocodec", RTLD_NOW | RTLD_LOCAL);
	if (!vt || !vcp) {
		return;
	}
	sw_hevc_create = (create_fn)dlsym(vcp, "HEVCVideoDecoder_CreateInstance");
	reg_dec_fn reg_dec = (reg_dec_fn)dlsym(vt, "VTRegisterVideoDecoderWithInfo");
	vt_emit_frame = (emit_fn)dlsym(vt, "VTDecoderSessionEmitDecodedFrame");
	vt_emit_tile = (emit_fn)dlsym(vt, "VTDecoderSessionEmitDecodedTile");
	vt_set_pb_attrs = (set_pb_attrs_fn)dlsym(vt, "VTDecoderSessionSetPixelBufferAttributes");
	vt_get_pb_pool = (get_pb_pool_fn)dlsym(vt, "VTDecoderSessionGetPixelBufferPool");

	CFStringRef *kHW = dlsym(vt, "kVTVideoDecoder_IsHardwareAccelerated");
	CFStringRef *kTile = dlsym(vt, "kVTVideoDecoder_SupportsTiledDecompression");
	CFStringRef *kSandbox = dlsym(vt, "kVTVideoDecoder_AllowSandboxedDecode");
	CFStringRef *kRating = dlsym(vt, "kVTVideoDecoderInfo_Rating");
	CFStringRef *kFSpec = dlsym(vt, "kVTVideoDecoder_FactoryFunctionHasSpecificationArgument");
	if (!sw_hevc_create || !reg_dec || !vt_emit_frame || !vt_emit_tile || !kHW || !kRating || !kFSpec) {
		say("hakios: irisdec: missing VideoToolbox symbols\n");
		return;
	}

	int rating = 100;
	CFNumberRef rnum = CFNumberCreate(NULL, kCFNumberIntType, &rating);

	/*
	 * Register both IsHardwareAccelerated=true and IsHardwareAccelerated=false entries at Rating=100:
	 * clients that don't have libhakios-irisdec loaded locally (e.g. CMPhoto/ImageIO) see local
	 * VTIsHardwareDecodeSupported==0 and ask videocodecd for a software-eligible decoder; the Rating=100
	 * non-HW entry still beats VCPHEVC/H264SW (Rating=0) inside videocodecd and decodes on Iris2.
	 */
	OSStatus hst_hw = 0, hst_sw = 0, ast_hw = 0, ast_sw = 0;
	for (int hw = 1; hw >= 0; --hw) {
		CFBooleanRef bhw = hw ? kCFBooleanTrue : kCFBooleanFalse;
		const void *hk[6], *hv[6];
		CFIndex hn = 0;
		hk[hn] = *kHW;     hv[hn++] = bhw;
		hk[hn] = *kRating; hv[hn++] = rnum;
		hk[hn] = *kFSpec;  hv[hn++] = kCFBooleanTrue;
		if (kTile)    { hk[hn] = *kTile;    hv[hn++] = kCFBooleanTrue; }
		if (kSandbox) { hk[hn] = *kSandbox; hv[hn++] = kCFBooleanTrue; }
		CFDictionaryRef hinfo = CFDictionaryCreate(NULL, hk, hv, hn,
		    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
		OSStatus st = reg_dec('hvc1', hinfo, (void *)iris_hevc_create);
		if (hw) hst_hw = st; else hst_sw = st;
		CFRelease(hinfo);

		const void *ak[5], *av[5];
		CFIndex an = 0;
		ak[an] = *kHW;     av[an++] = bhw;
		ak[an] = *kRating; av[an++] = rnum;
		ak[an] = *kFSpec;  av[an++] = kCFBooleanTrue;
		if (kSandbox) { ak[an] = *kSandbox; av[an++] = kCFBooleanTrue; }
		CFDictionaryRef ainfo = CFDictionaryCreate(NULL, ak, av, an,
		    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
		st = reg_dec('avc1', ainfo, (void *)iris_avc_create);
		if (hw) ast_hw = st; else ast_sw = st;
		CFRelease(ainfo);
	}
	CFRelease(rnum);

	say("hakios: irisdec: registered Iris2 decoders (hvc1=%d/%d, avc1=%d/%d, sandbox=%d, tile=%d)\n",
	    (int)hst_hw, (int)hst_sw, (int)ast_hw, (int)ast_sw, kSandbox != NULL, kTile != NULL);
}
