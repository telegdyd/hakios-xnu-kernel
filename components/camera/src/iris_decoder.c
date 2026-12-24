/*
 * iris_decoder.c (libhakios-irisdec.dylib): native VideoToolbox hardware HEVC and H.264 decoder backed by
 * Qualcomm SM8450 Iris2 (/dev/hakios-iris), injected into videocodecd on iOS 27.
 *
 * Registers hardware-accelerated 'hvc1' (frame + tiled HEIC) and 'avc1' (frame) decoders via
 * VTRegisterVideoDecoderWithInfo with higher rating than Apple's software decoders. Unsupported streams
 * (e.g. > 4096 px, monochrome or 4:2:2/4:4:4 profiles, or a second concurrent session when Iris2 is
 * busy) fall back cleanly to Apple's software decoders (VCPHEVC / H264SW), and so does a session whose first access
 * unit Iris2 refuses.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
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
#define IRIS_USE_SOFTWARE       1         /* iris_decode_one: hand this session to the software decoder */
#define MAX_SESSIONS            16
#define PENDING_SLOTS           64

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

struct pending_req {
	uint64_t tag;
	void *request;
	bool used;
};

struct dec_session {
	void *decoder;
	void *vt_session;
	uint32_t codec;         /* HAKIOS_IRIS_CODEC_HEVC or HAKIOS_IRIS_CODEC_AVC */
	bool is_tile;
	bool hardware;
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
	struct pending_req pending[PENDING_SLOTS];
	dispatch_queue_t emit_q;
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

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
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

struct emit_job {
	emit_fn fn;
	void *vt_sess;
	void *req;
	OSStatus status;
	uint32_t info_flags;
	CVPixelBufferRef pb;
	uint32_t iris_id;
	bool log_first;
};

static _Thread_local bool g_on_emit_q;

static void
run_emit_job(void *ctx)
{
	struct emit_job *j = (struct emit_job *)ctx;
	g_on_emit_q = true;
	OSStatus est = j->fn(j->vt_sess, j->req, j->status, j->info_flags, j->pb);
	g_on_emit_q = false;
	if (j->pb) {
		CFRelease(j->pb);
	}
	if (j->log_first || est != noErr) {
		say("hakios: irisdec: session %u async emit -> %d\n", j->iris_id, (int)est);
	}
	free(j);
}

static void
noop_sync(void *ctx)
{
	(void)ctx;
}

static void
enqueue_frame_emit(struct dec_session *s, void *req, OSStatus st, CVPixelBufferRef pb, bool log_first)
{
	struct emit_job *j = malloc(sizeof(*j));
	if (!j) {
		if (pb) CFRelease(pb);
		return;
	}
	j->fn = vt_emit_frame;
	j->vt_sess = s->vt_session;
	j->req = req;
	j->status = st;
	j->info_flags = 0;
	j->pb = pb;
	j->iris_id = s->iris_id;
	j->log_first = log_first;
	dispatch_async_f(s->emit_q, j, run_emit_job);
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

static void
free_session(struct dec_session *s)
{
	if (!s) {
		return;
	}
	close_iris(s);
	if (s->emit_q) {
		if (!g_on_emit_q) {
			dispatch_sync_f(s->emit_q, NULL, noop_sync);
		}
		dispatch_release(s->emit_q);
	}
	if (s->fmt) CFRelease(s->fmt);
	if (s->primaries) CFRelease(s->primaries);
	if (s->transfer) CFRelease(s->transfer);
	if (s->matrix) CFRelease(s->matrix);
	free(s->extradata);
	free(s->au_buf);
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
		CFNumberRef fmt_num = CFNumberCreate(NULL, kCFNumberSInt32Type, &s->pixel_fmt);
		CFNumberRef w_num = CFNumberCreate(NULL, kCFNumberSInt32Type, &s->width);
		CFNumberRef h_num = CFNumberCreate(NULL, kCFNumberSInt32Type, &s->height);
		CFDictionaryRef empty = CFDictionaryCreate(NULL, NULL, NULL, 0,
		    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
		const void *keys[] = {
			kCVPixelBufferPixelFormatTypeKey,
			kCVPixelBufferWidthKey,
			kCVPixelBufferHeightKey,
			kCVPixelBufferIOSurfacePropertiesKey,
		};
		const void *vals[] = { fmt_num, w_num, h_num, empty };
		CFDictionaryRef attrs = CFDictionaryCreate(NULL, keys, vals, 4,
		    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
		if (attrs) {
			(void)vt_set_pb_attrs(s->vt_session, attrs);
			CFRelease(attrs);
		}
		if (empty) CFRelease(empty);
		if (h_num) CFRelease(h_num);
		if (w_num) CFRelease(w_num);
		if (fmt_num) CFRelease(fmt_num);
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
alloc_pixel_buffer(struct dec_session *s, uint32_t w, uint32_t h)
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
	CFDictionaryRef empty = CFDictionaryCreate(NULL, NULL, NULL, 0,
	    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	const void *k[] = { kCVPixelBufferIOSurfacePropertiesKey };
	const void *v[] = { empty };
	CFDictionaryRef attrs = CFDictionaryCreate(NULL, k, v, 1,
	    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	CVReturn cr = CVPixelBufferCreate(NULL, w, h, s->pixel_fmt, attrs, &pb);
	CFRelease(attrs);
	CFRelease(empty);
	if (cr != kCVReturnSuccess) {
		return NULL;
	}
attach:
	if (s->primaries) CVBufferSetAttachment(pb, kCVImageBufferColorPrimariesKey, s->primaries, kCVAttachmentMode_ShouldPropagate);
	if (s->transfer) CVBufferSetAttachment(pb, kCVImageBufferTransferFunctionKey, s->transfer, kCVAttachmentMode_ShouldPropagate);
	if (s->matrix) CVBufferSetAttachment(pb, kCVImageBufferYCbCrMatrixKey, s->matrix, kCVAttachmentMode_ShouldPropagate);
	return pb;
}

/* Convert length-prefixed AVCC/HVCC sample buffer to Annex B, optionally prepending extradata. */
static bool
sample_to_annexb(struct dec_session *s, CMSampleBufferRef sample, bool prepend_extra, size_t *out_len)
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
	if (need > s->au_cap) {
		uint8_t *nb = realloc(s->au_buf, need);
		if (!nb) {
			return false;
		}
		s->au_buf = nb;
		s->au_cap = need;
	}
	uint8_t *dst = s->au_buf;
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
		if (dst_at + 4 + nlen > s->au_cap) {
			size_t grow = dst_at + 4 + nlen + 4096;
			uint8_t *nb = realloc(s->au_buf, grow);
			if (!nb) {
				free(tmp);
				return false;
			}
			s->au_buf = nb;
			s->au_cap = grow;
			dst = s->au_buf;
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

static void *
take_pending_req(struct dec_session *s, uint64_t tag)
{
	for (unsigned i = 0; i < PENDING_SLOTS; ++i) {
		if (s->pending[i].used && s->pending[i].tag == tag) {
			void *req = s->pending[i].request;
			s->pending[i].used = false;
			return req;
		}
	}
	return NULL;
}

static void
store_pending_req(struct dec_session *s, uint64_t tag, void *request)
{
	unsigned slot = (unsigned)(tag % PENDING_SLOTS);
	s->pending[slot].tag = tag;
	s->pending[slot].request = request;
	s->pending[slot].used = true;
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
	op.flags = HAKIOS_IRIS_DEC_DECODE_ORDER;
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
		s->emit_q = dispatch_queue_create("com.hakios.irisdec.emit", DISPATCH_QUEUE_SERIAL);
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
	if (s) {
		s->vt_session = vt_session;
		bool hw = open_iris_session(s, fmt, is_tile);
		pthread_mutex_unlock(&g_lock);
		if (hw) {
			return noErr;
		}
		if (codec == HAKIOS_IRIS_CODEC_AVC) {
			return VT_ERR_NOT_AVAILABLE; /* VideoToolbox falls back to H264SW */
		}
		return is_tile ? sw_begin_tile(dec, vt_session, fmt) : sw_begin(dec, vt_session, fmt);
	}
	pthread_mutex_unlock(&g_lock);
	return codec == HAKIOS_IRIS_CODEC_AVC ? VT_ERR_NOT_AVAILABLE :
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

/* Hand a frame (or a drop) to VideoToolbox now, after any frames still queued for earlier asynchronous requests. */
static OSStatus
emit_now(struct dec_session *s, emit_fn emit, void *req, uint32_t info, CVPixelBufferRef pb)
{
	void *vt_sess = s->vt_session;
	dispatch_queue_t q = s->emit_q;
	pthread_mutex_unlock(&g_lock);
	if (q && !g_on_emit_q) {
		dispatch_sync_f(q, NULL, noop_sync);
	}
	OSStatus est = emit(vt_sess, req, noErr, info, pb);
	pthread_mutex_lock(&g_lock);
	return est;
}

/*
 * Decodes one access unit on Iris2. A frame is handed to VideoToolbox before this returns unless the caller allowed
 * asynchronous decompression (an image decode never does: CMPhoto takes whatever was emitted when DecodeFrame returns,
 * and a frame emitted later came out black). Returns IRIS_USE_SOFTWARE when Iris2 cannot decode a session's first
 * access unit, or any tile of a picture (each is decoded on its own, and the camera's movie encoder takes Iris2 from a
 * decoder: a Live Photo's movie starts while Photos decodes its picture): the caller hands the session to the software
 * decoder, which decodes this access unit and the rest.
 */
static OSStatus
iris_decode_one(struct dec_session *s, void *request, CMSampleBufferRef sample,
    bool is_tile, CVPixelBufferRef dst_pb, uint32_t decode_flags, uint32_t *info_flags)
{
	if (info_flags) {
		*info_flags = 0;
	}
	bool sync = is_tile || !s->emit_q || !(decode_flags & VT_DECODE_ASYNC);
	size_t au_len = 0;
	if (!sample_to_annexb(s, sample, !s->sent_extradata, &au_len)) {
		return s->frames_decoded == 0 ? IRIS_USE_SOFTWARE : VT_ERR_MALFUNCTION;
	}

	uint64_t tag = ++s->next_tag;
	store_pending_req(s, tag, request);

	CVPixelBufferRef pb = NULL;
	bool own_pb = false;
	if (dst_pb && is_usable_pb(s, dst_pb, s->width, s->height)) {
		pb = dst_pb;
	} else {
		pb = alloc_pixel_buffer(s, s->width, s->height);
		own_pb = true;
	}
	if (!pb) {
		(void)take_pending_req(s, tag);
		return VT_ERR_MALFUNCTION;
	}
	if (CVPixelBufferLockBaseAddress(pb, 0) != kCVReturnSuccess) {
		(void)take_pending_req(s, tag);
		if (own_pb) CFRelease(pb);
		return VT_ERR_MALFUNCTION;
	}
	struct hakios_iris_dec_frame fr;
	memset(&fr, 0, sizeof(fr));
	fr.session_id = s->iris_id;
	fr.input = (uintptr_t)s->au_buf;
	fr.input_size = (uint32_t)au_len;
	fr.timestamp = tag;
	fr.output_y = (uintptr_t)CVPixelBufferGetBaseAddressOfPlane(pb, 0);
	fr.output_uv = (uintptr_t)CVPixelBufferGetBaseAddressOfPlane(pb, 1);
	fr.output_stride_y = (uint32_t)CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
	fr.output_stride_uv = (uint32_t)CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
	fr.output_max_height = (uint32_t)CVPixelBufferGetHeight(pb);

	int rc = ioctl(s->fd, HAKIOS_IRIS_DEC_FRAME, &fr);
	int io_err = rc != 0 ? errno : 0;
	CVPixelBufferUnlockBaseAddress(pb, 0);
	if (rc != 0) {
		say("hakios: irisdec: session %u DEC_FRAME err=%d au=%zu\n", s->iris_id, io_err, au_len);
		(void)take_pending_req(s, tag);
		if (own_pb) CFRelease(pb);
		return is_tile || s->frames_decoded == 0 ? IRIS_USE_SOFTWARE : VT_ERR_MALFUNCTION;
	}
	s->sent_extradata = true;

	emit_fn emit = is_tile ? vt_emit_tile : vt_emit_frame;
	uint32_t iris_id = s->iris_id;
	bool emitted_self = false;
	if (fr.out_flags & HAKIOS_IRIS_DEC_OUT_FRAME) {
		void *emit_req = take_pending_req(s, fr.out_timestamp);
		if (!emit_req) {
			emit_req = request;
		}
		s->frames_decoded++;
		uint64_t fnum = s->frames_decoded;
		uint64_t out_ts = fr.out_timestamp;
		if (fnum == 1) {
			say("hakios: irisdec: session %u first %s decoded (%ux%u, %llu us, ts=%llu, own_pb=%d%s)\n",
			    iris_id, is_tile ? "tile" : "frame", fr.out_width, fr.out_height,
			    (unsigned long long)fr.elapsed_us, (unsigned long long)out_ts, own_pb ? 1 : 0,
			    sync ? "" : ", async");
		}
		bool more = (fr.out_flags & HAKIOS_IRIS_DEC_OUT_MORE) != 0;
		if (sync) {
			if (emit_req == request) {
				emitted_self = true;
			}
			OSStatus est = emit_now(s, emit, emit_req, 0, pb);
			if (own_pb) CFRelease(pb);
			if (est != noErr && fnum <= 2) {
				say("hakios: irisdec: session %u emit(%s) -> %d\n",
				    iris_id, is_tile ? "tile" : "frame", (int)est);
			}
		} else {
			if (!own_pb) CFRetain(pb);
			enqueue_frame_emit(s, emit_req, noErr, pb, fnum == 1);
		}
		/* Drain any additional queued frames ready right now */
		while (more && s->hardware && s->fd >= 0) {
			CVPixelBufferRef pb2 = alloc_pixel_buffer(s, s->width, s->height);
			if (!pb2 || CVPixelBufferLockBaseAddress(pb2, 0) != kCVReturnSuccess) {
				if (pb2) CFRelease(pb2);
				break;
			}
			memset(&fr, 0, sizeof(fr));
			fr.session_id = s->iris_id;
			fr.output_y = (uintptr_t)CVPixelBufferGetBaseAddressOfPlane(pb2, 0);
			fr.output_uv = (uintptr_t)CVPixelBufferGetBaseAddressOfPlane(pb2, 1);
			fr.output_stride_y = (uint32_t)CVPixelBufferGetBytesPerRowOfPlane(pb2, 0);
			fr.output_stride_uv = (uint32_t)CVPixelBufferGetBytesPerRowOfPlane(pb2, 1);
			fr.output_max_height = (uint32_t)CVPixelBufferGetHeight(pb2);
			rc = ioctl(s->fd, HAKIOS_IRIS_DEC_FRAME, &fr);
			CVPixelBufferUnlockBaseAddress(pb2, 0);
			if (rc != 0 || !(fr.out_flags & HAKIOS_IRIS_DEC_OUT_FRAME)) {
				CFRelease(pb2);
				break;
			}
			void *er2 = take_pending_req(s, fr.out_timestamp);
			s->frames_decoded++;
			more = (fr.out_flags & HAKIOS_IRIS_DEC_OUT_MORE) != 0;
			if (er2) {
				if (sync) {
					if (er2 == request) {
						emitted_self = true;
					}
					(void)emit_now(s, emit, er2, 0, pb2);
					CFRelease(pb2);
				} else {
					enqueue_frame_emit(s, er2, noErr, pb2, false);
				}
			} else {
				CFRelease(pb2);
			}
		}
	} else {
		if (is_tile && s->frames_decoded == 0) {
			say("hakios: irisdec: session %u tile no-frame au=%zu us=%llu head=%02x%02x%02x%02x%02x%02x\n",
			    s->iris_id, au_len, (unsigned long long)fr.elapsed_us,
			    au_len > 0 ? s->au_buf[0] : 0, au_len > 1 ? s->au_buf[1] : 0,
			    au_len > 2 ? s->au_buf[2] : 0, au_len > 3 ? s->au_buf[3] : 0,
			    au_len > 4 ? s->au_buf[4] : 0, au_len > 5 ? s->au_buf[5] : 0);
		}
		if (own_pb) CFRelease(pb);
		if (sync && s->frames_decoded == 0) {
			(void)take_pending_req(s, tag);
			return IRIS_USE_SOFTWARE;
		}
	}
	if (!emitted_self && sync) {
		/* A synchronous request gets its answer now: no picture came out of this access unit. */
		if (take_pending_req(s, tag)) {
			(void)emit_now(s, emit, request, VT_INFO_DROPPED, NULL);
		}
	} else if (info_flags && !emitted_self) {
		*info_flags = VT_INFO_ASYNC;
	}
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
	close_iris(s);
	pthread_mutex_unlock(&g_lock);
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
	OSStatus st = iris_decode_one(s, request, sample, s->is_tile, NULL, decode_flags, info_flags);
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
	OSStatus st = iris_decode_one(s, request, sample, true, dst_pb, decode_flags, info_flags);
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
 * "Hand over the frames held back": none is, each has gone to emit_q by the time its decode call returns, and VideoToolbox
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

__attribute__((constructor))
static void
iris_decoder_init(void)
{
	if (access(HAKIOS_IRIS_DEVICE, F_OK) != 0) {
		return;
	}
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
