/*
 * libhakios-capture.dylib: inside cameracaptured, iOS 27's camera daemon, the flashlight.
 *
 * iOS 27 has no mediaserverd: the capture stack (CMCapture) runs in cameracaptured, and so does the
 * flashlight's server (com.apple.coremedia.flashlight). Control Center's button and AVFlashlight reach
 * it through FigFlashlightRemote; the server makes a FigFlashlightLocal for each client, which asks
 * the capture stack's device vendor (+[BWFigCaptureDeviceVendor sharedCaptureDeviceVendor]) for the
 * back camera's device and stream and sets the stream's "TorchLevel" (0 to 1). There is no camera of
 * Apple's here: no vendor, no device, and the flashlight is never available.
 *
 * Where the kernel has a flashlight (boot-arg torch=3, bsd/dev/board/torch.c: /dev/hakios-torch takes a
 * level of 0 to 1000), each FigFlashlightLocal is given a device and a stream of ours
 * (-_createDeviceAndStream), whose "TorchLevel" goes to the kernel; it says it is available
 * (-isAvailable, and in the "FlashlightAvailable" notification a client is sent as it connects),
 * and the capture stack's thermal monitor does not take the level down
 * (-[FigCaptureThermalMonitor maxTorchLevel] 1, -[FigFlashlightLocal isOverheated] NO): the kernel's
 * driver guards the light itself -- Android's current at most, a time limit, the module's fault and
 * temperature flags, the PMIC's and the battery's temperature. Everything else of FigFlashlightLocal is
 * Apple's: the levels, the notifications its clients get, the power-off.
 *
 * Methods are found by name and checked by their type encoding; a build where they differ is left
 * alone and says so. Where there is no /dev/hakios-torch nothing is changed. Messages the capture stack
 * sends our device or stream that they do not have are answered with 0 and named once in the log.
 *
 * The camera (only where the kernel has one: cam=5, /dev/hakios-camera): the capture stack's device vendor
 * is made with the create function of our capture device (components/camera/src/camera_device.c, its formats N104's
 * with HAKIOS_IOS27) in place of the one iOS looks for among the iPhones' ISP drivers in IOKit
 * (FigCaptureGetCaptureDeviceCreateFunction, which finds none here and fails after 8 s): the factory
 * +[BWFigCaptureDeviceVendor sharedCaptureDeviceVendorWithDefaultDeviceCreateFunction:] is given it when it
 * is given none. What the capture graph asks of hardware this phone has none of is refused or passed by,
 * as on 16.5 (see each below): video stabilization, the photograph's
 * SIS bracket and noise reduction -- and on iOS 27 its unified bracketing (NRF), its HDR and its packed 10-bit
 * buffers, which leave the photograph the pipeline 16.5 had; and the software HEVC encoder is registered for HEIC
 * photographs.
 *
 * (iOS 16.5 did all this in mediaserverd, by the addresses of the code it replaced:
 * userland/userland/src/inject_media.c.)
 */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <mach/mach_time.h>
#include <math.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

static int torch = -1;                  /* /dev/hakios-torch */
static Class device_class, stream_class;
static Ivar device_ivar, stream_ivar;
static unsigned level_said;
/* where the lines go: the console (the kernel's log, read with the loader's), as inject_sb.c does for processes other
 * than SpringBoard: a daemon's standard error is nowhere on Darwin 27 */
int hakios_camera_fd = 2;

static void
say(const char *format, ...) __printflike(1, 2);
static void preview_path(void);

static void
say(const char *format, ...)
{
	char line[256];
	va_list ap;
	int n;

	va_start(ap, format);
	n = vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 1) {
		n = (int)sizeof(line) - 1;
	}
	if (n > 0) {
		write(hakios_camera_fd, line, (size_t)n);
	}
}

/* a method's type encoding without the offsets ("B16@0:8" -> "B@:") */
static bool
types_are(Method m, const char *want)
{
	const char *t = m ? method_getTypeEncoding(m) : NULL;
	char out[48];
	size_t n = 0;

	if (t == NULL) {
		return false;
	}
	for (; *t != '\0' && n + 2 < sizeof(out); t++) {
		if (*t == '{') {                /* a structure by its braces only: "^{opaqueCMSampleBuffer=}" -> "^{}" */
			int depth = 1;

			out[n++] = '{';
			while (depth > 0 && t[1] != '\0') {
				t++;
				depth += *t == '{' ? 1 : *t == '}' ? -1 : 0;
			}
			out[n++] = '}';
		} else if (*t < '0' || *t > '9') {
			out[n++] = *t;
		}
	}
	out[n] = '\0';
	return strcmp(out, want) == 0;
}

static void
torch_set(uint32_t level)
{
	ssize_t written = write(torch, &level, sizeof(level));

	if (written != (ssize_t)sizeof(level) || level_said < 40) {
		level_said++;
		say("hakios: cameracaptured: the flashlight at %u of 1000%s\n", level,
		    written == (ssize_t)sizeof(level) ? "" : " (NOT TAKEN by /dev/hakios-torch)");
	}
}

/* ---- our device and stream ------------------------------------------------------------------------ */

/* the stream's -supportedProperties: none of the optional ones FigFlashlightLocal sets up */
static id
stream_properties(__unused id self, __unused SEL selector)
{
	static CFDictionaryRef none;

	if (none == NULL) {
		none = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	}
	return (id)none;
}

/* the stream's -setProperty:value: -- "TorchLevel", 0 to 1, as thousandths to the kernel */
static int
stream_set(__unused id self, __unused SEL selector, id key, id value)
{
	float level = 0;

	if (key != NULL && CFGetTypeID((CFTypeRef)key) == CFStringGetTypeID() && CFEqual((CFTypeRef)key, CFSTR("TorchLevel"))) {
		if (value != NULL && CFGetTypeID((CFTypeRef)value) == CFNumberGetTypeID()) {
			CFNumberGetValue((CFNumberRef)value, kCFNumberFloatType, &level);
		}
		level = level < 0 ? 0 : level > 1 ? 1 : level;
		torch_set((uint32_t)(level * 1000 + 0.5f));
	}
	return 0;
}

/* anything else asked of our device or stream: 0, and its name once */
static long
answer_zero(id self, SEL selector)
{
	static char said[16][96];
	static unsigned count;
	static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
	const char *name = sel_getName(selector);
	bool known = false;

	pthread_mutex_lock(&lock);
	for (unsigned i = 0; i < count && !known; i++) {
		known = strncmp(said[i], name, sizeof(said[i]) - 1) == 0;
	}
	if (!known && count < 16) {
		strlcpy(said[count++], name, sizeof(said[0]));
		say("hakios: cameracaptured: the flashlight's %s was asked -%s: answered 0\n", class_getName(object_getClass(self)), name);
	}
	pthread_mutex_unlock(&lock);
	return 0;
}

/* +resolveInstanceMethod: of our classes: every selector they lack answers 0 (answer_zero) */
static BOOL
resolve(Class cls, __unused SEL cmd, SEL selector)
{
	return class_addMethod(cls, selector, (IMP)answer_zero, "q@:");
}

static Class
make_class(const char *name, bool stream)
{
	Class made = objc_allocateClassPair(objc_getClass("NSObject"), name, 0);

	if (made == NULL) {
		return objc_getClass(name);
	}
	if (stream) {
		class_addMethod(made, sel_registerName("supportedProperties"), (IMP)stream_properties, "@@:");
		class_addMethod(made, sel_registerName("setProperty:value:"), (IMP)stream_set, "i@:@@");
	}
	class_addMethod(object_getClass((id)made), sel_registerName("resolveInstanceMethod:"), (IMP)resolve, "B@::");
	objc_registerClassPair(made);
	return made;
}

/* ---- FigFlashlightLocal --------------------------------------------------------------------------- */

typedef int (*int_fn)(id, SEL);
static int_fn original_create;

/* -[FigFlashlightLocal _createDeviceAndStream]: ours, set where Apple's would be */
static int
create_device_and_stream(id self, SEL selector)
{
	id device, stream;

	if (torch < 0) {
		return original_create(self, selector);
	}
	device = class_createInstance(device_class, 0);
	stream = class_createInstance(stream_class, 0);
	/*
	 * Retained there as Apple's own would be: object_setIvar() stores without retaining where the runtime
	 * does not know the ivar to be strong -- it did not here -- and the release below then freed our stream
	 * under FigFlashlightLocal: cameracaptured died in objc_msgSend at its first message to it (far 0x10, the
	 * freed object's class zeroed).
	 */
	object_setIvarWithStrongDefault(self, device_ivar, device);
	object_setIvarWithStrongDefault(self, stream_ivar, stream);
	((void (*)(id, SEL))objc_msgSend)(device, sel_registerName("release"));
	((void (*)(id, SEL))objc_msgSend)(stream, sel_registerName("release"));
	say("hakios: cameracaptured: a flashlight client gets the kernel's flashlight\n");
	return 0;
}

static BOOL
is_available(__unused id self, __unused SEL selector)
{
	return YES;
}

/*
 * What a client is told of the flashlight's availability, as it connects (-[FigFlashlightLocal notifyForCurrentState])
 * and as the capture devices come and go (-_handleDeviceAvailabilityChangedNotification:): not -isAvailable, which
 * answers a client that asks, but -[BWFigCaptureDeviceVendor isActiveDefaultDeviceAvailableToFlashlight:] of the
 * camera's device vendor -- none without the camera (cam=5), and a message to nil is NO. SpringBoard, which takes the
 * flashlight's state from what it is told, was told "not available", and the lock screen's flashlight button stayed
 * off (29.11: "FlashlightAvailable = 0" to SpringBoard while -isAvailable said yes). The flashlight is the kernel's: in
 * that notification it is available, as -isAvailable says; the others go as Apple's code posts them.
 */
typedef void (*post_fn)(id, SEL, CFStringRef, id);
static post_fn original_post;

static void
post_notification(id self, SEL selector, CFStringRef name, id value)
{
	if (name != NULL && CFStringCompare(name, CFSTR("FlashlightAvailable"), 0) == kCFCompareEqualTo) {
		value = (id)kCFBooleanTrue;
	}
	original_post(self, selector, name, value);
}

static BOOL
is_overheated(__unused id self, __unused SEL selector)
{
	return NO;
}

static float
max_torch_level(__unused id self, __unused SEL selector)
{
	return 1.0f;
}

static bool
replace(const char *class_name, const char *selector, const char *types, IMP with, IMP *original)
{
	Class cls = objc_getClass(class_name);
	Method m = cls ? class_getInstanceMethod(cls, sel_registerName(selector)) : NULL;

	if (!types_are(m, types)) {
		say("hakios: cameracaptured: no -[%s %s] of type %s: left alone\n", class_name, selector, types);
		return false;
	}
	if (original != NULL) {
		*original = method_getImplementation(m);
	}
	method_setImplementation(m, with);
	return true;
}

static bool camera;                     /* /dev/hakios-camera is there */

static void
flashlight_init(void)
{
	Class local = objc_getClass("FigFlashlightLocal");
	IMP was;

	device_ivar = local ? class_getInstanceVariable(local, "_device") : NULL;
	stream_ivar = local ? class_getInstanceVariable(local, "_stream") : NULL;
	if (device_ivar == NULL || stream_ivar == NULL) {
		say("hakios: cameracaptured: FigFlashlightLocal has no _device and _stream: the flashlight is left alone\n");
		return;
	}
	replace("FigFlashlightLocal", "isOverheated", "B@:", (IMP)is_overheated, NULL);
	replace("FigCaptureThermalMonitor", "maxTorchLevel", "f@:", (IMP)max_torch_level, NULL);
	if (camera) {
		/*
		 * With our camera the flashlight is Apple's all the way to our device: -_createDeviceAndStream asks the
		 * vendor for the back wide camera's device and its stream without control (-copyStreamWithoutControlFromDevice:,
		 * so no stream is requested and the sensor stays off), and that stream's "TorchLevel" goes to the kernel
		 * (camera_device.c). The vendor's priorities decide who has the light: Camera.app takes the device and the
		 * flashlight hears it is unavailable (-_handleDeviceAvailabilityChangedNotification:), as on an iPhone.
		 */
		say("hakios: cameracaptured: the flashlight is the camera's stream's (TorchLevel to /dev/hakios-torch)\n");
		return;
	}
	device_class = make_class("HakiosFlashlightDevice", false);
	stream_class = make_class("HakiosFlashlightStream", true);
	if (!replace("FigFlashlightLocal", "_createDeviceAndStream", "i@:", (IMP)create_device_and_stream, &was)) {
		return;
	}
	original_create = (int_fn)was;
	replace("FigFlashlightLocal", "isAvailable", "B@:", (IMP)is_available, NULL);
	{
		IMP was = NULL;

		if (replace("FigFlashlightLocal", "_postNotification:withValue:", "v@:^{}@", (IMP)post_notification, &was)) {
			original_post = (post_fn)was;
		}
	}
	say("hakios: cameracaptured: the flashlight is the kernel's (/dev/hakios-torch)\n");
}

/* ---- the camera ----------------------------------------------------------------------------------- */

extern OSStatus hakios_camera_device_create(CFAllocatorRef allocator, CFDictionaryRef options, void **out);

typedef id (*factory_fn)(Class, SEL, void *);
static factory_fn original_factory;

/* +[BWFigCaptureDeviceVendor sharedCaptureDeviceVendorWithDefaultDeviceCreateFunction:]: ours where none is given */
static id
vendor_factory(Class self, SEL selector, void *create)
{
	static bool said;

	if (create == NULL && camera) {
		create = (void *)hakios_camera_device_create;
		if (!said) {
			said = true;
			say("hakios: cameracaptured: the camera's device vendor is made with our capture device (camera_device.c)\n");
		}
	}
	return original_factory(self, selector, create);
}

/*
 * Video stabilization, of which this hardware has none: the capture graph's VIS pipeline needs the ISP's
 * processing session, and without it the graph is torn down -- the preview too. 0 is "none", in the
 * method the stack computes it by and in the type the application's configuration brings.
 */
static int
no_stabilization(__unused id self, __unused SEL selector)
{
	return 0;
}

/* A photograph's quality prioritization, "speed" at the most: one frame, no SIS bracket nothing here fuses */
typedef int (*int_getter)(id, SEL);
static int_getter original_quality;

static int
quality_prioritization(id self, SEL selector)
{
	int asked = original_quality(self, selector);

	return asked > 1 ? 1 : asked;
}

/*
 * A photograph's noise reduction and fusion scheme, 2 at the most: N104's plist says 4 (unified bracketing), and
 * the graph had FigCaptureStillImageUnifiedBracketingSinkPipeline make its BWUBNode, whose processor coordinator
 * is NRF's: NRF's DenoiseFusePipeline needs kernels with imageblock inputs (adjustEvmPyramidColor), which a GPU
 * without tile shaders has no way to run, so the coordinator failed when the graph went live, and every
 * photograph with it (-16808, "Processor coordinator setup previously failed"; logs/235342-run.log in
 * hakios-sm7325). Scheme 2 is what iOS 16.5 had for this phone (D22's plist): FigCaptureStillImageSinkPipeline,
 * whose noise reduction is BWGNRNode -- passed by below, as it was there.
 */
static int_getter original_scheme;

static void
ub_prepare(id self, SEL sel)
{
	struct objc_super sup = { self, class_getSuperclass(object_getClass(self)) };
	((void (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, sel);
}

static void
ub_prewarm(__unused id self, __unused SEL sel, __unused id settings, __unused id config, __unused id input)
{
}

static BOOL
ub_capture_type_supported(__unused id self, __unused SEL sel, int type, __unused id port)
{
	return type == 1;
}

static BOOL
ub_capture_type_supported_hr(__unused id self, __unused SEL sel, int type, __unused id port, __unused int flavor, __unused BOOL qsub)
{
	return type == 1;
}

static id ub_output;

static void
frame_coord_render(id self, __unused SEL sel, void *sample_buffer, id input)
{
	static uint64_t last_emit_ns;
	static mach_timebase_info_data_t tb;
	if (tb.denom == 0) {
		mach_timebase_info(&tb);
	}
	uint64_t now_ns = mach_absolute_time() * tb.numer / tb.denom;
	if (last_emit_ns != 0 && now_ns - last_emit_ns < 500000000ULL) {
		say("hakios: cameracaptured: FrameCoord dropping extra bracket frame\n");
		return;
	}
	last_emit_ns = now_ns;
	if (ub_output != nil) {
		say("hakios: cameracaptured: FrameCoord -> ub_output=%p (direct to StillImageScaler/PhotoEncoder)\n", (void *)ub_output);
		((void (*)(id, SEL, void *))objc_msgSend)(ub_output, sel_registerName("emitSampleBuffer:"), sample_buffer);
		return;
	}
	id outputs = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("outputs"));
	unsigned long n = outputs ? ((unsigned long (*)(id, SEL))objc_msgSend)(outputs, sel_registerName("count")) : 0;
	unsigned long idx = input ? ((unsigned long (*)(id, SEL))objc_msgSend)(input, sel_registerName("index")) : 0;
	id output = (outputs && idx < n) ? ((id (*)(id, SEL, unsigned long))objc_msgSend)(outputs, sel_registerName("objectAtIndex:"), idx) :
	    (outputs && n > 0) ? ((id (*)(id, SEL, unsigned long))objc_msgSend)(outputs, sel_registerName("objectAtIndex:"), 0) : nil;
	if (output != nil) {
		((void (*)(id, SEL, void *))objc_msgSend)(output, sel_registerName("emitSampleBuffer:"), sample_buffer);
	}
}

static void
ub_render(id self, __unused SEL sel, void *sample_buffer, __unused id input)
{
	static uint64_t last_emit_ns;
	static mach_timebase_info_data_t tb;
	if (tb.denom == 0) {
		mach_timebase_info(&tb);
	}
	uint64_t now_ns = mach_absolute_time() * tb.numer / tb.denom;
	if (last_emit_ns != 0 && now_ns - last_emit_ns < 500000000ULL) {
		say("hakios: cameracaptured: BWUBNode dropping extra bracket frame\n");
		return;
	}
	last_emit_ns = now_ns;
	id output = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("output"));
	if (output == nil) {
		id outputs = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("outputs"));
		if (outputs != nil && ((unsigned long (*)(id, SEL))objc_msgSend)(outputs, sel_registerName("count")) > 0) {
			output = ((id (*)(id, SEL, unsigned long))objc_msgSend)(outputs, sel_registerName("objectAtIndex:"), 0);
		}
	}
	say("hakios: cameracaptured: BWUBNode emitting still -> output=%p\n", (void *)output);
	if (output != nil) {
		((void (*)(id, SEL, void *))objc_msgSend)(output, sel_registerName("emitSampleBuffer:"), sample_buffer);
	}
}

static BOOL
no_bool(__unused id self, __unused SEL selector)
{
	return NO;
}

static id
no_obj(__unused id self, __unused SEL selector)
{
	return nil;
}

/*
 * N104's formats give their photographs as packed 10-bit buffers ('pf20', "UsesPacked10BitFirmwareStillImage
 * OutputPixelFormat"), which the camera's ISP here does not write (camera_device.c: 420f, 420v, BGRA): the
 * photograph's buffer stayed empty ("StillImage: 4224x2376 pf20 buffers are not for this ISP"). 8-bit stills.
 */
static BOOL
no_packed_stills(__unused id self, __unused SEL selector)
{
	static bool said;

	if (!said) {
		said = true;
		say("hakios: cameracaptured: a photograph's buffers are 8-bit, not packed 10-bit\n");
	}
	return NO;
}

/*
 * No HDR photographs: with scheme 2 the still image pipeline put a BWHDRNode before the noise reduction wherever
 * the format says HDR (N104's do), and the node's sample buffer processor is the iPhone's, which is not here:
 * -[BWHDRNode _setupSampleBufferProcessor] read through NULL when the graph went live, and cameracaptured died of
 * it at every start of the camera (SIGSEGV, far 8; logs/092322-run.log in hakios-sm7325). A bracket of exposures
 * has nothing to fuse it here anyway. (The pipeline's configuration takes it with a direct setter, -setHdrSupported:,
 * which the runtime does not see: the format's answer is where it comes from.)
 */
static BOOL
no_hdr(__unused id self, __unused SEL selector)
{
	static bool said;

	if (!said) {
		said = true;
		say("hakios: cameracaptured: no HDR photographs (no HDR processor here)\n");
	}
	return NO;
}

/*
 * Live Photo (Iris) without the iPhone's JPEG hardware. The staging node keeps the last seconds of video for the
 * moments before the shutter as JPEGs, at a compression that is a constant in the graph's builder (a rate of 3 or 4;
 * CMCapture's own override only takes another rate above 0), and a decompressor node after it makes them pictures
 * again. CMPhoto's encoder for them is the iPhone's JPEG block alone: every frame failed with -16994, the queues held
 * sound and no video, every photograph waited 2 s for the staging node and no movie was written.
 *
 * Both nodes stay, with their timing, trimming and back pressure; only what they call to compress and decompress a
 * frame is another: the frame is copied, as it is, into a pool of the compressor's own (the node upstream has buffers
 * for frames that are let go at once, as in the iPhone's case), and the decompressor hands that copy on. The cost is
 * memory: 3.1 MB for each 1654x1240 frame kept, no more of them than the node asks room for (57).
 */
static const char staged_pool_key;

static CVPixelBufferRef
staged_buffer(id self, CVPixelBufferRef source)
{
	size_t width = CVPixelBufferGetWidth(source), height = CVPixelBufferGetHeight(source);
	OSType format = CVPixelBufferGetPixelFormatType(source);
	Ivar high_ivar = class_getInstanceVariable(object_getClass(self), "_jpegSurfacePoolHighWaterBufferCount");
	int high = high_ivar != NULL ? *(int *)((char *)self + ivar_getOffset(high_ivar)) : 0;
	CVPixelBufferPoolRef pool = (CVPixelBufferPoolRef)objc_getAssociatedObject(self, &staged_pool_key);
	CVPixelBufferRef made = NULL;
	CVReturn rc;

	if (high <= 0 || high > 120) {
		high = 90;
	}
	if (pool != NULL) {
		CFDictionaryRef a = CVPixelBufferPoolGetPixelBufferAttributes(pool);
		int w = 0, h = 0, f = 0;

		CFNumberGetValue(CFDictionaryGetValue(a, kCVPixelBufferWidthKey), kCFNumberIntType, &w);
		CFNumberGetValue(CFDictionaryGetValue(a, kCVPixelBufferHeightKey), kCFNumberIntType, &h);
		CFNumberGetValue(CFDictionaryGetValue(a, kCVPixelBufferPixelFormatTypeKey), kCFNumberIntType, &f);
		if ((size_t)w != width || (size_t)h != height || (OSType)f != format) {
			pool = NULL;
		}
	}
	if (pool == NULL) {
		int w = (int)width, h = (int)height, f = (int)format;
		CFNumberRef wn = CFNumberCreate(NULL, kCFNumberIntType, &w), hn = CFNumberCreate(NULL, kCFNumberIntType, &h),
		    fn = CFNumberCreate(NULL, kCFNumberIntType, &f);
		CFDictionaryRef surface = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks,
		    &kCFTypeDictionaryValueCallBacks);
		const void *k[] = { kCVPixelBufferWidthKey, kCVPixelBufferHeightKey, kCVPixelBufferPixelFormatTypeKey,
		    kCVPixelBufferIOSurfacePropertiesKey };
		const void *v[] = { wn, hn, fn, surface };
		CFDictionaryRef attributes = CFDictionaryCreate(NULL, k, v, 4, &kCFTypeDictionaryKeyCallBacks,
		    &kCFTypeDictionaryValueCallBacks);

		rc = CVPixelBufferPoolCreate(NULL, NULL, attributes, &pool);
		CFRelease(attributes);
		CFRelease(surface);
		CFRelease(wn);
		CFRelease(hn);
		CFRelease(fn);
		if (rc != kCVReturnSuccess || pool == NULL) {
			say("hakios: cameracaptured: Live Photo: no pool of %zux%zu frames (%d)\n", width, height, rc);
			return NULL;
		}
		objc_setAssociatedObject(self, &staged_pool_key, (id)pool, OBJC_ASSOCIATION_RETAIN);
		CVPixelBufferPoolRelease(pool);         /* (the compressor has it now) */
		say("hakios: cameracaptured: Live Photo: %zux%zu %c%c%c%c frames kept as they are, %d at most\n", width, height,
		    format >> 24, format >> 16 & 255, format >> 8 & 255, format & 255, high);
	}
	CFNumberRef most = CFNumberCreate(NULL, kCFNumberIntType, &high);
	const void *ak[] = { kCVPixelBufferPoolAllocationThresholdKey }, *av[] = { most };
	CFDictionaryRef limit = CFDictionaryCreate(NULL, ak, av, 1, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);

	rc = CVPixelBufferPoolCreatePixelBufferWithAuxAttributes(NULL, pool, limit, &made);
	CFRelease(limit);
	CFRelease(most);
	if (rc != kCVReturnSuccess) {
		static unsigned refused;

		if (refused++ % 100 == 0) {
			say("hakios: cameracaptured: Live Photo: no buffer for a frame (%d, %u so far)\n", rc, refused);
		}
		return NULL;
	}
	return made;
}

static bool
copy_planes(CVPixelBufferRef from, CVPixelBufferRef to)
{
	bool done = false;

	if (CVPixelBufferLockBaseAddress(from, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) {
		return false;
	}
	if (CVPixelBufferLockBaseAddress(to, 0) == kCVReturnSuccess) {
		size_t planes = CVPixelBufferGetPlaneCount(from);

		done = planes > 0 && planes == CVPixelBufferGetPlaneCount(to);
		for (size_t p = 0; done && p < planes; p++) {
			const uint8_t *s = CVPixelBufferGetBaseAddressOfPlane(from, p);
			uint8_t *d = CVPixelBufferGetBaseAddressOfPlane(to, p);
			size_t ss = CVPixelBufferGetBytesPerRowOfPlane(from, p), ds = CVPixelBufferGetBytesPerRowOfPlane(to, p);
			size_t rows = CVPixelBufferGetHeightOfPlane(from, p), bytes = ss < ds ? ss : ds;

			if (s == NULL || d == NULL || rows != CVPixelBufferGetHeightOfPlane(to, p)) {
				done = false;
			} else if (ss == ds) {
				memcpy(d, s, bytes * rows);
			} else {
				for (size_t y = 0; y < rows; y++) {
					memcpy(d + y * ds, s + y * ss, bytes);
				}
			}
		}
		CVPixelBufferUnlockBaseAddress(to, 0);
	}
	CVPixelBufferUnlockBaseAddress(from, kCVPixelBufferLock_ReadOnly);
	return done;
}

/* -[BWIntermediateJPEGCompressor newJPEGSampleBufferFromUncompressedSampleBuffer:] */
static CMSampleBufferRef
stage_frame(id self, __unused SEL selector, CMSampleBufferRef sample)
{
	CVPixelBufferRef source = sample != NULL ? CMSampleBufferGetImageBuffer(sample) : NULL, copy;
	CMVideoFormatDescriptionRef description = NULL;
	CMSampleBufferRef out = NULL;
	CMSampleTimingInfo timing;

	if (source == NULL || (copy = staged_buffer(self, source)) == NULL) {
		return NULL;
	}
	if (copy_planes(source, copy)) {
		CVBufferPropagateAttachments(source, copy);
		if (CMSampleBufferGetSampleTimingInfo(sample, 0, &timing) == noErr &&
		    CMVideoFormatDescriptionCreateForImageBuffer(NULL, copy, &description) == noErr &&
		    CMSampleBufferCreateReadyWithImageBuffer(NULL, copy, description, &timing, &out) == noErr) {
			/* (the frame's metadata and CMCapture's attached media are attachments of the sample) */
			for (CMAttachmentMode mode = kCMAttachmentMode_ShouldNotPropagate; mode <= kCMAttachmentMode_ShouldPropagate; mode++) {
				CFDictionaryRef attached = CMCopyDictionaryOfAttachments(NULL, sample, mode);

				if (attached != NULL) {
					CMSetAttachments(out, attached, mode);
					CFRelease(attached);
				}
			}
		}
	}
	if (description != NULL) {
		CFRelease(description);
	}
	CVPixelBufferRelease(copy);
	return out;
}

/* -[BWPhotoDecompressor newUncompressedSampleBufferFromSampleBuffer:]: a staged frame is a picture already */
typedef CMSampleBufferRef (*decompress_fn)(id, SEL, CMSampleBufferRef);
static decompress_fn original_decompress;

static CMSampleBufferRef
unstage_frame(id self, SEL selector, CMSampleBufferRef sample)
{
	if (sample != NULL && CMSampleBufferGetImageBuffer(sample) != NULL) {
		return (CMSampleBufferRef)CFRetain(sample);
	}
	return original_decompress(self, selector, sample);
}

/*
 * What the formats of N104 say and this phone has not: video stabilization of a Live Photo, spatial overcapture
 * and depth. Camera.app's copies come from cameracaptured's (by XPC), so it offers none of them.
 */
typedef id (*format_init_fn)(id, SEL, CFDictionaryRef);
typedef id (*format_init_override_fn)(id, SEL, CFDictionaryRef, uint32_t);
static format_init_fn original_format_init;
static format_init_override_fn original_format_init_override;

static CFDictionaryRef
without_unsupported(CFDictionaryRef dictionary)
{
	static bool said;

	if (dictionary == NULL || CFGetTypeID(dictionary) != CFDictionaryGetTypeID()) {
		return dictionary != NULL ? CFRetain(dictionary) : NULL;
	}
	bool has_iris_vis = CFDictionaryGetValue(dictionary, CFSTR("IrisVideoStabilizationSupported")) == kCFBooleanTrue;
	bool has_overcap = CFDictionaryGetValue(dictionary, CFSTR("ConfigureForSpatialOverCaptureSupport")) == kCFBooleanTrue ||
	    CFDictionaryGetValue(dictionary, CFSTR("SpatialOverCaptureSupported")) == kCFBooleanTrue;
	bool has_depth = CFDictionaryGetValue(dictionary, CFSTR("SupportedDepthDataFormats")) != NULL ||
	    CFDictionaryGetValue(dictionary, CFSTR("StagePreviewRenderingSupported")) == kCFBooleanTrue ||
	    CFDictionaryGetValue(dictionary, CFSTR("StudioAndContourPreviewRenderingSupported")) == kCFBooleanTrue;
	if (!has_iris_vis && !has_overcap && !has_depth) {
		return CFRetain(dictionary);
	}
	CFMutableDictionaryRef copy = CFDictionaryCreateMutableCopy(NULL, 0, dictionary);
	if (has_iris_vis) {
		CFDictionarySetValue(copy, CFSTR("IrisVideoStabilizationSupported"), kCFBooleanFalse);
	}
	if (has_overcap) {
		CFDictionarySetValue(copy, CFSTR("ConfigureForSpatialOverCaptureSupport"), kCFBooleanFalse);
		CFDictionarySetValue(copy, CFSTR("SpatialOverCaptureSupported"), kCFBooleanFalse);
	}
	if (has_depth) {
		CFDictionaryRemoveValue(copy, CFSTR("SupportedDepthDataFormats"));
		CFDictionarySetValue(copy, CFSTR("StagePreviewRenderingSupported"), kCFBooleanFalse);
		CFDictionarySetValue(copy, CFSTR("StudioAndContourPreviewRenderingSupported"), kCFBooleanFalse);
	}
	if (!said) {
		said = true;
		say("hakios: cameracaptured: no Live Photo stabilization / spatial overcapture (single-ISP pipeline)\n");
	}
	return copy;
}

static id
format_init(id self, SEL selector, CFDictionaryRef dictionary)
{
	CFDictionaryRef changed = without_unsupported(dictionary);
	id format = original_format_init(self, selector, changed);

	if (changed != NULL) {
		CFRelease(changed);
	}
	return format;
}

static id
format_init_override(id self, SEL selector, CFDictionaryRef dictionary, uint32_t pixel_format)
{
	CFDictionaryRef changed = without_unsupported(dictionary);
	id format = original_format_init_override(self, selector, changed, pixel_format);

	if (changed != NULL) {
		CFRelease(changed);
	}
	return format;
}

/* A photograph's noise reduction (BWGNRNode) is the iPhone's and never hands the picture back: passed by */
static void
gnr_render(id self, __unused SEL selector, void *sample_buffer, __unused id input)
{
	id output = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("output"));

	if (output != nil) {
		((void (*)(id, SEL, void *))objc_msgSend)(output, sel_registerName("emitSampleBuffer:"), sample_buffer);
	}
}

typedef struct { double x, y, w, h; } ci_rect;
typedef int (*do_rot_fn)(id, SEL, void *, CVPixelBufferRef, ci_rect, CVPixelBufferRef, ci_rect, BOOL);
static do_rot_fn orig_do_rot;

/* rows of a two-plane 4:2:0 buffer made black, from first to end (even): the transfer leaves them as they were (green) */
static void
black_rows(CVPixelBufferRef b, size_t first, size_t end)
{
	const OSType format = CVPixelBufferGetPixelFormatType(b);
	const int luma = format == '420v' ? 16 : 0;
	static bool told;

	if (first >= end) {
		return;
	}
	if ((format != '420v' && format != '420f') || CVPixelBufferLockBaseAddress(b, 0) != kCVReturnSuccess) {
		if (!told) {
			told = true;
			say("hakios: cameracaptured: the preview's edges are not made black (format %08x)\n", (unsigned)format);
		}
		return;
	}
	for (size_t plane = 0; plane < 2; plane++) {
		uint8_t *base = CVPixelBufferGetBaseAddressOfPlane(b, plane);
		const size_t stride = CVPixelBufferGetBytesPerRowOfPlane(b, plane), rows = CVPixelBufferGetHeightOfPlane(b, plane);
		const size_t width = CVPixelBufferGetWidth(b), last = end >> plane < rows ? end >> plane : rows;

		for (size_t y = first >> plane; base != NULL && y < last; y++) {
			memset(base + y * stride, plane == 0 ? luma : 128, width);
		}
	}
	CVPixelBufferUnlockBaseAddress(b, 0);
}

/*
 * The preview's buffer has the iPhone 11's screen's shape (828x1792), and the application shows it over the whole of this
 * phone's panel, which is taller for its width: every picture came out that much too tall (3.2 % on a 1080x2412 panel:
 * a 4:3 frame 1080x1486, 16:9 1080x1980). The picture is drawn that much lower in the buffer instead, about the same
 * middle, and is in its own proportions on the panel.
 */
static ci_rect
square_pixels(CVPixelBufferRef dst, ci_rect dr)
{
	static double panel = -1;       /* its height over its width; 0: not known */
	double w = dst != NULL ? (double)CVPixelBufferGetWidth(dst) : 0, h = dst != NULL ? (double)CVPixelBufferGetHeight(dst) : 0;

	if (panel < 0) {
		char board[32] = { 0 };
		size_t size = sizeof(board);

		panel = sysctlbyname("hw.board.name", board, &size, NULL, 0) == 0 && strcmp(board, "negroni") == 0 ? 2412.0 / 1080 : 0;
	}
	if (panel <= 0 || w < 2 || h <= w || !isfinite(dr.y) || !isfinite(dr.h) || dr.h < 2) {
		return dr;
	}
	double much = panel / (h / w), low = 2 * floor(dr.h / much / 2 + 0.5);

	if (much <= 1.005 || much > 1.2) {
		return dr;
	}
	const double top = fmax(0, dr.y), bottom = fmin(h, dr.y + dr.h);

	dr.y = 2 * floor((dr.y + (dr.h - low) / 2) / 2 + 0.5);
	dr.h = low;
	black_rows(dst, (size_t)top & ~(size_t)1, (size_t)dr.y);
	black_rows(dst, (size_t)(dr.y + dr.h), ((size_t)ceil(bottom) + 1) & ~(size_t)1);
	return dr;
}

/*
 * BWPreviewStitcherRenderer's _wideCameraInfo/_superWideCameraInfo are not populated on our synthetic
 * capture device, so it passes an empty 0x0 sourceRect into doPixelRotationTransferWithSession: while
 * computing a valid 4:3 portrait destinationRect (e.g. 0,268 828x1106 inside 828x1792). Substitute
 * the full source buffer when sourceRect is empty/NaN so BWPreviewStitcherNode renders natively.
 */
static int
stitcher_do_rot(id self, SEL sel, void *session, CVPixelBufferRef src, ci_rect sr, CVPixelBufferRef dst, ci_rect dr, BOOL black_fill)
{
	if (src && (!isfinite(sr.w) || !isfinite(sr.h) || sr.w <= 1.0 || sr.h <= 1.0)) {
		sr = (ci_rect){ 0, 0, (double)CVPixelBufferGetWidth(src), (double)CVPixelBufferGetHeight(src) };
	}
	dr = square_pixels(dst, dr);
	return orig_do_rot(self, sel, session, src, sr, dst, dr, black_fill);
}

/*
 * -[BWGraph start:] prepares some of its nodes on a thread of its own while the sources start, and waits for none of
 * them: a sensor that starts takes longer than that. Here a mode switch's first frame can be there within 50 ms, before
 * BWPreviewStitcherNode is prepared. The node then takes its prepared renderer, none yet, for its live one, and
 * gives buffers nobody drew (YCbCr zeros: a green preview) until the graph stops. So the first frame waits for it.
 */
typedef void (*prepare_fn)(id, SEL);
typedef void (*became_live_fn)(id, SEL, long long, id, id);
static prepare_fn original_stitcher_prepare;
static became_live_fn original_stitcher_became_live;
static Ivar stitcher_live, stitcher_prepared;
static pthread_mutex_t stitcher_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t stitcher_ready = PTHREAD_COND_INITIALIZER;
static int stitchers_preparing;

static void
stitcher_prepare(id self, SEL sel)
{
	pthread_mutex_lock(&stitcher_lock);
	stitchers_preparing++;
	pthread_mutex_unlock(&stitcher_lock);
	original_stitcher_prepare(self, sel);
	pthread_mutex_lock(&stitcher_lock);
	stitchers_preparing--;
	pthread_cond_broadcast(&stitcher_ready);
	pthread_mutex_unlock(&stitcher_lock);
}

static void
stitcher_became_live(id self, SEL sel, long long configuration, id format, id input)
{
	struct timespec left = { 1, 0 };
	bool late = false;

	pthread_mutex_lock(&stitcher_lock);
	while (stitchers_preparing > 0 ||
	    (object_getIvar(self, stitcher_live) == nil && object_getIvar(self, stitcher_prepared) == nil)) {
		late = true;
		if (pthread_cond_timedwait_relative_np(&stitcher_ready, &stitcher_lock, &left) != 0) {
			say("hakios: cameracaptured: the preview stitcher is not prepared after a second\n");
			break;
		}
	}
	pthread_mutex_unlock(&stitcher_lock);
	if (late) {
		say("hakios: cameracaptured: the first frame waited for the preview stitcher\n");
	}
	original_stitcher_became_live(self, sel, configuration, format, input);
}

static void
stitcher_waits(void)
{
	Class cls = objc_getClass("BWPreviewStitcherNode");
	IMP was;

	stitcher_live = cls ? class_getInstanceVariable(cls, "_liveRenderer") : NULL;
	stitcher_prepared = cls ? class_getInstanceVariable(cls, "_preparedRenderer") : NULL;
	if (stitcher_live == NULL || stitcher_prepared == NULL) {
		say("hakios: cameracaptured: no renderers in BWPreviewStitcherNode: left alone\n");
		return;
	}
	/* (each original is there before its replacement can be called: no graph is made yet) */
	if (replace("BWPreviewStitcherNode", "prepareForCurrentConfigurationToBecomeLive", "v@:", (IMP)stitcher_prepare, &was)) {
		original_stitcher_prepare = (prepare_fn)was;
		if (replace("BWPreviewStitcherNode", "configurationWithID:updatedFormat:didBecomeLiveForInput:", "v@:q@@",
		    (IMP)stitcher_became_live, &was)) {
			original_stitcher_became_live = (became_live_fn)was;
		}
	}
}

/*
 * In BackWideDual, BWCrossoverNode joins the Wide and SuperWide inputs before BWFanOutNode /
 * BWPreviewStitcherNode. Because our single-sensor worker only streams the active lens at a time,
 * BWCrossoverNode's default implementation holds/drops frames waiting on the inactive stream; pass
 * each incoming buffer straight through to its output.
 */
static void
crossover_render(id self, __unused SEL selector, void *sample_buffer, __unused id input)
{
	id output = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("output"));
	if (output == nil) {
		id outputs = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("outputs"));
		if (outputs != nil && ((unsigned long (*)(id, SEL))objc_msgSend)(outputs, sel_registerName("count")) > 0) {
			output = ((id (*)(id, SEL, unsigned long))objc_msgSend)(outputs, sel_registerName("objectAtIndex:"), 0);
		}
	}
	if (output != nil) {
		((void (*)(id, SEL, void *))objc_msgSend)(output, sel_registerName("emitSampleBuffer:"), sample_buffer);
	}
}

extern void hakios_camera_still_crop(CMSampleBufferRef sample_buffer);

/* Never pass a null sample to nodes that insert it into an array. A photograph's part to keep is corrected on its way out. */
typedef void (*emit_fn)(id, SEL, void *);
static emit_fn original_emit;

static void
emit_sample_buffer(id self, SEL selector, void *sample_buffer)
{
	if (sample_buffer != NULL) {
		hakios_camera_still_crop((CMSampleBufferRef)sample_buffer);
		original_emit(self, selector, sample_buffer);
	}
}

/* The portrait filters' prewarming: nobody takes a portrait here */
static void
no_prewarm(__unused id self, __unused SEL selector, __unused unsigned version, __unused BOOL styles)
{
}

/*
 * The photograph's encoder: HEIC is HEVC, and VideoToolbox here has only the iPhone's hardware HEVC encoders.
 * Apple's software codec (VCPHEVC.videocodec) has an encoder its own registration leaves out; it is
 * registered here, as the codec registers its decoder. Where the kernel has the phone's video encoder
 * (/dev/hakios-iris, video-iris2), each encoder it makes has Iris2 in front of its HEIC tiles (iris_tiles.c),
 * the software one answering whatever Iris2 does not.
 */
bool hakios_save_trace;                 /* cam_save_trace=1: each line "[t=...] " on mach_absolute_time's clock */

int
hakios_trace_stamp(char *line, size_t size)
{
	static mach_timebase_info_data_t base;
	static int read;

	if (!read) {
		char args[1024] = "";
		size_t n = sizeof(args) - 1;

		read = 1;
		hakios_save_trace = sysctlbyname("kern.bootargs", args, &n, NULL, 0) == 0 && strstr(args, "cam_save_trace=1") != NULL;
	}
	if (!hakios_save_trace) {
		return 0;
	}
	if (base.denom == 0) {
		mach_timebase_info(&base);
	}
	uint64_t us = mach_absolute_time() * base.numer / base.denom / 1000;
	return snprintf(line, size, "[t=%llu.%03llu] ", (unsigned long long)(us / 1000), (unsigned long long)(us % 1000));
}
typedef OSStatus (*hevc_create_fn)(const void *, CFAllocatorRef, void **);
extern void hakios_iris_wrap_encoder(void *encoder, void (*log)(const char *, ...));
static hevc_create_fn software_hevc_create;

static void
iris_say(const char *format, ...)
{
	char line[320];
	va_list ap;

	va_start(ap, format);
	vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	say("%s", line);
}

static OSStatus
iris_hevc_create(const void *specification, CFAllocatorRef allocator, void **encoder)
{
	OSStatus status = software_hevc_create(specification, allocator, encoder);

	if (status == noErr && encoder != NULL && *encoder != NULL) {
		hakios_iris_wrap_encoder(*encoder, iris_say);
	}
	return status;
}

static void
register_hevc_encoder(void)
{
	void *codec = dlopen("/System/Library/VideoCodecs/VCPHEVC.videocodec", RTLD_NOW | RTLD_LOCAL);
	void *vt = dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", RTLD_NOW | RTLD_GLOBAL);
	void *create = codec != NULL ? dlsym(codec, "HEVCVideoEncoder_CreateInstance") : NULL;
	int (*register_encoder)(uint32_t, CFDictionaryRef, void *) = vt != NULL ? dlsym(vt, "VTRegisterVideoEncoderWithInfo") : NULL;
	CFStringRef *id_key = vt != NULL ? dlsym(vt, "kVTVideoEncoderList_EncoderID") : NULL;
	CFStringRef *name_key = vt != NULL ? dlsym(vt, "kVTVideoEncoderList_EncoderName") : NULL;
	CFStringRef *hardware_key = vt != NULL ? dlsym(vt, "kVTVideoEncoderList_IsHardwareAccelerated") : NULL;

	if (create == NULL || register_encoder == NULL || id_key == NULL || name_key == NULL || hardware_key == NULL) {
		say("hakios: cameracaptured: no software HEVC encoder to register\n");
		return;
	}
	const void *keys[] = { *id_key, *name_key, *hardware_key };
	const void *values[] = { CFSTR("com.apple.videotoolbox.videoencoder.hevc.vcp"), CFSTR("HEVC (VCPHEVC, software)"),
		kCFBooleanFalse };
	CFDictionaryRef info = CFDictionaryCreate(NULL, keys, values, 3, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	bool iris = access("/dev/hakios-iris", F_OK) == 0;

	software_hevc_create = (hevc_create_fn)create;
	int status = register_encoder('hvc1', info, iris ? (void *)iris_hevc_create : create);

	if (iris) {
		say("hakios: cameracaptured: HEIC tiles on Iris2 (/dev/hakios-iris), the software encoder behind it\n");
	}
	CFRelease(info);
	say("hakios: cameracaptured: the software HEVC encoder registered for 'hvc1' (%d)\n", status);
}

static bool
replace_class_method(const char *class_name, const char *selector, const char *types, IMP with, IMP *original)
{
	Class cls = objc_getClass(class_name);
	Method m = cls ? class_getClassMethod(cls, sel_registerName(selector)) : NULL;

	if (!types_are(m, types)) {
		say("hakios: cameracaptured: no +[%s %s] of type %s: left alone\n", class_name, selector, types);
		return false;
	}
	if (original != NULL) {
		*original = method_getImplementation(m);
	}
	method_setImplementation(m, with);
	return true;
}

static void
camera_init(void)
{
	IMP was;

	if (!replace_class_method("BWFigCaptureDeviceVendor", "sharedCaptureDeviceVendorWithDefaultDeviceCreateFunction:",
	    "@@:^?", (IMP)vendor_factory, &was)) {
		say("hakios: cameracaptured: the camera is left alone\n");
		return;
	}
	original_factory = (factory_fn)was;
	/* Both scalers render the same uncorrected sensor crop. Requesting a
	 * separate GDC path for WideBravo video prevents scaler assignment. */
	replace("BWMultiStreamCameraSourceNodeConfiguration", "geometricDistortionCorrectionOnVideoCaptureOutputEnabled",
	    "B@:", (IMP)no_bool, NULL);
	replace("BWMultiStreamCameraSourceNodeConfiguration", "geometricDistortionCorrectionOnPreviewOutputEnabled",
	    "B@:", (IMP)no_bool, NULL);
	replace("FigVideoCaptureConnectionConfiguration", "videoStabilizationMethod", "i@:", (IMP)no_stabilization, NULL);
	replace("FigVideoCaptureConnectionConfiguration", "videoStabilizationType", "i@:", (IMP)no_stabilization, NULL);
	if (replace("FigCaptureStillImageSettings", "qualityPrioritization", "i@:", (IMP)quality_prioritization, &was)) {
		original_quality = (int_getter)was;
	}
	replace("FigCaptureSourceAttributes", "previewQualityAdjustedPhotoFilterRenderingSupported", "B@:", (IMP)no_bool, NULL);
	replace("BWStillImageFrameCoordinatorNode", "renderSampleBuffer:forInput:", "v@:^{}@", (IMP)frame_coord_render, NULL);
	replace("BWUBNode", "prepareForCurrentConfigurationToBecomeLive", "v@:", (IMP)ub_prepare, NULL);
	replace("BWUBNode", "renderSampleBuffer:forInput:", "v@:^{}@", (IMP)ub_render, NULL);
	replace("BWUBNode", "handleStillImagePrewarmWithSettings:resourceConfig:forInput:", "v@:@@@", (IMP)ub_prewarm, NULL);
	replace("BWUBNode", "captureType:supportedForPortType:", "B@:i@", (IMP)ub_capture_type_supported, NULL);
	replace("BWUBNode", "captureType:supportedForPortType:highResolutionFlavor:zoomBasedQSub:", "B@:i@iB",
	    (IMP)ub_capture_type_supported_hr, NULL);
	replace("FigCaptureSourceVideoFormat", "usesPacked10BitFirmwareStillImageOutputPixelFormat", "B@:",
	    (IMP)no_packed_stills, NULL);
	replace("FigCaptureSourceVideoFormat", "isHDRSupported", "B@:", (IMP)no_hdr, NULL);
	replace("FigCaptureSourceVideoFormat", "isSpatialOverCaptureSupported", "B@:", (IMP)no_bool, NULL);
	replace("FigCaptureSourceVideoFormat", "configureForSpatialOverCaptureSupport", "B@:", (IMP)no_bool, NULL);
	replace("FigCaptureSourceVideoFormat", "isStagePreviewRenderingSupported", "B@:", (IMP)no_bool, NULL);
	replace("FigCaptureSourceVideoFormat", "isStudioAndContourPreviewRenderingSupported", "B@:", (IMP)no_bool, NULL);
	replace("FigCaptureSourceVideoFormat", "isStillImageDepthSupported", "B@:", (IMP)no_bool, NULL);
	replace("FigCaptureSourceVideoFormat", "isStreamingDepthSupported", "B@:", (IMP)no_bool, NULL);
	replace("FigCaptureSourceVideoFormat", "supportedDepthDataFormats", "@@:", (IMP)no_obj, NULL);
	/* (the dictionary an object or a CFDictionaryRef in the method's types) */
	if (replace("FigCaptureSourceVideoFormat", "initWithFigCaptureStreamFormatDictionary:", "@@:@", (IMP)format_init, &was) ||
	    replace("FigCaptureSourceVideoFormat", "initWithFigCaptureStreamFormatDictionary:", "@@:^{}", (IMP)format_init, &was)) {
		original_format_init = (format_init_fn)was;
	}
	if (replace("FigCaptureSourceVideoFormat", "initWithFigCaptureStreamFormatDictionary:pixelFormatOverride:", "@@:@I",
	    (IMP)format_init_override, &was) ||
	    replace("FigCaptureSourceVideoFormat", "initWithFigCaptureStreamFormatDictionary:pixelFormatOverride:", "@@:^{}I",
	    (IMP)format_init_override, &was)) {
		original_format_init_override = (format_init_override_fn)was;
	}
	if (replace("BWPhotoDecompressor", "newUncompressedSampleBufferFromSampleBuffer:", "^{}@:^{}", (IMP)unstage_frame, &was)) {
		original_decompress = (decompress_fn)was;
		replace("BWIntermediateJPEGCompressor", "newJPEGSampleBufferFromUncompressedSampleBuffer:", "^{}@:^{}",
		    (IMP)stage_frame, NULL);
	}
	replace("BWGNRNode", "renderSampleBuffer:forInput:", "v@:^{}@", (IMP)gnr_render, NULL);
	/*
	 * The preview stitcher joins the wide camera's preview with the ultra wide's (the frame's outside); there is
	 * one camera here, and its Core Image kernels (BWPreviewStitcherNodeCoreImageArchive's, compiled anew by
	 * our Metal compiler) gave pictures of zeros: the preview's frames were displayed (BWImageQueueSinkNode, about
	 * 8 a second) and every one of them was black, green where the zoom button's glass took its colour. The wide
	 * camera's buffer is passed on as it is; the Preview Scaler after it makes it the preview's size.
	 */
	replace("BWCrossoverNode", "renderSampleBuffer:forInput:", "v@:^{}@", (IMP)crossover_render, NULL);
	if (replace("BWPixelBufferTransferRenderer",
	    "doPixelRotationTransferWithSession:sourceBuffer:sourceRect:destinationBuffer:destinationRect:blackFillUnalignedEdges:",
	    "i@:^{}^{}{}^{}{}B", (IMP)stitcher_do_rot, &was)) {
		orig_do_rot = (do_rot_fn)was;
	}
	stitcher_waits();
	if (replace("BWNodeOutput", "emitSampleBuffer:", "v@:^{}", (IMP)emit_sample_buffer, &was)) {
		original_emit = (emit_fn)was;
	}
	replace_class_method("BWCoreImageFilterRenderer", "prewarmPortraitFilterVersion:semanticStyleFilters:", "v@:IB",
	    (IMP)no_prewarm, NULL);
	preview_path();
	register_hevc_encoder();
	say("hakios: cameracaptured: the camera is the kernel's (/dev/hakios-camera)\n");
}

/*
 * The Preview Scaler (a BWPixelTransferNode of the preview sink, crop mode 1) crops each buffer to the rect in its
 * metadata ("FinalCropRect"), which the preview stitcher wrote NaN (its camera information has no base zoom factor
 * here): the transfer from a NaN rect is -21774 and the preview stays dark. In crop mode 0 the node takes the whole
 * buffer: the preview is the camera's picture as it is, its overscan included, but a picture.
 */
typedef void (*crop_mode_fn)(id, SEL, int);
static crop_mode_fn original_set_crop_mode;

/*
 * The stitcher, passed by (below), also turned the camera's landscape buffer (4032x3024) into the preview's
 * portrait (828x1792), by the rotation the graph gives it (setRotationDegrees:). Passed by, the Preview Scaler
 * scaled the landscape buffer into the portrait one and wrote only bands of it: the rest of each frame stayed the
 * YCbCr black of an unwritten buffer (logs/054046-run.log, fb_yuv's profile). The rotation is handed to the
 * Preview Scaler instead.
 */
typedef void (*rotation_fn)(id, SEL, int);
static rotation_fn original_stitcher_rotation;
static rotation_fn original_transfer_rotation;
static int stitcher_rotation = -1;
static id preview_scaler;

static void
stitcher_set_rotation(id self, SEL sel, int degrees)
{
	stitcher_rotation = degrees;
	original_stitcher_rotation(self, sel, degrees);
}

static void
transfer_set_rotation(id self, SEL sel, int degrees)
{
	if (self == preview_scaler && degrees == 0) {
		int want = stitcher_rotation >= 0 ? stitcher_rotation : 90;

		say("hakios: cameracaptured: the Preview Scaler asked for rotation 0: keeping %d instead\n", want);
		degrees = want;
	}
	original_transfer_rotation(self, sel, degrees);
}

static void
set_crop_mode(id self, SEL sel, int mode)
{
	static int told;

	if (mode == 1 && !told) {
		told = 1;
		say("hakios: cameracaptured: a pixel transfer's crop mode 1 (FinalCropRect) taken as 0\n");
	}
	original_set_crop_mode(self, sel, mode == 1 ? 0 : mode);
}

/*
 * With the wide and the ultra wide camera together the graph asks for a tenth more picture than it gives out, to shift one
 * camera's against the other's with as the zoom goes from one to the other. The node that does that is passed by here, so
 * the border was only made and scaled away again: 4K video came as 4224x2376, and the transfer to 3840x2160 took the GPU
 * 16 ms at its fastest and 50 ms once the phone was warm (317 MHz) -- of the 33 there are. The pictures waited for it, 15 MB
 * each, until no memory was left for the next (50 of them), and recordings lost up to a third of their frames.
 */
extern bool hakios_camera_no_border;    /* the wide camera's zoom comes without the tenth (camera_device.c, effective_zoom()) */
typedef void (*set_border_fn)(id, SEL, float);
static set_border_fn original_set_border;

static void
set_border(id self, SEL sel, __unused float border)
{
	original_set_border(self, sel, 0);
}

typedef BOOL (*graph_connect_fn)(id, SEL, id, id, id);
static graph_connect_fn original_graph_connect;

static BOOL
graph_connect(id self, SEL sel, id output, id input, id stage)
{
	id onode = output ? ((id (*)(id, SEL))objc_msgSend)(output, sel_registerName("node")) : nil;
	id inode = input ? ((id (*)(id, SEL))objc_msgSend)(input, sel_registerName("node")) : nil;
	const char *oc = onode ? class_getName(object_getClass(onode)) : "nil";
	const char *ic = inode ? class_getName(object_getClass(inode)) : "nil";
	if (output == nil || input == nil) {
		say("hakios: cameracaptured: BWGraph connectOutput:toInput: %s -> %s (skipping nil)\n", oc, ic);
		return YES;
	}
	if (strcmp(oc, "BWUBNode") == 0 && strcmp(ic, "BWStillImageScalerNode") == 0) {
		ub_output = output;
		say("hakios: cameracaptured: saved ub_output=%p (BWUBNode -> BWStillImageScalerNode)\n", (void *)ub_output);
	}
	return original_graph_connect(self, sel, output, input, stage);
}

typedef void (*bool_setter_fn)(id, SEL, BOOL);
static bool_setter_fn orig_prim_seg, orig_sec_seg, orig_inf_seg;

static void
no_prim_seg(id self, SEL sel, __unused BOOL v)
{
	orig_prim_seg(self, sel, NO);
}

static void
no_sec_seg(id self, SEL sel, __unused BOOL v)
{
	orig_sec_seg(self, sel, NO);
}

static void
no_inf_seg(id self, SEL sel, __unused BOOL v)
{
	orig_inf_seg(self, sel, NO);
}

typedef BOOL (*resolve_fn)(id, SEL);
static resolve_fn orig_resolve;

static BOOL
conn_resolve(id self, SEL sel)
{
	if (orig_resolve(self, sel)) {
		return YES;
	}
	id out = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("output"));
	id in = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("input"));
	id onode = out ? ((id (*)(id, SEL))objc_msgSend)(out, sel_registerName("node")) : nil;
	id inode = in ? ((id (*)(id, SEL))objc_msgSend)(in, sel_registerName("node")) : nil;
	const char *oc = onode ? class_getName(object_getClass(onode)) : "";
	const char *ic = inode ? class_getName(object_getClass(inode)) : "";
	if (strcmp(oc, "BWInferenceNode") == 0 && strcmp(ic, "BWStreamingFilterNode") == 0) {
		say("hakios: cameracaptured: BWNodeConnection %s -> %s resolveCommonBufferFormat bypassed\n", oc, ic);
		return YES;
	}
	return NO;
}

extern void hakios_camera_trigger_uw_still(void);

typedef void (*failed_still_fn)(id, SEL, int);
typedef void (*coord_err_fn)(id, SEL, id, int);
static failed_still_fn orig_failed_still;
static coord_err_fn orig_coord_err;

static void
wrap_failed_still(id self, SEL sel, int err)
{
	if (err == -12787) {
		say("hakios: cameracaptured: failedToCaptureStillImageFromFirmwareWithError(-12787) -> triggering BackSuperWide still\n");
		hakios_camera_trigger_uw_still();
		return;
	}
	orig_failed_still(self, sel, err);
}

static void
wrap_coord_err(id self, SEL sel, id stream, int err)
{
	if (err == -12787) {
		say("hakios: cameracaptured: captureStream:stillImageCaptureError:(-12787) -> triggering BackSuperWide still\n");
		hakios_camera_trigger_uw_still();
		return;
	}
	orig_coord_err(self, sel, stream, err);
}

typedef uint64_t (*flags_getter_fn)(id, SEL);
static flags_getter_fn orig_cs_flags, orig_css_flags;

static uint64_t
clean_cs_flags(id self, SEL sel)
{
	return orig_cs_flags(self, sel) & ~0x10000000ULL;
}

static uint64_t
clean_css_flags(id self, SEL sel)
{
	return orig_css_flags(self, sel) & ~0x10000000ULL;
}

static void
preview_path(void)
{
	IMP crop, gconn, imp;

	if (replace("BWPixelTransferNode", "setCropMode:", "v@:i", (IMP)set_crop_mode, &crop)) {
		original_set_crop_mode = (crop_mode_fn)crop;
	}

	if (replace("BWMultiStreamCameraSourceNodeConfiguration", "setOverscanForShiftMitigation:", "v@:f", (IMP)set_border, &imp)) {
		original_set_border = (set_border_fn)imp;
		hakios_camera_no_border = true;
	}

	if (replace("BWGraph", "connectOutput:toInput:pipelineStage:", "B@:@@@", (IMP)graph_connect, &gconn)) {
		original_graph_connect = (graph_connect_fn)gconn;
	}
	if (replace("BWStreamingFilterNode", "setPrimaryStreamingPersonSegmentationEnabled:", "v@:B", (IMP)no_prim_seg, &imp)) {
		orig_prim_seg = (bool_setter_fn)imp;
	}
	if (replace("BWStreamingFilterNode", "setSecondaryStreamingPersonSegmentationEnabled:", "v@:B", (IMP)no_sec_seg, &imp)) {
		orig_sec_seg = (bool_setter_fn)imp;
	}
	if (replace("BWStreamingFilterNode", "setStreamingSegmentationFromInferenceEngine:", "v@:B", (IMP)no_inf_seg, &imp)) {
		orig_inf_seg = (bool_setter_fn)imp;
	}
	if (replace("BWNodeConnection", "resolveCommonBufferFormat", "B@:", (IMP)conn_resolve, &imp)) {
		orig_resolve = (resolve_fn)imp;
	}
	if (replace("BWStillImageCaptureSettings", "captureFlags", "Q@:", (IMP)clean_cs_flags, &imp)) {
		orig_cs_flags = (flags_getter_fn)imp;
	}
	if (replace("BWStillImageCaptureStreamSettings", "captureFlags", "Q@:", (IMP)clean_css_flags, &imp)) {
		orig_css_flags = (flags_getter_fn)imp;
	}
	if (replace("BWFigVideoCaptureStream", "failedToCaptureStillImageFromFirmwareWithError:", "v@:i", (IMP)wrap_failed_still, &imp)) {
		orig_failed_still = (failed_still_fn)imp;
	}
	if (replace("BWStillImageCoordinatorNode", "captureStream:stillImageCaptureError:", "v@:@i", (IMP)wrap_coord_err, &imp)) {
		orig_coord_err = (coord_err_fn)imp;
	}
}

/* CMCapture may come after this library: the methods are replaced once its classes are there */
static void
image_added(__unused const struct mach_header *header, __unused intptr_t slide)
{
	static bool done;

	if (done || objc_getClass("FigFlashlightLocal") == NULL || objc_getClass("BWFigCaptureDeviceVendor") == NULL) {
		return;
	}
	done = true;
	if (torch >= 0) {
		flashlight_init();
	}
	if (camera) {
		camera_init();
	}
}

__attribute__((constructor)) static void
capture_init(void)
{
	torch = open("/dev/hakios-torch", O_WRONLY);
	camera = access("/dev/hakios-camera", F_OK) == 0;
	if (torch < 0 && !camera) {
		return;                 /* neither a flashlight (torch=3) nor a camera (cam=5) in the kernel: Apple's code */
	}
	if ((hakios_camera_fd = open("/dev/console", O_WRONLY | O_NOCTTY)) < 0) {
		hakios_camera_fd = 2;
	}
	_dyld_register_func_for_add_image(image_added);
}
