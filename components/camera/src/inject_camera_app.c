/*
 * libhakios-camapp.dylib: Camera.app's preview given a size (iOS 26/27; etc/inject.conf names Camera).
 *
 * The preview is an AVSpatialOverCaptureVideoPreviewLayer whose one sublayer shows the session's image queue
 * (contents a CASlotProxy). AVFoundation sizes that sublayer from the over-capture geometry: the wide camera's
 * frame within the ultra wide's, from their base zoom factors -- and there is one camera here, whose camera
 * information has no base zoom factor (cameracaptured's preview stitcher reads it as 0 too). The size came out
 * 0x0 at the layer's centre (a layer dump on com.hakios.layers, logs/041316-run.log in hakios-sm7325): the frames
 * reached the image queue about 8 a second, cameracaptured and the window server did their work, and the preview
 * was black. A sublayer of the preview layer given an empty or NaN size takes the preview layer's bounds instead:
 * the picture fills the preview, as AVLayerVideoGravityResizeAspectFill would with one camera.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <math.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

typedef struct { double x, y, w, h; } rect;

static void
say(const char *format, ...)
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

static Class preview_class;

static bool
usable(rect r)
{
	return isfinite(r.x) && isfinite(r.y) && isfinite(r.w) && isfinite(r.h) && r.w > 0 && r.h > 0;
}

static void (*original_set_bounds)(id, SEL, rect);
static void (*original_set_frame)(id, SEL, rect);

static bool
is_preview(id layer)
{
	for (Class c = object_getClass(layer); c != Nil; c = class_getSuperclass(c)) {
		if (c == preview_class) {
			return true;
		}
	}
	return false;
}

static bool
fix(id self, rect *r, const char *what)
{
	static int told;
	id super;
	rect bounds;

	if (usable(*r) || preview_class == Nil) {
		return false;
	}
	super = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("superlayer"));
	if (super == nil || !is_preview(super)) {
		return false;
	}
	bounds = ((rect (*)(id, SEL))objc_msgSend)(super, sel_registerName("bounds"));
	if (!usable(bounds)) {
		return false;
	}
	if (!told) {
		told = 1;
		say("hakios: Camera: the preview's picture layer was given %s %g,%g %gx%g: the preview layer's %gx%g instead\n", what,
		    r->x, r->y, r->w, r->h, bounds.w, bounds.h);
	}
	*r = bounds;
	return true;
}

static void
set_bounds(id self, SEL sel, rect r)
{
	(void)fix(self, &r, "bounds");
	original_set_bounds(self, sel, r);
}

static void
set_frame(id self, SEL sel, rect r)
{
	(void)fix(self, &r, "frame");
	original_set_frame(self, sel, r);
}

/*
 * And where AVFoundation gives the sublayer no size at all (it stays at its first, 0x0), at the preview layer's
 * layout: each sublayer without a usable size gets the preview layer's bounds, centred.
 */
typedef void (*layout_fn)(id, SEL);
static layout_fn original_layouts[2];
static Class layout_classes[2];

static void
fix_sublayers(id self)
{
	static int told;
	rect bounds = ((rect (*)(id, SEL))objc_msgSend)(self, sel_registerName("bounds"));
	id sublayers = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("sublayers"));
	long count = sublayers != nil ? ((long (*)(id, SEL))objc_msgSend)(sublayers, sel_registerName("count")) : 0;

	if (!usable(bounds)) {
		return;
	}
	for (long i = 0; i < count; i++) {
		id sub = ((id (*)(id, SEL, long))objc_msgSend)(sublayers, sel_registerName("objectAtIndex:"), i);
		rect b = ((rect (*)(id, SEL))objc_msgSend)(sub, sel_registerName("bounds"));
		struct { double x, y; } centre = { bounds.x + bounds.w / 2, bounds.y + bounds.h / 2 };

		if (usable(b)) {
			continue;
		}
		if (told < 3) {
			told++;
			say("hakios: Camera: the preview's sublayer %s had bounds %g,%g %gx%g at layout: the preview's %gx%g instead\n",
			    object_getClassName(sub), b.x, b.y, b.w, b.h, bounds.w, bounds.h);
		}
		original_set_bounds(sub, sel_registerName("setBounds:"), (rect){ 0, 0, bounds.w, bounds.h });
		((void (*)(id, SEL, typeof(centre)))objc_msgSend)(sub, sel_registerName("setPosition:"), centre);
	}
}

static void
layout_0(id self, SEL sel)
{
	original_layouts[0](self, sel);
	fix_sublayers(self);
}

static void
layout_1(id self, SEL sel)
{
	original_layouts[1](self, sel);
	fix_sublayers(self);
}

typedef void (*add_fn)(id, SEL, id);
typedef void (*insert_fn)(id, SEL, id, unsigned);
static add_fn original_add;
static insert_fn original_insert;

static void
add_sublayer(id self, SEL sel, id layer)
{
	original_add(self, sel, layer);
	fix_sublayers(self);
}

static void
insert_sublayer(id self, SEL sel, id layer, unsigned index)
{
	original_insert(self, sel, layer, index);
	fix_sublayers(self);
}

static void
hook_layout(void)
{
	static const char *const names[2] = { "AVCaptureVideoPreviewLayer", "AVSpatialOverCaptureVideoPreviewLayer" };
	static const IMP with[2] = { (IMP)layout_0, (IMP)layout_1 };
	SEL layout = sel_registerName("layoutSublayers");

	for (int i = 0; i < 2; i++) {
		Class c = objc_getClass(names[i]);
		Method m = c != Nil ? class_getInstanceMethod(c, layout) : NULL;

		if (m == NULL) {
			continue;
		}
		/* (a method of its own, or one it inherits: the latter is added to the class, not replaced in CALayer) */
		if (class_addMethod(c, layout, with[i], method_getTypeEncoding(m))) {
			original_layouts[i] = (layout_fn)method_getImplementation(m);
		} else {
			original_layouts[i] = (layout_fn)method_setImplementation(m, with[i]);
		}
		layout_classes[i] = c;
	}
	{
		Class c = objc_getClass("AVCaptureVideoPreviewLayer");
		SEL add = sel_registerName("addSublayer:"), insert = sel_registerName("insertSublayer:atIndex:");
		Method a = c != Nil ? class_getInstanceMethod(c, add) : NULL, n = c != Nil ? class_getInstanceMethod(c, insert) : NULL;

		if (a != NULL) {
			original_add = (add_fn)method_getImplementation(a);
			if (!class_addMethod(c, add, (IMP)add_sublayer, method_getTypeEncoding(a))) {
				original_add = (add_fn)method_setImplementation(a, (IMP)add_sublayer);
			}
		}
		if (n != NULL) {
			original_insert = (insert_fn)method_getImplementation(n);
			if (!class_addMethod(c, insert, (IMP)insert_sublayer, method_getTypeEncoding(n))) {
				original_insert = (insert_fn)method_setImplementation(n, (IMP)insert_sublayer);
			}
		}
	}
}

/*
 * One camera each side, not the iPhone 11's: the identity's capabilities (CameraUI's CAMCaptureCapabilities) said a
 * back ultra wide and a wide-dual device. Camera.app asked for BackWideDual, fell back to the back camera ("Failed to
 * find device BackWideDual for mode Photo. Falling back to BackWide") and kept the dual device's zoom, where 1x on the
 * screen is zoom factor 2 (the wide camera within the ultra wide's picture): the preview and every photo were the
 * middle half of the sensor (FinalCropRect 0.25, 0.25, 0.5 x 0.5). No ultra wide and no dual: 1x is the whole sensor.
 */
static BOOL
not_here(__unused id self, __unused SEL selector)
{
	return NO;
}

static void
one_camera_each_side(void)
{
	static const char *const answers[] = {
		"isBackSuperWideSupported", "isFrontSuperWideSupported", "isSuperWideSupported",
		"isSuperWideSupportedForDevicePosition:", "isSuperWideSupportedForMode:devicePosition:videoConfiguration:",
		"_isSuperWideZoomSupportedForMode:devicePosition:videoConfiguration:", "isBackQuadraSuperWideSupported",
		"isBackWideDualSupported", "isFrontWideDualSupported", "isWideDualSupported", "isWideDualSupportedForDevicePosition:",
		"isBackDualSupported", "isFrontDualSupported", "isDualSupported", "isDualSupportedForDevicePosition:",
		"isDualSupportedForMode:devicePosition:videoConfiguration:videoStabilizationStrength:",
	};
	Class capabilities = objc_getClass("CAMCaptureCapabilities");
	unsigned done = 0;

	if (capabilities == Nil) {
		say("hakios: Camera: no CAMCaptureCapabilities: its cameras are the identity's\n");
		return;
	}
	for (unsigned i = 0; i < sizeof(answers) / sizeof(answers[0]); i++) {
		Method m = class_getInstanceMethod(capabilities, sel_registerName(answers[i]));
		const char *types = m != NULL ? method_getTypeEncoding(m) : NULL;

		if (types != NULL && (types[0] == 'B' || types[0] == 'c')) {
			method_setImplementation(m, (IMP)not_here);
			done++;
		}
	}
	say("hakios: Camera: one camera each side, no ultra wide or dual device (%u of %zu answers)\n", done,
	    sizeof(answers) / sizeof(answers[0]));
}

/* What the identity's cameras have and these have not. The ultra-wide's sensor has no mode above 60 frames a second: in
 * Slo-mo 0.5x was offered and gave 30. The front camera has no 4K at 60: Video said it and kept the rate from before. */
enum { CAPTURE_MODE_SLOMO = 2 };
static BOOL (*original_super_wide)(id, SEL, long, long, long);

static BOOL
super_wide_but_slomo(id self, SEL selector, long mode, long position, long configuration)
{
	return mode != CAPTURE_MODE_SLOMO && original_super_wide(self, selector, mode, position, configuration);
}

static void
only_these_cameras_rates(void)
{
	Class capabilities = objc_getClass("CAMCaptureCapabilities");
	Method m = capabilities == Nil ? NULL : class_getInstanceMethod(capabilities,
	    sel_registerName("isSuperWideSupportedForMode:devicePosition:videoConfiguration:"));

	if (m == NULL) {
		say("hakios: Camera: Slo-mo's ultra-wide is the identity's\n");
		return;
	}
	original_super_wide = (BOOL (*)(id, SEL, long, long, long))method_setImplementation(m, (IMP)super_wide_but_slomo);
	m = class_getInstanceMethod(capabilities, sel_registerName("isFront4k60VideoSupported"));
	if (m == NULL) {
		say("hakios: Camera: the front camera's 4K at 60 is the identity's\n");
		return;
	}
	method_setImplementation(m, (IMP)not_here);
}

/* The iOS 27 mode dial places an adaptive-luminance backdrop below its titles and the liquid lens. On negroni
 * that backdrop sometimes turns white. Give its existing masked container a fixed color instead. */
static Class loupe_backdrop_class;
static layout_fn original_loupe_layout;

static bool
is_loupe_backdrop(id layer)
{
	if (object_getClass(layer) != loupe_backdrop_class) {
		return false;
	}
	id filters = ((id (*)(id, SEL))objc_msgSend)(layer, sel_registerName("filters"));
	unsigned long count = ((unsigned long (*)(id, SEL))objc_msgSend)(filters, sel_registerName("count"));
	for (unsigned long i = 0; i < count; ++i) {
		id filter = ((id (*)(id, SEL, unsigned long))objc_msgSend)(filters, sel_registerName("objectAtIndex:"), i);
		SEL type_selector = sel_registerName("type");
		if (!class_respondsToSelector(object_getClass(filter), type_selector)) {
			continue;
		}
		id type = ((id (*)(id, SEL))objc_msgSend)(filter, type_selector);
		const char *name = ((const char *(*)(id, SEL))objc_msgSend)(type, sel_registerName("UTF8String"));
		if (name != NULL && strcmp(name, "limitAveragePixelLuminance") == 0) {
			return true;
		}
	}
	return false;
}

static void
layout_mode_loupe(id self, SEL selector)
{
	original_loupe_layout(self, selector);
	SEL superlayer = sel_registerName("superlayer"), sublayers = sel_registerName("sublayers");
	SEL frame = sel_registerName("frame"), count = sel_registerName("count"), at = sel_registerName("objectAtIndex:");
	id wrapper = ((id (*)(id, SEL))objc_msgSend)(self, superlayer);
	id parent = ((id (*)(id, SEL))objc_msgSend)(wrapper, superlayer);
	if (parent == nil) {
		return;
	}
	rect target = ((rect (*)(id, SEL))objc_msgSend)(wrapper, frame);
	id siblings = ((id (*)(id, SEL))objc_msgSend)(parent, sublayers);
	unsigned long n = ((unsigned long (*)(id, SEL))objc_msgSend)(siblings, count);
	for (unsigned long i = 0; i < n; ++i) {
		id sibling = ((id (*)(id, SEL, unsigned long))objc_msgSend)(siblings, at, i);
		if (sibling == wrapper) {
			break;
		}
		rect candidate = ((rect (*)(id, SEL))objc_msgSend)(sibling, frame);
		id mask = ((id (*)(id, SEL))objc_msgSend)(sibling, sel_registerName("mask"));
		if (mask == nil || candidate.x != target.x || candidate.y != target.y || candidate.w != target.w || candidate.h != target.h) {
			continue;
		}
		id children = ((id (*)(id, SEL))objc_msgSend)(sibling, sublayers);
		if (((unsigned long (*)(id, SEL))objc_msgSend)(children, count) != 1) {
			continue;
		}
		id backdrop = ((id (*)(id, SEL, unsigned long))objc_msgSend)(children, at, 0);
		if (!is_loupe_backdrop(backdrop)) {
			continue;
		}
		id color = ((id (*)(id, SEL, double, double))objc_msgSend)((id)objc_getClass("UIColor"),
		    sel_registerName("colorWithWhite:alpha:"), 0.13, 1);
		const void *fill = ((const void *(*)(id, SEL))objc_msgSend)(color, sel_registerName("CGColor"));
		if (fill == NULL) {
			return;
		}
		SEL hidden = sel_registerName("isHidden");
		bool was_hidden = ((BOOL (*)(id, SEL))objc_msgSend)(backdrop, hidden);
		id transaction = (id)objc_getClass("CATransaction");
		((void (*)(id, SEL))objc_msgSend)(transaction, sel_registerName("begin"));
		((void (*)(id, SEL, BOOL))objc_msgSend)(transaction, sel_registerName("setDisableActions:"), YES);
		((void (*)(id, SEL, const void *))objc_msgSend)(sibling, sel_registerName("setBackgroundColor:"), fill);
		((void (*)(id, SEL, BOOL))objc_msgSend)(backdrop, sel_registerName("setHidden:"), YES);
		((void (*)(id, SEL))objc_msgSend)(transaction, sel_registerName("commit"));
		if (!was_hidden) {
			say("hakios: Camera: the mode loupe uses a steady fill on negroni\n");
		}
		return;
	}
}

static void
hook_mode_loupe(Class layer)
{
	char board[32] = {0};
	size_t length = sizeof(board);
	if (sysctlbyname("hw.board.name", board, &length, NULL, 0) != 0 || strcmp(board, "negroni") != 0) {
		return;
	}
	loupe_backdrop_class = objc_getClass("CABackdropLayer");
	if (loupe_backdrop_class == Nil) {
		return;
	}
	SEL layout = sel_registerName("layoutSublayers");
	const char *image = "/System/Library/PrivateFrameworks/CameraUI.framework/CameraUI";
	const char suffix[] = "ModeLoupeLayer";
	unsigned count = 0;
	const char **names = objc_copyClassNamesForImage(image, &count);
	for (unsigned i = 0; i < count; ++i) {
		const char *name = names[i];
		size_t size = strlen(name), suffix_size = sizeof(suffix) - 1;
		if (size < suffix_size || strcmp(name + size - suffix_size, suffix) != 0) {
			continue;
		}
		Class loupe = objc_getClass(name);
		Method method = class_getInstanceMethod(loupe, layout);
		if (class_getSuperclass(loupe) == layer && method != NULL && method != class_getInstanceMethod(layer, layout)) {
			original_loupe_layout = (layout_fn)method_getImplementation(method);
			method_setImplementation(method, (IMP)layout_mode_loupe);
			break;
		}
	}
	free(names);
}

/*
 * The glass behind the strip of modes (UIKit's UISDFBackdropView, a CABackdropLayer) takes what is under it anew every
 * 1/30 s by a clock of its own (updateRate). In the video modes that is the preview, 30 pictures a second by the camera's
 * clock: out of step, the window server drew the whole screen for each of the two, up to 60 times a second. At 0, as
 * Camera's other blurs have it, the glass follows what is under it, in the same frame.
 */
static void (*original_set_update_rate)(id, SEL, double);

static void
set_update_rate(id self, SEL sel, double seconds)
{
	static bool told;

	if (seconds > 0) {
		if (!told) {
			told = true;
			say("hakios: Camera: the glass follows the picture under it, not a clock of its own (every %.1f ms)\n", seconds * 1000);
		}
		seconds = 0;
	}
	original_set_update_rate(self, sel, seconds);
}

static void
hook_glass_rate(void)
{
	Class backdrop = objc_getClass("CABackdropLayer");
	Method rate = backdrop != Nil ? class_getInstanceMethod(backdrop, sel_registerName("setUpdateRate:")) : NULL;
	char type[8] = "";

	if (rate != NULL) {
		method_getArgumentType(rate, 2, type, sizeof(type));
	}
	if (strcmp(type, "d") != 0) {
		say("hakios: Camera: no -[CABackdropLayer setUpdateRate:] of a double here: the glass keeps its clock\n");
		return;
	}
	original_set_update_rate = (void (*)(id, SEL, double))method_getImplementation(rate);
	method_setImplementation(rate, (IMP)set_update_rate);
}

/*
 * When the board also has a 3x telephoto sensor (e.g. negroni's OV08A10), insert a 3.0x CAMZoomPoint
 * into BackWideDual's continuous zoom platter (0.5x, 1.0x, 5.0x max -> 0.5x, 1.0x, 3.0x, 5.0x max)
 * so Camera.app renders a native ".5 | 1x | 3" pill bar that taps straight into optical 3x handoff.
 */
static BOOL (*original_zc_config)(id, SEL, double, id, BOOL, BOOL, BOOL);

static BOOL
zoom_control_config(id self, SEL sel, double z, id pts, BOOL create_max, BOOL compact, BOOL animated)
{
	id use_pts = pts;

	if (pts != nil && ((unsigned long (*)(id, SEL))objc_msgSend)(pts, sel_registerName("count")) == 3) {
		SEL at = sel_registerName("objectAtIndex:");
		SEL disp = sel_registerName("displayZoomFactor");
		SEL zf = sel_registerName("zoomFactor");
		id p0 = ((id (*)(id, SEL, unsigned long))objc_msgSend)(pts, at, 0);
		id p1 = ((id (*)(id, SEL, unsigned long))objc_msgSend)(pts, at, 1);
		id p2 = ((id (*)(id, SEL, unsigned long))objc_msgSend)(pts, at, 2);
		double d0 = ((double (*)(id, SEL))objc_msgSend)(p0, disp);
		double d1 = ((double (*)(id, SEL))objc_msgSend)(p1, disp);
		double d2 = ((double (*)(id, SEL))objc_msgSend)(p2, disp);
		double f1 = ((double (*)(id, SEL))objc_msgSend)(p1, zf);
		double f2 = ((double (*)(id, SEL))objc_msgSend)(p2, zf);

		if (fabs(d0 - 0.5) < 0.05 && fabs(d1 - 1.0) < 0.05 && d2 >= 3.05 && f1 * 3.0 <= f2) {
			Class zp = objc_getClass("CAMZoomPoint");
			id p3 = zp != Nil ? ((id (*)(id, SEL, double, double))objc_msgSend)((id)zp,
			    sel_registerName("zoomPointWithFactor:displayed:"), f1 * 3.0, 3.0) : nil;
			if (p3 != nil) {
				id marr = ((id (*)(id, SEL))objc_msgSend)(pts, sel_registerName("mutableCopy"));
				((void (*)(id, SEL, id, unsigned long))objc_msgSend)(marr,
				    sel_registerName("insertObject:atIndex:"), p3, 2);
				use_pts = marr;
			}
		}
	}
	BOOL ret = original_zc_config(self, sel, z, use_pts, create_max, compact, animated);
	if (use_pts != pts) {
		((void (*)(id, SEL))objc_msgSend)(use_pts, sel_registerName("release"));
	}
	return ret;
}

/* The identity ends the zoom at 3x in Video and 5x in Photo, by its two cameras. With a 3x telephoto behind them: at 9x and
 * 15x, as the iPhones that have one. (Factors are the ultra-wide's: 2 is 1x.) */
static double
video_zoom_most(__unused id self, __unused SEL sel)
{
	return 18;
}

static double
photo_zoom_most(__unused id self, __unused SEL sel)
{
	return 30;
}

static void
hook_zoom_most(void)
{
	Class capabilities = objc_getClass("CAMCaptureCapabilities");
	static const struct { const char *name; IMP most; } limits[] = {
		{ "_backWideDualVideoModeMaximumZoomFactor", (IMP)video_zoom_most },
		{ "_backWideDualPhotoModeMaximumZoomFactor", (IMP)photo_zoom_most },
	};

	for (unsigned i = 0; i < sizeof(limits) / sizeof(limits[0]); i++) {
		Method m = capabilities != Nil ? class_getInstanceMethod(capabilities, sel_registerName(limits[i].name)) : NULL;
		const char *types = m != NULL ? method_getTypeEncoding(m) : NULL;

		if (types == NULL || types[0] != 'd') {
			say("hakios: Camera: %s is not here (%s): the identity's zoom\n", limits[i].name, types ? types : "none");
			continue;
		}
		say("hakios: Camera: %s %g -> %g\n", limits[i].name,
		    ((double (*)(id, SEL))method_getImplementation(m))(((id (*)(id, SEL))objc_msgSend)((id)capabilities,
		    sel_registerName("capabilities")), sel_registerName(limits[i].name)),
		    ((double (*)(id, SEL))limits[i].most)(nil, NULL));
		method_setImplementation(m, limits[i].most);
	}
}

static void
hook_tele_zoom_pill(void)
{
	Class zc = objc_getClass("CAMZoomControl");
	SEL sel = sel_registerName("configureForContinuousZoomWithZoomFactor:zoomPoints:createButtonForMaxZoomFactor:compactPlatterLayout:animated:");
	Method m = zc != Nil ? class_getInstanceMethod(zc, sel) : NULL;

	if (m != NULL) {
		original_zc_config = (BOOL (*)(id, SEL, double, id, BOOL, BOOL, BOOL))method_setImplementation(m, (IMP)zoom_control_config);
		say("hakios: Camera: 3x telephoto zoom pill enabled (.5 | 1x | 3)\n");
	}
}

/*
 * HDR video. AVFoundation's table of the models has no HDR frame rate for an iPhone 11 (AVGQCameraHDR10BitVideoCaptureMaxFPS),
 * and by it Camera and its page in Settings hide "HDR Video". These cameras' formats have it (inject_capture.c), up to 60
 * frames a second in 1080p. Settings opens CameraUI only when its page is.
 */
static BOOL
here(__unused id self, __unused SEL selector)
{
	return YES;
}

/* 4K at 60 is recorded without: the camera has no such format in ten bits (inject_capture.c says why). */
#define VIDEO_4K60 9    /* (as Camera counts what "Record Video" offers; 1080p at 60 is 1) */
static BOOL (*original_hdr_for)(id, SEL, long, long);

static BOOL
hdr_for(id self, SEL selector, long configuration, long encoding)
{
	return configuration != VIDEO_4K60 && original_hdr_for(self, selector, configuration, encoding);
}

static void
hdr_video(void)
{
	static const char *const answers[] = { "isHDR10BitVideoSupported", "isHDR10BitVideoSupports60FPS" };
	static bool done;
	Class capabilities = done ? Nil : objc_getClass("CAMCaptureCapabilities");

	if (capabilities == Nil) {
		return;
	}
	done = true;
	for (unsigned i = 0; i < sizeof(answers) / sizeof(answers[0]); i++) {
		Method m = class_getInstanceMethod(capabilities, sel_registerName(answers[i]));

		if (m == NULL) {
			say("hakios: Camera: no %s: HDR video is the identity's\n", answers[i]);
			continue;
		}
		method_setImplementation(m, (IMP)here);
	}
	Method each = class_getInstanceMethod(capabilities, sel_registerName("isHDR10BitVideoSupportedForVideoConfiguration:videoEncodingBehavior:"));

	if (each != NULL) {
		original_hdr_for = (BOOL (*)(id, SEL, long, long))method_getImplementation(each);
		method_setImplementation(each, (IMP)hdr_for);
	}
	say("hakios: %s: HDR video offered\n", getprogname());
}

/*
 * Photographs of 24 megapixels ("HEIF 24", as Camera counts them 2, 12 megapixels being 1): the main camera's frames made one
 * finer than any (camera_large.h), and an iPhone 11 has none. Camera and its page in Settings offer the sizes these tables say,
 * by Camera's mode, and the choice at the top of the screen where "Resolution Control" is on: it is, until somebody turns it
 * off. An iPhone that has them takes them unless it is told otherwise, and so does this.
 */
#define PHOTO_12MP 1
#define PHOTO_24MP 2
static CFDictionaryRef photo_sizes, photo_size;

static CFDictionaryRef
photo_sizes_of(__unused id self, __unused SEL selector)
{
	return photo_sizes;
}

static CFDictionaryRef
photo_size_of(__unused id self, __unused SEL selector)
{
	return photo_size;
}

static void
photo_24mp(void)
{
	static bool done;
	char cams[128] = "";
	size_t cams_len = sizeof(cams);
	Class capabilities = done ? Nil : objc_getClass("CAMCaptureCapabilities");
	Method sizes = class_getInstanceMethod(capabilities, sel_registerName("_backCameraSupportedCompressedResolutionsByMode"));
	Method size = class_getInstanceMethod(capabilities, sel_registerName("_backCameraDefaultCompressedResolutionByMode"));

	if (capabilities == Nil || sysctlbyname("kern.hakios.cameras", cams, &cams_len, NULL, 0) != 0 || strstr(cams, "imx789") == NULL) {
		return;
	}
	done = true;
	if (sizes == NULL || size == NULL) {
		say("hakios: %s: the sizes of photographs are the identity's\n", getprogname());
		return;
	}
	const long photo = 0, is[] = { PHOTO_12MP, PHOTO_24MP };
	const void *mode = CFNumberCreate(NULL, kCFNumberLongType, &photo);
	const void *each[] = { CFNumberCreate(NULL, kCFNumberLongType, &is[0]), CFNumberCreate(NULL, kCFNumberLongType, &is[1]) };
	const void *both = CFArrayCreate(NULL, each, 2, &kCFTypeArrayCallBacks);

	photo_sizes = CFDictionaryCreate(NULL, &mode, &both, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	photo_size = CFDictionaryCreate(NULL, &mode, &each[1], 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	method_setImplementation(sizes, (IMP)photo_sizes_of);
	method_setImplementation(size, (IMP)photo_size_of);

	/* (what nobody has chosen yet: the size, the one Settings has, and the choice on the screen) */
	const CFStringRef domain = CFSTR("com.apple.camera"), choices[] = { CFSTR("CAMUserPreferencesDesiredPhotoResolution"),
		CFSTR("CAMUserPreferenceMaximumHEICPhotoResolution"), CFSTR("CAMUserPreferenceEnablePhotoFormatControl") };
	const CFTypeRef first[] = { each[1], each[1], kCFBooleanTrue };
	for (unsigned i = 0; i < sizeof(choices) / sizeof(choices[0]); i++) {
		CFTypeRef set = CFPreferencesCopyAppValue(choices[i], domain);

		if (set == NULL) {
			CFPreferencesSetAppValue(choices[i], first[i], domain);
		} else {
			CFRelease(set);
		}
	}
	(void)CFPreferencesAppSynchronize(domain);
	say("hakios: %s: 24-megapixel photographs offered\n", getprogname());
}

static void
image_added(__unused const struct mach_header *header, __unused intptr_t slide)
{
	hdr_video();
	photo_24mp();
}

__attribute__((constructor))
static void
camera_app_init(void)
{
	const char *name = getprogname();
	Class layer = objc_getClass("CALayer");
	Method bounds, frame;

	if (name != NULL && strcmp(name, "Preferences") == 0) {
		_dyld_register_func_for_add_image(image_added);
		return;
	}
	if (name == NULL || strcmp(name, "Camera") != 0 || layer == Nil) {
		return;
	}
	/*
	 * BackWideDual (0.5x Ultra-Wide + 1x Wide) is now advertised natively via SupportedSynchronizedStreamsGroups
	 * when the board has an ultra-wide sensor (e.g. negroni's S5KJN1SQ03). Only fall back to single-camera
	 * capabilities on boards without an ultra-wide sensor.
	 */
	{
		char cams[128] = "";
		size_t cams_len = sizeof(cams);
		if (sysctlbyname("kern.hakios.cameras", cams, &cams_len, NULL, 0) != 0 || strstr(cams, "s5kjn1sq03") == NULL) {
			one_camera_each_side();
		} else {
			say("hakios: Camera: BackWideDual enabled (0.5x ultra-wide + 1x wide)\n");
			only_these_cameras_rates();
			if (strstr(cams, "ov08a10") != NULL) {
				hook_tele_zoom_pill();
				hook_zoom_most();
			}
			hdr_video();
			photo_24mp();
		}
	}
	hook_mode_loupe(layer);
	hook_glass_rate();
	preview_class = objc_getClass("AVCaptureVideoPreviewLayer");
	bounds = class_getInstanceMethod(layer, sel_registerName("setBounds:"));
	frame = class_getInstanceMethod(layer, sel_registerName("setFrame:"));
	if (preview_class == Nil || bounds == NULL || frame == NULL) {
		say("hakios: Camera: no AVCaptureVideoPreviewLayer or CALayer setters here: the preview is left alone\n");
		return;
	}
	original_set_bounds = (void (*)(id, SEL, rect))method_setImplementation(bounds, (IMP)set_bounds);
	original_set_frame = (void (*)(id, SEL, rect))method_setImplementation(frame, (IMP)set_frame);
	hook_layout();
	say("hakios: Camera: a sublayer of the preview layer without a size takes the preview's\n");
}
