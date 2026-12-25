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
#include <dispatch/dispatch.h>

#include "camera_scaler.h"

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

static void
frame_coord_render(id self, __unused SEL sel, void *sample_buffer, id input)
{
	if (extra_picture(sample_buffer)) {
		return;
	}
	id ub_output = ub_output_of(self);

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
	/*
	 * A Portrait photograph is what became of all the frames, and says so, as the node's own does: by that
	 * BWStillImageDisparitySplitterNode, further on, knows it from the frames it was made of, of which it gives none on.
	 */
	if (CMGetAttachment(sample_buffer, CFSTR("DepthData"), NULL) != NULL) {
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

static void
bravo_disparity_render(id self, __unused SEL sel, void *sample_buffer, __unused id input)
{
	id output = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("output"));
	CFTypeRef from = CMGetAttachment(sample_buffer, CFSTR("DepthData"), NULL);
	CVImageBufferRef photograph = CMSampleBufferGetImageBuffer(sample_buffer);

	if (from != NULL && CFGetTypeID(from) == CFDictionaryGetTypeID() && photograph != NULL) {
		id media = ((id (*)(id, SEL, CFStringRef))objc_msgSend)(output, sel_registerName("mediaPropertiesForAttachedMediaKey:"), CFSTR("Depth"));
		id pool = media != nil ? ((id (*)(id, SEL))objc_msgSend)(media, sel_registerName("livePixelBufferPool")) : nil;
		CVPixelBufferRef map = pool != nil ? ((CVPixelBufferRef (*)(id, SEL))objc_msgSend)(pool, sel_registerName("newPixelBuffer")) : NULL;
		CMVideoFormatDescriptionRef format = NULL;
		CMSampleTimingInfo when = kCMTimingInfoInvalid;
		CMSampleBufferRef depth = NULL;

		if (map != NULL && depth_into(from, map) && CMVideoFormatDescriptionCreateForImageBuffer(NULL, map, &format) == 0 &&
		    CMSampleBufferGetSampleTimingInfo(sample_buffer, 0, &when) == 0 &&
		    CMSampleBufferCreateReadyWithImageBuffer(NULL, map, format, &when, &depth) == 0) {
			CFTypeRef had = CMGetAttachment(sample_buffer, CFSTR("AttachedMedia"), NULL);
			CFMutableDictionaryRef all = had != NULL && CFGetTypeID(had) == CFDictionaryGetTypeID() ?
			    CFDictionaryCreateMutableCopy(NULL, 0, had) :
			    CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
			CFDictionaryRef about = depth_metadata(from, photograph);

			CFDictionarySetValue(all, CFSTR("Depth"), depth);
			CMSetAttachment(sample_buffer, CFSTR("AttachedMedia"), all, kCMAttachmentMode_ShouldPropagate);
			CMSetAttachment(sample_buffer, CFSTR("DepthMetadata"), about, kCMAttachmentMode_ShouldPropagate);
			CFRelease(about);
			CFRelease(all);
			say("hakios: cameracaptured: a photograph's depth, %zux%zu\n", CVPixelBufferGetWidth(map), CVPixelBufferGetHeight(map));
		} else {
			say("hakios: cameracaptured: a photograph's depth is not given on (pool %d, map %d, format %#x)\n", pool != nil, map != NULL,
			    map != NULL ? (unsigned)CVPixelBufferGetPixelFormatType(map) : 0);
		}
		if (depth != NULL) {
			CFRelease(depth);
		}
		if (format != NULL) {
			CFRelease(format);
		}
		CVPixelBufferRelease(map);
	}
	((void (*)(id, SEL, void *))objc_msgSend)(output, sel_registerName("emitSampleBuffer:"), sample_buffer);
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
	/* (Portrait's lights: they want a face's shape from a network that is not there) */
	bool has_lights = CFDictionaryGetValue(dictionary, CFSTR("StagePreviewRenderingSupported")) == kCFBooleanTrue ||
	    CFDictionaryGetValue(dictionary, CFSTR("StudioAndContourPreviewRenderingSupported")) == kCFBooleanTrue;
	if (!has_iris_vis && !has_overcap && !has_lights) {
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
	if (has_lights) {
		CFDictionarySetValue(copy, CFSTR("StagePreviewRenderingSupported"), kCFBooleanFalse);
		CFDictionarySetValue(copy, CFSTR("StudioAndContourPreviewRenderingSupported"), kCFBooleanFalse);
	}
	if (!said) {
		said = true;
		say("hakios: cameracaptured: no Live Photo stabilization / spatial overcapture (single-ISP pipeline)\n");
	}
	return copy;
}

static void try_ivars(id o);
static void try_floats(const char *what, id o);
static void try_list(const char *cls, const char *has);
static volatile int try_list_on; static char try_buf[9000];
static IMP try_was_shift, try_was_sdof, try_was_rup, try_was_wait, try_was_rwr, try_was_ipd, try_was_iem;
#include <mach/thread_act.h>
static uint64_t try_t[8], try_n[8], try_cpu[8]; static const char *const try_nm[8] = { "render call", "gpu waits", "cva render", "scaler", "disparity", "matte" };
static uint64_t try_now(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
void try_add(int k, uint64_t from, uint64_t cfrom); void try_add(int k, uint64_t from, uint64_t cfrom) { __atomic_add_fetch(&try_t[k], try_now() - from, __ATOMIC_RELAXED); __atomic_add_fetch(&try_cpu[k], clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) - cfrom, __ATOMIC_RELAXED); if (__atomic_add_fetch(&try_n[k], 1, __ATOMIC_RELAXED) % 60 == 0 && k == 0) { static uint64_t last; char b[400] = ""; for (int i = 0; i < 6; i++) { char c[80]; snprintf(c, sizeof(c), "%s %llu x %.1f ms (cpu %.1f); ", try_nm[i], try_n[i], try_n[i] ? try_t[i] / 1e6 / try_n[i] : 0, try_n[i] ? try_cpu[i] / 1e6 / try_n[i] : 0); strlcat(b, c, sizeof(b)); try_n[i] = try_t[i] = try_cpu[i] = 0; } say("hakios: camera: TRY times in %.1f s: %s\n", (try_now() - last) / 1e9, b); last = try_now(); } }
#define TRY_T uint64_t t0 = try_now(), c0 = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID)
#include <mach/mach.h>
static mach_port_t try_who; static uintptr_t try_lo, try_hi; static volatile bool try_on;
struct try_hit { uintptr_t at; int n; }; static struct try_hit try_leaf[600], try_up[1200]; static int try_nleaf, try_nup, try_samples, try_idle;
static void try_tally(struct try_hit *t, int *n, int most, uintptr_t at) { for (int i = 0; i < *n; i++) if (t[i].at == at) { t[i].n++; return; } if (*n < most) { t[*n].at = at; t[(*n)++].n = 1; } }
static int try_cmp(const void *a, const void *b) { return ((const struct try_hit *)b)->n - ((const struct try_hit *)a)->n; }
static uintptr_t try_sym(uintptr_t pc) { Dl_info d; return dladdr((void *)pc, &d) && d.dli_saddr ? (uintptr_t)d.dli_saddr : pc & ~0xfffUL; }
static void *try_sampler(void *z) { (void)z; for (;;) { usleep(2000); if (!try_on) continue; arm_thread_state64_t st; mach_msg_type_number_t c = ARM_THREAD_STATE64_COUNT; thread_basic_info_data_t bi; mach_msg_type_number_t bc = THREAD_BASIC_INFO_COUNT; uintptr_t pcs[14]; int n = 0;
	if (thread_suspend(try_who)) continue; if (try_on && !thread_get_state(try_who, ARM_THREAD_STATE64, (thread_state_t)&st, &c)) { thread_info(try_who, THREAD_BASIC_INFO, (thread_info_t)&bi, &bc); pcs[n++] = ((uintptr_t *)&st)[32] & 0x7fffffffffUL; pcs[n++] = ((uintptr_t *)&st)[30] & 0x7fffffffffUL; uintptr_t fp = ((uintptr_t *)&st)[29] & 0x7fffffffffUL; while (n < 14 && fp > try_lo && fp < try_hi && !(fp & 7)) { uintptr_t nx = ((uintptr_t *)fp)[0] & 0x7fffffffffUL, lr = ((uintptr_t *)fp)[1] & 0x7fffffffffUL; pcs[n++] = lr; if (nx <= fp) break; fp = nx; } }
	thread_resume(try_who); if (!n) continue; try_samples++; uintptr_t seen[14]; int m = 0; for (int i = 0; i < n; i++) { uintptr_t y = try_sym(pcs[i]); if (i == 0) try_tally(try_leaf, &try_nleaf, 600, y); int k = 0; for (; k < m && seen[k] != y; k++); if (k == m) { seen[m++] = y; if (i != 1) try_tally(try_up, &try_nup, 1200, y); } }
	if (try_samples == 4000) { for (int w = 0; w < 2; w++) { struct try_hit *t = w ? try_up : try_leaf; int nn = w ? try_nup : try_nleaf; qsort(t, (size_t)nn, sizeof(*t), try_cmp); for (int i = 0; i < nn && i < (w ? 45 : 25); i++) { Dl_info d; memset(&d, 0, sizeof(d)); dladdr((void *)t[i].at, &d); const char *f = d.dli_fname ? strrchr(d.dli_fname, '/') : NULL; say("hakios: camera: TRY %s %5.1f%% %s %s +%lx\n", w ? "in " : "at ", t[i].n * 100.0 / try_samples, f ? f + 1 : "?", d.dli_sname ? d.dli_sname : "?", (unsigned long)(t[i].at - (uintptr_t)d.dli_fbase)); } } return NULL; } } }
static void try_begin(void) { pthread_t me = pthread_self(); static bool made; try_who = pthread_mach_thread_np(me); try_hi = (uintptr_t)pthread_get_stackaddr_np(me); try_lo = try_hi - pthread_get_stacksize_np(me); if (!made) { made = true; pthread_t t; pthread_create(&t, NULL, try_sampler, NULL); } try_on = true; }
static void try_says(void);
static void try_rup(id o, SEL c, id q, void *px, void *sb, void *out, id h) { (void)try_says; { static CMSampleBufferRef (*media)(CMSampleBufferRef, CFStringRef); static unsigned n, w, dis, has; if (!media) media = (CMSampleBufferRef (*)(CMSampleBufferRef, CFStringRef))(((uintptr_t)try_was_rup & 0x7fffffffffUL) - 0x1b0e00fbcUL + 0x1b0b17a18UL); n++; w += media((CMSampleBufferRef)sb, CFSTR("Depth")) != NULL; CFTypeRef x = CMGetAttachment((CMSampleBufferRef)sb, CFSTR("DepthDisabled"), NULL); dis += x == kCFBooleanTrue; has += CMGetAttachment((CMSampleBufferRef)sb, CFSTR("HasCorrespondingDepthData"), NULL) != NULL; if (n % 30 == 0) { say("hakios: camera: TRY renderer has depth %u of 30, disabled %u, marked %u\n", w, dis, has); w = dis = has = 0; } } TRY_T; ((void (*)(id, SEL, id, void *, void *, void *, id))try_was_rup)(o, c, q, px, sb, out, h); try_on = false; try_add(0, t0, c0); }
static void try_wait(id o, SEL c) { TRY_T; ((void (*)(id, SEL))try_was_wait)(o, c); try_add(1, t0, c0); }
static id try_o(id o, const char *n) { return o && class_respondsToSelector(object_getClass(o), sel_registerName(n)) ? ((id (*)(id, SEL))objc_msgSend)(o, sel_registerName(n)) : NULL; }
static void try_dump(const char *name, CVPixelBufferRef p) { if (!p) { say("hakios: camera: TRY dump %s nil\n", name); return; } char f[120]; snprintf(f, sizeof(f), "/private/var/tmp/dump-%s.raw", name); FILE *o = fopen(f, "w"); CVPixelBufferLockBaseAddress(p, 1); unsigned fmt = CVPixelBufferGetPixelFormatType(p); size_t pl = CVPixelBufferGetPlaneCount(p), n = pl ? pl : 1; for (size_t i = 0; o && i < n; i++) { const uint8_t *b = (const uint8_t *)(pl ? CVPixelBufferGetBaseAddressOfPlane(p, i) : CVPixelBufferGetBaseAddress(p)); size_t row = pl ? CVPixelBufferGetBytesPerRowOfPlane(p, i) : CVPixelBufferGetBytesPerRow(p), h = pl ? CVPixelBufferGetHeightOfPlane(p, i) : CVPixelBufferGetHeight(p); fwrite(b, row, h, o); say("hakios: camera: TRY dump %s plane %zu %zux%zu row %zu %c%c%c%c\n", name, i, CVPixelBufferGetWidth(p), h, row, fmt >> 24, fmt >> 16 & 255, fmt >> 8 & 255, fmt & 255); } CVPixelBufferUnlockBaseAddress(p, 1); if (o) fclose(o); }
static int try_rwr(id o, SEL c, id a, id b, id d, id e) { { static unsigned n; static bool did; if (++n >= 170 && !did && access("/private/var/tmp/dumpnow", F_OK) == 0) { did = true; try_floats("request", a); try_floats("background", try_o(a, "background")); try_floats("matting", try_o(a, "mattingRequest")); try_floats("disparity", try_o(try_o(a, "mattingRequest"), "disparityPostprocessingRequest")); try_floats("pipeline", o); { id pr = try_o(a, "mattingRequest"); pr = pr ? try_o(try_o(pr, "disparityPostprocessingRequest"), "properties") : NULL; try_floats("properties", pr); } { unsigned n2 = 0; (void)n2; id vm = NULL; for (Class k = object_getClass(o); k && !vm; k = class_getSuperclass(k)) { unsigned m2 = 0; Ivar *l = class_copyIvarList(k, &m2); for (unsigned i = 0; i < m2; i++) { const char *ty = ivar_getTypeEncoding(l[i]); if (ty && strstr(ty, "VideoMattingMetal")) vm = *(id *)((char *)o + ivar_getOffset(l[i])); } free(l); } say("hakios: camera: TRY matting object %p\n", (void *)vm); if (vm) dispatch_after(dispatch_time(0, 400000000), dispatch_get_global_queue(0, 0), ^{ try_ivars(vm); }); } id m = try_o(a, "mattingRequest"), q = try_o(m, "disparityPostprocessingRequest"); say("hakios: camera: TRY request %s matte %s disparity %s\n", object_getClassName(a), m ? object_getClassName(m) : "nil", q ? object_getClassName(q) : "nil"); CVPixelBufferRef col = (CVPixelBufferRef)try_o(a, "destinationColorPixelBuffer"), al = (CVPixelBufferRef)try_o(m, "destinationAlphaMattePixelBuffer"), di = (CVPixelBufferRef)try_o(q, "destinationDisparityPixelBuffer"), in = (CVPixelBufferRef)try_o(q, "fixedPointDisparityPixelBuffer"); CVPixelBufferRetain(col); CVPixelBufferRetain(al); CVPixelBufferRetain(di); CVPixelBufferRetain(in); unlink("/private/var/tmp/dumpnow"); dispatch_after(dispatch_time(0, 700000000), dispatch_get_global_queue(0, 0), ^{ try_dump("colour", col); try_dump("matte", al); try_dump("disparity", di); try_dump("input", in); say("hakios: camera: TRY dumped\n"); CVPixelBufferRelease(col); CVPixelBufferRelease(al); CVPixelBufferRelease(di); CVPixelBufferRelease(in); }); } }
	static unsigned nf; nf++; if (nf == 41 || nf == 121) { try_list_on = 0; usleep(2000); for (size_t i = 0; i < strlen(try_buf); i += 380) say("hakios: camera: TRY list %u %.380s\n", nf, try_buf + i); } if (nf == 40 || nf == 120) { try_buf[0] = 0; try_list_on = 1; }
	TRY_T; int r = ((int (*)(id, SEL, id, id, id, id))try_was_rwr)(o, c, a, b, d, e); try_add(2, t0, c0); return r; }
static id try_ipd(id o, SEL c, id a, id b, bool f, int *st, void *z) { TRY_T; id r = ((id (*)(id, SEL, id, id, bool, int *, void *))try_was_ipd)(o, c, a, b, f, st, z); try_add(4, t0, c0); return r; }
static void try_hook(const char *cls, const char *sel, IMP to, IMP *was) { Method m = class_getInstanceMethod(objc_getClass(cls), sel_registerName(sel)); say("hakios: camera: TRY hook %s %d\n", sel, m != NULL); if (m) *was = method_setImplementation(m, to); }
static IMP try_was_rs, try_was_ens; static long try_rs(id o, SEL c) { long v = ((long (*)(id, SEL))try_was_rs)(o, c); static unsigned n; static long last = -99; if (n++ % 200 == 5 || v != last) { last = v; id f = try_o(o, "colorFilter"); say("hakios: camera: TRY strategy %ld filter %s\n", v, f ? object_getClassName(f) : "nil"); } return v; }
typedef int (*sdg_fn)(id, SEL); static IMP try_was_sg; static int try_sg(id o, SEL c) { int v = ((int (*)(id, SEL))try_was_sg)(o, c); static int last = -99; if (v != last) { last = v; say("hakios: camera: TRY sdof %d\n", v); } return v; }
typedef struct { unsigned long w, h, d; } try_sz; static IMP try_was_ps, try_was_tg, try_was_th, try_was_im; static id try_cur;
static void try_name(try_sz g, char k) { if (try_list_on != 1) return; char b[90] = "?"; { static const char *(*nm)(void *); if (!nm) nm = (const char *(*)(void *))dlsym(RTLD_DEFAULT, "arcturus_engine_kernel_name"); void *kn = try_cur ? (void *)try_o(try_cur, "hakiosKernel") : NULL; if (nm && kn) strlcpy(b, nm(kn), sizeof(b)); } char c[140]; snprintf(c, sizeof(c), "%s%c%lux%lu ", b, k, g.w, g.h); strlcat(try_buf, c, sizeof(try_buf)); }
static void try_ps(id o, SEL c, id p) { try_cur = p; ((void (*)(id, SEL, id))try_was_ps)(o, c, p); }
static void try_tg(id o, SEL c, try_sz a, try_sz b) { try_name(a, ':'); ((void (*)(id, SEL, try_sz, try_sz))try_was_tg)(o, c, a, b); }
static void try_th(id o, SEL c, try_sz a, try_sz b) { try_name(a, '='); ((void (*)(id, SEL, try_sz, try_sz))try_was_th)(o, c, a, b); }
static id try_mm(id o, SEL c, id a, id b, bool d, bool e, float x, float y, float z, id t, bool need, id h, bool f, int *st) { (void)o; (void)c; (void)a; (void)b; (void)d; (void)e; (void)x; (void)y; (void)z; (void)t; (void)need; (void)h; (void)f; (void)st; return NULL; }
static const char *const try_dn[8] = { "CVAPortraitRequest", "CVAMattingRequest", "CVADisparityPostprocessingRequest", "CVAPortraitResult_Impl", "CVAMattingResult_Impl", "CVADisparityPostprocessingResult_Impl", "ArcturusCommandBuffer", "ArcturusTexture" };
static volatile int try_made[8], try_gone[8]; static id try_live[6000]; static int try_at[6000]; static pthread_mutex_t try_tl = PTHREAD_RECURSIVE_MUTEX_INITIALIZER;
static void try_count(void) { for (int i = 0; i < 8; i++) { Class k = objc_getClass(try_dn[i]); if (!k) { say("hakios: camera: TRY no %s\n", try_dn[i]); continue; } SEL d = sel_registerName("dealloc"); Method m = class_getInstanceMethod(k, d); IMP was = method_getImplementation(m); int ii = i; IMP now = imp_implementationWithBlock((id)^(id o) { __atomic_add_fetch(&try_gone[ii], 1, __ATOMIC_RELAXED); if (ii == 7) { pthread_mutex_lock(&try_tl); for (int q = 0; q < 6000; q++) if (try_live[q] == o) { try_live[q] = NULL; break; } pthread_mutex_unlock(&try_tl); } ((void (*)(id, SEL))was)(o, d); }); if (!class_addMethod(k, d, now, "v@:")) method_setImplementation(m, now);
	Class mk = object_getClass((id)k); SEL a = sel_registerName("allocWithZone:"); Method am = class_getInstanceMethod(mk, a); IMP aw = method_getImplementation(am); IMP an = imp_implementationWithBlock((id)^(id o, void *z) { __atomic_add_fetch(&try_made[ii], 1, __ATOMIC_RELAXED); id made = ((id (*)(id, SEL, void *))aw)(o, a, z); if (ii == 7) { pthread_mutex_lock(&try_tl); for (int q = 0; q < 6000; q++) if (!try_live[q]) { try_live[q] = made; try_at[q] = try_made[7]; break; } pthread_mutex_unlock(&try_tl); } return made; }); if (!class_addMethod(mk, a, an, method_getTypeEncoding(am))) method_setImplementation(am, an); } }
static void try_says(void) { static unsigned n; if (n++ % 60 != 55) return; struct { unsigned long w, h, f, rc; int surf, n; } g[80]; int m = 0, all = 0; pthread_mutex_lock(&try_tl); for (int q = 0; q < 6000; q++) { id t = try_live[q]; if (!t) continue; all++; if (try_at[q] > try_made[7] - 80) continue; unsigned long w = ((unsigned long (*)(id, SEL))objc_msgSend)(t, sel_registerName("width")), h = ((unsigned long (*)(id, SEL))objc_msgSend)(t, sel_registerName("height")), f = ((unsigned long (*)(id, SEL))objc_msgSend)(t, sel_registerName("pixelFormat")), rc = ((unsigned long (*)(id, SEL))objc_msgSend)(t, sel_registerName("retainCount")); int sf = ((void *(*)(id, SEL))objc_msgSend)(t, sel_registerName("iosurface")) != NULL; int k = 0; for (; k < m; k++) if (g[k].w == w && g[k].h == h && g[k].f == f && g[k].rc == rc && g[k].surf == sf) { g[k].n++; break; } if (k == m && m < 80) { g[m].w = w; g[m].h = h; g[m].f = f; g[m].rc = rc; g[m].surf = sf; g[m++].n = 1; } } pthread_mutex_unlock(&try_tl); say("hakios: camera: TRY tex live %d made %d gone %d\n", all, try_made[7], try_gone[7]); for (int k = 0; k < m; k++) if (g[k].n > 3) say("hakios: camera: TRY tex %u: %d of %lux%lu fmt %lu surface %d rc %lu\n", n, g[k].n, g[k].w, g[k].h, g[k].f, g[k].surf, g[k].rc); }
#include <IOSurface/IOSurfaceRef.h>
struct try_pb { CVPixelBufferRef pb; IOSurfaceRef sf; int seen; bool freed; }; static struct try_pb try_pbs[64]; static int try_npb; static IMP try_was_npb; static IMP try_was_tx; static struct { IOSurfaceRef f; id t; double at; } try_tx[4096]; static int try_ntx; static void try_dead(id t);
static id try_newtx(id o, SEL c, id d, IOSurfaceRef f, unsigned long pl) { id t = ((id (*)(id, SEL, id, IOSurfaceRef, unsigned long))try_was_tx)(o, c, d, f, pl); if (t && IOSurfaceGetWidth(f) == 320) { pthread_mutex_lock(&try_tl); int i = 0; for (; i < try_ntx && try_tx[i].t; i++); if (i < 4096) { try_tx[i].f = f; try_tx[i].t = t; try_tx[i].at = try_now() / 1e9; if (i == try_ntx) try_ntx++; } pthread_mutex_unlock(&try_tl); } return t; }
static void try_dead(id t) { pthread_mutex_lock(&try_tl); for (int i = 0; i < try_ntx; i++) if (try_tx[i].t == t) try_tx[i].t = NULL; pthread_mutex_unlock(&try_tl); }
static void try_hook(const char *cls, const char *sel, IMP to, IMP *was);
static void try_arc(void) { static bool d; if (d || !objc_getClass("ArcturusDevice")) return; d = true;  try_hook("ArcturusDevice", "newTextureWithDescriptor:iosurface:plane:", (IMP)try_newtx, &try_was_tx); { Class k = objc_getClass("ArcturusTexture"); SEL d = sel_registerName("dealloc"); Method m = class_getInstanceMethod(k, d); IMP was = method_getImplementation(m); IMP now = imp_implementationWithBlock((id)^(id o) { try_dead(o); ((void (*)(id, SEL))was)(o, d); }); if (!class_addMethod(k, d, now, "v@:")) method_setImplementation(m, now); } }
static CVPixelBufferRef try_npb_fn(id o, SEL c) { try_arc(); CVPixelBufferRef p = ((CVPixelBufferRef (*)(id, SEL))try_was_npb)(o, c); static unsigned fails; if (p && CVPixelBufferGetWidth(p) == 320) { IOSurfaceRef f = CVPixelBufferGetIOSurface(p); int i = 0; for (; i < try_npb && try_pbs[i].sf != f; i++); if (i == try_npb && i < 64) { try_npb++; CFRetain(f); try_pbs[i].sf = f; try_pbs[i].seen = 0; } if (i < 64) { try_pbs[i].pb = p; try_pbs[i].seen++; } }
	static id small; if (p && CVPixelBufferGetWidth(p) == 320) { small = o; fails = 0; } if (!p && o == small && ++fails % 60 == 20) { say("hakios: camera: TRY pool %s empty, %d small ones seen\n", object_getClassName(o), try_npb); for (int i = 0; i < try_npb; i++) say("hakios: camera: TRY buffer %d surface %u given %d times, use %d in use %d, held by the pixel buffer? %ld\n", i, IOSurfaceGetID(try_pbs[i].sf), try_pbs[i].seen, IOSurfaceGetUseCount(try_pbs[i].sf), IOSurfaceIsInUse(try_pbs[i].sf), (long)CFGetRetainCount(try_pbs[i].sf)); for (int i = 0; i < try_npb; i++) { if (IOSurfaceGetUseCount(try_pbs[i].sf) == 0) continue; char b[400] = ""; pthread_mutex_lock(&try_tl); for (int q = 0; q < try_ntx; q++) if (try_tx[q].t && try_tx[q].f == try_pbs[i].sf) { char e[60]; snprintf(e, sizeof(e), "[rc %lu, %.1f s old] ", ((unsigned long (*)(id, SEL))objc_msgSend)(try_tx[q].t, sel_registerName("retainCount")), try_now() / 1e9 - try_tx[q].at); strlcat(b, e, sizeof(b)); } pthread_mutex_unlock(&try_tl); say("hakios: camera: TRY holder %d pixel buffer rc %ld textures %s\n", i, (long)CFGetRetainCount(try_pbs[i].pb), b); } } return p; }
typedef struct { unsigned long x, y, z, w, h, d; } try_rg; static float try_half(uint16_t v) { __fp16 h; memcpy(&h, &v, 2); return h; }
static void try_texture(const char *name, id t) { unsigned long w = ((unsigned long (*)(id, SEL))objc_msgSend)(t, sel_registerName("width")), h = ((unsigned long (*)(id, SEL))objc_msgSend)(t, sel_registerName("height")), f = ((unsigned long (*)(id, SEL))objc_msgSend)(t, sel_registerName("pixelFormat")); int comp = f == 10 || f == 25 || f == 55 ? 1 : f == 30 || f == 65 ? 2 : 4, bytes = f == 10 || f == 30 || f == 70 || f == 80 ? 1 : f == 55 || f == 125 ? 4 : 2; if (!(f == 10 || f == 25 || f == 55 || f == 30 || f == 65 || f == 70 || f == 80 || f == 115 || f == 125)) { say("hakios: camera: TRY tx %s %lux%lu fmt %lu\n", name, w, h, f); return; } size_t row = (w * comp * bytes + 255) & ~255UL; uint8_t *b = (uint8_t *)calloc(h, row); try_rg rg = { 0, 0, 0, w, h, 1 }; ((void (*)(id, SEL, void *, unsigned long, try_rg, unsigned long))objc_msgSend)(t, sel_registerName("getBytes:bytesPerRow:fromRegion:mipmapLevel:"), b, row, rg, 0UL); char o[300] = ""; for (int c = 0; c < comp; c++) { double mn = 1e30, mx = -1e30, sum = 0; long nan = 0; for (unsigned long y = 0; y < h; y++) for (unsigned long x = 0; x < w; x++) { const uint8_t *q = b + y * row + (x * comp + c) * bytes; double v = bytes == 1 ? *q / 255.0 : bytes == 2 ? try_half(*(const uint16_t *)(const void *)q) : *(const float *)(const void *)q; if (v != v) { nan++; continue; } mn = v < mn ? v : mn; mx = v > mx ? v : mx; sum += v; } char e[80]; snprintf(e, sizeof(e), "[%.3f..%.3f mean %.3f nan %ld] ", mn, mx, sum / (w * h), nan); strlcat(o, e, sizeof(o)); } say("hakios: camera: TRY tx %s %lux%lu fmt %lu %s\n", name, w, h, f, o); free(b); }
static void try_ivars(id o) { for (Class k = object_getClass(o); k && k != objc_getClass("NSObject"); k = class_getSuperclass(k)) { unsigned n = 0; Ivar *l = class_copyIvarList(k, &n); for (unsigned i = 0; i < n; i++) { const char *ty = ivar_getTypeEncoding(l[i]); if (!ty) continue; const char *nm = ivar_getName(l[i]); ptrdiff_t at = ivar_getOffset(l[i]); if (strstr(ty, "MTLTexture")) { if (ty[0] == '@') { id t = *(id *)((char *)o + at); if (t && strcmp(nm, "_bg") == 0) { unsigned long lv = ((unsigned long (*)(id, SEL))objc_msgSend)(t, sel_registerName("mipmapLevelCount")); say("hakios: camera: TRY tx levels %lu\n", lv); FILE *f = fopen("/private/var/tmp/dump-levels.raw", "w"); for (unsigned long q = 0; q < lv && q < 7; q++) { unsigned long w = 1504 >> q, h = 1128 >> q; size_t row = (w * 4 + 255) & ~255UL; uint8_t *b = (uint8_t *)calloc(h, row); try_rg rg = { 0, 0, 0, w, h, 1 }; ((void (*)(id, SEL, void *, unsigned long, try_rg, unsigned long))objc_msgSend)(t, sel_registerName("getBytes:bytesPerRow:fromRegion:mipmapLevel:"), b, row, rg, q); for (unsigned long y = 0; f && y < h; y++) fwrite(b + y * row, 4, w, f); free(b); } if (f) fclose(f); } if (t) try_texture(nm, t); } else if (ty[0] == '[') { int c = atoi(ty + 1); for (int q = 0; q < c && q < 4; q++) { id t = ((id *)((char *)o + at))[q]; char e[90]; snprintf(e, sizeof(e), "%s[%d]", nm, q); if (t) try_texture(e, t); } } } else if (ty[0] == 'f') say("hakios: camera: TRY fl %s %.4f\n", nm, *(float *)((char *)o + at)); } free(l); } }
static IMP try_was_sb; static void try_sb(id o, SEL c, const void *b, unsigned long len, unsigned long at) { ((void (*)(id, SEL, const void *, unsigned long, unsigned long))try_was_sb)(o, c, b, len, at); static const char *(*nm)(void *); if (!nm) nm = (const char *(*)(void *))dlsym(RTLD_DEFAULT, "arcturus_engine_kernel_name"); void *kn = try_cur ? (void *)try_o(try_cur, "hakiosKernel") : NULL; const char *k = nm && kn ? nm(kn) : "?"; static struct { const char *k; unsigned n; } seen[60]; int i = 0; for (; i < 60 && seen[i].k && strcmp(seen[i].k, k); i++); if (i == 60) return; if (!seen[i].k) seen[i].k = strdup(k); if (!strstr(k, "isparity") && !strstr(k, "lpha") && !strstr(k, "asked") && !strstr(k, "omposite") && !strstr(k, "split") && !strstr(k, "Fg") && !strstr(k, "guided") && !strstr(k, "rotate") && !strstr(k, "infimum")) return; if (seen[i].n++ % 40 != 12) return; char t[500] = ""; for (unsigned long q = 0; q + 4 <= len && q < 64; q += 4) { float f; uint32_t u; memcpy(&f, (const char *)b + q, 4); memcpy(&u, &f, 4); char e[30]; if (u != 0 && (u < 0x30000000 || u > 0xc8000000)) snprintf(e, sizeof(e), "#%x ", u); else snprintf(e, sizeof(e), "%.4f ", f); strlcat(t, e, sizeof(t)); } say("hakios: camera: TRY const %s[%lu] %s\n", k, at, t); }
static void try_floats(const char *what, id o) { if (!o) { say("hakios: camera: TRY nums %s nil\n", what); return; } char b[900] = ""; for (Class k = object_getClass(o); k && k != objc_getClass("NSObject"); k = class_getSuperclass(k)) { unsigned n = 0; Ivar *l = class_copyIvarList(k, &n); for (unsigned i = 0; i < n; i++) { const char *ty = ivar_getTypeEncoding(l[i]); char *at = (char *)o + ivar_getOffset(l[i]); char e[90] = ""; if (!ty) continue; if (ty[0] == 'f') snprintf(e, sizeof(e), "%s=%.4f ", ivar_getName(l[i]), *(float *)(void *)at); else if (ty[0] == 'd') snprintf(e, sizeof(e), "%s=%.4f ", ivar_getName(l[i]), *(double *)(void *)at); else if (ty[0] == 'B') snprintf(e, sizeof(e), "%s=%d ", ivar_getName(l[i]), *(bool *)at); else if (ty[0] == 'i' || ty[0] == 'I') snprintf(e, sizeof(e), "%s=%d ", ivar_getName(l[i]), *(int *)(void *)at); strlcat(b, e, sizeof(b)); } free(l); } for (size_t i = 0; i < strlen(b); i += 260) say("hakios: camera: TRY nums %s %s: %.260s\n", what, object_getClassName(o), b + i); }
static IMP try_was_an; static float *try_an(id o, SEL c, int st, float stab, float ap) { float *v = ((float *(*)(id, SEL, int, float, float))try_was_an)(o, c, st, stab, ap); static unsigned n; static int last = -1; if (st != last || n++ % 60 == 10) { last = st; say("hakios: camera: TRY anim status %d stability %.3f aperture %.3f -> %.3f\n", st, stab, ap, v ? *v : -1); } return v; }
static IMP try_was_fm;
static int try_fm(id o, SEL q, CGRect r, bool only, bool cont, bool smooth, bool track, float bias, CGPoint at, float nr, float fr, bool over) { say("hakios: camera: TRY mode auto rect %.3f %.3f %.3f %.3f only %d continuous %d smooth %d tracking %d seed %.3f %.3f over %d\n", r.origin.x, r.origin.y, r.size.width, r.size.height, only, cont, smooth, track, at.x, at.y, over); return ((int (*)(id, SEL, CGRect, bool, bool, bool, bool, float, CGPoint, float, float, bool))try_was_fm)(o, q, r, only, cont, smooth, track, bias, at, nr, fr, over); }
typedef struct { float r, sd; } try_rpair; static IMP try_was_rs;
static try_rpair try_radius(id o, SEL q, float f, float d, float n, float x, bool nw) { try_rpair r = ((try_rpair (*)(id, SEL, float, float, float, float, bool))try_was_rs)(o, q, f, d, n, x, nw); static int k; if (++k % 30 == 0) say("hakios: camera: TRY radius f %.1f focus %.4f N %.2f x %.0f new %d -> %.3f sd %.3f\n", f, d, n, x, nw, r.r, r.sd); return r; }
static void try_late(void) { static bool d; if (d) return; d = true; if (access("/private/var/tmp/quiet", F_OK) == 0) return; { char nm[160] = ""; Class k = objc_getClass("VideoMattingMetal"); unsigned nn = 0; Method *l = class_copyMethodList(k, &nn); for (unsigned i = 0; i < nn; i++) { const char *z = sel_getName(method_getName(l[i])); if (strstr(z, "blurRadiusAndStdAtInfinity") && strlen(z) < sizeof(nm)) strcpy(nm, z); } free(l); if (nm[0]) try_hook("VideoMattingMetal", nm, (IMP)try_radius, &try_was_rs); } try_list("VideoMattingMetal", "lurRadius"); { static IMP was; (void)was; } try_list("CVAFilterMaskedVariableBlur", "enc"); try_list("CVAFilterRenderComposite", "enc"); (void)try_count;  (void)try_mm; (void)try_was_im; try_hook("BWStreamingCVAFilterRendererAnimator", "simulateNextFrameWithEffectStatus:portraitStability:clientSuppliedSimulatedAperture:", (IMP)try_an, &try_was_an); try_hook("ArcturusComputeCommandEncoder", "setBytes:length:atIndex:", (IMP)try_sb, &try_was_sb); try_hook("ArcturusComputeCommandEncoder", "setComputePipelineState:", (IMP)try_ps, &try_was_ps); try_hook("ArcturusComputeCommandEncoder", "dispatchThreadgroups:threadsPerThreadgroup:", (IMP)try_tg, &try_was_tg); try_hook("ArcturusComputeCommandEncoder", "dispatchThreads:threadsPerThreadgroup:", (IMP)try_th, &try_was_th); (void)try_rs; (void)try_sg; try_hook("ArcturusCommandBuffer", "waitUntilCompleted", (IMP)try_wait, &try_was_wait); try_hook("BWStreamingCVAFilterRenderer", "renderUsingParameters:inputPixelBuffer:inputSampleBuffer:processedPixelBuffer:completionHandler:", (IMP)try_rup, &try_was_rup); try_hook("CVAPortraitVideoPipeline_Impl", "renderWithRequest:disparityPostprocessingCompletionHandler:mattingCompletionHandler:portraitCompletionHandler:", (IMP)try_rwr, &try_was_rwr); try_hook("CVAPortraitVideoPipeline_Impl", "internal_postprocessDisparityWithRequest:disparityPostprocessingCompletionHandler:isFinalStage:status:", (IMP)try_ipd, &try_was_ipd); }
static void try_shift(id o, SEL c, float a, float b, float d, id faces, float e, float f, bool occ, id fa, float ps) { try_late(); static int n; if (n++ % 20 == 10) say("hakios: camera: TRY stats shift %.4f invalid %.4f close %.4f eroded %.4f fg %.4f person %.4f\n", a, b, d, e, f, ps); ((void (*)(id, SEL, float, float, float, id, float, float, bool, id, float))try_was_shift)(o, c, a, b, d, faces, e, f, occ, fa, ps); }
static id try_sdofbg(id o, SEL c, id m, float focal, float gain, CGRect r, float noise, id x, id *err) { static int n; if (n++ % 60 == 20) say("hakios: camera: TRY sdof focal ratio %.3f gain %.3f rect %.2f %.2f %.2f %.2f\n", focal, gain, r.origin.x, r.origin.y, r.size.width, r.size.height); return ((id (*)(id, SEL, id, float, float, CGRect, float, id, id *))try_was_sdof)(o, c, m, focal, gain, r, noise, x, err); }
static void try_list(const char *cls, const char *has) { unsigned n = 0; Class k = objc_getClass(cls); Method *l = k ? class_copyMethodList(k, &n) : NULL; for (unsigned i = 0; i < n; i++) if (strstr(sel_getName(method_getName(l[i])), has)) { Dl_info d; uintptr_t f = (uintptr_t)method_getImplementation(l[i]) & 0x7fffffffffUL; memset(&d, 0, sizeof(d)); dladdr((void *)f, &d); say("hakios: camera: TRY has %s +%lx %.330s\n", cls, (unsigned long)(f - (uintptr_t)d.dli_fbase), sel_getName(method_getName(l[i]))); } free(l); }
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
	if (src && (!isfinite(sr.w) || !isfinite(sr.h) || sr.w <= 1.0 || sr.h <= 1.0)) {
		sr = middle_shaped(src, dr);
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
 *
 * Not UHD60, which stays as it was, in eight bits: the stabilizer, the turning of the preview and the screen take all the GPU has.
 * With the preview at 30 and ten more pictures in reserve it was between 60 and 40 a second, the warmer the phone the fewer, and
 * 43 with the 3x lens, whose pictures the processors have to make larger. (The iPhone 12's HDR ends at 30 a second.)
 */
static const char *const hdr_formats[] = { "1080p30", "UHD30", "1080p60" };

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
	CFRelease(plain);
	CFRelease(large);
	CFRelease(ahead_number);
	CFRelease(from_camera);
	say("hakios: cameracaptured: %d formats for HDR video\n", named);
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
 */
static void (*original_preview_render)(id, SEL, void *, id);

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
	if (get != NULL && set != NULL) {
		void *queue = ((void *(*)(id, SEL))objc_msgSend)(self, sel_registerName("imageQueue"));

		if (queue != NULL && (get(queue) & 1) != 0) {
			set(queue, 1, 0);
		}
	}
	original_preview_render(self, sel, sample, input);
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
	if (replace("BWImageQueueSinkNode", "renderSampleBuffer:forInput:", "v@:^{}@", (IMP)preview_render, &was)) {
		original_preview_render = (void (*)(id, SEL, void *, id))was;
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
	replace("FigCaptureSourceAttributes", "previewQualityAdjustedPhotoFilterRenderingSupported", "B@:", (IMP)no_bool, NULL);
	replace("BWStillImageFrameCoordinatorNode", "renderSampleBuffer:forInput:", "v@:^{}@", (IMP)frame_coord_render, NULL);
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
	{ Method m = class_getInstanceMethod(objc_getClass("BWBravoPortraitSceneMonitorV2"), sel_registerName("setSDOFBackgroundShiftSum:invalidShiftRatio:closeCanonicalDisparityAverage:faceCanonicalDisparityAverages:erodedForegroundRatio:foregroundRatio:occluded:faces:personSegmentationRatio:")); if (m) { say("hakios: camera: TRY shift %s\n", method_getTypeEncoding(m)); try_was_shift = method_setImplementation(m, (IMP)try_shift); }
	  try_hook("BWPixelBufferPool", "newPixelBuffer", (IMP)try_npb_fn, &try_was_npb);
	  try_list("CVAPortraitVideoPipeline_Impl", "yntheticDepth"); try_list("CVAPortraitVideoPipeline_Impl", "simulatedFocal");  (void)try_sdofbg; (void)try_was_sdof; }
	replace("FigCaptureSourceVideoFormat", "isStagePreviewRenderingSupported", "B@:", (IMP)no_bool, NULL);
	replace("FigCaptureSourceVideoFormat", "isStudioAndContourPreviewRenderingSupported", "B@:", (IMP)no_bool, NULL);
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

__attribute__((constructor)) static void try_soon(void) { dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 3000000000), dispatch_get_global_queue(0, 0), ^{ try_hook("BWFigVideoCaptureDevice", "setFocusModeAutoWithRect:restrictToRect:continuous:smooth:tracking:trackingLensPositionBias:trackingSeedingPoint:rangeRestrictionNear:rangeRestrictionFar:isFocusRectInOverscanSpace:", (IMP)try_fm, &try_was_fm); });}
