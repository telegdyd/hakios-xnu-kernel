/*
 * Fast Metal preview rotation/crop/scale for BWPreviewStitcherRenderer (inject_capture.c).
 *
 * VideoToolbox's VTPixelRotationSession runs a generic 10-bit compute kernel (VTMTSComputeFunction1x1) that takes
 * 6-10 ms per frame on Adreno 730 (and 2-3 ms in 8-bit), plus CPU black_rows() memsets dirtying IOSurface pages.
 * Sampling the source Y and UV IOSurface planes through Adreno's hardware bilinear texture unit into the destination
 * Y and UV planes in a single Metal command buffer (two 1-quad render passes, letterbox fill in-shader with
 * MTLLoadActionDontCare) cuts preview rotation to ~1 ms and avoids CPU cache flushes.
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOSurface/IOSurfaceRef.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "camera_rot.h"

static void
rot_say(const char *format, ...)
{
	char line[300];
	va_list ap;
	int fd;

	va_start(ap, format);
	vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	if (fd >= 0) {
		write(fd, line, strlen(line));
		close(fd);
	}
}

struct rot_vertex_params {
	float pos[4][2];        /* NDC x, y for triangle strip (TL, TR, BL, BR) */
	float loc[4][2];        /* normalized [0,1]x[0,1] inside dr (outside -> black fill) */
	float uv[4][2];         /* source plane UV */
};

struct rot_frag_params {
	float uv_clamp[4];      /* u_min, v_min, u_max, v_max */
	float clear_val[4];     /* black-fill value */
};

static NSString *const rot_shader_source =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct VParams { float2 pos[4]; float2 loc[4]; float2 uv[4]; };\n"
     "struct FParams { float4 uv_clamp; float4 clear_val; };\n"
     "struct VOut { float4 pos [[position]]; float2 loc; float2 uv; };\n"
     "vertex VOut hakios_rot_vs(uint vid [[vertex_id]], constant VParams &p [[buffer(0)]]) {\n"
     "    VOut o;\n"
     "    o.pos = float4(p.pos[vid], 0.0f, 1.0f);\n"
     "    o.loc = p.loc[vid];\n"
     "    o.uv  = p.uv[vid];\n"
     "    return o;\n"
     "}\n"
     "fragment float4 hakios_rot_y(VOut in [[stage_in]], texture2d<float> tex [[texture(0)]],\n"
     "                             sampler s [[sampler(0)]], constant FParams &fp [[buffer(0)]]) {\n"
     "    if (in.loc.x < 0.0f || in.loc.x > 1.0f || in.loc.y < 0.0f || in.loc.y > 1.0f) {\n"
     "        return fp.clear_val;\n"
     "    }\n"
     "    float2 uv = clamp(in.uv, fp.uv_clamp.xy, fp.uv_clamp.zw);\n"
     "    return float4(tex.sample(s, uv).r, 0.0f, 0.0f, 1.0f);\n"
     "}\n"
     "fragment float4 hakios_rot_uv(VOut in [[stage_in]], texture2d<float> tex [[texture(0)]],\n"
     "                              sampler s [[sampler(0)]], constant FParams &fp [[buffer(0)]]) {\n"
     "    if (in.loc.x < 0.0f || in.loc.x > 1.0f || in.loc.y < 0.0f || in.loc.y > 1.0f) {\n"
     "        return fp.clear_val;\n"
     "    }\n"
     "    float2 uv = clamp(in.uv, fp.uv_clamp.xy, fp.uv_clamp.zw);\n"
     "    float2 c = tex.sample(s, uv).rg;\n"
     "    return float4(c.x, c.y, 0.0f, 1.0f);\n"
     "}\n";

static pthread_mutex_t rot_lock = PTHREAD_MUTEX_INITIALIZER;
static int rot_state;   /* 0: uninit, 1: ready, -1: unavailable */
static id<MTLDevice> rot_device;
static id<MTLCommandQueue> rot_queue;
static id<MTLSamplerState> rot_sampler;
static id<MTLRenderPipelineState> rot_pipe_y8, rot_pipe_uv8, rot_pipe_y16, rot_pipe_uv16;

/* VideoToolbox property query symbols (resolved lazily) */
typedef int32_t (*vt_copy_prop_fn)(void *, CFStringRef, CFAllocatorRef, void *);
static vt_copy_prop_fn vt_copy_prop;
static CFStringRef vt_key_rot, vt_key_fliph, vt_key_flipv;
static CFStringRef vt_rot_0, vt_rot_cw90, vt_rot_180, vt_rot_ccw90;
static bool vt_resolved;

static void
resolve_vt_symbols(void)
{
	if (vt_resolved) {
		return;
	}
	vt_resolved = true;
	void *vt = dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", RTLD_LAZY);
	if (vt == NULL) {
		return;
	}
	vt_copy_prop = (vt_copy_prop_fn)dlsym(vt, "VTSessionCopyProperty");
	CFStringRef *p;
	if ((p = (CFStringRef *)dlsym(vt, "kVTPixelRotationPropertyKey_Rotation")) != NULL) vt_key_rot = *p;
	if ((p = (CFStringRef *)dlsym(vt, "kVTPixelRotationPropertyKey_FlipHorizontalOrientation")) != NULL) vt_key_fliph = *p;
	if ((p = (CFStringRef *)dlsym(vt, "kVTPixelRotationPropertyKey_FlipVerticalOrientation")) != NULL) vt_key_flipv = *p;
	if ((p = (CFStringRef *)dlsym(vt, "kVTRotation_0")) != NULL) vt_rot_0 = *p;
	if ((p = (CFStringRef *)dlsym(vt, "kVTRotation_CW90")) != NULL) vt_rot_cw90 = *p;
	if ((p = (CFStringRef *)dlsym(vt, "kVTRotation_180")) != NULL) vt_rot_180 = *p;
	if ((p = (CFStringRef *)dlsym(vt, "kVTRotation_CCW90")) != NULL) vt_rot_ccw90 = *p;
}

static bool
query_vt_session(void *session, int *rot_deg, bool *flip_h, bool *flip_v)
{
	*rot_deg = 0;
	*flip_h = false;
	*flip_v = false;
	resolve_vt_symbols();
	if (session == NULL || vt_copy_prop == NULL || vt_key_rot == NULL) {
		return false;
	}
	CFTypeRef val = NULL;
	if (vt_copy_prop(session, vt_key_rot, NULL, &val) == 0 && val != NULL) {
		if (vt_rot_0 != NULL && CFEqual(val, vt_rot_0)) {
			*rot_deg = 0;
		} else if (vt_rot_cw90 != NULL && CFEqual(val, vt_rot_cw90)) {
			*rot_deg = 90;
		} else if (vt_rot_180 != NULL && CFEqual(val, vt_rot_180)) {
			*rot_deg = 180;
		} else if (vt_rot_ccw90 != NULL && CFEqual(val, vt_rot_ccw90)) {
			*rot_deg = 270;
		} else {
			CFRelease(val);
			return false;
		}
		CFRelease(val);
	}
	val = NULL;
	if (vt_key_fliph != NULL && vt_copy_prop(session, vt_key_fliph, NULL, &val) == 0 && val != NULL) {
		*flip_h = (val == kCFBooleanTrue);
		CFRelease(val);
	}
	val = NULL;
	if (vt_key_flipv != NULL && vt_copy_prop(session, vt_key_flipv, NULL, &val) == 0 && val != NULL) {
		*flip_v = (val == kCFBooleanTrue);
		CFRelease(val);
	}
	return true;
}

static id<MTLRenderPipelineState>
make_pipeline(id<MTLDevice> dev, id<MTLFunction> vs, id<MTLFunction> fs, MTLPixelFormat fmt, NSError **err)
{
	MTLRenderPipelineDescriptor *desc = [[MTLRenderPipelineDescriptor alloc] init];
	desc.vertexFunction = vs;
	desc.fragmentFunction = fs;
	desc.colorAttachments[0].pixelFormat = fmt;
	id<MTLRenderPipelineState> p = [dev newRenderPipelineStateWithDescriptor:desc error:err];
	[desc release];
	return p;
}

static bool
rot_init_locked(void)
{
	if (rot_state != 0) {
		return rot_state > 0;
	}
	@autoreleasepool {
		rot_device = MTLCreateSystemDefaultDevice();
		if (rot_device == nil) {
			rot_say("hakios: cameracaptured: metal rot: no Metal device\n");
			rot_state = -1;
			return false;
		}
		rot_queue = [rot_device newCommandQueue];
		if (rot_queue == nil) {
			rot_say("hakios: cameracaptured: metal rot: no command queue\n");
			rot_state = -1;
			return false;
		}
		MTLSamplerDescriptor *sd = [[MTLSamplerDescriptor alloc] init];
		sd.minFilter = MTLSamplerMinMagFilterLinear;
		sd.magFilter = MTLSamplerMinMagFilterLinear;
		sd.sAddressMode = MTLSamplerAddressModeClampToEdge;
		sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
		rot_sampler = [rot_device newSamplerStateWithDescriptor:sd];
		[sd release];

		NSError *err = nil;
		id<MTLLibrary> lib = [rot_device newLibraryWithSource:rot_shader_source options:nil error:&err];
		if (lib == nil) {
			rot_say("hakios: cameracaptured: metal rot: compile failed: %s\n",
			    err != nil ? err.localizedDescription.UTF8String : "unknown");
			rot_state = -1;
			return false;
		}
		id<MTLFunction> vs = [lib newFunctionWithName:@"hakios_rot_vs"];
		id<MTLFunction> fy = [lib newFunctionWithName:@"hakios_rot_y"];
		id<MTLFunction> fuv = [lib newFunctionWithName:@"hakios_rot_uv"];
		rot_pipe_y8 = make_pipeline(rot_device, vs, fy, MTLPixelFormatR8Unorm, &err);
		rot_pipe_uv8 = make_pipeline(rot_device, vs, fuv, MTLPixelFormatRG8Unorm, &err);
		rot_pipe_y16 = make_pipeline(rot_device, vs, fy, MTLPixelFormatR16Unorm, &err);
		rot_pipe_uv16 = make_pipeline(rot_device, vs, fuv, MTLPixelFormatRG16Unorm, &err);
		[vs release];
		[fy release];
		[fuv release];
		[lib release];
		if (rot_sampler == nil || rot_pipe_y8 == nil || rot_pipe_uv8 == nil || rot_pipe_y16 == nil || rot_pipe_uv16 == nil) {
			rot_say("hakios: cameracaptured: metal rot: pipeline failed: %s\n",
			    err != nil ? err.localizedDescription.UTF8String : "unknown");
			rot_state = -1;
			return false;
		}
		rot_state = 1;
		return true;
	}
}

static void
build_plane_params(struct rot_vertex_params *vp, struct rot_frag_params *fp,
    double src_w, double src_h, double sx, double sy, double sw, double sh,
    double dst_w, double dst_h, double dx, double dy, double dw, double dh,
    int rot_deg, bool flip_h, bool flip_v, bool full_dst,
    float c0, float c1)
{
	/* Triangle strip corners: 0=(0,0) TL, 1=(1,0) TR, 2=(0,1) BL, 3=(1,1) BR */
	static const double cx[4] = { 0.0, 1.0, 0.0, 1.0 };
	static const double cy[4] = { 0.0, 0.0, 1.0, 1.0 };

	const double u0 = sx / src_w, u1 = (sx + sw) / src_w;
	const double v0 = sy / src_h, v1 = (sy + sh) / src_h;

	for (int i = 0; i < 4; i++) {
		double px, py, lx, ly;
		if (full_dst) {
			px = cx[i] * dst_w;
			py = cy[i] * dst_h;
			lx = (px - dx) / dw;
			ly = (py - dy) / dh;
		} else {
			px = dx + cx[i] * dw;
			py = dy + cy[i] * dh;
			lx = cx[i];
			ly = cy[i];
		}
		vp->pos[i][0] = (float)(px / dst_w * 2.0 - 1.0);
		vp->pos[i][1] = (float)(1.0 - py / dst_h * 2.0);
		vp->loc[i][0] = (float)lx;
		vp->loc[i][1] = (float)ly;

		/* VTPixelRotationSession applies rotation first, then H/V flip in output space.
		 * Inverse mapping (dst -> src): undo flips first, then undo rotation. */
		double tx = flip_h ? (1.0 - lx) : lx;
		double ty = flip_v ? (1.0 - ly) : ly;
		double rx, ry;
		switch (rot_deg) {
		case 90:        /* CW90 */
			rx = ty;
			ry = 1.0 - tx;
			break;
		case 180:
			rx = 1.0 - tx;
			ry = 1.0 - ty;
			break;
		case 270:       /* CCW90 */
			rx = 1.0 - ty;
			ry = tx;
			break;
		default:        /* 0 */
			rx = tx;
			ry = ty;
			break;
		}
		vp->uv[i][0] = (float)(u0 + rx * (u1 - u0));
		vp->uv[i][1] = (float)(v0 + ry * (v1 - v0));
	}

	/* Clamp UV inside sr by half a texel so linear filtering never bleeds across crop edges. */
	double umin = (sx + 0.5) / src_w, umax = (sx + sw - 0.5) / src_w;
	double vmin = (sy + 0.5) / src_h, vmax = (sy + sh - 0.5) / src_h;
	if (umin > umax) umin = umax = (sx + sw * 0.5) / src_w;
	if (vmin > vmax) vmin = vmax = (sy + sh * 0.5) / src_h;
	fp->uv_clamp[0] = (float)umin;
	fp->uv_clamp[1] = (float)vmin;
	fp->uv_clamp[2] = (float)umax;
	fp->uv_clamp[3] = (float)vmax;
	fp->clear_val[0] = c0;
	fp->clear_val[1] = c1;
	fp->clear_val[2] = 0.0f;
	fp->clear_val[3] = 1.0f;
}

static id<MTLTexture>
plane_texture(id<MTLDevice> dev, IOSurfaceRef surf, size_t plane, MTLPixelFormat fmt, MTLTextureUsage usage)
{
	size_t w = IOSurfaceGetWidthOfPlane(surf, plane);
	size_t h = IOSurfaceGetHeightOfPlane(surf, plane);
	if (w == 0 || h == 0) {
		return nil;
	}
	MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
	d.usage = usage;
	return [dev newTextureWithDescriptor:d iosurface:surf plane:plane];
}

bool
hakios_camera_metal_rot(void *vt_session, CVPixelBufferRef src, double sx, double sy, double sw, double sh,
    CVPixelBufferRef dst, double dx, double dy, double dw, double dh, bool black_fill)
{
	if (src == NULL || dst == NULL || !isfinite(sx) || !isfinite(sy) || !isfinite(sw) || !isfinite(sh) ||
	    !isfinite(dx) || !isfinite(dy) || !isfinite(dw) || !isfinite(dh) || sw < 2.0 || sh < 2.0 || dw < 2.0 || dh < 2.0) {
		return false;
	}
	const OSType sf = CVPixelBufferGetPixelFormatType(src), df = CVPixelBufferGetPixelFormatType(dst);
	if (sf != df || (sf != 'x420' && sf != '420f' && sf != '420v')) {
		return false;
	}
	IOSurfaceRef ssurf = CVPixelBufferGetIOSurface(src), dsurf = CVPixelBufferGetIOSurface(dst);
	if (ssurf == NULL || dsurf == NULL || IOSurfaceGetPlaneCount(ssurf) != 2 || IOSurfaceGetPlaneCount(dsurf) != 2) {
		return false;
	}
	int rot_deg = 0;
	bool flip_h = false, flip_v = false;
	if (!query_vt_session(vt_session, &rot_deg, &flip_h, &flip_v)) {
		return false;
	}

	pthread_mutex_lock(&rot_lock);
	const bool ready = rot_init_locked();
	pthread_mutex_unlock(&rot_lock);
	if (!ready) {
		return false;
	}

	const bool ten = (sf == 'x420');
	const MTLPixelFormat y_fmt = ten ? MTLPixelFormatR16Unorm : MTLPixelFormatR8Unorm;
	const MTLPixelFormat uv_fmt = ten ? MTLPixelFormatRG16Unorm : MTLPixelFormatRG8Unorm;
	const float y_clear = ten ? (4096.0f / 65535.0f) : (sf == '420v' ? (16.0f / 255.0f) : 0.0f);
	const float uv_clear = ten ? (32768.0f / 65535.0f) : (128.0f / 255.0f);

	const double src_w = (double)IOSurfaceGetWidthOfPlane(ssurf, 0);
	const double src_h = (double)IOSurfaceGetHeightOfPlane(ssurf, 0);
	const double dst_w = (double)IOSurfaceGetWidthOfPlane(dsurf, 0);
	const double dst_h = (double)IOSurfaceGetHeightOfPlane(dsurf, 0);
	const double uv_sw = (double)IOSurfaceGetWidthOfPlane(ssurf, 1);
	const double uv_sh = (double)IOSurfaceGetHeightOfPlane(ssurf, 1);
	const double uv_dw = (double)IOSurfaceGetWidthOfPlane(dsurf, 1);
	const double uv_dh = (double)IOSurfaceGetHeightOfPlane(dsurf, 1);
	if (src_w < 2 || src_h < 2 || dst_w < 2 || dst_h < 2 || uv_sw < 1 || uv_sh < 1 || uv_dw < 1 || uv_dh < 1) {
		return false;
	}

	const bool covers_all = (dx <= 0.5 && dy <= 0.5 && dx + dw >= dst_w - 0.5 && dy + dh >= dst_h - 0.5);
	const bool full_dst = black_fill || covers_all;

	struct rot_vertex_params vp_y, vp_uv;
	struct rot_frag_params fp_y, fp_uv;
	build_plane_params(&vp_y, &fp_y, src_w, src_h, sx, sy, sw, sh, dst_w, dst_h, dx, dy, dw, dh,
	    rot_deg, flip_h, flip_v, full_dst, y_clear, 0.0f);
	build_plane_params(&vp_uv, &fp_uv, uv_sw, uv_sh, sx * 0.5, sy * 0.5, sw * 0.5, sh * 0.5,
	    uv_dw, uv_dh, dx * 0.5, dy * 0.5, dw * 0.5, dh * 0.5,
	    rot_deg, flip_h, flip_v, full_dst, uv_clear, uv_clear);

	bool ok = false;
	@autoreleasepool {
		id<MTLTexture> sy_tex = plane_texture(rot_device, ssurf, 0, y_fmt, MTLTextureUsageShaderRead);
		id<MTLTexture> suv_tex = plane_texture(rot_device, ssurf, 1, uv_fmt, MTLTextureUsageShaderRead);
		id<MTLTexture> dy_tex = plane_texture(rot_device, dsurf, 0, y_fmt, MTLTextureUsageRenderTarget);
		id<MTLTexture> duv_tex = plane_texture(rot_device, dsurf, 1, uv_fmt, MTLTextureUsageRenderTarget);
		if (sy_tex != nil && suv_tex != nil && dy_tex != nil && duv_tex != nil) {
			id<MTLCommandBuffer> cb = [rot_queue commandBuffer];
			if (cb != nil) {
				MTLLoadAction la = full_dst ? MTLLoadActionDontCare : MTLLoadActionLoad;

				MTLRenderPassDescriptor *rdy = [MTLRenderPassDescriptor renderPassDescriptor];
				rdy.colorAttachments[0].texture = dy_tex;
				rdy.colorAttachments[0].loadAction = la;
				rdy.colorAttachments[0].storeAction = MTLStoreActionStore;
				id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rdy];
				if (enc != nil) {
					[enc setRenderPipelineState:ten ? rot_pipe_y16 : rot_pipe_y8];
					[enc setVertexBytes:&vp_y length:sizeof(vp_y) atIndex:0];
					[enc setFragmentBytes:&fp_y length:sizeof(fp_y) atIndex:0];
					[enc setFragmentTexture:sy_tex atIndex:0];
					[enc setFragmentSamplerState:rot_sampler atIndex:0];
					[enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
					[enc endEncoding];
				}

				MTLRenderPassDescriptor *rduv = [MTLRenderPassDescriptor renderPassDescriptor];
				rduv.colorAttachments[0].texture = duv_tex;
				rduv.colorAttachments[0].loadAction = la;
				rduv.colorAttachments[0].storeAction = MTLStoreActionStore;
				id<MTLRenderCommandEncoder> enc2 = [cb renderCommandEncoderWithDescriptor:rduv];
				if (enc2 != nil) {
					[enc2 setRenderPipelineState:ten ? rot_pipe_uv16 : rot_pipe_uv8];
					[enc2 setVertexBytes:&vp_uv length:sizeof(vp_uv) atIndex:0];
					[enc2 setFragmentBytes:&fp_uv length:sizeof(fp_uv) atIndex:0];
					[enc2 setFragmentTexture:suv_tex atIndex:0];
					[enc2 setFragmentSamplerState:rot_sampler atIndex:0];
					[enc2 drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
					[enc2 endEncoding];
				}

				if (enc != nil && enc2 != nil) {
					[cb commit];
					[cb waitUntilCompleted];
					ok = (cb.status == MTLCommandBufferStatusCompleted);
				}
			}
		}
		[sy_tex release];
		[suv_tex release];
		[dy_tex release];
		[duv_tex release];
	}

	if (ok) {
		static OSType last_fmt;
		static int last_rot = -1;
		static size_t last_sw, last_dw;
		if (sf != last_fmt || rot_deg != last_rot || (size_t)src_w != last_sw || (size_t)dst_w != last_dw) {
			last_fmt = sf;
			last_rot = rot_deg;
			last_sw = (size_t)src_w;
			last_dw = (size_t)dst_w;
			rot_say("hakios: cameracaptured: Metal preview rot '%c%c%c%c' %.0fx%.0f -> %.0fx%.0f (rot %d, flipH %d, flipV %d)\n",
			    (char)(sf >> 24), (char)(sf >> 16), (char)(sf >> 8), (char)sf, src_w, src_h, dst_w, dst_h,
			    rot_deg, flip_h ? 1 : 0, flip_v ? 1 : 0);
		}
	}
	return ok;
}
