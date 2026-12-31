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
#include <CoreGraphics/CoreGraphics.h>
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

#include "camera_depth.h"
#include "camera_matte.h"
#include "camera_scaler.h"
#include "camera_large.h"
#include "camera_rot.h"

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
 * A movie is steadied by the graph (BWVISNode), from the phone's motion that comes with each frame (camera_motion.c). An
 * iPhone 11 has its ISP turn the picture for most formats (3: in strips, 4: by a mesh), or as it comes (1); the same is
 * done by the GPU (2) for the others, and here for all of them. Not above 60 frames a second: those formats ask the
 * ISP for it, and there is no margin in their pictures.
 */
typedef int (*int_getter)(id, SEL);
static int_getter original_steady_standard, original_steady_cinematic;
extern double hakios_camera_widest(void);       /* camera_device.c: of the camera the graph is made for */
#define WIDEST  4000

/* the camera a stabilizer is being chosen for: its format is asked of the request just before */
typedef id (*format_fn)(id, SEL);
static format_fn original_required_format;
static int device_type;

static id
required_format(id self, SEL selector)
{
	device_type = ((int (*)(id, SEL))objc_msgSend)(self, sel_registerName("sourceDeviceType"));
	return original_required_format(self, selector);
}

static int
steady_type(int type)
{
	return type == 3 || type == 4 ? 2 : type;
}

/*
 * 4K of the ultra-wide by itself, which is 4K60: that mode of it has 3840 pixels and nothing beside to steady the picture in,
 * so as with Slo-mo the GPU has no part in it. (Asked for more, the processors made each picture larger: 39 a second.)
 */
#define ULTRA_WIDE_ALONE 7
static bool
steady_none(id format)
{
	static int said = -1;

	if (device_type != said) {
		said = device_type;
		say("hakios: cameracaptured: a stabilizer for a camera of type %d\n", said);
	}
	return device_type == ULTRA_WIDE_ALONE &&
	    ((CMVideoDimensions (*)(id, SEL))objc_msgSend)(format, sel_registerName("dimensions")).width == 3840;
}

/* (a format that says nothing: with a camera whose frames bring their motion the ISP would be taken to do it) */
static int
steady_standard(id self, SEL selector)
{
	const int type = original_steady_standard(self, selector);

	return steady_none(self) ? 1 : type == 0 ? 2 : steady_type(type);
}

static int
steady_cinematic(id self, SEL selector)
{
	const int type = original_steady_cinematic(self, selector);

	return steady_none(self) ? 1 : type == 0 ? 2 : steady_type(type);
}

/* ... and the application's own word for the type, where it brings one */
static int_getter original_steady_type;

static int
connection_steady_type(id self, SEL selector)
{
	return steady_type(original_steady_type(self, selector));
}

extern bool hakios_camera_steady;       /* camera_device.c holds the lens still then */
/*
 * The margin a picture is steadied in is asked for as more picture, and for 4K video that is 4224 pixels across; the widest
 * read here is 4000. So it is 4 % of 3840 there, all that the sensor has.
 */
struct part { double x, y; };
struct extent { int32_t width, height; };
typedef void (*margin_fn)(id, SEL, struct part);
typedef struct part (*margin_get_fn)(id, SEL);
typedef void (*extent_fn)(id, SEL, struct extent);
static margin_fn original_set_margin;
static extent_fn original_set_extent;

static void
set_extent(id self, SEL selector, struct extent size)
{
	typedef struct extent (*extent_get_fn)(id, SEL);
	const struct part asked = ((margin_get_fn)objc_msgSend)(self, sel_registerName("visOverscan"));
	struct extent scaled = ((extent_get_fn)objc_msgSend)(self, sel_registerName("cropDimensionsWhenFESIsEnabled"));
	struct extent crop = scaled.width > 0 && scaled.height > 0 ? scaled : ((extent_get_fn)objc_msgSend)(self, sel_registerName("sensorCropDimensions"));
	struct part margin = asked;

	if (margin.x > 0 && size.width > 0 && size.height > 0) {
		const double most_there = hakios_camera_widest(), widest = scaled.width > 0 && scaled.width < most_there ? scaled.width : most_there;

		if (size.width <= widest && size.width * (1 + margin.x) > widest) {
			margin.x = widest / size.width - 1;
		}
		if (crop.width > 0 && crop.height > 0) {
			const double most = (1 + margin.x) * size.width * crop.height / crop.width / size.height - 1;

			margin.y = margin.y > most ? (most > 0 ? most : 0) : margin.y;
		}
		say("hakios: cameracaptured: a margin of %.1f x %.1f %% to steady %dx%d in (%.1f x %.1f %% asked for, of %dx%d)\n", 100 * margin.x,
		    100 * margin.y, size.width, size.height, 100 * asked.x, 100 * asked.y, crop.width, crop.height);
		if (margin.x != asked.x || margin.y != asked.y) {
			original_set_margin(self, sel_registerName("setVisOverscan:"), margin);
		}
	}
	/* (its margin says whether a movie is steadied; the front and the back camera's never run together) */
	__atomic_store_n(&hakios_camera_steady, margin.x > 0, __ATOMIC_RELEASE);
	original_set_extent(self, selector, size);
}

/*
 * The stabilizer's renderer has a controller of Apple's scaler made with it (FigM2MController: AppleM2ScalerCSCDriver),
 * which only a BT.2020 picture's conversion is for, and is not made without one. There is no such scaler here: a
 * controller of nothing is what the stabilizer gets, and only it: elsewhere there being none is what has the other way taken.
 */
typedef id (*init_fn)(id, SEL);
static init_fn original_scaler_init;
static int_getter original_steady_prepare;
static _Thread_local bool steady_preparing;
static bool clips;                      /* this is nebulad (clips_init()) */

static id
scaler_init(id self, SEL selector)
{
	id made = original_scaler_init(self, selector);

	return made != NULL || !(steady_preparing || clips) ? made : class_createInstance(objc_getClass("FigM2MController"), 0);
}

static int
steady_prepare(id self, SEL selector)
{
	steady_preparing = true;
	const int error = original_steady_prepare(self, selector);
	steady_preparing = false;

	if (error != 0) {
		say("hakios: cameracaptured: the stabilizer: error %d\n", error);
	}
	return error;
}

/* A photograph's quality prioritization, "speed" at the most: one frame, no SIS bracket nothing here fuses */
static int_getter original_quality;

static int
quality_prioritization(id self, SEL selector)
{
	int asked = original_quality(self, selector);

	return asked > 1 ? 1 : asked;
}

/*
 * A Portrait photograph taken with the blur in the viewfinder is of both rear lenses on an iPhone 11: its depth is found from what
 * the two saw. Here the depth comes with the main lens's picture (camera_depth.m) and the other lens is not asked for one, so
 * such a photograph waited for its three pictures for ever, and none was taken after it. It is of the main lens alone.
 */
#define CAPTURE_WITH_DEPTH      0x800ULL
typedef id (*of_streams_fn)(id, SEL, long long, int, unsigned long long, unsigned long long, id, BOOL, BOOL, id);
static of_streams_fn original_of_streams;

static id
of_streams(id self, SEL selector, long long number, int type, unsigned long long flags, unsigned long long scene, id statistics,
    BOOL original, BOOL raw, id streams)
{
	CFArrayRef all = (CFArrayRef)streams;
	const void *main_lens = NULL;

	for (CFIndex i = 0; (flags & CAPTURE_WITH_DEPTH) != 0 && all != NULL && CFArrayGetCount(all) > 1 && i < CFArrayGetCount(all); i++) {
		const id one = (id)CFArrayGetValueAtIndex(all, i);
		CFStringRef port = (CFStringRef)((id (*)(id, SEL))objc_msgSend)(one, sel_registerName("portType"));

		if (port != NULL && CFEqual(port, CFSTR("PortTypeBack"))) {
			main_lens = one;
		}
	}
	CFArrayRef alone = main_lens != NULL ? CFArrayCreate(NULL, &main_lens, 1, &kCFTypeArrayCallBacks) : NULL;
	const id made = original_of_streams(self, selector, number, type, flags, scene, statistics, original, raw,
	    alone != NULL ? (id)alone : streams);

	if (alone != NULL) {
		CFRelease(alone);
	}
	return made;
}

/*
 * How many frames a photograph is made of: 5 in good light, for processors that make them one. The device gives 3 pictures of
 * each (camera_device.c, STILL_PICTURES), so with more to come a photograph never ended, and one asked for before it had was
 * never taken.
 */
static int_getter original_frame_count;

static int
frame_count(id self, SEL selector)
{
	const int asked = original_frame_count(self, selector);

	return asked > 3 ? 3 : asked;
}

/*
 * A photograph of 24 megapixels in tiles of 512x512, as one of 12 is: of its own CMPhoto cuts what is over 16 into tiles of an
 * eighth of it, 640x896, which the phone's video encoder has no grid of (iris_tiles.c) and the processors take 5 s for.
 */
typedef int (*add_main_fn)(id, SEL, CVPixelBufferRef, CFTypeRef, CFDictionaryRef, void *);
static add_main_fn original_add_main;

static int
add_main(id self, SEL selector, CVPixelBufferRef picture, CFTypeRef metadata, CFDictionaryRef options, void *handle)
{
	CFMutableDictionaryRef with = NULL;

	if (picture != NULL && options != NULL && CVPixelBufferGetWidth(picture) == HAKIOS_STILL_LARGE_WIDTH &&
	    (with = CFDictionaryCreateMutableCopy(NULL, 0, options)) != NULL) {
		CFDictionaryRef tile = CGSizeCreateDictionaryRepresentation(CGSizeMake(512, 512));

		CFDictionarySetValue(with, CFSTR("Tiling"), tile);
		CFRelease(tile);
	}
	const int error = original_add_main(self, selector, picture, metadata, with != NULL ? with : options, handle);
	if (with != NULL) {
		CFRelease(with);
	}
	return error;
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

/*
 * Where a graph's photographs go: the output into its scaler, kept with the graph (graph_connect()). Not one for all: a
 * photograph is made for a second after the shutter, and with another mode chosen meanwhile the output was the next graph's
 * or none's any more (cameracaptured ended, and the photograph with it).
 */
static const char ub_output_key;

static id
ub_output_of(id node)
{
	id graph = ((id (*)(id, SEL))objc_msgSend)(node, sel_registerName("graph"));

	return graph != nil ? objc_getAssociatedObject(graph, &ub_output_key) : nil;
}

/*
 * Whether this is one of the pictures the device gives after a photograph's first (camera_device.c, STILL_PICTURES),
 * which only end the capture. By its number and not by the time since the last: Time-lapse takes a photograph every half
 * second, and one dropped whole never ended, so no other was ever taken.
 */
static bool
extra_picture(void *sample_buffer)
{
	CVImageBufferRef image = sample_buffer != NULL ? CMSampleBufferGetImageBuffer(sample_buffer) : NULL;
	CFTypeRef number = image != NULL ? CVBufferGetAttachment(image, CFSTR("hakios.still-number"), NULL) : NULL;
	int n = 0;

	return number != NULL && CFGetTypeID(number) == CFNumberGetTypeID() &&
	    CFNumberGetValue(number, kCFNumberIntType, &n) && n != 0;
}

/* a photograph asked for: its settings say how large, before the camera is asked for its frames */
struct size_of_two { int32_t width, height; };  /* (CMVideoDimensions) */
typedef long (*capture_fn)(id, SEL, id);
/* the ways one begins: Camera's shutter as it is touched and as it is let go, and what other applications ask for */
static const char *const captures[] = { "beginStillImageMomentCaptureWithSettings:", "commitStillImageMomentCaptureWithSettings:",
	"initiateStillImageCaptureNowWithSettings:", "captureStillImageNowWithSettings:" };
static capture_fn original_capture[sizeof(captures) / sizeof(captures[0])];

static long
capture(id self, SEL selector, id settings)
{
	struct size_of_two size = { 0, 0 };

	if (settings != nil && class_respondsToSelector(object_getClass(settings), sel_registerName("outputDimensions"))) {
		size = ((struct size_of_two (*)(id, SEL))objc_msgSend)(settings, sel_registerName("outputDimensions"));
		hakios_camera_want_large(size.width > 4032 || size.height > 4032);
	}
	/* (all but the shutter let go, which is of the photograph that its touch began) */
	if (selector != sel_registerName(captures[1])) {
		hakios_camera_hurry_large();
	}
	say("hakios: cameracaptured: a photograph of %dx%d asked for\n", size.width, size.height);
	for (unsigned i = 0; i < sizeof(captures) / sizeof(captures[0]); i++) {
		if (selector == sel_registerName(captures[i])) {
			return original_capture[i](self, selector, settings);
		}
	}
	return 0;
}

static void
resize(id settings, int width, int height)
{
	((void (*)(id, SEL, int))objc_msgSend)(settings, sel_registerName("setOutputWidth:"), width);
	((void (*)(id, SEL, int))objc_msgSend)(settings, sel_registerName("setOutputHeight:"), height);
}

/*
 * What a photograph will be, once what it was asked to be is known: 24 megapixels become 12 there unless the frames are to be
 * made one by Apple's own processors (the capture's flags say so). Here they are made one before the graph has them, so what
 * was asked for stays.
 */
typedef int (*settle_fn)(id, SEL);
static settle_fn original_settle;

static int
settle_size(id self, SEL selector)
{
	const Ivar from = class_getInstanceVariable(object_getClass(self), "_currentRequestedStillImageCaptureSettings");
	const SEL read = sel_registerName("outputDimensions");
	const id asked = from != NULL ? object_getIvar(self, from) : nil;
	const struct size_of_two was = asked != nil ? ((struct size_of_two (*)(id, SEL))objc_msgSend)(asked, read) : (struct size_of_two){ 0, 0 };
	const int result = original_settle(self, selector);

	if (was.width == HAKIOS_STILL_LARGE_WIDTH && was.height == HAKIOS_STILL_LARGE_HEIGHT) {
		resize(asked, was.width, was.height);
	}
	return result;
}

/* a photograph asked for with 24 megapixels that has 12 (too dark, zoomed, or an earlier frame's): it is saved as what it is */
static void
as_it_is(CMSampleBufferRef sample_buffer)
{
	const CVImageBufferRef image = CMSampleBufferGetImageBuffer(sample_buffer);
	const id both = (id)CMGetAttachment(sample_buffer, CFSTR("StillSettings"), NULL);
	const SEL asked = sel_registerName("requestedSettings");
	const id settings = both != nil && class_respondsToSelector(object_getClass(both), asked) ? ((id (*)(id, SEL))objc_msgSend)(both, asked) : nil;

	if (image == NULL || settings == nil) {
		return;
	}
	const struct size_of_two size = ((struct size_of_two (*)(id, SEL))objc_msgSend)(settings, sel_registerName("outputDimensions"));
	if (size.width == HAKIOS_STILL_LARGE_WIDTH && size.height == HAKIOS_STILL_LARGE_HEIGHT &&
	    CVPixelBufferGetWidth(image) < HAKIOS_STILL_LARGE_WIDTH) {
		resize(settings, 4032, 3024);
		say("hakios: cameracaptured: the photograph goes on with 12 megapixels\n");
	}
}

/* the photograph with its picture of 24 megapixels in place of that of 12, all else it says the same; NULL: it has none */
static CMSampleBufferRef
of_large(CMSampleBufferRef sample_buffer)
{
	CVImageBufferRef image = CMSampleBufferGetImageBuffer(sample_buffer);
	CVPixelBufferRef large = image == NULL ? NULL : (CVPixelBufferRef)CVBufferCopyAttachment(image, HAKIOS_STILL_LARGE, NULL);
	CMVideoFormatDescriptionRef format = NULL;
	CMSampleTimingInfo timing = kCMTimingInfoInvalid;
	CMSampleBufferRef made = NULL;

	if (large == NULL) {
		return NULL;
	}
	/* (it is the photograph's alone: the graph's buffer comes again for the next) */
	CVBufferRemoveAttachment(image, HAKIOS_STILL_LARGE);
	CVBufferPropagateAttachments(image, large);
	(void)CMSampleBufferGetSampleTimingInfo(sample_buffer, 0, &timing);
	if (CMVideoFormatDescriptionCreateForImageBuffer(NULL, large, &format) == 0 &&
	    CMSampleBufferCreateReadyWithImageBuffer(NULL, large, format, &timing, &made) == 0) {
		CMPropagateAttachments(sample_buffer, made);
		CFDictionaryRef own = CMCopyDictionaryOfAttachments(NULL, sample_buffer, kCMAttachmentMode_ShouldNotPropagate);

		if (own != NULL) {
			CMSetAttachments(made, own, kCMAttachmentMode_ShouldNotPropagate);
			CFRelease(own);
		}
	}
	if (format != NULL) {
		CFRelease(format);
	}
	CFRelease(large);
	return made;
}

static void
frame_coord_render(id self, __unused SEL sel, void *sample_buffer, id input)
{
	if (extra_picture(sample_buffer)) {
		return;
	}
	id ub_output = ub_output_of(self);

	if (ub_output != nil) {
		CMSampleBufferRef large = of_large(sample_buffer);

		if (large != NULL) {
			say("hakios: cameracaptured: the photograph goes on with its 24 megapixels\n");
			((void (*)(id, SEL, void *))objc_msgSend)(ub_output, sel_registerName("emitSampleBuffer:"), large);
			CFRelease(large);
			return;
		}
		as_it_is(sample_buffer);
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

static bool lone_depth(void *sample_buffer);

static void
ub_render(id self, __unused SEL sel, void *sample_buffer, __unused id input)
{
	if (extra_picture(sample_buffer)) {
		return;
	}
	id output = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("output"));
	if (output == nil) {
		id outputs = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("outputs"));
		if (outputs != nil && ((unsigned long (*)(id, SEL))objc_msgSend)(outputs, sel_registerName("count")) > 0) {
			output = ((id (*)(id, SEL, unsigned long))objc_msgSend)(outputs, sel_registerName("objectAtIndex:"), 0);
		}
	}
	say("hakios: cameracaptured: BWUBNode emitting still -> output=%p\n", (void *)output);
	const bool lone = lone_depth(sample_buffer);
	/*
	 * A Portrait photograph is what became of all the frames, and says so, as the node's own does: by that
	 * BWStillImageDisparitySplitterNode, further on, knows it from the frames it was made of, of which it gives none on.
	 */
	if (CMGetAttachment(sample_buffer, CFSTR("DepthData"), NULL) != NULL || lone) {
		CFNumberRef had = (CFNumberRef)CMGetAttachment(sample_buffer, CFSTR("StillImageProcessingFlags"), NULL);
		int32_t flags = 0;

		if (had != NULL && CFGetTypeID(had) == CFNumberGetTypeID()) {
			CFNumberGetValue(had, kCFNumberSInt32Type, &flags);
		}
		flags |= 0x400;
		CFNumberRef now = CFNumberCreate(NULL, kCFNumberSInt32Type, &flags);
		CMSetAttachment(sample_buffer, CFSTR("StillImageProcessingFlags"), now, kCMAttachmentMode_ShouldPropagate);
		CFRelease(now);
	}
	if (output != nil) {
		((void (*)(id, SEL, void *))objc_msgSend)(output, sel_registerName("emitSampleBuffer:"), sample_buffer);
	}
}

/*
 * A Portrait photograph's depth, as BWStillImageBravoDisparityNode hangs it on the photograph: on an iPhone 11 that node finds
 * it from what both rear lenses saw. Here it has come with the picture (camera_device.c, depth_attach()), and is only put into
 * the form that the matting, the blur and the encoder take it in: a picture of 1 over the distance in metres, from the node's
 * own pool, as "Depth" of the photograph's attached media, and what lens it was seen through.
 */
static double
number_of(CFDictionaryRef d, CFStringRef key)
{
	CFTypeRef n = CFDictionaryGetValue(d, key);
	double is = 0;

	return n != NULL && CFGetTypeID(n) == CFNumberGetTypeID() && CFNumberGetValue(n, kCFNumberDoubleType, &is) ? is : 0;
}

static bool
depth_into(CFDictionaryRef from, CVPixelBufferRef to)
{
	CVPixelBufferRef raw = (CVPixelBufferRef)CFDictionaryGetValue(from, CFSTR("NormalizedDX"));
	const float unit = (float)number_of(from, CFSTR("DisparityNormalizationMultiplier"));
	const float offset = (float)number_of(from, CFSTR("DisparityNormalizationOffset"));
	const OSType format = CVPixelBufferGetPixelFormatType(to);

	if (raw == NULL || (format != kCVPixelFormatType_DisparityFloat16 && format != kCVPixelFormatType_DisparityFloat32) ||
	    CVPixelBufferLockBaseAddress(raw, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) {
		return false;
	}
	if (CVPixelBufferLockBaseAddress(to, 0) != kCVReturnSuccess) {
		CVPixelBufferUnlockBaseAddress(raw, kCVPixelBufferLock_ReadOnly);
		return false;
	}
	const size_t w = CVPixelBufferGetWidth(raw), h = CVPixelBufferGetHeight(raw), row = CVPixelBufferGetBytesPerRow(raw);
	const size_t wide = CVPixelBufferGetWidth(to), high = CVPixelBufferGetHeight(to), into = CVPixelBufferGetBytesPerRow(to);
	const uint8_t *at = CVPixelBufferGetBaseAddress(raw);
	uint8_t *out = CVPixelBufferGetBaseAddress(to);

	for (size_t y = 0; y < high; y++) {
		const float v = fmaxf(0, fminf(h - 1.001f, (y + 0.5f) * h / high - 0.5f)), fy = v - (size_t)v;
		const uint16_t *a = (const uint16_t *)(const void *)(at + (size_t)v * row), *b = (const uint16_t *)(const void *)((const uint8_t *)a + row);

		for (size_t x = 0; x < wide; x++) {
			const float u = fmaxf(0, fminf(w - 1.001f, (x + 0.5f) * w / wide - 0.5f)), fx = u - (size_t)u;
			const size_t i = (size_t)u;
			const float is = ((a[i] * (1 - fx) + a[i + 1] * fx) * (1 - fy) + (b[i] * (1 - fx) + b[i + 1] * fx) * fy) * unit + offset;

			if (format == kCVPixelFormatType_DisparityFloat16) {
				((__fp16 *)(void *)(out + y * into))[x] = (__fp16)is;
			} else {
				((float *)(void *)(out + y * into))[x] = is;
			}
		}
	}
	CVPixelBufferUnlockBaseAddress(to, 0);
	CVPixelBufferUnlockBaseAddress(raw, kCVPixelBufferLock_ReadOnly);
	return true;
}

static void
put_number(CFMutableDictionaryRef d, CFStringRef key, CFNumberType type, const void *is)
{
	CFNumberRef n = CFNumberCreate(NULL, type, is);

	CFDictionarySetValue(d, key, n);
	CFRelease(n);
}

static void
put_data(CFMutableDictionaryRef d, CFStringRef key, const void *is, CFIndex size)
{
	CFDataRef data = CFDataCreate(NULL, is, size);

	CFDictionarySetValue(d, key, data);
	CFRelease(data);
}

/* what the depth was seen through: Apple's names (_sidn_depthMetadataAttachmentDictionaryFromBravoDisparityMetadata) */
static CFDictionaryRef
depth_metadata(CFDictionaryRef from, CVImageBufferRef photograph)
{
	CFMutableDictionaryRef d = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	const float w = CVPixelBufferGetWidth(photograph), h = CVPixelBufferGetHeight(photograph);
	const float focal = (float)number_of(from, CFSTR("hakios.focal-length")) * w, pixel = (float)number_of(from, CFSTR("hakios.pixel-size"));
	const int32_t one = 1;
	/* (a matrix by columns, each of three numbers and a gap) */
	const float intrinsic[12] = { focal, 0, 0, 0, 0, focal, 0, 0, w / 2, h / 2, 1, 0 };
	const float extrinsic[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0 };
	CFDictionaryRef of = CGSizeCreateDictionaryRepresentation(CGSizeMake(w, h));

	put_number(d, CFSTR("Quality"), kCFNumberSInt32Type, &one);
	put_number(d, CFSTR("Accuracy"), kCFNumberSInt32Type, &one);            /* (metres, not only nearer and farther) */
	CFDictionarySetValue(d, CFSTR("Filtered"), kCFBooleanTrue);             /* (no holes in it) */
	put_data(d, CFSTR("IntrinsicMatrix"), intrinsic, sizeof(intrinsic));
	CFDictionarySetValue(d, CFSTR("IntrinsicMatrixReferenceDimensions"), of);
	put_data(d, CFSTR("ExtrinsicMatrix"), extrinsic, sizeof(extrinsic));
	put_number(d, CFSTR("PixelSize"), kCFNumberFloat32Type, &pixel);
	CFRelease(of);
	return d;
}

/*
 * Before it BWStillImageMultiCameraDoserNode keeps each lens's photograph back until the other's is there as well, for the two
 * to be looked at together. There is the one lens's here, and it goes on at once.
 */
static void
doser_render(id self, __unused SEL sel, void *sample_buffer, id input)
{
	id outputs = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("outputs"));
	const unsigned long index = ((unsigned long (*)(id, SEL))objc_msgSend)(input, sel_registerName("index"));

	if (index < ((unsigned long (*)(id, SEL))objc_msgSend)(outputs, sel_registerName("count"))) {
		id output = ((id (*)(id, SEL, unsigned long))objc_msgSend)(outputs, sel_registerName("objectAtIndex:"), index);

		((void (*)(id, SEL, void *))objc_msgSend)(output, sel_registerName("emitSampleBuffer:"), sample_buffer);
	}
}

/* MAP (depth_into()'s) made as near and as far as it is, but where MATTE has its edge */
static void
depth_along(CVPixelBufferRef matte, CVPixelBufferRef map)
{
	const size_t wide = CVPixelBufferGetWidth(map), high = CVPixelBufferGetHeight(map), into = CVPixelBufferGetBytesPerRow(map);
	const size_t w = CVPixelBufferGetWidth(matte), h = CVPixelBufferGetHeight(matte), row = CVPixelBufferGetBytesPerRow(matte);
	const bool half = CVPixelBufferGetPixelFormatType(map) == kCVPixelFormatType_DisparityFloat16;

	if (CVPixelBufferLockBaseAddress(matte, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) {
		return;
	}
	if (CVPixelBufferLockBaseAddress(map, 0) != kCVReturnSuccess) {
		CVPixelBufferUnlockBaseAddress(matte, kCVPixelBufferLock_ReadOnly);
		return;
	}
	const uint8_t *is = CVPixelBufferGetBaseAddress(matte);
	uint8_t *to = CVPixelBufferGetBaseAddress(map);
	float far = INFINITY, near = -INFINITY;

	for (size_t y = 0; y < high; y++) {
		for (size_t x = 0; x < wide; x++) {
			const float was = half ? ((const __fp16 *)(const void *)(to + y * into))[x] : ((const float *)(const void *)(to + y * into))[x];

			far = fminf(far, was);
			near = fmaxf(near, was);
		}
	}
	for (size_t y = 0; y < high; y++) {
		const size_t y0 = y * h / high, y1 = (y + 1) * h / high;

		for (size_t x = 0; x < wide; x++) {
			const size_t x0 = x * w / wide, x1 = (x + 1) * w / wide;
			uint32_t sum = 0;

			for (size_t j = y0; j < y1; j++) {
				for (size_t i = x0; i < x1; i++) {
					sum += is[j * row + i];
				}
			}
			const float now = far + (near - far) * sum / (255.0f * (y1 - y0) * (x1 - x0));

			if (half) {
				((__fp16 *)(void *)(to + y * into))[x] = (__fp16)now;
			} else {
				((float *)(void *)(to + y * into))[x] = now;
			}
		}
	}
	CVPixelBufferUnlockBaseAddress(map, 0);
	CVPixelBufferUnlockBaseAddress(matte, kCVPixelBufferLock_ReadOnly);
}

/* PICTURE as a sample of the photograph's time, for its attached media; NULL when it cannot be */
static CMSampleBufferRef
as_media(void *photograph, CVPixelBufferRef picture)
{
	CMVideoFormatDescriptionRef format = NULL;
	CMSampleTimingInfo when = kCMTimingInfoInvalid;
	CMSampleBufferRef media = NULL;

	if (CMVideoFormatDescriptionCreateForImageBuffer(NULL, picture, &format) == 0 && CMSampleBufferGetSampleTimingInfo(photograph, 0, &when) == 0) {
		(void)CMSampleBufferCreateReadyWithImageBuffer(NULL, picture, format, &when, &media);
	}
	if (format != NULL) {
		CFRelease(format);
	}
	return media;
}

/*
 * The faces in a photograph (camera_matte.m), as CMCapture's own look for them hangs them on it. The lights go by them: where the
 * light falls, and that there is somebody whose matte it may go by at all.
 */
static void
hang_faces(void *sample_buffer, CFArrayRef faces)
{
	static const int kinds[] = { 801, 802 };        /* the face's landmarks, and that there is one */
	const void *names[] = { CFSTR("VisionExtendedFaceObservations"), CFSTR("VisionFaceDetectionObservations") }, *both[] = { faces, faces };
	const Class result = objc_getClass("BWInferenceResult");
	const SEL init = sel_registerName("initWithInferenceType:inferences:atTimestamp:");
	const CMTime when = CMSampleBufferGetPresentationTimeStamp(sample_buffer);
	CFTypeRef had = CMGetAttachment(sample_buffer, CFSTR("Inferences"), NULL);

	if (result == Nil || !class_respondsToSelector(result, init)) {
		say("hakios: cameracaptured: a photograph's faces have no way to be hung on it\n");
		return;
	}
	CFMutableDictionaryRef all = had != NULL && CFGetTypeID(had) == CFDictionaryGetTypeID() ? CFDictionaryCreateMutableCopy(NULL, 0, had) :
	    CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	CFDictionaryRef seen = CFDictionaryCreate(NULL, names, both, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);

	for (unsigned i = 0; i < sizeof(kinds) / sizeof(kinds[0]); i++) {
		CFNumberRef kind = CFNumberCreate(NULL, kCFNumberIntType, &kinds[i]);
		const id made = ((id (*)(id, SEL, int, id, CMTime))objc_msgSend)(((id (*)(Class, SEL))objc_msgSend)(result, sel_registerName("alloc")), init,
		    kinds[i], (id)seen, when);

		if (made != nil) {
			CFDictionarySetValue(all, kind, made);
			CFRelease(made);
		}
		CFRelease(kind);
	}
	CMSetAttachment(sample_buffer, CFSTR("Inferences"), all, kCMAttachmentMode_ShouldPropagate);
	CFRelease(seen);
	CFRelease(all);
}

/*
 * FROM (depth_attach()'s) into MAP, which is hung on the photograph as its depth; false when it cannot be. With it goes the
 * matte, who the photograph is of (camera_matte.m), as CMCapture's own network's would: "PersonSegmentationMask".
 */
static bool
hang_depth(void *sample_buffer, CFDictionaryRef from, CVPixelBufferRef map)
{
	CVImageBufferRef photograph = CMSampleBufferGetImageBuffer(sample_buffer);
	CMSampleBufferRef depth = NULL, mask = NULL;
	bool hung = false;

	if (map != NULL && photograph != NULL && depth_into(from, map)) {
		CFArrayRef faces = NULL;
		CVPixelBufferRef matte = hakios_matte_make(photograph, (CVPixelBufferRef)CFDictionaryGetValue(from, CFSTR("NormalizedDX")),
		    (int)number_of(from, CFSTR("hakios.turn")), &faces);

		if (faces != NULL) {
			hang_faces(sample_buffer, faces);
			CFRelease(faces);
		}
		if (matte != NULL) {
			depth_along(matte, map);
			mask = as_media(sample_buffer, matte);
			CVPixelBufferRelease(matte);
		}
		depth = as_media(sample_buffer, map);
	}
	if (depth != NULL) {
		CFTypeRef had = CMGetAttachment(sample_buffer, CFSTR("AttachedMedia"), NULL);
		CFMutableDictionaryRef all = had != NULL && CFGetTypeID(had) == CFDictionaryGetTypeID() ?
		    CFDictionaryCreateMutableCopy(NULL, 0, had) :
		    CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
		CFDictionaryRef about = depth_metadata(from, photograph);

		CFDictionarySetValue(all, CFSTR("Depth"), depth);
		if (mask != NULL) {
			/* (without word of its version, 1.0, with it, the encoder leaves it out) */
			const int32_t version = 0x10000;
			CFMutableDictionaryRef which = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);

			put_number(which, CFSTR("PortraitEffectsMatteVersion"), kCFNumberSInt32Type, &version);
			CMSetAttachment(mask, CFSTR("PortraitEffectsMatteMetadata"), which, kCMAttachmentMode_ShouldPropagate);
			CFRelease(which);
			CFDictionarySetValue(all, CFSTR("PersonSegmentationMask"), mask);
		}
		CMSetAttachment(sample_buffer, CFSTR("AttachedMedia"), all, kCMAttachmentMode_ShouldPropagate);
		CMSetAttachment(sample_buffer, CFSTR("DepthMetadata"), about, kCMAttachmentMode_ShouldPropagate);
		CFRelease(about);
		CFRelease(all);
		hung = true;
	}
	if (depth != NULL) {
		CFRelease(depth);
	}
	if (mask != NULL) {
		CFRelease(mask);
	}
	if (hung) {
		say("hakios: cameracaptured: a photograph's depth, %zux%zu, %s\n", CVPixelBufferGetWidth(map), CVPixelBufferGetHeight(map),
		    mask != NULL ? "and its matte" : "without a matte");
	} else {
		say("hakios: cameracaptured: a photograph's depth is not given on (map %d, format %#x)\n", map != NULL,
		    map != NULL ? (unsigned)CVPixelBufferGetPixelFormatType(map) : 0);
	}
	return hung;
}

/*
 * The depth of a photograph by a camera alone (the front one). CMCapture has hung it on the photograph already, but as it comes
 * from the camera: small, in fixed point, and with no word of the lens it was seen through. The matting, the blur and the encoder
 * then leave it alone, and the photograph is an ordinary one. It is put in their form here, as large as the rear pair's is.
 */
static bool
lone_depth(void *sample_buffer)
{
	CFTypeRef media = CMGetAttachment(sample_buffer, CFSTR("AttachedMedia"), NULL);
	CVImageBufferRef photograph = CMSampleBufferGetImageBuffer(sample_buffer);
	CFTypeRef from = CMGetAttachment(sample_buffer, CFSTR("hakios.DepthData"), NULL);

	if (from == NULL && photograph != NULL) {
		from = CVBufferGetAttachment(photograph, CFSTR("hakios.DepthData"), NULL);
	}
	if (from == NULL || CFGetTypeID(from) != CFDictionaryGetTypeID() || media == NULL || CFGetTypeID(media) != CFDictionaryGetTypeID() ||
	    !CFDictionaryContainsKey(media, CFSTR("Depth"))) {
		return false;
	}
	CFMutableDictionaryRef buffer = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	CFDictionaryRef none = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	CVPixelBufferRef map = NULL;

	CFDictionarySetValue(buffer, kCVPixelBufferIOSurfacePropertiesKey, none);
	CVPixelBufferCreate(NULL, 768, 576, kCVPixelFormatType_DisparityFloat16, buffer, &map);
	const bool hung = hang_depth(sample_buffer, from, map);
	CVPixelBufferRelease(map);
	CFRelease(none);
	CFRelease(buffer);
	return hung;
}

static void
bravo_disparity_render(id self, __unused SEL sel, void *sample_buffer, __unused id input)
{
	id output = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("output"));
	CFTypeRef from = CMGetAttachment(sample_buffer, CFSTR("DepthData"), NULL);

	if (from != NULL && CFGetTypeID(from) == CFDictionaryGetTypeID()) {
		id media = ((id (*)(id, SEL, CFStringRef))objc_msgSend)(output, sel_registerName("mediaPropertiesForAttachedMediaKey:"), CFSTR("Depth"));
		id pool = media != nil ? ((id (*)(id, SEL))objc_msgSend)(media, sel_registerName("livePixelBufferPool")) : nil;
		CVPixelBufferRef map = pool != nil ? ((CVPixelBufferRef (*)(id, SEL))objc_msgSend)(pool, sel_registerName("newPixelBuffer")) : NULL;

		hang_depth(sample_buffer, from, map);
		CVPixelBufferRelease(map);
	}
	((void (*)(id, SEL, void *))objc_msgSend)(output, sel_registerName("emitSampleBuffer:"), sample_buffer);
}

/*
 * Live depth from the front camera. A pipeline whose depth comes with the picture (1) has it from one of a pair's cameras: its
 * "bravo" one is told that it brings depth, and a camera alone that it does not, so that the blur has nothing to go by and the
 * pipeline is not made ("Failed to set up camera session"), again and again. The front camera is told that it does. What its
 * pipeline is after is written and read inside CMCapture, by no message: so the pipeline's configuration is kept as it is made, and
 * looked at as the pipeline begins, whose parent's part comes first.
 */
enum { DEPTH_WITH_PICTURE = 1 };
static bool front_brings_depth;
static CFTypeRef pipeline_configuration;

static id
pipeline_configuration_init(id self, __unused SEL sel)
{
	/* (it has no -init of its own: its parent is NSObject, whose does nothing) */
	static pthread_mutex_t one = PTHREAD_MUTEX_INITIALIZER;

	pthread_mutex_lock(&one);
	CFTypeRef was = pipeline_configuration;

	pipeline_configuration = CFRetain((CFTypeRef)self);
	pthread_mutex_unlock(&one);
	if (was != NULL) {
		CFRelease(was);
	}
	return self;
}

static id (*original_source_pipeline)(id, SEL, id, id, id);
static id
source_pipeline_init(id self, SEL sel, id graph, id name, id source)
{
	id configuration = (id)pipeline_configuration;
	Ivar at = configuration != nil ? class_getInstanceVariable(object_getClass(configuration), "_depthType") : NULL;
	int *depth = at != NULL ? (int *)(void *)((char *)(void *)configuration + ivar_getOffset(at)) : NULL;

	if (name != nil && CFStringHasPrefix((CFStringRef)name, CFSTR("Front Camera"))) {
		front_brings_depth = depth != NULL && *depth == DEPTH_WITH_PICTURE;
	} else if (name != nil && CFStringHasPrefix((CFStringRef)name, CFSTR("Back"))) {
		front_brings_depth = false;
	}
	return original_source_pipeline(self, sel, graph, name, source);
}

static void (*original_node_depth_type)(id, SEL, int);
static void
node_depth_type(id self, SEL sel, int type)
{
	original_node_depth_type(self, sel, front_brings_depth ? DEPTH_WITH_PICTURE : type);
}

/*
 * Whether Portrait may blur with a camera alone. BWSingleCameraPortraitSceneMonitor goes by the faces an iPhone's ISP marks in the
 * picture and how far their size says they are; this one marks none, and so it always said "Place subject within 1 metre". Who
 * is in the picture is what the depth is made of here, and that says it: 1 is "go ahead" (2 for the stage lights), 3 that one.
 */
static BOOL (*original_single_status)(id, SEL, void *, id, uint64_t, BOOL, BOOL, int, int, int *, int *);
static BOOL
single_status(id self, SEL sel, void *sample_buffer, id statistics, uint64_t scene, BOOL flash, BOOL digital, int thermal, int power,
    int *effect, int *stage)
{
	float who[4];
	const bool there = hakios_depth_subject(who);

	(void)original_single_status(self, sel, sample_buffer, statistics, scene, flash, digital, thermal, power, effect, stage);
	if (effect != NULL) {
		*effect = there ? 1 : 3;
	}
	if (stage != NULL) {
		*stage = there ? 2 : 1;
	}
	return YES;
}

/*
 * The same for the rear cameras. BWBravoPortraitSceneMonitorV2 goes by how far the blur has moved the background, and as long as
 * it says no there is no blur: with a light chosen before the first one, it said "Place subject within" for ever.
 */
static BOOL (*original_rear_status)(id, SEL, void *, id, uint64_t, BOOL, BOOL, int, int, int *, int *);
static BOOL
rear_status(id self, SEL sel, void *sample_buffer, id statistics, uint64_t scene, BOOL flash, BOOL digital, int thermal, int power,
    int *effect, int *stage)
{
	const BOOL said = original_rear_status(self, sel, sample_buffer, statistics, scene, flash, digital, thermal, power, effect, stage);
	float who[4];

	if (effect != NULL && (*effect == 1 || *effect == 3)) {
		*effect = hakios_depth_subject(who) ? 1 : 3;
		if (stage != NULL) {
			*stage = *effect == 1 ? 2 : 1;
		}
	}
	return said;
}

/*
 * An iPhone's dot projector camera lies a quarter turned beside the front camera, and the blur (AppleCVA) turns the front's depth to
 * its picture for it: 320 by 240 so turned does not fit, and the blur is not made (-22903). Here the depth is of the picture and
 * lies as it does. The class comes with a framework that the blur's renderer loads: it is looked for as that is about to be used.
 */
static void (*original_depth_turn)(id, SEL, unsigned long);
static void
depth_turn(id self, SEL sel, unsigned long quarters)
{
	original_depth_turn(self, sel, front_brings_depth ? 0 : quarters);
}

static int (*original_blur_prepare)(id, SEL, id, id, id);
static int
blur_prepare(id self, SEL sel, id parameters, id format, id media)
{
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		(void)dlopen("/System/Library/PrivateFrameworks/AppleCVA.framework/AppleCVA", RTLD_LAZY);
		replace("CVAVideoPipelineProperties_Impl", "setInputToOutputDisparityPixelBufferRotation:", "v@:Q", (IMP)depth_turn,
		    (IMP *)&original_depth_turn);
	});
	return original_blur_prepare(self, sel, parameters, format, media);
}

/*
 * Portrait's lights in the viewfinder. The blur's renderer lights by who is in the picture, which a network of CMCapture's own
 * finds in every one of them ("StreamingPersonSegmentationMask"); without it the picture gets the light's colours and nothing
 * else, not even the blur. Here it is known already, from the depth (camera_depth.m), and is hung on the picture. Natural
 * Light, which has no parameters, does without.
 *
 * Where skin is ("StreamingSkinSegmentationMask") tells the lights which part of it to light as a face. That is looked for with the
 * depth, too (camera_skin.m); as long as it is not known the mask says nowhere, and a face stays as it is. With none at all AppleCVA
 * takes the lights' first form, in which High-Key Light Mono is not black and white.
 */
#define MASK_WIDE 512
#define MASK_HIGH 384
static CVPixelBufferRef
new_mask(void)
{
	static CVPixelBufferPoolRef pool;
	CVPixelBufferRef made = NULL;

	if (pool == NULL) {
		const int32_t is[] = { kCVPixelFormatType_OneComponent8, MASK_WIDE, MASK_HIGH };
		const CFStringRef names[] = { kCVPixelBufferPixelFormatTypeKey, kCVPixelBufferWidthKey, kCVPixelBufferHeightKey };
		CFMutableDictionaryRef of = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
		CFDictionaryRef surface = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);

		for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
			put_number(of, names[i], kCFNumberSInt32Type, &is[i]);
		}
		CFDictionarySetValue(of, kCVPixelBufferIOSurfacePropertiesKey, surface);
		(void)CVPixelBufferPoolCreate(NULL, NULL, of, &pool);
		CFRelease(surface);
		CFRelease(of);
	}
	return pool != NULL && CVPixelBufferPoolCreatePixelBuffer(NULL, pool, &made) == kCVReturnSuccess ? made : NULL;
}

/* What `fill' has of the newest picture; NULL: nothing. The last one again as long as there is no other. */
struct seen {
	bool (*fill)(CVPixelBufferRef);
	CVPixelBufferRef last;
	unsigned number;
	bool there;
};

static CVPixelBufferRef
seen_mask(struct seen *of)
{
	const unsigned now = hakios_depth_number();
	CVPixelBufferRef made = of->last == NULL || now != of->number ? new_mask() : NULL;

	if (made != NULL) {
		of->there = of->fill(made);
		of->number = now;
		CVPixelBufferRelease(of->last);
		of->last = made;
	}
	return of->there ? of->last : NULL;
}

static CVPixelBufferRef
no_skin(void)
{
	static CVPixelBufferRef none;

	if (none == NULL && (none = new_mask()) != NULL && CVPixelBufferLockBaseAddress(none, 0) == kCVReturnSuccess) {
		memset(CVPixelBufferGetBaseAddress(none), 0, CVPixelBufferGetBytesPerRow(none) * MASK_HIGH);
		CVPixelBufferUnlockBaseAddress(none, 0);
	}
	return none;
}

/* Whether the light of PARAMETERS is one painted on a face: Studio, Contour, the two of the stage, High-Key; not where it has none of it */
static bool
on_faces(id parameters)
{
	SEL which = sel_registerName("renderingStrategy");

	return class_respondsToSelector(object_getClass(parameters), which) && ((int (*)(id, SEL))objc_msgSend)(parameters, which) % 2 != 0;
}

static void (*original_blur_render)(id, SEL, id, CVPixelBufferRef, void *, CVPixelBufferRef, id);
static void
blur_render(id self, SEL sel, id parameters, CVPixelBufferRef picture, void *sample_buffer, CVPixelBufferRef into, id done)
{
	static struct seen people = { .fill = hakios_depth_mask }, skins = { .fill = hakios_depth_skin };
	CVPixelBufferRef who = parameters != nil && sample_buffer != NULL ? seen_mask(&people) : NULL, skin = NULL;

	if (who != NULL) {
		hakios_depth_ask_skin();
		skin = seen_mask(&skins);
		skin = skin != NULL ? skin : no_skin();
	}
	if (who != NULL && on_faces(parameters)) {
		/* (CMCapture hands it on to AppleCVA, as from its own tracking of faces) */
		hakios_depth_ask_face();
		CFDictionaryRef face = hakios_depth_face(CVPixelBufferGetWidth(picture), CVPixelBufferGetHeight(picture));

		if (face != NULL) {
			CMSetAttachment(sample_buffer, CFSTR("TrackedFaces"), face, kCMAttachmentMode_ShouldNotPropagate);
			CFRelease(face);
		}
	}
	CMSampleBufferRef mask = who != NULL ? as_media(sample_buffer, who) : NULL, bare = skin != NULL ? as_media(sample_buffer, skin) : NULL;

	if (mask != NULL) {
		CFTypeRef had = CMGetAttachment(sample_buffer, CFSTR("AttachedMedia"), NULL);
		CFMutableDictionaryRef all = had != NULL && CFGetTypeID(had) == CFDictionaryGetTypeID() ?
		    CFDictionaryCreateMutableCopy(NULL, 0, had) :
		    CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);

		CFDictionarySetValue(all, CFSTR("StreamingPersonSegmentationMask"), mask);
		if (bare != NULL) {
			CFDictionarySetValue(all, CFSTR("StreamingSkinSegmentationMask"), bare);
		}
		CMSetAttachment(sample_buffer, CFSTR("AttachedMedia"), all, kCMAttachmentMode_ShouldPropagate);
		CFRelease(all);
		CFRelease(mask);
	}
	if (bare != NULL) {
		CFRelease(bare);
	}
	original_blur_render(self, sel, parameters, picture, sample_buffer, into, done);
}

/*
 * The zooms at which depth comes with the picture: CMCapture lists a pair's, from its lenses, and of a camera alone none, so that at
 * no zoom would a photograph have it ("Not delivering depth data because the requested zoom factor isn't supported"). The front
 * camera's comes with all of its picture.
 */
static id (*original_depth_zooms)(id, SEL);
static id
depth_zooms(id self, SEL sel)
{
	id zooms = original_depth_zooms(self, sel);
	SEL kind = sel_registerName("stillImageDepthDataType");

	if ((zooms != nil && CFArrayGetCount((CFArrayRef)zooms) != 0) || !class_respondsToSelector(object_getClass(self), kind) ||
	    ((int (*)(id, SEL))objc_msgSend)(self, kind) != DEPTH_WITH_PICTURE) {
		return zooms;
	}
	const float whole = 1;
	CFNumberRef n = CFNumberCreate(NULL, kCFNumberFloat32Type, &whole);
	CFArrayRef all = CFArrayCreate(NULL, (const void **)&n, 1, &kCFTypeArrayCallBacks);

	CFRelease(n);
	return (id)CFAutorelease(all);
}

static BOOL
no_bool(__unused id self, __unused SEL selector)
{
	return NO;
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

/*
 * How far Portrait's blur goes and where it begins, for a format that has depth and does not say: of a pair of cameras CMCapture
 * takes it from the tuning, of a camera alone it does not, and at an aperture of 0 there is no blur. These are what the tuning
 * says for the front (CameraSetup.plist: SDOFRenderingParameters, PortraitLightingParameters).
 */
static CFDictionaryRef
with_aperture(CFDictionaryRef dictionary)
{
	static const struct {
		const char *name;
		float is;
	} range[] = {
		{ "DefaultSimulatedAperture", 4.5f }, { "MinSimulatedAperture", 1.4f }, { "MaxSimulatedAperture", 16 },
		{ "DefaultPortraitLightingEffectStrength", 0.5f }, { "MinPortraitLightingEffectStrength", 0 },
		{ "MaxPortraitLightingEffectStrength", 1 },
	};
	CFTypeRef depth = dictionary != NULL ? CFDictionaryGetValue(dictionary, CFSTR("SupportedDepthDataFormats")) : NULL;

	if (depth == NULL || CFGetTypeID(depth) != CFArrayGetTypeID() || CFArrayGetCount(depth) == 0 ||
	    CFDictionaryContainsKey(dictionary, CFSTR("DefaultSimulatedAperture"))) {
		return dictionary;
	}
	CFMutableDictionaryRef copy = CFDictionaryCreateMutableCopy(NULL, 0, dictionary);

	for (unsigned i = 0; i < sizeof(range) / sizeof(range[0]); i++) {
		CFStringRef key = CFStringCreateWithCString(NULL, range[i].name, kCFStringEncodingUTF8);

		put_number(copy, key, kCFNumberFloat32Type, &range[i].is);
		CFRelease(key);
	}
	CFRelease(dictionary);
	return copy;
}

/*
 * The back camera's format for photographs has them of 24 megapixels too (camera_large.h), said as an iPhone that has them
 * says it (Flavor 1; 2 are those of the sensor's every pixel, 48).
 */
static CFDictionaryRef
with_large(CFDictionaryRef dictionary)
{
	/* (the first is the one a photograph has when nothing asks for another) */
	const int is[][3] = { { 4032, 3024, 0 }, { HAKIOS_STILL_LARGE_WIDTH, HAKIOS_STILL_LARGE_HEIGHT, 1 } };
	const CFStringRef names[] = { CFSTR("Width"), CFSTR("Height"), CFSTR("Flavor") };

	if (dictionary == NULL || !hakios_camera_has_large() || (int)number_of(dictionary, CFSTR("SensorWidth")) != 4224 ||
	    (int)number_of(dictionary, CFSTR("SensorHeight")) != 3168 ||
	    (int)number_of(dictionary, CFSTR("HighQualitySensorWidth")) != 4032 ||
	    CFDictionaryContainsKey(dictionary, CFSTR("HighResStillImageDimensions"))) {
		return dictionary;
	}
	CFMutableDictionaryRef copy = CFDictionaryCreateMutableCopy(NULL, 0, dictionary);
	CFMutableArrayRef sizes = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);

	for (unsigned k = 0; k < sizeof(is) / sizeof(is[0]); k++) {
		CFMutableDictionaryRef size = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);

		for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
			put_number(size, names[i], kCFNumberIntType, &is[k][i]);
		}
		CFArrayAppendValue(sizes, size);
		CFRelease(size);
	}
	CFDictionarySetValue(copy, CFSTR("HighResStillImageDimensions"), sizes);
	CFRelease(sizes);
	CFRelease(dictionary);
	return copy;
}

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
	if (!has_iris_vis && !has_overcap) {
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
	if (!said) {
		said = true;
		say("hakios: cameracaptured: no Live Photo stabilization / spatial overcapture (single-ISP pipeline)\n");
	}
	return copy;
}

static id
format_init(id self, SEL selector, CFDictionaryRef dictionary)
{
	CFDictionaryRef changed = with_large(with_aperture(without_unsupported(dictionary)));
	id format = original_format_init(self, selector, changed);

	if (changed != NULL) {
		CFRelease(changed);
	}
	return format;
}

static id
format_init_override(id self, SEL selector, CFDictionaryRef dictionary, uint32_t pixel_format)
{
	CFDictionaryRef changed = with_large(with_aperture(without_unsupported(dictionary)));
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
square_pixels_rect(CVPixelBufferRef dst, ci_rect dr, double *orig_top, double *orig_bottom, bool *shrunk)
{
	static double panel = -1;       /* its height over its width; 0: not known */
	double w = dst != NULL ? (double)CVPixelBufferGetWidth(dst) : 0, h = dst != NULL ? (double)CVPixelBufferGetHeight(dst) : 0;

	*shrunk = false;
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
	*orig_top = fmax(0, dr.y);
	*orig_bottom = fmin(h, dr.y + dr.h);
	dr.y = 2 * floor((dr.y + (dr.h - low) / 2) / 2 + 0.5);
	dr.h = low;
	*shrunk = true;
	return dr;
}

/*
 * BWPreviewStitcherRenderer's _wideCameraInfo/_superWideCameraInfo are not populated on our synthetic
 * capture device, so it passes an empty 0x0 sourceRect into doPixelRotationTransferWithSession: while
 * computing a valid 4:3 portrait destinationRect (e.g. 0,268 828x1106 inside 828x1792). Substitute
 * the source buffer when sourceRect is empty/NaN so BWPreviewStitcherNode renders natively: as much of its middle as has
 * the destination's shape. (All of it, Photo's 16:9 and 1:1 had the whole 4:3 picture squeezed into them.)
 */
static ci_rect
middle_shaped(CVPixelBufferRef src, ci_rect dr)
{
	const double w = (double)CVPixelBufferGetWidth(src), h = (double)CVPixelBufferGetHeight(src);
	ci_rect sr = { 0, 0, w, h };

	if (!isfinite(dr.w) || !isfinite(dr.h) || dr.w < 2 || dr.h < 2) {
		return sr;
	}
	/* (the sensors' picture lies on its side, and is turned as it is drawn) */
	const double shape = w > h ? fmax(dr.w / dr.h, dr.h / dr.w) : dr.w / dr.h;

	if (shape > w / h * 1.01) {
		sr.h = 2 * floor(w / shape / 2 + 0.5);
		sr.y = 2 * floor((h - sr.h) / 4);
	} else if (shape < w / h / 1.01) {
		sr.w = 2 * floor(h * shape / 2 + 0.5);
		sr.x = 2 * floor((w - sr.w) / 4);
	}
	return sr;
}

static int
stitcher_do_rot(id self, SEL sel, void *session, CVPixelBufferRef src, ci_rect sr, CVPixelBufferRef dst, ci_rect dr, BOOL black_fill)
{
	double orig_top = 0, orig_bottom = 0;
	bool shrunk = false;

	if (src && (!isfinite(sr.w) || !isfinite(sr.h) || sr.w <= 1.0 || sr.h <= 1.0)) {
		sr = middle_shaped(src, dr);
	}
	dr = square_pixels_rect(dst, dr, &orig_top, &orig_bottom, &shrunk);
	if (hakios_camera_metal_rot(session, src, sr.x, sr.y, sr.w, sr.h, dst, dr.x, dr.y, dr.w, dr.h, black_fill || shrunk)) {
		return 0;
	}
	if (shrunk) {
		black_rows(dst, (size_t)orig_top & ~(size_t)1, (size_t)dr.y);
		black_rows(dst, (size_t)(dr.y + dr.h), ((size_t)ceil(orig_bottom) + 1) & ~(size_t)1);
	}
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
/* The photograph's and the recordings' encoder (hevc_encoder.c). */
extern void hakios_register_hevc_encoder(const char *program, void (*log)(const char *, ...));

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

/*
 * HDR video. What CMCapture knows of this phone's formats is its model's AVCaptureSession.plist, and an iPhone 11 records no
 * HDR; a format's "Variants" are made besides it, each with what it says otherwise, and one whose pixels are 'x420', ten bits,
 * is an HDR one to all of iOS (its colours BT.2020's, its light HLG's: -[FigCaptureSourceVideoFormat supportedColorSpaces]).
 * So they are added as the plist is read.
 *
 * The stabilizer looks ahead for a second and a half of frames, all of them kept: of 4K in ten bits 27 MB each, 2.2 GB in all
 * with what else holds one, and the phone's memory was gone. Half a second there.
 */
static const char *const hdr_formats[] = { "1080p30", "UHD30", "1080p60", "UHD60" };

static CFMutableDictionaryRef
device_called(CFArrayRef devices, CFStringRef name)
{
	for (CFIndex i = 0; devices != NULL && i < CFArrayGetCount(devices); i++) {
		CFMutableDictionaryRef device = (CFMutableDictionaryRef)CFArrayGetValueAtIndex(devices, i);
		CFTypeRef is = CFDictionaryGetValue(device, CFSTR("uniqueName"));

		if (is != NULL && CFEqual(is, name)) {
			return device;
		}
	}
	return NULL;
}

/*
 * The size of the matte in a photograph's file. CMCapture takes it over from the list of devices for a camera of several
 * lenses alone, and one that does not say it has none in its files: the front's Portrait photographs were blurred and lit
 * by their matte, and a later edit in Photos had only their depth. It is said for the front camera here.
 */
static CFTypeRef front_matte;           /* the rear pair's, from front_depth() */
typedef id (*source_init_fn)(id, SEL, uint32_t, id, id, id, id, id, id);
static source_init_fn original_source_init;

static id
source_init(id self, SEL sel, uint32_t media, id attributes, id cached, id formats, id missing, id with, id without)
{
	const CFStringRef key = CFSTR("PortraitEffectsMatteMainImageDownscalingFactor");
	CFMutableDictionaryRef more = NULL;

	if (front_matte != NULL && attributes != NULL && CFGetTypeID((CFTypeRef)attributes) == CFDictionaryGetTypeID()) {
		CFDictionaryRef is = (CFDictionaryRef)attributes;
		CFTypeRef name = CFDictionaryGetValue(is, CFSTR("NonLocalizedName"));

		if (name != NULL && CFEqual(name, CFSTR("Front Camera")) && !CFDictionaryContainsKey(is, key)) {
			more = CFDictionaryCreateMutableCopy(NULL, 0, is);
			CFDictionarySetValue(more, key, front_matte);
		}
	}
	id made = original_source_init(self, sel, media, more != NULL ? (id)more : attributes, cached, formats, missing, with, without);

	if (more != NULL) {
		CFRelease(more);
	}
	return made;
}

/*
 * Portrait with the front camera. An iPhone 11 has it by a device of its own, the front camera with the dot projector beside it.
 * The iPhones without that one (the SE) have it by the front camera itself, whose formats then say that depth comes with them.
 * So say this one's: as the rear pair's do, which is how camera_device.c's depth_attach() gives it for either side.
 */
static void
front_depth(CFArrayRef devices, CFNumberRef from_camera)
{
	CFMutableDictionaryRef front = device_called(devices, CFSTR("Front Camera"));
	CFDictionaryRef pair = device_called(devices, CFSTR("Back Dual Wide Camera"));
	CFMutableDictionaryRef to = front != NULL ? (CFMutableDictionaryRef)CFDictionaryGetValue(front, CFSTR("MultiStream")) : NULL;
	CFDictionaryRef from = pair != NULL ? CFDictionaryGetValue(pair, CFSTR("MultiStream")) : NULL;
	CFDictionaryRef depth = from != NULL ? CFDictionaryGetValue(from, CFSTR("DepthDataFormats")) : NULL;
	CFDictionaryRef theirs = from != NULL ? CFDictionaryGetValue(from, CFSTR("AVCaptureDeviceFormats")) : NULL;
	CFDictionaryRef ours = to != NULL ? CFDictionaryGetValue(to, CFSTR("AVCaptureDeviceFormats")) : NULL;
	CFTypeRef matte = pair != NULL ? CFDictionaryGetValue(pair, CFSTR("PortraitEffectsMatteMainImageDownscalingFactor")) : NULL;
	CFIndex count = ours != NULL ? CFDictionaryGetCount(ours) : 0;
	int made = 0;

	if (depth == NULL || theirs == NULL || count == 0) {
		say("hakios: cameracaptured: the front camera's formats are not as known: no Portrait with it\n");
		return;
	}
	/* (Portrait's lights in the viewfinder) */
	const CFStringRef lights[] = { CFSTR("StagePreviewRenderingSupported"), CFSTR("StudioAndContourPreviewRenderingSupported") };
	const void *names[count], *formats[count];

	CFDictionaryGetKeysAndValues(ours, names, formats);
	for (CFIndex i = 0; i < count; i++) {
		/* (the front's 7 MP is the middle of its 12, and as high for its width) */
		CFDictionaryRef like = CFDictionaryGetValue(theirs, CFEqual(names[i], CFSTR("7MP")) ? CFSTR("12MP") : names[i]);

		CFTypeRef value = like != NULL ? CFDictionaryGetValue(like, CFSTR("SupportedDepthDataFormats")) : NULL;

		for (unsigned k = 0; like != NULL && k < sizeof(lights) / sizeof(lights[0]); k++) {
			CFTypeRef shows = CFDictionaryGetValue(like, lights[k]);

			if (shows != NULL) {
				CFDictionarySetValue((CFMutableDictionaryRef)formats[i], lights[k], shows);
			}
		}
		if (value != NULL) {
			CFDictionarySetValue((CFMutableDictionaryRef)formats[i], CFSTR("SupportedDepthDataFormats"), value);
			made++;
		}
	}
	CFDictionarySetValue(to, CFSTR("DepthDataFormats"), depth);
	CFDictionarySetValue(front, CFSTR("stillImageDepthDataType"), from_camera);
	CFDictionarySetValue(front, CFSTR("previewQualityAdjustedPhotoFilterRenderingSupported"), kCFBooleanTrue);
	if (matte != NULL && front_matte == NULL) {
		front_matte = CFRetain(matte);
	}
	say("hakios: cameracaptured: %d of the front camera's formats come with depth\n", made);
}

static CFTypeRef
with_hdr_formats(CFDictionaryRef plist)
{
	CFMutableDictionaryRef all = (CFMutableDictionaryRef)CFPropertyListCreateDeepCopy(NULL, plist, kCFPropertyListMutableContainers);
	CFArrayRef devices = all != NULL ? CFDictionaryGetValue(all, CFSTR("AVCaptureDevices")) : NULL;
	const double ahead = 0.5;
	const int one = 1;
	CFNumberRef from_camera = CFNumberCreate(NULL, kCFNumberIntType, &one);
	CFNumberRef ahead_number = CFNumberCreate(NULL, kCFNumberDoubleType, &ahead);
	const void *keys[] = { CFSTR("PixelFormatType"), CFSTR("CinematicVideoStabilizationExtendedLookAheadDuration") };
	const void *values[] = { CFSTR("x420"), ahead_number };
	CFDictionaryRef plain = CFDictionaryCreate(NULL, keys, values, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	CFDictionaryRef large = CFDictionaryCreate(NULL, keys, values, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	int named = 0;

	for (CFIndex i = 0; devices != NULL && i < CFArrayGetCount(devices); i++) {
		CFMutableDictionaryRef device = (CFMutableDictionaryRef)CFArrayGetValueAtIndex(devices, i);
		CFDictionaryRef streams = CFDictionaryGetValue(device, CFSTR("MultiStream"));

		if (CFDictionaryContainsKey(device, CFSTR("stillImageDepthDataType"))) {
			/*
			 * Where a photograph's depth comes from. An iPhone 11 finds it itself, out of both rear lenses' raw pictures (2), or
			 * has the front's dot projector (3). 1 is the iPhones' before it: the camera gives it (camera_device.c, depth_attach()).
			 */
			CFDictionarySetValue(device, CFSTR("stillImageDepthDataType"), from_camera);
		}
		CFDictionaryRef formats = streams != NULL && CFGetTypeID(streams) == CFDictionaryGetTypeID() ?
		    CFDictionaryGetValue(streams, CFSTR("AVCaptureDeviceFormats")) : NULL;

		for (unsigned k = 0; formats != NULL && k < sizeof(hdr_formats) / sizeof(hdr_formats[0]); k++) {
			CFStringRef name = CFStringCreateWithCString(NULL, hdr_formats[k], kCFStringEncodingUTF8);
			CFMutableDictionaryRef format = (CFMutableDictionaryRef)CFDictionaryGetValue(formats, name);

			if (format != NULL && !CFDictionaryContainsKey(format, CFSTR("Variants"))) {
				CFStringRef ours = CFStringCreateWithFormat(NULL, NULL, CFSTR("%@_x420"), name);
				CFDictionaryRef variant = strncmp(hdr_formats[k], "UHD", 3) == 0 ? large : plain;
				CFDictionaryRef variants = CFDictionaryCreate(NULL, (const void **)&ours, (const void **)&variant, 1,
				    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);

				CFDictionarySetValue(format, CFSTR("Variants"), variants);
				CFRelease(variants);
				CFRelease(ours);
				named++;
			}
			CFRelease(name);
		}
	}
	front_depth(devices, from_camera);
	CFRelease(plain);
	CFRelease(large);
	CFRelease(ahead_number);
	CFRelease(from_camera);
	say("hakios: cameracaptured: %d formats for HDR video\n", named);
	return all;
}

/*
 * How Portrait is drawn is tuned by the camera that the depth comes from (CameraSetup.plist): on an iPhone 11's front that is
 * the infrared one. Without it for the front camera itself CMCapture has no version of the blur for it, and shows the picture as
 * it is ("renderingVersion != 0").
 */
static CFTypeRef
with_front_tuning(CFDictionaryRef plist)
{
	static const char *const of_depth[] = { "SDOFRenderingParameters", "PortraitLightingParameters" };
	CFMutableDictionaryRef all = (CFMutableDictionaryRef)CFPropertyListCreateDeepCopy(NULL, plist, kCFPropertyListMutableContainers);
	CFDictionaryRef ports = all != NULL ? CFDictionaryGetValue(all, CFSTR("TuningParameters")) : NULL;
	CFDictionaryRef sides[2] = { ports != NULL ? CFDictionaryGetValue(ports, CFSTR("PortTypeFrontInfrared")) : NULL,
	    ports != NULL ? CFDictionaryGetValue(ports, CFSTR("PortTypeFront")) : NULL };
	int made = 0;

	/* (each has its sensors by their numbers: one each) */
	if (sides[0] != NULL && sides[1] != NULL && CFDictionaryGetCount(sides[0]) == 1 && CFDictionaryGetCount(sides[1]) == 1) {
		const void *from = NULL, *to = NULL;

		CFDictionaryGetKeysAndValues(sides[0], NULL, &from);
		CFDictionaryGetKeysAndValues(sides[1], NULL, &to);
		for (unsigned i = 0; i < sizeof(of_depth) / sizeof(of_depth[0]); i++) {
			CFStringRef key = CFStringCreateWithCString(NULL, of_depth[i], kCFStringEncodingUTF8);
			CFTypeRef value = CFDictionaryGetValue(from, key);

			if (value != NULL && !CFDictionaryContainsKey(to, key)) {
				CFDictionarySetValue((CFMutableDictionaryRef)to, key, value);
				made++;
			}
			CFRelease(key);
		}
	}
	say("hakios: cameracaptured: %d of Portrait's tunings for the front camera\n", made);
	return all;
}

static id (*original_plist)(id, SEL, id);
static id
plist_of_url(id self, SEL sel, id url)
{
	id made = original_plist(self, sel, url);
	CFStringRef name = made != NULL && url != NULL ? CFURLCopyLastPathComponent((CFURLRef)url) : NULL;

	if (name != NULL && CFEqual(name, CFSTR("AVCaptureSession.plist")) && CFDictionaryContainsKey((CFDictionaryRef)made, CFSTR("AVCaptureDevices"))) {
		made = (id)CFAutorelease(with_hdr_formats((CFDictionaryRef)made));
	}
	if (name != NULL) {
		CFRelease(name);
	}
	return made;
}

/* (the cameras' tuning is read by CMCapture's own reader, piece by piece as it is asked for) */
static id (*original_flat_plist)(id, SEL, id);
static id
flat_plist_of_url(id self, SEL sel, id url)
{
	id made = original_flat_plist(self, sel, url);
	CFStringRef name = made != NULL && url != NULL ? CFURLCopyLastPathComponent((CFURLRef)url) : NULL;

	if (name != NULL && CFEqual(name, CFSTR("CameraSetup.plist")) &&
	    ((id (*)(id, SEL, CFStringRef))objc_msgSend)(made, sel_registerName("objectForKeyedSubscript:"), CFSTR("TuningParameters")) != nil) {
		CFTypeRef ours = with_front_tuning((CFDictionaryRef)made);

		made = ours != NULL ? (id)CFAutorelease(ours) : made;
	}
	if (name != NULL) {
		CFRelease(name);
	}
	return made;
}

/*
 * Ten bits packed three samples to a word ('p420'), which CMCapture would have its nodes hand on: no unit of this GPU reads
 * or writes that, nor does the encoder. Whoever says he takes it is made to say the same a sample to a halfword ('x420').
 */
static void (*original_supported_formats)(id, SEL, id);
static void
supported_formats(id self, SEL sel, id formats)
{
	CFArrayRef list = (CFArrayRef)formats;
	CFMutableArrayRef made = NULL;

	for (CFIndex i = 0; list != NULL && i < CFArrayGetCount(list); i++) {
		CFNumberRef n = CFArrayGetValueAtIndex(list, i);
		int32_t f = 0;

		if (CFGetTypeID(n) != CFNumberGetTypeID() || !CFNumberGetValue(n, kCFNumberSInt32Type, &f)) {
			continue;
		}
		if (f == 'p420' || f == 'pf20' || f == 'p422' || f == 'pf22' || f == 'p444' || f == 'pf44') {
			if (made == NULL) {
				made = CFArrayCreateMutableCopy(NULL, 0, list);
			}
			f = 'x' << 24 | (f & 0xffffff);
			CFNumberRef plain = CFNumberCreate(NULL, kCFNumberSInt32Type, &f);
			CFArraySetValueAtIndex(made, i, plain);
			CFRelease(plain);
		}
	}
	for (CFIndex i = made != NULL ? CFArrayGetCount(made) - 1 : 0; i > 0; i--) {
		if (CFArrayGetFirstIndexOfValue(made, CFRangeMake(0, i), CFArrayGetValueAtIndex(made, i)) != kCFNotFound) {
			CFArrayRemoveValueAtIndex(made, i);
		}
	}
	original_supported_formats(self, sel, made != NULL ? (id)made : formats);
	if (made != NULL) {
		CFRelease(made);
	}
}

/*
 * What colours a camera's frames are of (BWColorSpaceProperties). HDR ones are an iPhone sensor's, P3 with BT.709's matrix (5),
 * unless the stream says it has BT.2020's (6): then nothing is converted. These have, from the IFE on (camera_device.c). Taken
 * for P3, they were converted once more on their way into a movie, which came out dark and grey.
 */
enum { COLOUR_P3_HLG = 5, COLOUR_BT2020_HLG = 6 };
typedef struct { int32_t width, height; } dimensions;
static int (*original_colour)(id, SEL, int, uint32_t, dimensions, uint32_t, id);
static int (*original_wide_colour)(id, SEL, bool, int, uint32_t, dimensions, uint32_t, id);

static int
hdr_colour(id self, SEL sel, int space, uint32_t source, dimensions size, uint32_t wanted, id supported)
{
	const int is = original_colour(self, sel, space, source, size, wanted, supported);

	return is == COLOUR_P3_HLG ? COLOUR_BT2020_HLG : is;
}

/* A format between two nodes says nothing of its colours where a node changes none (the stabilizer's): the movie's encoder
 * then took ten bits for BT.709's. */
static int (*original_format_colour)(id, SEL);
static int
format_colour(id self, SEL sel)
{
	const int is = original_format_colour(self, sel);

	return is == 0 && ((uint32_t (*)(id, SEL))objc_msgSend)(self, sel_registerName("pixelFormat")) == 'x420' ? COLOUR_BT2020_HLG : is;
}

/*
 * A movie in HDR is HLG alone: Dolby Vision's metadata for each picture, which VideoToolbox works out from all of its pixels,
 * Iris2 has no way to take. That was 53 ms of the GPU's for one of 4K, for nothing, and the movie was not kept up with. The
 * graph asks for it as it starts a recording in HDR (HDRMetadataInsertionMode_Auto), in the settings that come to the encoder
 * attached to the recording's first picture. A session takes the property only before that one, so it is changed there.
 */
static void (*original_encoder_render)(id, SEL, void *, id);

static void
encoder_render(id self, SEL sel, void *sample, id input)
{
	const CFStringRef which = CFSTR("RecordingVideoSettings"), inner = CFSTR("AVVideoCompressionPropertiesKey"),
	    mode = CFSTR("HDRMetadataInsertionMode");
	CFDictionaryRef settings = sample != NULL ? CMGetAttachment(sample, which, NULL) : NULL;
	CFDictionaryRef properties = settings != NULL && CFGetTypeID(settings) == CFDictionaryGetTypeID() ?
	    CFDictionaryGetValue(settings, inner) : NULL;

	if (properties != NULL && CFDictionaryContainsKey(properties, mode)) {
		CFMutableDictionaryRef made = CFDictionaryCreateMutableCopy(NULL, 0, settings);
		CFMutableDictionaryRef own = CFDictionaryCreateMutableCopy(NULL, 0, properties);

		CFDictionarySetValue(own, mode, CFSTR("HDRMetadataInsertionMode_None"));
		CFDictionarySetValue(made, inner, own);
		CMSetAttachment(sample, which, made, 1 /* kCMAttachmentMode_ShouldPropagate */);
		CFRelease(own);
		CFRelease(made);
	}
	original_encoder_render(self, sel, sample, input);
}

static int
hdr_wide_colour(id self, SEL sel, bool wide, int space, uint32_t source, dimensions size, uint32_t wanted, id supported)
{
	const int is = original_wide_colour(self, sel, wide, space, source, size, wanted, supported);

	return is == COLOUR_P3_HLG ? COLOUR_BT2020_HLG : is;
}

/*
 * The preview's image queue, redrawn when it has a new picture. CMCapture makes it asynchronous (kCAImageQueueAsync,
 * bit 0): the display controller of Apple's phones then shows the pictures on a plane of their own, without the window
 * server. Here every layer is drawn by the GPU, and an asynchronous queue had the window server draw the whole screen,
 * the glass included, at each of the panel's 120 refreshes, new picture or not: 314 MHz of the GPU's work for a preview
 * of 30 pictures a second, which left too little for recording in HDR. (Looked at with every picture: the queue is
 * made anew with each size, by a method that is not in the class.)
 *
 * With kCAImageQueueAsync cleared, CAImageQueueInsertImage wakes the window server immediately on insert. Sync
 * strategy 3 (_displayTimeSyncedWithFramePTS:) still stamps each preview frame with a future 120 Hz vsync time meant
 * for an asynchronous hardware plane, so backboardd wakes at the immediately following vsync (re-compositing the old
 * frame) and again 8.3 ms later when the target time arrives (45-55 fps in 30 fps video, 120 fps in 60 fps video).
 * Strategy 1 (immediate, displayTime = -1e10) lets backboardd composite once per camera frame.
 */
static void (*original_preview_render)(id, SEL, void *, id);
static void (*original_set_sync_strategy)(id, SEL, int);

static void
preview_set_sync_strategy(id self, SEL sel, int strategy)
{
	static int told;

	if (strategy > 1) {
		if (!told) {
			told = 1;
			say("hakios: cameracaptured: preview sync strategy %d -> 1 (immediate)\n", strategy);
		}
		strategy = 1;
	}
	original_set_sync_strategy(self, sel, strategy);
}

static void
preview_render(id self, SEL sel, void *sample, id input)
{
	static unsigned (*get)(void *);
	static void (*set)(void *, unsigned, unsigned);
	static bool looked;

	if (!looked) {
		void *core = dlopen("/System/Library/Frameworks/QuartzCore.framework/QuartzCore", RTLD_LAZY);

		looked = true;
		get = core ? (unsigned (*)(void *))dlsym(core, "CAImageQueueGetFlags") : NULL;
		set = core ? (void (*)(void *, unsigned, unsigned))dlsym(core, "CAImageQueueSetFlags") : NULL;
	}
	void *queue = (get != NULL && set != NULL) ? ((void *(*)(id, SEL))objc_msgSend)(self, sel_registerName("imageQueue")) : NULL;
	if (queue != NULL && (get(queue) & 1) != 0) {
		set(queue, 1, 0);
	}
	original_preview_render(self, sel, sample, input);
	if (queue != NULL && (get(queue) & 1) != 0) {
		set(queue, 1, 0);
	}
}

/*
 * The sensor's pictures for a movie of 4K at 60 in HDR: ten more than the graph has made, which are those the stabilizer looks
 * ahead for (half a second, see with_hdr_formats()) and four, another four as a recording begins. All are made at once, not
 * while they are waited for.
 */
#define MORE_PICTURES 10
typedef id (*pool_init_fn)(id, SEL, id, unsigned long, id, BOOL, id, BOOL, BOOL);
static pool_init_fn original_pool_init;

static id
pool_init(id self, SEL sel, id format, unsigned long capacity, id name, BOOL clients, id memory, BOOL pressure, BOOL report)
{
	const bool more = format != NULL && capacity > 30 &&
	    ((uint32_t (*)(id, SEL))objc_msgSend)(format, sel_registerName("pixelFormat")) == 'x420' &&
	    ((unsigned long (*)(id, SEL))objc_msgSend)(format, sel_registerName("width")) > 3840;
	id pool = original_pool_init(self, sel, format, capacity + (more ? MORE_PICTURES : 0), name, clients, memory, pressure, report);

	if (more && pool != NULL) {
		((void (*)(id, SEL, void (^)(void)))objc_msgSend)(pool, sel_registerName("preallocateWithCompletionHandler:"), ^{ });
	}
	return pool;
}

/*
 * The stabilizer's own pictures of 4K in ten bits, a dozen of 27 MB, are made with the viewfinder. Made one by one as a
 * recording began, 12 to 16 ms each with the stabilizer waiting, they put it behind: of 60 pictures a second some 20 were
 * lost in each of the first two.
 */
static void (*original_steady_live)(id, SEL);

static void
steady_live(id self, SEL sel)
{
	original_steady_live(self, sel);
	id output = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("output"));
	id format = output != NULL ? ((id (*)(id, SEL))objc_msgSend)(output, sel_registerName("videoFormat")) : NULL;
	id pool = output != NULL ? ((id (*)(id, SEL))objc_msgSend)(output, sel_registerName("preparedPixelBufferPool")) : NULL;

	if (pool == NULL && output != NULL) {
		pool = ((id (*)(id, SEL))objc_msgSend)(output, sel_registerName("livePixelBufferPool"));
	}
	if (format == NULL || pool == NULL || ((uint32_t (*)(id, SEL))objc_msgSend)(format, sel_registerName("pixelFormat")) != 'x420' ||
	    ((unsigned long (*)(id, SEL))objc_msgSend)(format, sel_registerName("width")) < 3840) {
		return;
	}
	((void (*)(id, SEL, void (^)(void)))objc_msgSend)(pool, sel_registerName("preallocateWithCompletionHandler:"), ^{ });
}

static void
camera_init(void)
{
	IMP was;
	{
		IMP was;

		if (replace_class_method("NSDictionary", "dictionaryWithContentsOfURL:", "@@:@", (IMP)plist_of_url, &was)) {
			original_plist = (id (*)(id, SEL, id))was;
		}
		if (replace_class_method("FigCaptureFlatPlist", "flatPlistWithContentsOfURL:", "@@:@", (IMP)flat_plist_of_url, &was)) {
			original_flat_plist = (id (*)(id, SEL, id))was;
		}
		if (replace_class_method("BWVideoFormat",
		    "colorSpacePropertiesWithSourceColorSpace:sourcePixelFormat:sourceDimensions:requestedPixelFormat:supportedColorSpaces:",
		    "i@:iI{}I@", (IMP)hdr_colour, &was)) {
			original_colour = (int (*)(id, SEL, int, uint32_t, dimensions, uint32_t, id))was;
		}
		if (replace_class_method("BWVideoFormat", "colorSpacePropertiesForSourceThatSupportsWideColor:sourceColorSpace:"
		    "sourcePixelFormat:sourceDimensions:requestedPixelFormat:supportedColorSpaces:", "i@:BiI{}I@", (IMP)hdr_wide_colour, &was)) {
			original_wide_colour = (int (*)(id, SEL, bool, int, uint32_t, dimensions, uint32_t, id))was;
		}
		if (replace("BWVideoFormat", "colorSpaceProperties", "i@:", (IMP)format_colour, &was)) {
			original_format_colour = (int (*)(id, SEL))was;
		}
		if (replace("BWVideoCompressorNode", "renderSampleBuffer:forInput:", "v@:^{}@", (IMP)encoder_render, &was)) {
			original_encoder_render = (void (*)(id, SEL, void *, id))was;
		}
		if (replace("BWVideoFormatRequirements", "setSupportedPixelFormats:", "v@:@", (IMP)supported_formats, &was)) {
			original_supported_formats = (void (*)(id, SEL, id))was;
		}
	}


	if (class_getInstanceMethod(objc_getClass("BWPixelBufferPool"), sel_registerName("preallocateWithCompletionHandler:")) != NULL &&
	    replace("BWVISNode", "prepareForCurrentConfigurationToBecomeLive", "v@:", (IMP)steady_live, &was)) {
		original_steady_live = (void (*)(id, SEL))was;
	}
	if (class_getInstanceMethod(objc_getClass("BWPixelBufferPool"), sel_registerName("preallocateWithCompletionHandler:")) != NULL &&
	    replace("BWPixelBufferPool", "initWithVideoFormat:capacity:name:clientProvidesPool:memoryPool:providesBackPressure:"
	    "reportSlowBackPressureAllocations:", "@@:@Q@B@BB", (IMP)pool_init, &was)) {
		original_pool_init = (pool_init_fn)was;
	}
	if (replace("BWImageQueueSinkNode", "renderSampleBuffer:forInput:", "v@:^{}@", (IMP)preview_render, &was)) {
		original_preview_render = (void (*)(id, SEL, void *, id))was;
	}
	if (replace("BWImageQueueSinkNode", "setSyncStrategy:", "v@:i", (IMP)preview_set_sync_strategy, &was)) {
		original_set_sync_strategy = (void (*)(id, SEL, int))was;
	}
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
	if (replace("FigCaptureSourceBacking", "initWithMediaType:attributes:cachedProperties:formats:missingFormatNames:"
	    "synchronizedStreamUniqueIDs:unsynchronizedStreamUniqueIDs:", "@@:I@@@@@@", (IMP)source_init, &was)) {
		original_source_init = (source_init_fn)was;
	}
	if (replace("FigCaptureSourceConfiguration", "requiredFormat", "@@:", (IMP)required_format, &was)) {
		original_required_format = (format_fn)was;
	}
	if (replace("FigCaptureSourceVideoFormat", "stabilizationTypeOverrideForStandard", "i@:", (IMP)steady_standard, &was)) {
		original_steady_standard = (int_getter)was;
	}
	if (replace("FigCaptureSourceVideoFormat", "stabilizationTypeOverrideForCinematic", "i@:", (IMP)steady_cinematic, &was)) {
		original_steady_cinematic = (int_getter)was;
	}
	/* (its own init, not NSObject's) */
	if (class_getInstanceMethod(objc_getClass("FigM2MController"), sel_registerName("init")) !=
	    class_getInstanceMethod(objc_getClass("NSObject"), sel_registerName("init")) &&
	    replace("FigM2MController", "init", "@@:", (IMP)scaler_init, &was)) {
		original_scaler_init = (init_fn)was;
		if (replace("BWVISProcessorController", "prepareToProcess", "i@:", (IMP)steady_prepare, &was)) {
			original_steady_prepare = (int_getter)was;
		}
	}
	if (replace("FigVideoCaptureConnectionConfiguration", "videoStabilizationType", "i@:", (IMP)connection_steady_type, &was)) {
		original_steady_type = (int_getter)was;
	}
	if ((was = class_getMethodImplementation(objc_getClass("BWMultiStreamCameraSourceNodeConfiguration"),
	    sel_registerName("setVisOverscan:"))) != NULL) {
		original_set_margin = (margin_fn)was;
		if (replace("BWMultiStreamCameraSourceNodeConfiguration", "setVideoCaptureDimensions:", "v@:{}", (IMP)set_extent, &was)) {
			original_set_extent = (extent_fn)was;
		}
	}
	if (replace("FigCaptureStillImageSettings", "qualityPrioritization", "i@:", (IMP)quality_prioritization, &was)) {
		original_quality = (int_getter)was;
	}
	if (replace("BWStillImageCaptureStreamSettings", "expectedFrameCaptureCount", "i@:", (IMP)frame_count, &was)) {
		original_frame_count = (int_getter)was;
	}
	replace("BWStillImageCaptureSettings", "initWithSettingsID:captureType:captureFlags:sceneFlags:frameStatisticsByPortType:"
	    "deliverOriginalImage:deliverSushiRaw:captureStreamSettings:", "@@:qiQQ@BB@", (IMP)of_streams, (IMP *)&original_of_streams);
	replace("FigCaptureSourceAttributes", "previewQualityAdjustedPhotoFilterRenderingSupported", "B@:", (IMP)no_bool, NULL);
	replace("BWStillImageFrameCoordinatorNode", "renderSampleBuffer:forInput:", "v@:^{}@", (IMP)frame_coord_render, NULL);
	if (hakios_camera_has_large()) {
		Method resolves = class_getInstanceMethod(objc_getClass("BWStillImageCoordinatorNode"),
		    sel_registerName("_configureCurrentCaptureRequestStateForFigCaptureStillImageSettings"));

		if (resolves != NULL) {
			original_settle = (settle_fn)method_getImplementation(resolves);
			method_setImplementation(resolves, (IMP)settle_size);
		}
		Method adds = class_getInstanceMethod(objc_getClass("BWCMPhotoEncoderManager"),
		    sel_registerName("addMainImage:metadata:options:imageHandleOut:"));

		if (adds != NULL) {
			original_add_main = (add_main_fn)method_getImplementation(adds);
			method_setImplementation(adds, (IMP)add_main);
		}
		for (unsigned i = 0; i < sizeof(captures) / sizeof(captures[0]); i++) {
			Method begins = class_getInstanceMethod(objc_getClass("BWStillImageCoordinatorNode"), sel_registerName(captures[i]));

			if (begins != NULL) {
				original_capture[i] = (capture_fn)method_getImplementation(begins);
				method_setImplementation(begins, (IMP)capture);
			}
		}
	}
	replace("FigCaptureSourcePipeline", "initWithGraph:name:sourceID:", "@@:@@@", (IMP)source_pipeline_init,
	    (IMP *)&original_source_pipeline);
	replace("BWSingleCameraPortraitSceneMonitor", "resolveSDOFStatusWithSampleBuffer:frameStatisticsByPortType:sceneFlags:"
	    "flashOrTorchWillBeActive:digitalFlashWillFire:thermalPressureLevel:peakPowerPressureLevel:effectStatus:stagePreviewStatus:",
	    "B@:^{}@QBBii^i^i", (IMP)single_status, (IMP *)&original_single_status);
	replace("BWBravoPortraitSceneMonitorV2", "resolveSDOFStatusWithSampleBuffer:frameStatisticsByPortType:sceneFlags:"
	    "flashOrTorchWillBeActive:digitalFlashWillFire:thermalPressureLevel:peakPowerPressureLevel:effectStatus:stagePreviewStatus:",
	    "B@:^{}@QBBii^i^i", (IMP)rear_status, (IMP *)&original_rear_status);
	replace("BWStreamingCVAFilterRenderer", "prepareForRenderingWithParameters:inputVideoFormat:inputMediaPropertiesByAttachedMediaKey:",
	    "i@:@@@", (IMP)blur_prepare, (IMP *)&original_blur_prepare);
	replace("BWStreamingCVAFilterRenderer", "renderUsingParameters:inputPixelBuffer:inputSampleBuffer:processedPixelBuffer:completionHandler:",
	    "v@:@^{}^{}^{}@?", (IMP)blur_render, (IMP *)&original_blur_render);
	replace("FigCaptureSourceAttributes", "videoZoomFactorsForDepthDataDelivery", "@@:", (IMP)depth_zooms, (IMP *)&original_depth_zooms);
	replace("BWMultiStreamCameraSourceNodeConfiguration", "setDepthType:", "v@:i", (IMP)node_depth_type,
	    (IMP *)&original_node_depth_type);
	if (objc_getClass("FigCaptureCameraSourcePipelineConfiguration") == Nil ||
	    class_getSuperclass(objc_getClass("FigCaptureCameraSourcePipelineConfiguration")) != objc_getClass("NSObject") ||
	    !class_addMethod(objc_getClass("FigCaptureCameraSourcePipelineConfiguration"), sel_registerName("init"),
	    (IMP)pipeline_configuration_init, "@@:")) {
		say("hakios: cameracaptured: a pipeline's configuration is not as known: no Portrait with the front camera\n");
	}
	replace("BWStillImageMultiCameraDoserNode", "renderSampleBuffer:forInput:", "v@:^{}@", (IMP)doser_render, NULL);
	replace("BWStillImageBravoDisparityNode", "renderSampleBuffer:forInput:", "v@:^{}@", (IMP)bravo_disparity_render, NULL);
	replace("BWUBNode", "prepareForCurrentConfigurationToBecomeLive", "v@:", (IMP)ub_prepare, NULL);
	replace("BWUBNode", "renderSampleBuffer:forInput:", "v@:^{}@", (IMP)ub_render, NULL);
	replace("BWUBNode", "handleStillImagePrewarmWithSettings:resourceConfig:forInput:", "v@:@@@", (IMP)ub_prewarm, NULL);
	replace("BWUBNode", "captureType:supportedForPortType:", "B@:i@", (IMP)ub_capture_type_supported, NULL);
	replace("BWUBNode", "captureType:supportedForPortType:highResolutionFlavor:zoomBasedQSub:", "B@:i@iB",
	    (IMP)ub_capture_type_supported_hr, NULL);
	replace("FigCaptureSourceVideoFormat", "usesPacked10BitFirmwareStillImageOutputPixelFormat", "B@:",
	    (IMP)no_packed_stills, NULL);
	replace("FigCaptureSourceVideoFormat", "isHDRSupported", "B@:", (IMP)no_hdr, NULL);
	/* The stabilizer turns an iPhone sensor's P3 colours into HDR's BT.2020 while it draws. These frames have BT.2020's from
	 * the IFE on; and with that to do it draws both planes at once, which this GPU does not (nothing of an HDR movie came). */
	replace("BWVISProcessorControllerConfiguration", "p3ToBT2020ConversionEnabled", "B@:", (IMP)no_bool, NULL);
	replace("FigCaptureSourceVideoFormat", "isSpatialOverCaptureSupported", "B@:", (IMP)no_bool, NULL);
	replace("FigCaptureSourceVideoFormat", "configureForSpatialOverCaptureSupport", "B@:", (IMP)no_bool, NULL);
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
	hakios_register_hevc_encoder("cameracaptured", iris_say);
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
		objc_setAssociatedObject(self, &ub_output_key, output, OBJC_ASSOCIATION_RETAIN);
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

/*
 * nebulad, which makes Time-lapse's movie out of its stills, steadies it by the motion they were given: with the stabilizer
 * that cameracaptured's movies have, and the same scaler missing. Nothing else of this library is for it.
 */

static void
clips_init(void)
{
	IMP was;

	if (class_getInstanceMethod(objc_getClass("FigM2MController"), sel_registerName("init")) !=
	    class_getInstanceMethod(objc_getClass("NSObject"), sel_registerName("init")) &&
	    replace("FigM2MController", "init", "@@:", (IMP)scaler_init, &was)) {
		original_scaler_init = (init_fn)was;
	}
}

/* CMCapture may come after this library: the methods are replaced once its classes are there */
static void
image_added(const struct mach_header *header, __unused intptr_t slide)
{
	static bool done;
	Dl_info image;

	if (clips) {
		if (!done && objc_getClass("FigM2MController") != NULL) {
			done = true;
			clips_init();
		}
		return;
	}
	if (camera && dladdr(header, &image) != 0 && image.dli_fname != NULL && strstr(image.dli_fname, "/AppleCVAPhoto") != NULL) {
		hakios_camera_scaler();
	}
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
	clips = strcmp(getprogname(), "nebulad") == 0;
	if (clips) {
		if ((hakios_camera_fd = open("/dev/console", O_WRONLY | O_NOCTTY)) < 0) {
			hakios_camera_fd = 2;
		}
		_dyld_register_func_for_add_image(image_added);
		return;
	}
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
