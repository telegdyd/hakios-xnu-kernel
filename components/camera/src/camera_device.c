/*
 * The phone's cameras as Darwin's capture stack wants them: a FigCaptureDevice with two FigCaptureStreams,
 * the wide camera as the back camera and the front one as the front camera, made for mediaserverd's
 * BWFigCaptureDeviceVendor in place of the device Apple's H10ISP.mediacapture makes of the iPhone's ISP
 * (part of libhakios-media.dylib; inject_media.c gives the vendor our device's create function when
 * the kernel has a camera: cam=5).
 *
 * Both are CoreMedia "derived objects" (CMDerivedObjectCreate): a table of functions for the base
 * class (properties) and one for the device or stream class, as H10ISP's are laid out in Darwin 16.5:
 *   device  RequestStreams, RelinquishStreams (and a processing session and Pearl calibration, not here)
 *   stream  Start, Stop, AddAttachmentsToSampleBuffer
 * A stream's frames go to the capture graph through the blocks it is given in its property
 * "VideoOutputHandlers" ({ output: { PixelBufferHandler: ^(CVPixelBufferRef, CMTime) } }), for the
 * outputs "VideoOutputConfigurations" describes (the graph's own buffer pools) and "VideoOutputsEnabled"
 * switches on. A frame: read from the kernel's /dev/hakios-camera (RAW10), made into a picture by
 * camera_isp.c (exposure, white balance kept to the sensor's reference lights, the colour matrix and
 * lens shading of the camera's own tuning, gamma, zoom), one pixel buffer for each output, with the
 * metadata the graph keeps its frame statistics and its zoom by. The kernel gives one sensor's frames
 * at a time: a stream that starts stops the other's frames and has the kernel change sensors.
 *
 * The formats the streams offer are named as the iPhone X's cameras' are in CMCapture's
 * D22/AVCaptureSession.plist (FigCaptureStreamFormats, by the sensor sizes and frame rates the plist
 * matches them by), so that their AVCaptureDevice formats and session presets resolve: the pictures
 * are scaled from the sensor's frames to whatever size is asked for.
 *
 * The shutter: StillImageCaptureNow asks for one frame of the whole sensor on the StillImage output
 * (the time machine's TimeMachineSuspendNow/ResumeNow are taken and ignored); with the flash, the rear LED
 * lit at the board's photo flash level and the exposure let settle under it first (flash_frame()). The
 * flashlight is the back stream's TorchLevel, both through the kernel's /dev/hakios-torch. Focus, where there is
 * a lens motor (the wide camera's): by contrast, continuous, and on the window a tap gives (af_frame()).
 *
 * Everything asked of the device and the streams that is not answered here is said in mediaserverd's
 * log ("hakios: camera: ..."), once per property.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <IOSurface/IOSurfaceRef.h>
#include <ctype.h>
#include <dirent.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <math.h>
#include <notify.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/sysctl.h>
#include <sys/uio.h>
#include <unistd.h>
#ifdef __aarch64__
#include <arm_neon.h>
#endif
#include "camera_isp.h"
#include "camera_merge.h"
#include "camera_blend.h"
#include "camera_depth.h"
#include "camera_motion.h"
#include "camera_still.h"
#include "camera_large.h"
#include "camera_tap.h"

void hakios_camera_say(const char *format, ...) __attribute__((format(printf, 1, 2)));
int hakios_trace_stamp(char *line, size_t size);         /* inject_capture.c: "[t=...] " with cam_save_trace=1 */
extern int hakios_camera_fd;                            /* inject_capture.c: the console */

void
hakios_camera_say(const char *format, ...)
{
	char line[440];
	va_list ap;
	int n = hakios_trace_stamp(line, sizeof(line));

	n += snprintf(line + n, sizeof(line) - (size_t)n, "hakios: camera: ");

	va_start(ap, format);
	n += vsnprintf(line + n, sizeof(line) - (size_t)n, format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 2) {
		n = sizeof(line) - 2;
	}
	line[n++] = '\n';
	write(hakios_camera_fd, line, (size_t)n);
}
#define say hakios_camera_say

/* ---- CoreMedia's derived objects, as Darwin 16.5 lays them out ---------------------------------------- */

typedef struct OpaqueCMBaseObject *CMBaseObjectRef;
typedef const void *CMBaseClassID;
static CMBaseObjectRef all_streams[3];  /* the device's: back, front, back ultra-wide */
static int dual_selected;               /* BackWideDual: 0 = Back Wide (IMX789/OV08A10), 2 = Back Ultra-Wide (S5KJN1SQ03) */
static int dual_primary;                /* ... and the one the graph last named its primary, the same way */
static long dual_streams;               /* how many streams the graph has active */

struct base_class {
	uint64_t        version;
	uint64_t        storage_size;
	Boolean         (*equal)(CMBaseObjectRef, CMBaseObjectRef);
	OSStatus        (*invalidate)(CMBaseObjectRef);
	void            (*finalize)(CMBaseObjectRef);
	CFStringRef     (*copy_debug_description)(CMBaseObjectRef);
	OSStatus        (*copy_property)(CMBaseObjectRef, CFStringRef, CFAllocatorRef, void *);
	OSStatus        (*set_property)(CMBaseObjectRef, CFStringRef, CFTypeRef);
	OSStatus        (*notification_barrier)(CMBaseObjectRef);
	const void *    protocols;
	const void *    reserved;
};
struct device_class {
	uint64_t        version;                /* 3 */
	void *          processing_session_create;
	OSStatus        (*request_streams)(CMBaseObjectRef, CFArrayRef, CFDictionaryRef);
	OSStatus        (*relinquish_streams)(CMBaseObjectRef, CFArrayRef, CFDictionaryRef);
	void *          pearl_calibration;
};
struct stream_class {
	uint64_t        version;                /* 2 */
	OSStatus        (*start)(CMBaseObjectRef);
	OSStatus        (*stop)(CMBaseObjectRef);
	OSStatus        (*add_attachments)(CMBaseObjectRef, CMSampleBufferRef, CFDictionaryRef);
};
struct sync_group_class {
	uint64_t        version;                /* 1 */
	OSStatus        (*stop)(CMBaseObjectRef);
};
struct vtable {
	const void *    reserved;
	const struct base_class *base;
	const void *    derived;
};

#define ERR_PARAM               (-12780)
#define ERR_NOT_AVAILABLE       (-12783)
#define ERR_UNSUPPORTED         (-12782)

static OSStatus (*derived_create)(CFAllocatorRef, const struct vtable *, CMBaseClassID, CMBaseObjectRef *);
static void *(*derived_storage)(CMBaseObjectRef);
static CMBaseClassID (*device_class_id)(void);
static CMBaseClassID (*stream_class_id)(void);
static CMBaseClassID (*sync_group_class_id)(void);
static CFStringRef port_back;           /* kFigCapturePortType_BackFacingCamera */
static CFStringRef port_front;          /* kFigCapturePortType_FrontFacingCamera */
static CFStringRef port_super_wide;     /* kFigCapturePortType_BackFacingSuperWideCamera */
static uint32_t sensor_uw = HAKIOS_CAMERA_NONE;
static uint32_t sensor_tele = HAKIOS_CAMERA_NONE;

/*
 * The frames' metadata: what H10ISP's stream attaches to every frame (a dictionary under
 * kFigCaptureSampleBufferAttachmentKey_MetadataDictionary, through the stream's
 * AddAttachmentsToSampleBuffer when the graph defers it), and what the capture device keeps its frame
 * statistics of. -[BWFrameStatisticsByPortType updateWithFrameMetadata:updateFocusDistance:] counts
 * a frame only for a buffer that has it, and -[BWFigVideoCaptureDevice
 * _stillImageCaptureInProgressSubstateForFrameStatisticsByPortType:...] puts a standard photograph
 * off until more than four frames have been counted (then only while AFStatus is 2, a coarse focus
 * scan): without it the shutter's capture was put off on every frame (the retry in
 * _updateStateUsingVideoSampleBuffer:fromCaptureStream:), for ever, and StillImageCaptureNow never
 * came. The dictionary goes on the pixel buffer too, and mutable, as the ISP's does: FigImageControl_Focus
 * (the device's camera controls, on every frame once the sample buffer has metadata) reads it from
 * the pixel buffer with no check that it is there -- CFDictionaryGetValue(NULL, ...): mediaserverd
 * died of SIGSEGV -- and adds its own keys to it. The keys are CoreMedia's; the values come from the
 * frame's header and our ISP's levels, in Apple's units where they are known (the exposure in seconds,
 * gains with 256 for 1x); lux and SNR are rough.
 */
enum {
	MD_PORT, MD_PTS, MD_EXPOSURE, MD_AGC, MD_ISP_DGAIN, MD_ISP_DGAIN_RANGE, MD_SENSOR_DGAIN, MD_ISO_BASE, MD_FRAME_RATE, MD_LUX, MD_SNR,
	MD_AF_STATUS, MD_FOCUSING, MD_AE_STABLE, MD_AE_LOCKED, MD_AWB_STABLE, MD_AWB_LOCKED, MD_AF_LOCKED, MD_ZOOM, MD_ZOOMED, MD_EXPOSURE_BIAS, MD_EXPOSURE_BIAS_ID,
	MD_MOTION, MD_ROWS_SKEW, MD_FRAME_SKEW, MD_RAW_WIDTH, MD_RAW_HEIGHT, MD_RAW_CROP, MD_READOUT, MD_QUADRA, MD_LENS, MD_FOCUS_AT, MD_FOCUS_DISTANCE, MD_FOCUS_REGION, MD_FOCUS_REGION_TYPE, MD_FOCUS_ID,
	MD_MANUAL_FOCUS_ID, MD_AF_STABLE, MD_FOCUS_PEAKS, MD_KEYS
};
static const char *const md_names[MD_KEYS] = {
	"kFigCaptureStreamMetadata_PortType", "kFigCaptureSampleBufferAttachmentKey_OriginalPresentationTimeStamp",
	"kFigCaptureStreamMetadata_ExposureTime", "kFigCaptureStreamMetadata_AGC", "kFigCaptureStreamMetadata_ispDGain",
	"kFigCaptureStreamMetadata_ispDGainRangeExpansionFactor",
	"kFigCaptureStreamMetadata_sensorDGain", "kFigCaptureStreamMetadata_ISOBase", "kFigCaptureStreamMetadata_CurrentFrameRate",
	"kFigCaptureStreamMetadata_LuxLevel", "kFigCaptureStreamMetadata_NormalizedSNR", "kFigCaptureStreamMetadata_AFStatus",
	"kFigCaptureStreamMetadata_FocusingMethod", "kFigCaptureStreamMetadata_AEStable", "kFigCaptureStreamMetadata_AELocked",
	"kFigCaptureStreamMetadata_AWBStable", "kFigCaptureStreamMetadata_AWBLocked", "kFigCaptureStreamMetadata_AFLocked",
	"kFigCaptureStreamMetadata_ZoomFactor", "kFigCaptureStreamMetadata_DigitalZoomRatio", "kFigCaptureStreamMetadata_ExposureBias",
	"kFigCaptureStreamMetadata_ExposureBiasCommandID",
	"kFigCaptureStreamMetadata_ISPMotionData", "kFigCaptureStreamMetadata_RollingShutterSkew",
	"kFigCaptureStreamMetadata_FrameRollingShutterSkew", "kFigCaptureStreamMetadata_RawSensorWidth",
	"kFigCaptureStreamMetadata_RawSensorHeight", "kFigCaptureStreamMetadata_TotalSensorCropRect",
	"kFigCaptureStreamMetadata_SensorReadoutRect", "kFigCaptureStreamMetadata_QuadraBinningFactor",
	"kFigCaptureSampleBufferMetadata_LensPositionPrecomputed", "kFigCaptureStreamMetadata_CurrentFocusPosition",
	"kFigCaptureStreamMetadata_FocusDistance", "kFigCaptureStreamMetadata_FocusRegion", "kFigCaptureStreamMetadata_FocusRegionType",
	"kFigCaptureStreamMetadata_FocusNowCommandID", "kFigCaptureStreamMetadata_ManualFocusCommandID",
	"kFigCaptureStreamMetadata_AFStable", "kFigCaptureStreamMetadata_FocusPeakSumArray",
};
static CFStringRef md_key[MD_KEYS];
#define still_zoom_attachment   CFSTR("hakios.still-zoom")      /* on a photograph: the zoom the graph is to cut */
#define still_number_attachment CFSTR("hakios.still-number")    /* ... which of its STILL_PICTURES it is, from 0 */
static CFStringRef md_attachment;       /* kFigCaptureSampleBufferAttachmentKey_MetadataDictionary */

static bool
find_functions(void)
{
	CFStringRef *port;

	derived_create = dlsym(RTLD_DEFAULT, "CMDerivedObjectCreate");
	derived_storage = dlsym(RTLD_DEFAULT, "CMBaseObjectGetDerivedStorage");
	device_class_id = dlsym(RTLD_DEFAULT, "FigCaptureDeviceGetClassID");
	stream_class_id = dlsym(RTLD_DEFAULT, "FigCaptureStreamGetClassID");
	sync_group_class_id = dlsym(RTLD_DEFAULT, "FigCaptureSynchronizedStreamsGroupGetClassID");
	port = dlsym(RTLD_DEFAULT, "kFigCapturePortType_BackFacingCamera");
	port_back = port != NULL ? *port : NULL;
	port = dlsym(RTLD_DEFAULT, "kFigCapturePortType_FrontFacingCamera");
	port_front = port != NULL ? *port : NULL;
	port = dlsym(RTLD_DEFAULT, "kFigCapturePortType_BackFacingSuperWideCamera");
	port_super_wide = port != NULL ? *port : NULL;
	{
		char cams[128] = "";
		size_t cams_len = sizeof(cams);
		if (sysctlbyname("kern.hakios.cameras", cams, &cams_len, NULL, 0) == 0) {
			char *p = cams;
			while (*p != '\0') {
				unsigned long num = strtoul(p, &p, 10);
				if (*p == ':' && num > 0) {
					p++;
					const char *chip = p;
					while (*p != '\0' && *p != ',') {
						p++;
					}
					size_t n = (size_t)(p - chip);
					if (n == 10 && strncmp(chip, "s5kjn1sq03", 10) == 0) {
						sensor_uw = (uint32_t)(num - 1);
					} else if (n == 7 && strncmp(chip, "ov08a10", 7) == 0) {
						sensor_tele = (uint32_t)(num - 1);
					}
				}
				if (*p == ',') {
					p++;
				}
			}
		}
	}
	port = dlsym(RTLD_DEFAULT, "kFigCaptureSampleBufferAttachmentKey_MetadataDictionary");
	md_attachment = port != NULL ? *port : NULL;
	for (int i = 0; i < MD_KEYS; i++) {
		port = dlsym(RTLD_DEFAULT, md_names[i]);
		md_key[i] = port != NULL ? *port : NULL;
		if (md_key[i] == NULL) {
			say("%s is not there: the frames' metadata go without it", md_names[i]);
		}
	}
	if (md_attachment == NULL || md_key[MD_PORT] == NULL) {
		say("kFigCaptureSampleBufferAttachmentKey_MetadataDictionary or the port's key is not there: frames without "
		    "metadata, and the shutter will wait for ever");
		md_attachment = NULL;
	}
	if (derived_create == NULL || derived_storage == NULL || device_class_id == NULL || stream_class_id == NULL || port_back == NULL ||
	    port_front == NULL) {
		say("CoreMedia's or CMCapture's functions are not there: no camera");
		return false;
	}
	return true;
}

/* ---- what is asked and not answered: said once per name ------------------------------------------- */

static CFMutableSetRef said_names;
static pthread_mutex_t said_lock = PTHREAD_MUTEX_INITIALIZER;

static void
say_value(const char *what, CFStringRef key, CFTypeRef value)
{
	char name[160] = "?", text[600] = "";

	CFStringGetCString(key, name, sizeof(name), kCFStringEncodingUTF8);
	if (value != NULL) {
		CFStringRef d = CFCopyDescription(value);

		CFStringGetCString(d, text, sizeof(text), kCFStringEncodingUTF8);
		CFRelease(d);
		for (char *c = text; *c; c++) {
			*c = *c == '\n' ? ' ' : *c;
		}
	}
	say("%s %s%s%s", what, name, value ? " = " : "", text);
}

static void
say_once(const char *what, CFStringRef key, CFTypeRef value)
{
	CFStringRef tag = CFStringCreateWithFormat(NULL, NULL, CFSTR("%s %@"), what, key);

	pthread_mutex_lock(&said_lock);
	if (said_names == NULL) {
		said_names = CFSetCreateMutable(NULL, 0, &kCFTypeSetCallBacks);
	}
	bool first = !CFSetContainsValue(said_names, tag);

	CFSetAddValue(said_names, tag);
	pthread_mutex_unlock(&said_lock);
	CFRelease(tag);
	if (first) {
		say_value(what, key, value);
	}
}

/* ---- numbers and dictionaries ---------------------------------------------------------------------- */

static CFNumberRef
number_i(int64_t v)
{
	return CFNumberCreate(NULL, kCFNumberSInt64Type, &v);
}

static CFNumberRef
number_f(double v)
{
	return CFNumberCreate(NULL, kCFNumberDoubleType, &v);
}

/*
 * A flash mode as CMCapture writes it (FlashMode, and StillImageCaptureNow's FlashMode): CMCaptureCore's
 * kFigCaptureFlashMode_ForceFlashOn, _ForceFlashOff or _Auto, the strings "ForceFlashOn", "ForceFlashOff", "Auto".
 * CMCapture decides an auto flash itself (from the frames' exposure) and writes On or Off for each photograph.
 */
enum { FLASH_OFF, FLASH_ON, FLASH_AUTO };

static int
flash_mode_of(CFTypeRef v)
{
	if (v != NULL && CFGetTypeID(v) == CFStringGetTypeID()) {
		return CFEqual(v, CFSTR("ForceFlashOn")) ? FLASH_ON : CFEqual(v, CFSTR("Auto")) ? FLASH_AUTO : FLASH_OFF;
	}
	return FLASH_OFF;
}

static CFStringRef
flash_mode_name(int mode)
{
	return mode == FLASH_ON ? CFSTR("ForceFlashOn") : mode == FLASH_AUTO ? CFSTR("Auto") : CFSTR("ForceFlashOff");
}

static void
put(CFMutableDictionaryRef d, const char *key, CFTypeRef value)
{
	CFStringRef k = CFStringCreateWithCString(NULL, key, kCFStringEncodingUTF8);

	CFDictionarySetValue(d, k, value);
	CFRelease(k);
	CFRelease(value);
}

static CFDictionaryRef
new_dict(void)
{
	return CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
}

static bool
key_is(CFStringRef key, const char *name)
{
	char buffer[128];

	return CFStringGetCString(key, buffer, sizeof(buffer), kCFStringEncodingUTF8) && strcmp(buffer, name) == 0;
}

/* ---- what the device and the stream say they have ---------------------------------------------------- */

/*
 * The capture stack asks only for the properties an object lists in its "SupportedPropertiesDictionary"
 * ({ name: { PropertyType, ReadWriteStatus } }). Listed here: what is answered, and what is taken
 * (and, for now, mostly not acted on) without failing the graph that sets it.
 */
struct prop {
	const char *name, *type, *access;
};

static const struct prop stream_props[] = {
	{ "PortType", "String", "ReadOnly" }, { "UniqueID", "String", "ReadOnly" }, { "NonLocalizedName", "String", "ReadOnly" },
#ifdef HAKIOS_IOS27
	{ "ModuleInfo", "Collection", "ReadOnly" },             /* (cameras[].module_sensor_id) */
#endif
	{ "SupportedFormatsArray", "Collection", "ReadOnly" }, { "FocalLength", "Number", "ReadOnly" },
	{ "LensFNumber", "Number", "ReadOnly" }, { "PixelSize", "Number", "ReadOnly" },
	{ "MaxZoomFactor", "Number", "ReadOnly" }, { "SupportedColorSpaces", "Collection", "ReadOnly" },
	{ "SynchronizedStreamsSecondaryStreamConfiguration", "Collection", "ReadWrite" },
	{ "HasAutoFocusPositionSensor", "Boolean", "ReadOnly" }, { "Clock", "Clock", "ReadOnly" },
	{ "FormatIndex", "Number", "ReadWrite" }, { "MinimumFrameRate", "Number", "ReadWrite" }, { "MaximumFrameRate", "Number", "ReadWrite" },
	{ "MaximumAllowedFrameRate", "Number", "ReadWrite" }, { "VideoOutputConfigurations", "Collection", "ReadWrite" },
	{ "VideoOutputsEnabled", "Collection", "ReadWrite" }, { "VideoOutputHandlers", "Collection", "WriteOnly" },
	{ "DeferAdditionOfAttachments", "Boolean", "ReadWrite" }, { "TorchLevel", "Number", "ReadWrite" },
	{ "HighCurrentTorchEnabled", "Boolean", "ReadWrite" }, { "ColorSpace", "Number", "ReadWrite" }, { "ZoomFactor", "Number", "ReadWrite" },
	{ "ExposureBias", "Number", "ReadWrite" }, { "DeviceOrientation", "Number", "ReadWrite" }, { "FlashMode", "String", "ReadWrite" },
	{ "StillImageCaptureNow", "Collection", "WriteOnly" }, { "TimeMachinePTSRange", "Collection", "ReadOnly" },
	{ "LockAENow", "Boolean", "WriteOnly" }, { "UnlockAENow", "Boolean", "WriteOnly" },
	{ "LockAWBNow", "Boolean", "WriteOnly" }, { "UnlockAWBNow", "Boolean", "WriteOnly" }, { "MaxIntegrationTime", "Number", "ReadWrite" },
	{ "AEMaxGain", "Number", "ReadWrite" }, { "AEMinGain", "Number", "ReadWrite" }, { "FaceDetectionEnabled", "Boolean", "ReadWrite" },
	{ "VideoRecordingInProgress", "Boolean", "ReadWrite" }, { "MemoryPoolID", "Number", "ReadWrite" },
	{ "ChromaNoiseReductionEnabled", "Boolean", "ReadWrite" }, { "TemporalNoiseReductionEnabled", "Boolean", "ReadWrite" },
	{ "MultipleOutputSupportEnabled", "Boolean", "ReadWrite" }, { "VideoOutputsColorInfo", "Collection", "ReadWrite" },
	{ "RegionOfInterestForCameraControls", "Collection", "ReadWrite" }, { "AEMeteringMode", "Number", "ReadWrite" },
	{ "MaxFrameCoalescingDuration", "Number", "ReadWrite" }, { "LimitAERange", "Boolean", "ReadWrite" },
	{ "TimeMachineSuspendNow", "Boolean", "WriteOnly" }, { "TimeMachineResumeNow", "Boolean", "WriteOnly" },
	/* focus (the wide camera's lens motor; see af_frame()) */
	{ "AutoFocusNow", "Collection", "WriteOnly" }, { "ContinuousAutoFocusNow", "Collection", "WriteOnly" },
	{ "FocusNow", "Collection", "WriteOnly" }, { "PeakTrackingFocusNow", "Collection", "WriteOnly" },
	{ "LockAFNow", "Boolean", "WriteOnly" }, { "ManualFocusNow", "Collection", "WriteOnly" },
	{ "AEWindowParams", "Collection", "ReadWrite" }, { "Apply3AWindowSettings", "Number", "WriteOnly" },
	/* (with it iOS has the sensor's tuning for noise and sharpness from N104's CameraSetup.plist, which a Portrait photograph
	 * is prepared by: without, cameracaptured ended at the shutter. The values themselves are for Apple's ISP: not used) */
	{ "NoiseReductionAndSharpeningConfiguration", "Collection", "ReadWrite" },
	{ "AFWindowParams", "Collection", "ReadWrite" }, { "AutoFocusMode", "Number", "ReadWrite" },
	/* the phone's motion comes with every frame (camera_motion.c): Time-lapse asks for no stills without it */
	{ "ISPMotionDataEnabled", "Boolean", "ReadWrite" },
	/* how near each part of the picture is, for Portrait (see depth_attach()) */
	{ "DepthEngineSupportedOutputConfigurations", "Collection", "ReadOnly" }, { "DepthEngineOutputConfigurations", "Collection", "ReadOnly" },
	{ "DepthEngineConfiguration", "Collection", "ReadWrite" }, { "DepthEngineEnabled", "Boolean", "ReadWrite" },
}, device_props[] = {
	{ "StreamArray", "Collection", "ReadOnly" }, { "Clock", "Clock", "ReadOnly" }, { "ClientIsActive", "Boolean", "ReadWrite" },
	{ "SupportedSynchronizedStreamsGroups", "Collection", "ReadOnly" }, { "MemoryPoolID", "Number", "ReadWrite" },
};

static CFDictionaryRef
supported(const struct prop *p, size_t n)
{
	CFMutableDictionaryRef all = (CFMutableDictionaryRef)new_dict();

	for (size_t i = 0; i < n; i++) {
		CFMutableDictionaryRef one = (CFMutableDictionaryRef)new_dict();

		put(one, "PropertyType", CFStringCreateWithCString(NULL, p[i].type, kCFStringEncodingUTF8));
		put(one, "ReadWriteStatus", CFStringCreateWithCString(NULL, p[i].access, kCFStringEncodingUTF8));
		put(all, p[i].name, one);
	}
	return all;
}

/*
 * A stream format as the plist's matches it (csu_resolveFormatIndexForNamedStreamFormat): the sensor's
 * size, the frame rate ("MaxFrameRate", compared exactly), SIFR ("SIFREnabled", iOS 26/27), the front-end
 * scaler's output where the plist's format is an FES one; and the crop the picture is taken from (0: all
 * of the sensor), which the scalers' and the still image's native sizes are as well. ("FrontHorizontalScaleFactor" is
 * only for what a format costs the ISP.)
 */
struct fmt {
	int             width, height, fps;
	bool            sifr;
	int             fes_width, fes_height, crop_width, crop_height;
	bool            binned;
};
#define FORMATS 8

/* ---- the formats ----------------------------------------------------------------------------------- */

#define PF_420F         0x34323066      /* '420f' */
#define PF_420V         0x34323076      /* '420v' */
#define PF_BGRA         0x42475241      /* 'BGRA' */
#define PF_DISPARITY    0x31312e35      /* '11.5': how near, sixteen bits each; what they stand for goes along */
#define PF_X420         0x78343230      /* 'x420': as 420v, each sample the upper ten bits of sixteen */

/* moving pictures of a video, not the photo preview's */
static bool
video_format(OSType format)
{
	return format == PF_420V || format == PF_X420;
}

static CFDictionaryRef
output_info(int width, int height)
{
	CFMutableDictionaryRef o = (CFMutableDictionaryRef)new_dict();
	CFNumberRef pf[4] = { number_i(PF_420F), number_i(PF_420V), number_i(PF_BGRA), number_i(PF_X420) };
	CFArrayRef pfs = CFArrayCreate(NULL, (const void **)pf, 4, &kCFTypeArrayCallBacks);

	for (int i = 0; i < 4; i++) {
		CFRelease(pf[i]);
	}
	put(o, "SupportedPixelFormats", pfs);
	put(o, "NativeWidth", number_i(width));
	put(o, "NativeHeight", number_i(height));
	put(o, "MaxDownscaleFactor", number_f(32));
	put(o, "MaxScaleFactor", number_f(1));
	put(o, "MinScaleFactor", number_f(1.0 / 32));
	put(o, "OutputWidthAlignmentRequirement", number_i(16));
	return o;
}

static CFDictionaryRef
format(const struct fmt *spec, double fov)
{
	const bool binned = spec->binned;
	CFMutableDictionaryRef f = (CFMutableDictionaryRef)new_dict(), outputs = (CFMutableDictionaryRef)new_dict();
	CMVideoFormatDescriptionRef fd = NULL;
	int sensor_width = spec->width, sensor_height = spec->height, max_fps = spec->fps;
	int crop_width = spec->crop_width ? spec->crop_width : sensor_width;
	int crop_height = spec->crop_height ? spec->crop_height : sensor_height;
	int scaler_width = spec->fes_width ? spec->fes_width : crop_width;
	int scaler_height = spec->fes_height ? spec->fes_height : crop_height;

	CMVideoFormatDescriptionCreate(NULL, PF_420F, sensor_width, sensor_height, NULL, &fd);
	if (fd != NULL) {
		put(f, "FormatDescription", fd);
	}
	put(f, "VideoMinFrameRate", number_f(2));
	put(f, "VideoMaxFrameRate", number_f(max_fps));
	put(f, "VideoIsBinned", CFRetain(binned ? kCFBooleanTrue : kCFBooleanFalse));
	put(f, "VideoBinningFactorHorizontal", number_i(binned ? 2 : 1));
	put(f, "VideoBinningFactorVertical", number_i(binned ? 2 : 1));
	put(f, "VideoFieldOfView", number_f(fov));
	put(f, "VideoMinIntegrationTime", number_i(100));
	put(f, "VideoMaxIntegrationTime", number_i(1000000 / 15));
	put(f, "VideoRawBitDepth", number_i(10));
	put(f, "VideoMaxWidth", number_i(sensor_width));
	put(f, "VideoMaxHeight", number_i(sensor_height));
	put(f, "Experimental", CFRetain(kCFBooleanFalse));
	put(f, "SensorWidth", number_i(sensor_width));
	put(f, "SensorHeight", number_i(sensor_height));
	put(f, "ISOBase", number_f(32));
	put(f, "DefaultAEMaxGain", number_f(64));

	/*
	 * The sensor crop geometry the capture-graph builder reads off this format to resolve non-zero
	 * output dimensions (confirmed by a hook: -[FigCaptureSourceVideoFormat sensorCropDimensions] /
	 * postGDCCropDimensions] return these). Everything spans the full sensor: no GDC crop.
	 */
	put(f, "SensorCropWidth", number_i(crop_width));
	put(f, "SensorCropHeight", number_i(crop_height));
	put(f, "PreGDCSensorCropWidth", number_i(crop_width));
	put(f, "PreGDCSensorCropHeight", number_i(crop_height));
	put(f, "PostGDCCropWidth", number_i(crop_width));
	put(f, "PostGDCCropHeight", number_i(crop_height));
	put(f, "GeometricDistortionCorrectedNativeWidth", number_i(crop_width));
	put(f, "GeometricDistortionCorrectedNativeHeight", number_i(crop_height));
	/* (iOS 26/27: what the plist's format is matched on besides the sizes and the frame rate) */
	if (spec->sifr) {
		put(f, "SIFREnabled", CFRetain(kCFBooleanTrue));
	}
	if (spec->fes_width) {
		put(f, "FrontEndScalerOutputWidth", number_i(spec->fes_width));
		put(f, "FrontEndScalerOutputHeight", number_i(spec->fes_height));
	}

	put(outputs, "PrimaryScaler", output_info(scaler_width, scaler_height));
	put(outputs, "SecondaryScaler", output_info(scaler_width, scaler_height));
	put(outputs, "StillImage", output_info(crop_width, crop_height));
	put(f, "SupportedOutputs", outputs);
	return f;
}

/* ---- the stream ------------------------------------------------------------------------------------- */

#define HELD    3               /* the moving pictures kept from the pool after they are given (see deliver) */

struct output {
	const char *    name;
	CFDictionaryRef config;                 /* from VideoOutputConfigurations */
	bool            enabled;
	void *          handler;                /* a block: ^(CVPixelBufferRef, CMTime) */
	bool            said_shape;
	bool            video_range;
	uint32_t        last_w, last_h;
	float           cut;            /* the zoom its picture is made with: of the sensor's middle, 1 for as much as fits */
	float           left, zoom_said; /* of the zoom, what is left to the graph (1: nothing), and what its frames say then */
	float           measured_bias;  /* most recent preview compensation sampled at the output */
	uint64_t        delivered, refused;
	uint64_t        render_ns, render_count;
	CVPixelBufferRef held[HELD];            /* the pictures given last, kept from the pool (see deliver) */
	unsigned        held_next;
	unsigned        most;                   /* the pictures the graph may have at once, 0: as many as it likes */
	CVPixelBufferPoolRef own, own_like;     /* with `most': a pool of our own, and the graph's that it is made after */
	bool            said_pool;
	bool            said_lock;
};

static void let_go(struct output *out);

#define OUTPUTS 3
/* those out at once in Portrait: OFFERS and HELD, and the delay the graph has of its own */
#define DEPTH_PICTURES  9
static const char *const output_names[OUTPUTS] = { "PrimaryScaler", "SecondaryScaler", "StillImage" };

#define MAX_ZOOM        30              /* (15x: the factors are the ultra-wide's) */

/*
 * The device's cameras, a stream each, as the iPhone X's are in CMCapture's D22/AVCaptureSession.plist
 * (its devices' uniqueIDs, and the stream formats its formats and presets are matched to by sensor size
 * and frame rate). Which of the phone's sensors is the back camera and which the front one is the
 * board's (camera { } darwin-sensor and darwin-front), and so is whether a sensor's pictures are upside down:
 * the kernel says it in every frame's header. It gives one sensor's frames at a time; a stream's frames
 * start with its own sensor's (see worker()).
 */

static const struct camera {
	bool            front;          /* the front camera (else the back one) */
	bool            super_wide;     /* back ultra-wide camera */
	const char      *name, *unique_id;
	double          focal_length, f_number, pixel_size, fov;
	struct fmt      formats[FORMATS];       /* those there are (width 0 after the last) */
	/*
	 * The camera module's sensor, as ModuleInfo's "sensorID" (0: not answered). cameracaptured looks it up
	 * in CMCapture.framework/<the identity's model>/CameraSetup.plist (TuningParameters, "0x0503") for the
	 * camera's tuning and its camera information. Without it the camera had no information at all: no
	 * BaseZoomFactor, read as 0, which the preview stitcher divides by, so the preview's crop was NaN, the
	 * Preview Scaler's picture 16x16 and every transfer -21774 (a dark preview).
	 */
	uint32_t        module_sensor_id;
} cameras[3] = {
#ifdef HAKIOS_IOS27
	/*
	 * Darwin 26/27: the identity is an iPhone 11 (iPhone12,1), so the formats are N104's, from
	 * CMCapture.framework/N104/AVCaptureSession.plist: "Photo", "Video-FullSensor-FES-30" (1080p and 720p at
	 * 30 and the High preset), "Video-60" (back) or "Video-30" (front: UHD). None of D22's would match.
	 */
	{ false, false, "Back Camera", "com.apple.avfoundation.avcapturedevice.built-in_video:0", 4.25, 1.8, 1.4, 68.0,
	/* ("Photo" and its FES companion first: Camera.app's 12MP format takes the companion, whose still is 4032x3024;
	 * after "Video-60": slo-mo's "Video-120", "Video-Binned-240" and "Video-Binned-FES-240") */
	  { { 4224, 3168, 60, true, 0, 0, 4032, 3024 }, { 4224, 3168, 30, true, 2304, 1728, 4032, 3024 },
	    { 4224, 3168, 30, true, 2304, 1728, 4224, 2376 }, { 4224, 2384, 60, true, 0, 0, 4224, 2376 },
	    { 4224, 2384, 60, true, 2304, 1296, 0, 0 }, { 4224, 2376, 120, false, 2112, 1188, 0, 0 },
	    { 2112, 1188, 240, false, 0, 0, 0, 0, true }, { 2112, 1188, 240, false, 1536, 864, 0, 0, true } },
	  0x0503 },       /* N104's DefaultSensorIDs */
	{ true, false, "Front Camera", "com.apple.avfoundation.avcapturedevice.built-in_video:1", 2.71, 2.2, 1.0, 70.0,
	  { { 4032, 3024, 30, true, 0, 0, 4032, 3024 }, { 4032, 3024, 30, true, 2112, 1584, 4032, 3024 },
	    { 4032, 3024, 30, true, 2112, 1584, 4032, 2268 }, { 4032, 2272, 30, true, 0, 0, 4032, 2268 },
	  /* ("Video-FES-60", "Video-Binned-120", "Video-Binned-FES-120"; not "Video-60": 4K at 60 is more than its sensor has) */
	    { 4032, 2272, 60, false, 2112, 1188, 4032, 2268 }, { 2016, 1136, 120, false, 0, 0, 0, 0, true },
	    { 2016, 1136, 120, false, 1536, 864, 0, 0, true } }, 0x0514 },
	{ false, true, "Back Ultra Wide Camera", "com.apple.avfoundation.avcapturedevice.built-in_video:5", 1.54, 2.4, 1.0, 115.0,
	  { { 4224, 3024, 30, true, 0, 0, 4032, 3024 }, { 4224, 3024, 30, true, 2304, 1648, 4032, 3024 },
	    { 4224, 3024, 30, true, 2304, 1648, 4224, 2376 }, { 4224, 2384, 60, true, 0, 0, 4224, 2376 },
	    { 4224, 2384, 60, true, 2304, 1296, 0, 0 } }, 0x0372 },
#else
	{ false, false, "Back Camera", "com.apple.avfoundation.avcapturedevice.built-in_video:0", 4.0, 1.8, 1.22, 65.0,
	  { { 4032, 3024, 30 }, { 4224, 2376, 60 } } },        /* "Photo", "Video-60" */
	{ true, false, "Front Camera", "com.apple.avfoundation.avcapturedevice.built-in_video:1", 2.87, 2.2, 1.0, 70.0,
	  { { 3088, 2320, 30 }, { 3840, 2160, 30 } } },        /* "Photo", "Video-30" */
	{ false, true, "Back Ultra Wide Camera", "com.apple.avfoundation.avcapturedevice.built-in_video:5", 1.54, 2.4, 1.0, 115.0,
	  { { 4032, 3024, 30 }, { 4224, 2376, 60 } } },
#endif
};

/* the kernel's sensor whose frames a camera shows: the board's; back wide hands off to telephoto at >= 3x zoom */
/* the zoom at which the telephoto shows what the main camera does: later in a mode that has the middle of it alone */
#define TELE_ZOOM       3.11f
/* how much longer than said the lenses of the ultra-wide (1) and the telephoto (2) are, the main one's as said: learned from
 * their pictures at each change (mix_find()) */
static float lens_longer[3] = { 1, 1, 1 };

static float
tele_zoom(const struct hakios_camera_frame *f, float zoom)
{
	const float narrower = f->full_width != 0 && f->area_width != 0 ? (float)f->full_width / f->area_width : 1;

	return fmaxf(1.0f, zoom / (TELE_ZOOM * lens_longer[2] * narrower));
}

static uint32_t g_target_fps = 30;

static uint32_t
sensor_of(const struct camera *camera, const struct hakios_camera_frame *head, float zoom)
{
	if (camera->front && head->darwin_front != HAKIOS_CAMERA_NONE) {
		return head->darwin_front;
	}
	if (camera->super_wide && sensor_uw != HAKIOS_CAMERA_NONE) {
		return sensor_uw;
	}
	if (!camera->front && !camera->super_wide && sensor_tele != HAKIOS_CAMERA_NONE) {
		/* (at 60 the telephoto reads 2400 of its 3264 pixels a line; it has nothing faster) */
		const uint32_t fps = __atomic_load_n(&g_target_fps, __ATOMIC_ACQUIRE);
		const float from = fps > 60 ? INFINITY : fps > 30 ? 3264.0f / 2400 : 1;

		if (zoom >= (head->sensor == sensor_tele ? 2.85f : 3.0f) * from) {
			return sensor_tele;
		}
	}
	return head->darwin_back;
}

/* ExposureBias is an unsigned 8.8 gain. The optional command ID is echoed on an applied frame. */
struct exposure_bias {
	uint16_t gain;
	int32_t command_id;
};

/* the pictures the capture graph is given for each photograph it asks for (see struct still_job) */
#define STILL_PICTURES  3
static void still_turn(void);           /* one that was asked for has its turn */

struct stream {
	CFArrayRef      formats;
	CFDictionaryRef supported;
	CFDictionaryRef colour_info;    /* from VideoOutputsColorInfo */
	CFDictionaryRef metadata;       /* the last frame's (frame_metadata()), for a buffer that has none of its own */
	pthread_mutex_t metadata_lock;  /* (not `lock': AddAttachmentsToSampleBuffer may come while a frame is given out) */
	unsigned        stills_wanted;  /* photographs asked for by StillImageCaptureNow, not yet given */
	uint64_t        shutter;        /* when the last of them was, on mach_absolute_time()'s clock */
	unsigned        flash_stills;   /* ... asked for with the flash: held back while it lights the scene (see flash_frame()) */
	int             flash_mode;     /* FlashMode, as the capture device sets it for a photograph: FLASH_OFF, _ON, _AUTO */
	uint32_t        torch_level;    /* TorchLevel, in thousandths: what the LED goes back to after a photograph's flash */
	int             format_index;
	double          min_fps, max_fps;
	float           zoom;           /* ZoomFactor: the picture is the middle 1/zoom of the sensor each way */
	const struct camera *camera;
	CFStringRef     port;
	pthread_mutex_t controls_lock;
	bool            ae_spot, ae_locked, awb_locked;
	struct exposure_bias exposure_bias;
	bool            af_now;         /* a focus asked for (AutoFocusNow and the like): a search at the next frame */
	bool            af_locked;      /* LockAFNow: no search but one asked for */
	/* what a search was asked for with: its number, given back in the frames' metadata once it is done, and to lock then */
	int32_t         focus_command, manual_focus_command;
	bool            lock_after_focus;
	float           af_window[4];   /* AFWindowParams: where to focus, as fractions of the frame (x0, y0, x1, y1) */
	bool            af_strict;      /* RegionStrictness: there and nowhere else, a tap; else on a face, if there is one */
	float           person_distance;        /* whoever is in Portrait's picture, in metres (person_at()) */
	CFDictionaryRef depth_data;             /* the last depth_attach() made, of the mask and the distance it was made of */
	unsigned        depth_number;
	float           depth_distance;
	CFDictionaryRef depth_configuration;    /* DepthEngineConfiguration: how near things are is wanted too (depth_attach()) */
	struct output   out[OUTPUTS];
	pthread_mutex_t lock;
	pthread_t       worker;
	/* (running and worker_started change only under run_lock, in the starts and stops: see stream_begin()) */
	bool            running;        /* the worker is to go on: false asks it to end */
	bool            worker_started; /* there is a worker to be joined */
	bool            worker_done;    /* the worker has ended, by itself or asked to: set by the worker alone, as it ends */
	volatile bool   graph_running;  /* the capture graph has started this stream: frames may be given out */
	int             torch;
	uint64_t        frames, stills_given;
	uint64_t        graph_started_at, graph_first_seq, graph_last_seq;
	uint64_t        graph_frames, graph_delivered_at_start, graph_refused_at_start;
	uint64_t        graph_render_ns_at_start, graph_render_count_at_start;
};

static struct stream *
stream_of(CMBaseObjectRef o)
{
	return derived_storage(o);
}

bool hakios_camera_steady;              /* the graph has a margin to steady the movie in (inject_capture.c) */
static bool steadied;                   /* ... and does it: not Slo-mo, whose pictures it leaves to the ISP */
/* the numbers of the last focus commands that are done: MD_FOCUS_ID, MD_MANUAL_FOCUS_ID */
static struct { int32_t focus, manual; } focus_done;
static float focus_sharpness;           /* the last sharpness measured where it focuses (af_frame()) */

/* a number or truth in a command's dictionary; 0 without one */
static int32_t
command_number(CFTypeRef command, const char *name)
{
	int32_t number = 0;

	if (command != NULL && CFGetTypeID(command) == CFDictionaryGetTypeID()) {
		CFStringRef key = CFStringCreateWithCString(NULL, name, kCFStringEncodingUTF8);
		CFTypeRef value = CFDictionaryGetValue(command, key);

		if (value != NULL && CFGetTypeID(value) == CFNumberGetTypeID()) {
			(void)CFNumberGetValue(value, kCFNumberSInt32Type, &number);
		} else if (value != NULL && CFGetTypeID(value) == CFBooleanGetTypeID()) {
			number = CFBooleanGetValue(value);
		}
		CFRelease(key);
	}
	return number;
}

/* Is it a dictionary that has VALUE under NAME? */
static bool
command_says(CFTypeRef command, const char *name, CFStringRef value)
{
	if (command == NULL || CFGetTypeID(command) != CFDictionaryGetTypeID()) {
		return false;
	}
	CFStringRef key = CFStringCreateWithCString(NULL, name, kCFStringEncodingUTF8);
	CFTypeRef is = CFDictionaryGetValue(command, key);

	CFRelease(key);
	return is != NULL && CFEqual(is, value);
}

bool hakios_camera_no_border;           /* the wide camera's zoom comes without the graph's border (inject_capture.c) */

static float
effective_zoom(const struct stream *active, bool co_running)
{
	/*
	 * In BackWideDual (N104), CMCapture sets Back Camera's stream ZoomFactor to the total zoom, 1.929 at 1x
	 * display zoom (over 1.10 where the graph keeps its border for shifting: 1.7536), and multiplies the
	 * stream's reported metadata ZoomFactor by BaseZoomFactor (1.929) to feed BWZoomCommandHandler. Dividing that out
	 * yields both the true 1x-relative sensor zoom and the exact metadata ZoomFactor so
	 * BWZoomCommandHandler tracks total zoom cleanly without snapping the UI zoom pill back.
	 */
	return (!active->camera->front && !active->camera->super_wide && co_running) ?
	    fmaxf(1.0f, active->zoom / (hakios_camera_no_border ? 1.92896f : 1.7536f)) : active->zoom;
}

static int
output_index(CFStringRef name)
{
	for (int i = 0; i < OUTPUTS; i++) {
		if (key_is(name, output_names[i])) {
			return i;
		}
	}
	return -1;
}

/* whether the graph's buffers for an output are HDR's */
static bool
output_is_hdr(const struct output *out)
{
	CFTypeRef pool = out->config != NULL ? CFDictionaryGetValue(out->config, CFSTR("BufferPool")) : NULL;
	CFDictionaryRef made = pool != NULL && CFGetTypeID(pool) == CVPixelBufferPoolGetTypeID() ?
	    CVPixelBufferPoolGetPixelBufferAttributes((CVPixelBufferPoolRef)pool) : NULL;
	CFTypeRef format = made != NULL ? CFDictionaryGetValue(made, kCVPixelBufferPixelFormatTypeKey) : NULL;
	int32_t is = 0;

	if (format != NULL && CFGetTypeID(format) == CFArrayGetTypeID() && CFArrayGetCount(format) != 0) {
		format = CFArrayGetValueAtIndex(format, 0);
	}
	return format != NULL && CFGetTypeID(format) == CFNumberGetTypeID() && CFNumberGetValue(format, kCFNumberSInt32Type, &is) && is == PF_X420;
}

static double dict_number(CFDictionaryRef d, const char *name, double otherwise);

/*
 * How far the lens is focused, in metres; 0: not known. The main camera's module has its motor's codes for four distances in
 * its flash (kern.hakios.cam_af_cal), which are 5 m, 1 m, 50 cm and 10 cm: they lie on one line over the distance's
 * reciprocal, as a lens's travel does, to three hundredths.
 */
static double
focus_metres(const struct hakios_camera_frame *f)
{
	static unsigned far_code, near_code;
	static bool asked;

	if (!asked) {
		char text[128] = "";
		size_t size = sizeof(text) - 1;
		unsigned least, most, start, second, middle;

		if (sysctlbyname("kern.hakios.cam_af_cal", text, &size, NULL, 0) == 0 && text[0] != '\0') {
			asked = true;
			if (sscanf(text, "min=%u max=%u start=%u inf=%u inf2=%u mid=%u macro=%u", &least, &most, &start, &far_code, &second, &middle,
			    &near_code) != 7) {
				far_code = near_code = 0;
			}
		}
	}
	if (f->focus == HAKIOS_CAMERA_NO_FOCUS || f->sensor != f->darwin_back || near_code <= far_code) {
		return 0;
	}
	return 1 / fmax(0.1, 0.2 + ((double)f->focus - far_code) * (10 - 0.2) / (near_code - far_code));
}

/*
 * Whoever is in Portrait's picture is where the lens has settled: a selfie's arm away where it has no motor, and what the
 * telephoto is for where its motor's codes are not known.
 */
static void
person_at(struct stream *s, const struct hakios_camera_frame *f, bool focusing)
{
	const double metres = focus_metres(f), is = metres > 0 ? fmin(3, fmax(0.3, metres)) : s->camera->front ? 0.6 : 1.8;

	if (s->person_distance <= 0) {
		s->person_distance = (float)is;
	} else if (!focusing) {
		s->person_distance += ((float)is - s->person_distance) * 0.2f;
	}
}

static OSStatus
stream_copy_property(CMBaseObjectRef o, CFStringRef key, CFAllocatorRef allocator, void *out)
{
	struct stream *s = stream_of(o);
	CFTypeRef value = NULL;

	(void)allocator;
	if (key_is(key, "PortType")) {
		value = CFRetain(s->port);
	} else if (key_is(key, "ModuleInfo") && s->camera->module_sensor_id != 0) {
		CFMutableDictionaryRef info = (CFMutableDictionaryRef)new_dict();

		put(info, "sensorID", number_i(s->camera->module_sensor_id));
		/*
		 * With a sensor known, the motion processing (FigMotionProcessingUtilities) asks the module's lens,
		 * focus actuator and stabilisation integrator as well, and fails the stream's start without them
		 * ("lensIDcf && actuatorIDcf && integratorIDcf", -12783: the session never ran). The tuning's
		 * FocalLengthCharacterization knows lens 1 with actuator 1 on the back camera, and lens 1 with none
		 * (a fixed focus) on the front one.
		 */
		put(info, "ModuleLensID", number_i(1));
		put(info, "ModuleActuatorID", number_i((s->camera->front || s->camera->super_wide) ? 0 : 1));
		/* (the actuator is looked at only for a module that has a focus; without, the back camera's lens is not found) */
		if (!s->camera->front && !s->camera->super_wide) {
			put(info, "ModuleFocusID", number_i(1));
		}
		put(info, "ModuleIntegratorID", number_i(1));
		value = info;
	} else if (key_is(key, "UniqueID") || key_is(key, "ModelID")) {
		value = CFStringCreateWithCString(NULL, s->camera->unique_id, kCFStringEncodingUTF8);
	} else if (key_is(key, "NonLocalizedName") || key_is(key, "LocalizedName")) {
		value = CFStringCreateWithCString(NULL, s->camera->name, kCFStringEncodingUTF8);
	} else if (key_is(key, "Manufacturer")) {
		value = CFRetain(CFSTR("Apple Inc."));
	} else if (key_is(key, "SupportedFormatsArray")) {
		value = CFRetain(s->formats);
	} else if (key_is(key, "FormatIndex")) {
		value = number_i(s->format_index);
	} else if (key_is(key, "MinimumFrameRate")) {
		value = number_f(s->min_fps);
	} else if (key_is(key, "MaximumFrameRate")) {
		value = number_f(s->max_fps);
	} else if (key_is(key, "Clock")) {
		value = CFRetain(CMClockGetHostTimeClock());
	} else if (key_is(key, "TorchLevel")) {
		value = number_f(0);
	} else if (key_is(key, "ExposureBias")) {
		pthread_mutex_lock(&s->controls_lock);
		value = number_i(s->exposure_bias.gain);
		pthread_mutex_unlock(&s->controls_lock);
	} else if (key_is(key, "VideoOutputConfigurations") || key_is(key, "VideoOutputsEnabled")) {
		/*
		 * ReadWrite, but the capture-graph builder READS these back while it builds the graph
		 * (BWMultiStreamCameraSourceNode's _updateOutputsStorage does a getProperty: for
		 * VideoOutputConfigurations, not IfSupported:), and a failed read tears the graph down. Return
		 * what each output holds now.
		 */
		bool configs = key_is(key, "VideoOutputConfigurations");
		CFMutableDictionaryRef d = (CFMutableDictionaryRef)new_dict();

		pthread_mutex_lock(&s->lock);
		for (int i = 0; i < OUTPUTS; i++) {
			CFStringRef name = CFStringCreateWithCString(NULL, output_names[i], kCFStringEncodingUTF8);

			if (configs) {
				if (s->out[i].config != NULL) {
					CFDictionarySetValue(d, name, s->out[i].config);
				}
			} else {
				CFDictionarySetValue(d, name, s->out[i].enabled ? kCFBooleanTrue : kCFBooleanFalse);
			}
			CFRelease(name);
		}
		pthread_mutex_unlock(&s->lock);
		value = d;
	} else if (key_is(key, "VideoOutputsColorInfo")) {
		/*
		 * ReadWrite, and the capture graph READS it before it starts the session:
		 * -[BWMultiStreamCameraSourceNode _verifyColorSpacePropertiesForAllOutputs] does a
		 * getProperty:error: for it, and an error there fails the session's transition to running
		 * and tears the whole graph down again. For each output whose colour space the node has set
		 * (0 is "unset"; 1 is sRGB, Rec. 709 primaries and transfer with the 601 matrix), the
		 * pixel buffer attachments of that colour space must equal this property's entry for the
		 * output, key for key. On iOS 26/27 the still image output always has one (sRGB, the iPhone
		 * 11's 12 MP format uses packed 10-bit stills), and with no entry for it every start of the
		 * session failed there (BWMultiStreamCameraSourceNode.m:15630, err -12780: some 160 tries a
		 * run, the preview black, no photograph): H10ISP gives an entry for every output, as here --
		 * the attachments this stream's buffers carry (see hand_over()).
		 */
		CFMutableDictionaryRef all = (CFMutableDictionaryRef)new_dict();
		const void *keys[] = { kCVImageBufferColorPrimariesKey, kCVImageBufferYCbCrMatrixKey, kCVImageBufferTransferFunctionKey };
		const void *values[] = { kCVImageBufferColorPrimaries_ITU_R_709_2, kCVImageBufferYCbCrMatrix_ITU_R_601_4,
					 kCVImageBufferTransferFunction_ITU_R_709_2 };
		const void *hdr[] = { kCVImageBufferColorPrimaries_ITU_R_2020, kCVImageBufferYCbCrMatrix_ITU_R_2020,
				      kCVImageBufferTransferFunction_ITU_R_2100_HLG };
		CFDictionaryRef one = CFDictionaryCreate(NULL, keys, values, 3, &kCFTypeDictionaryKeyCallBacks,
		    &kCFTypeDictionaryValueCallBacks);
		CFDictionaryRef wide = CFDictionaryCreate(NULL, keys, hdr, 3, &kCFTypeDictionaryKeyCallBacks,
		    &kCFTypeDictionaryValueCallBacks);

		pthread_mutex_lock(&s->lock);
		for (int i = 0; i < OUTPUTS; i++) {
			put(all, output_names[i], CFRetain(output_is_hdr(&s->out[i]) ? wide : one));
		}
		pthread_mutex_unlock(&s->lock);
		CFRelease(wide);
		put(all, "IntermediateTap", CFRetain(one));
		CFRelease(one);
		value = all;
	} else if (key_is(key, "DepthEngineSupportedOutputConfigurations")) {
		/* (those the formats of the model's AVCaptureSession.plist have) */
		static const int sizes[][2] = { { 320, 240 }, { 320, 180 }, { 160, 120 }, { 160, 90 } };
		CFMutableArrayRef all = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
		CFNumberRef format = number_i(PF_DISPARITY);
		CFArrayRef formats = CFArrayCreate(NULL, (const void **)&format, 1, &kCFTypeArrayCallBacks);

		for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
			CFMutableDictionaryRef one = (CFMutableDictionaryRef)new_dict();

			put(one, "Width", number_i(sizes[i][0]));
			put(one, "Height", number_i(sizes[i][1]));
			put(one, "PixelFormats", CFRetain(formats));
			CFArrayAppendValue(all, one);
			CFRelease(one);
		}
		CFRelease(formats);
		CFRelease(format);
		value = all;
	} else if (key_is(key, "DepthEngineOutputConfigurations")) {
		CFMutableDictionaryRef all = (CFMutableDictionaryRef)new_dict(), one = (CFMutableDictionaryRef)new_dict();

		pthread_mutex_lock(&s->lock);
		put(one, "Width", number_i(s->depth_configuration != NULL ? (int)dict_number(s->depth_configuration, "OutputWidth", 320) : 320));
		put(one, "Height", number_i(s->depth_configuration != NULL ? (int)dict_number(s->depth_configuration, "OutputHeight", 240) : 240));
		pthread_mutex_unlock(&s->lock);
		put(all, "NormalizedDX", one);
		value = all;
	} else if (key_is(key, "DepthEngineConfiguration") || key_is(key, "DepthEngineEnabled")) {
		pthread_mutex_lock(&s->lock);
		value = key_is(key, "DepthEngineEnabled") ? CFRetain(s->depth_configuration != NULL ? kCFBooleanTrue : kCFBooleanFalse) :
		    s->depth_configuration != NULL ? CFRetain(s->depth_configuration) : new_dict();
		pthread_mutex_unlock(&s->lock);
	} else if (key_is(key, "SupportedPropertiesDictionary")) {
		value = CFRetain(s->supported);
	} else if (key_is(key, "FocalLength")) {
		value = number_f(s->camera->focal_length);     /* (the iPhone X's cameras', in millimetres) */
	} else if (key_is(key, "LensFNumber")) {
		value = number_f(s->camera->f_number);
	} else if (key_is(key, "PixelSize")) {
		/*
		 * The capture-graph builder REQUIRES this of the stream: -[BWFigVideoCaptureStream
		 * initWithCaptureStream:...] does a getProperty: (not IfSupported:) for it, and without it the
		 * init fails, so FigVideoCaptureSourcesActivateAndCreateDevices errors and the graph is never
		 * built. The sensor's pixel pitch in micrometres (the iPhone X cameras'); any value in
		 * (0, 100) is accepted.
		 */
		value = number_f(s->camera->pixel_size);
	} else if (key_is(key, "CameraViewMatrix")) {
		static const float eye4[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
		value = CFDataCreate(NULL, (const UInt8 *)eye4, sizeof(eye4));
	} else if (key_is(key, "SynchronizedStreamsSecondaryStreamConfiguration")) {
		value = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	} else if (key_is(key, "TimeMachinePTSRange")) {
		value = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	} else if (key_is(key, "MaxZoomFactor")) {
		value = number_f(MAX_ZOOM);
	} else if (key_is(key, "ZoomFactor")) {
		value = number_f(s->zoom);
	} else if (key_is(key, "SupportedColorSpaces")) {
		/* (4 would be HDR video's BT.2020 as it is, but with two of them every video's frames are held to an iPhone's:
		 * BT.709's matrix, for one. inject_capture.c, hdr_colour(), says it for HDR alone) */
		CFNumberRef srgb = number_i(0);

		value = CFArrayCreate(NULL, (const void **)&srgb, 1, &kCFTypeArrayCallBacks);
		CFRelease(srgb);
	} else if (key_is(key, "FlashMode")) {
		pthread_mutex_lock(&s->lock);
		value = CFRetain(flash_mode_name(s->flash_mode));
		pthread_mutex_unlock(&s->lock);
	} else if (key_is(key, "ColorSpace") || key_is(key, "DeviceOrientation")) {
		value = number_i(0);
	} else if (key_is(key, "HasAutoFocusPositionSensor") || key_is(key, "HighCurrentTorchEnabled") ||
	    key_is(key, "DeferAdditionOfAttachments")) {
		value = CFRetain(kCFBooleanFalse);
	} else if (key_is(key, "AEMaxGain")) {
		/*
		 * Listed in the supported properties, so asked for with IfSupported: at the stream's start, where an
		 * error is a failure (iOS 26/27). The format's own limits: 64x the most gain, 1x the least, the
		 * longest exposure a fifteenth of a second, and the frame rate the format's.
		 */
		value = number_f(64);
	} else if (key_is(key, "AEMinGain")) {
		value = number_f(1);
	} else if (key_is(key, "MaxIntegrationTime")) {
		value = number_i(1000000 / 15);
	} else if (key_is(key, "MaximumAllowedFrameRate")) {
		value = number_f(s->max_fps);
	} else {
		say_once("stream: no answer for", key, NULL);
		return ERR_NOT_AVAILABLE;
	}
	*(CFTypeRef *)out = value;
	return 0;
}

static void torch_set(struct stream *s, CFTypeRef value);

static double
dict_number(CFDictionaryRef d, const char *name, double otherwise)
{
	CFStringRef k = CFStringCreateWithCString(NULL, name, kCFStringEncodingUTF8);
	CFTypeRef v = CFDictionaryGetValue(d, k);
	double n = otherwise;

	CFRelease(k);
	if (v != NULL && CFGetTypeID(v) == CFNumberGetTypeID()) {
		CFNumberGetValue(v, kCFNumberDoubleType, &n);
	}
	return n;
}

/*
 * AFWindowParams, as fractions of the frame: what the windows with a weight cover together (a tap's square comes as 4 x 4 of
 * them); none is the middle. `whole': what they count the frame as, 1000 or, for the lenses of a group, 1.
 */
static void
af_window(struct stream *s, CFTypeRef value, double whole)
{
	const CFIndex n = value != NULL && CFGetTypeID(value) == CFArrayGetTypeID() ? CFArrayGetCount(value) : 0;
	double x0 = 1, y0 = 1, x1 = 0, y1 = 0, width, height;

	for (CFIndex i = 0; i < n; i++) {
		CFDictionaryRef w = CFArrayGetValueAtIndex(value, i);

		if (CFGetTypeID(w) != CFDictionaryGetTypeID() || !((width = dict_number(w, "width", 0)) > 0) ||
		    !((height = dict_number(w, "height", 0)) > 0) || dict_number(w, "weight", 1) <= 0) {
			continue;
		}
		/* (fmin and fmax leave out what is not a number) */
		x0 = fmin(x0, dict_number(w, "hStart", 0) / whole);
		y0 = fmin(y0, dict_number(w, "vStart", 0) / whole);
		x1 = fmax(x1, fmin(1, (dict_number(w, "hStart", 0) + width) / whole));
		y1 = fmax(y1, fmin(1, (dict_number(w, "vStart", 0) + height) / whole));
	}
	if (!(x1 > x0) || !(y1 > y0)) {
		s->af_window[0] = s->af_window[1] = 0.3f;
		s->af_window[2] = s->af_window[3] = 0.7f;
		return;
	}
	width = fmin(1, x1 - x0);
	height = fmin(1, y1 - y0);
	/* (at least a tenth of the frame each way, about the middle of what was asked) */
	if (width < 0.1) {
		x0 -= (0.1 - width) / 2;
		width = 0.1;
	}
	if (height < 0.1) {
		y0 -= (0.1 - height) / 2;
		height = 0.1;
	}
	x0 = x0 < 0 ? 0 : x0 + width > 1 ? 1 - width : x0;
	y0 = y0 < 0 ? 0 : y0 + height > 1 ? 1 - height : y0;
	s->af_window[0] = (float)x0;
	s->af_window[1] = (float)y0;
	s->af_window[2] = (float)(x0 + width);
	s->af_window[3] = (float)(y0 + height);
}

static OSStatus
stream_set_property(CMBaseObjectRef o, CFStringRef key, CFTypeRef value)
{
	struct stream *s = stream_of(o);

	if (key_is(key, "FormatIndex")) {
		int64_t i = 0;

		if (value != NULL && CFGetTypeID(value) == CFNumberGetTypeID()) {
			CFNumberGetValue(value, kCFNumberSInt64Type, &i);
		}
		if (i < 0 || i >= CFArrayGetCount(s->formats)) {
			return ERR_PARAM;
		}
		s->format_index = (int)i;
		say("stream: format %lld", (long long)i);
		return 0;
	}
	if (key_is(key, "ZoomFactor")) {
		/*
		 * The zoom: the camera's pictures -- moving and still alike -- made of the middle of the sensor
		 * (src/camera_isp.c, crop()), as the iPhone's ISP crops for it. Digital: no more detail than
		 * that part of the sensor has.
		 */
		double zoom = 1;

		if (value != NULL && CFGetTypeID(value) == CFNumberGetTypeID()) {
			CFNumberGetValue(value, kCFNumberDoubleType, &zoom);
		}
		zoom = !(zoom >= 1) ? 1 : zoom > MAX_ZOOM ? MAX_ZOOM : zoom;        /* (NaN: 1, not a NaN crop) */
		if (fabs(zoom - s->zoom) >= 0.25 || (zoom == 1) != (s->zoom == 1)) {
			say("stream: %s zoom %.2fx", s->camera->name, zoom);
		}
		s->zoom = (float)zoom;
		if (s->camera->super_wide) {
			/* (from just under 1x on, 1.92896 of its own: its middle is what the main one had) */
			int want = zoom < (__atomic_load_n(&dual_selected, __ATOMIC_ACQUIRE) == 2 ? 1.928 : 1.92) ? 2 : 0;
			if (__atomic_exchange_n(&dual_selected, want, __ATOMIC_ACQ_REL) != want) {
				say("sync_group: zoom %.2fx -> %s", zoom, want == 2 ? "Back Ultra Wide Camera" : "Back Camera");
			}
		}
		return 0;
	}
	if (key_is(key, "MinimumFrameRate") || key_is(key, "MaximumFrameRate")) {
		double fps = 0;

		if (value != NULL && CFGetTypeID(value) == CFNumberGetTypeID()) {
			CFNumberGetValue(value, kCFNumberDoubleType, &fps);
		}
		double *slot = key_is(key, "MinimumFrameRate") ? &s->min_fps : &s->max_fps;
		if (slot == &s->max_fps && *slot != fps) {
			say("stream: %s MaximumFrameRate %.1f -> %.1f", s->camera->name, *slot, fps);
		}
		*slot = fps;
		say_once("stream: set", key, value);
		return 0;
	}
	if (key_is(key, "VideoOutputConfigurations") || key_is(key, "VideoOutputsEnabled") || key_is(key, "VideoOutputHandlers")) {
		bool configs = key_is(key, "VideoOutputConfigurations"), enabled = key_is(key, "VideoOutputsEnabled");

		say_once("stream: set", key, value);
		if (value == NULL || CFGetTypeID(value) != CFDictionaryGetTypeID()) {
			return 0;
		}
		pthread_mutex_lock(&s->lock);
		CFIndex n = CFDictionaryGetCount(value);
		const void **keys = calloc((size_t)n + 1, sizeof(void *)), **values = calloc((size_t)n + 1, sizeof(void *));

		CFDictionaryGetKeysAndValues(value, keys, values);
		bool named[OUTPUTS] = { false };
		char set[128] = "";
		for (CFIndex i = 0; i < n; i++) {
			int k = CFGetTypeID(keys[i]) == CFStringGetTypeID() ? output_index(keys[i]) : -1;
			struct output *out;

			if (k < 0) {
				say_once("stream: an output not here:", keys[i], NULL);
				continue;
			}
			out = &s->out[k];
			named[k] = true;
			strlcat(set, " ", sizeof(set));
			strlcat(set, out->name, sizeof(set));
			if (configs) {
				if (out->config != NULL) {
					CFRelease(out->config);
				}
				let_go(out);
				out->config = CFGetTypeID(values[i]) == CFDictionaryGetTypeID() ? CFRetain(values[i]) : NULL;
			} else if (enabled) {
				int64_t on = 1;

				if (CFGetTypeID(values[i]) == CFBooleanGetTypeID()) {
					on = CFBooleanGetValue(values[i]);
				} else if (CFGetTypeID(values[i]) == CFNumberGetTypeID()) {
					CFNumberGetValue(values[i], kCFNumberSInt64Type, &on);
				}
				out->enabled = on != 0;
			} else {
				CFTypeRef h = CFGetTypeID(values[i]) == CFDictionaryGetTypeID() ?
				    CFDictionaryGetValue(values[i], CFSTR("PixelBufferHandler")) : NULL;

				if (out->handler != NULL) {
					CFRelease(out->handler);
				}
				/* Photo -> Video clears the old output with an explicit
				 * CFNull before installing the new graph's block. */
				out->handler = h != NULL && h != kCFNull ? (void *)CFRetain(h) : NULL;
				/*
				 * The graph is gone, and its pool with it: the next one gives a configuration of its own, but not to
				 * an output it does not use, whose old pool kept every frame of a recording (57 of 4K, 780 MB).
				 */
				if (out->handler == NULL && out->config != NULL) {
					let_go(out);
					CFRelease(out->config);
					out->config = NULL;
				}
			}
		}
		/*
		 * Those enabled are the whole set: one left out (Video's second picture, in Photo) is not wanted any more. The
		 * configurations are not: just before a photograph comes the StillImage's alone, and the preview goes on.
		 */
		for (int k = 0; enabled && k < OUTPUTS; k++) {
			struct output *out = &s->out[k];

			if (!named[k] && out->enabled) {
				strlcat(set, ", not ", sizeof(set));
				strlcat(set, out->name, sizeof(set));
				out->enabled = false;
			}
		}
		say("stream: %s %s:%s", s->camera->name, configs ? "configurations" : enabled ? "enabled" : "handlers", set);
		free(keys);
		free(values);
		pthread_mutex_unlock(&s->lock);
		return 0;
	}
	if (key_is(key, "StillImageCaptureNow")) {
		still_turn();
		/*
		 * The shutter: the capture graph's still image coordinator asks for a photograph by writing
		 * this, with what it wants of it (how many pictures, the flash, the settings' number by which
		 * it will know the frames again). One frame of the sensor goes to the StillImage output for
		 * each ask. With the flash (FlashMode, which CMCapture's -[BWFigVideoCaptureDevice
		 * _convertStillImageCaptureSettings:...] puts in for a flash capture, Camera.app's flash on, or
		 * auto in a dark scene: it decides that itself, from the frames' exposure) they are held back
		 * while the LED lights the scene: flash_frame().
		 */
		CFTypeRef flash = value != NULL && CFGetTypeID(value) == CFDictionaryGetTypeID() ?
		    CFDictionaryGetValue(value, CFSTR("FlashMode")) : NULL;

		pthread_mutex_lock(&s->lock);
		/* (without the key, the stream's FlashMode, set for this photograph just before) */
		bool with_flash = (flash != NULL ? flash_mode_of(flash) : s->flash_mode) == FLASH_ON;
		if (with_flash) {
			s->flash_stills += STILL_PICTURES;
		} else {
			s->stills_wanted += STILL_PICTURES;
		}
		s->shutter = mach_absolute_time();
		unsigned wanted = s->stills_wanted, held = s->flash_stills;
		pthread_mutex_unlock(&s->lock);
		say("stream: StillImageCaptureNow (%s, stills_wanted=%u, with the flash %u)", s->camera->name, wanted, held);
		if (flash != NULL) {
			say_value("stream: with the flash:", key, value);
		}
		return 0;
	}
	if (key_is(key, "DepthEngineEnabled")) {
		return 0;
	}
	if (key_is(key, "DepthEngineConfiguration")) {
		CFTypeRef which = value != NULL && CFGetTypeID(value) == CFDictionaryGetTypeID() ? CFDictionaryGetValue(value, CFSTR("EnabledOutputs")) : NULL;
		const bool on = which != NULL && CFGetTypeID(which) == CFArrayGetTypeID() && CFArrayGetCount(which) != 0;

		pthread_mutex_lock(&s->lock);
		const bool was = s->depth_configuration != NULL;
		if (was) {
			CFRelease(s->depth_configuration);
		}
		s->depth_configuration = on ? CFRetain(value) : NULL;
		if (s->depth_data != NULL) {
			CFRelease(s->depth_data);
			s->depth_data = NULL;
		}
		s->out[0].most = on ? DEPTH_PICTURES : 0;
		pthread_mutex_unlock(&s->lock);
		if (on != was) {
			/* (begun as well: the other camera saw somebody else) */
			hakios_depth_over();
			say("stream: %s depth %s", s->camera->name, on ? "wanted" : "not wanted");
		}
		return 0;
	}
	if (key_is(key, "FlashMode")) {
		/* (set before each photograph: what StillImageCaptureNow's FlashMode then says again) */
		int mode = flash_mode_of(value);

		pthread_mutex_lock(&s->lock);
		bool changed = s->flash_mode != mode;
		s->flash_mode = mode;
		pthread_mutex_unlock(&s->lock);
		if (changed) {
			char name[32] = "";

			if (value != NULL && CFGetTypeID(value) == CFStringGetTypeID()) {
				CFStringGetCString(value, name, sizeof(name), kCFStringEncodingUTF8);
			}
			say("stream: FlashMode %s (%s)", name[0] != '\0' ? name : "not a mode", s->camera->name);
		}
		return 0;
	}
	if (key_is(key, "VideoOutputsColorInfo")) {
		pthread_mutex_lock(&s->lock);
		if (s->colour_info != NULL) {
			CFRelease(s->colour_info);
		}
		s->colour_info = value != NULL && CFGetTypeID(value) == CFDictionaryGetTypeID() ? CFRetain(value) : NULL;
		pthread_mutex_unlock(&s->lock);
		return 0;
	}
	if (key_is(key, "TorchLevel")) {
		torch_set(s, value);
		return 0;
	}
	if (key_is(key, "AEMeteringMode") || key_is(key, "ExposureBias") ||
	    key_is(key, "LockAENow") || key_is(key, "UnlockAENow")) {
		pthread_mutex_lock(&s->controls_lock);
		if (key_is(key, "AEMeteringMode")) {
			s->ae_spot = value != NULL && CFGetTypeID(value) == CFStringGetTypeID() &&
			    CFEqual(value, CFSTR("MeteringModeSpot"));
		} else if (key_is(key, "ExposureBias")) {
			CFTypeRef gain_value = value, id_value = NULL;
			if (value != NULL && CFGetTypeID(value) == CFDictionaryGetTypeID()) {
				gain_value = CFDictionaryGetValue(value, CFSTR("ExposureBias"));
				id_value = CFDictionaryGetValue(value, CFSTR("CommandID"));
			}
			int32_t gain = 0, command_id = 0;
			if (id_value != NULL && CFGetTypeID(id_value) == CFNumberGetTypeID()) {
				(void)CFNumberGetValue(id_value, kCFNumberSInt32Type, &command_id);
			}
			if (gain_value == NULL || CFGetTypeID(gain_value) != CFNumberGetTypeID() ||
			    !CFNumberGetValue(gain_value, kCFNumberSInt32Type, &gain) || gain < 1 || gain > UINT16_MAX) {
				pthread_mutex_unlock(&s->controls_lock);
				return ERR_PARAM;
			}
			if (s->exposure_bias.gain != gain || s->exposure_bias.command_id != command_id) {
				say("exposure bias: %+.2f EV (gain %d/256, command %d)", log2(gain / 256.0), gain, command_id);
			}
			s->exposure_bias = (struct exposure_bias){ (uint16_t)gain, command_id };
		} else {
			s->ae_locked = key_is(key, "LockAENow") && value != kCFBooleanFalse;
		}
		pthread_mutex_unlock(&s->controls_lock);
		return 0;
	}
	if (key_is(key, "LockAWBNow") || key_is(key, "UnlockAWBNow")) {
		pthread_mutex_lock(&s->controls_lock);
		s->awb_locked = key_is(key, "LockAWBNow") && value != kCFBooleanFalse;
		pthread_mutex_unlock(&s->controls_lock);
		say_value("stream: white balance:", key, value);
		return 0;
	}
	if (key_is(key, "AEWindowParams") || key_is(key, "Apply3AWindowSettings")) {
		/*
		 * Portrait's focus (FigSampleBufferProcessor_Autofocus) gives with every picture where to measure the light and
		 * where to focus, and then has them taken up together: with the first of them refused, none of it came through, a
		 * tap's focus included. What it has given so far has a weight of 0, by which the light is measured as before.
		 */
		if (key_is(key, "AEWindowParams") && value != NULL && CFGetTypeID(value) == CFDictionaryGetTypeID() &&
		    dict_number(value, "weight", 0) != 0) {
			say_once("stream: a window to measure the light in, with a weight (not used)", key, value);
		}
		return 0;
	}
	if (key_is(key, "AutoFocusNow") || key_is(key, "ContinuousAutoFocusNow") || key_is(key, "FocusNow") ||
	    key_is(key, "PeakTrackingFocusNow") || key_is(key, "LockAFNow") || key_is(key, "ManualFocusNow") ||
	    key_is(key, "AFWindowParams") || key_is(key, "AutoFocusMode")) {
		/*
		 * Camera.app's tap: AutoFocusMode "AutoFocusModeWeightedSum", AFWindowParams an array of
		 * { hStart, vStart, width, height, weight } in thousandths of the frame (the first window is
		 * the one taken here; an empty value is the middle), then AutoFocusNow (true). LockAFNow
		 * keeps the lens where it is until focus is asked for again.
		 */
		if (!key_is(key, "AFWindowParams") || (value != NULL && CFGetTypeID(value) == CFArrayGetTypeID() &&
		    CFArrayGetCount(value) > 0)) {
			say_value("stream: focus:", key, value);        /* (an empty window, the middle: often, unsaid) */
		}
		pthread_mutex_lock(&s->controls_lock);
		if (key_is(key, "AFWindowParams")) {
			af_window(s, value, 1000);
		} else if (key_is(key, "LockAFNow")) {
			s->af_locked = value != kCFBooleanFalse;
			if (s->af_locked) {
				s->af_now = false;
			}
		} else if (key_is(key, "ManualFocusNow")) {
			/* (Time-lapse: the lens to stay where it is, which LockAFNow just before it has done) */
			s->manual_focus_command = command_number(value, "CommandID");
		} else if (key_is(key, "AutoFocusNow") || key_is(key, "ContinuousAutoFocusNow") || key_is(key, "FocusNow") ||
		    key_is(key, "PeakTrackingFocusNow")) {
			s->focus_command = command_number(value, "CommandID");
			s->lock_after_focus = command_number(value, "LockAfterFocus") != 0;
			s->af_strict = command_says(value, "RegionStrictness", CFSTR("Strict"));
			s->af_locked = false;
			if (value != kCFBooleanFalse) {
				s->af_now = true;
			}
		}
		pthread_mutex_unlock(&s->controls_lock);
		return 0;
	}
	say_once("stream: set (not used)", key, value);
	return 0;
}

/* the flashlight: TorchLevel (0 to 1) as thousandths to the kernel's /dev/hakios-torch (torch=3) */
static void
torch_set(struct stream *s, CFTypeRef value)
{
	float level = 0;
	uint32_t thousandths;

	if (value != NULL && CFGetTypeID(value) == CFNumberGetTypeID()) {
		CFNumberGetValue(value, kCFNumberFloatType, &level);
	}
	level = level < 0 ? 0 : level > 1 ? 1 : level;
	thousandths = (uint32_t)(level * 1000 + 0.5f);
	__atomic_store_n(&s->torch_level, thousandths, __ATOMIC_RELEASE);
	if (s->torch < 0) {
		s->torch = open("/dev/hakios-torch", O_WRONLY);
	}
	if (s->torch < 0 || write(s->torch, &thousandths, sizeof(thousandths)) != (ssize_t)sizeof(thousandths)) {
		say("the flashlight at %u of 1000 NOT TAKEN (no /dev/hakios-torch)", thousandths);
	} else {
		say("the flashlight at %u of 1000", thousandths);
	}
}

/* ---- the frames ------------------------------------------------------------------------------------- */

/* Applied sensor settings and the live ISP gains for the same RAW10 frame. */
struct isp_params {
	uint64_t sequence;
	uint32_t exposure_lines;
	uint32_t analog_gain, gain_unity;
	float digital_gain;
	float wb[3];
	float cct;
	float ccm[3][3];
};

static float colour_temperature(const struct isp *isp);

/*
 * The photograph through the camera ISP's BPS and IPE (/dev/hakios-icp, CONFIG_ICP): the shutter frame's RAW10 in,
 * the IPE's 4000 x 3008 NV12 back, with live digital gain, AWB gains, the tuning's lens shading and (when tuned) its
 * interpolated CCM patched into BPS's programs. False when the kernel has no such service or this one failed: the processors
 * draw it then.
 */
struct icp_raw_header {
	char magic[8];
	uint32_t width, height, stride, flags;
	uint32_t digital_gain_q12, wb_r_q12, wb_g_q12, wb_b_q12;
	int16_t ccm_q7[9];
	int16_t pad;
	uint16_t shading[4][ICP_SHADING_H][ICP_SHADING_W];
};
#define ICP_IQ_GAINS        (1u << 0)
#define ICP_IQ_CCM          (1u << 1)
#define ICP_IQ_SHADING      (1u << 2)
struct icp_nv12_header {
	char magic[8];
	uint32_t width, height, stride, luma, chroma, reserved[3];
};
/* its firmware stays up while this is open: from the camera's start or the first photograph to some seconds after the last */
struct icp {
	int             fd;             /* -1: closed */
	uint8_t         *laid;          /* the frame as BPS takes it */
	uint8_t         *image;         /* the header and the IPE's picture */
};
#define ICP_IDLE_SECONDS    10
#define ICP_IMAGE_BYTES     (sizeof(struct icp_nv12_header) + (size_t)4032 * ICP_HEIGHT * 3 / 2)
static bool icp_absent, preview_hw_iq, preview_from_shadow;
static uint8_t *cpu_shadow;
static size_t cpu_shadow_cap;
static uint32_t cpu_shadow_w, cpu_shadow_h, cpu_shadow_pf;

static int16_t
ccm_to_q7(float v)
{
	float s = v * 128.0f;
	int32_t q = (int32_t)(s >= 0.0f ? s + 0.5f : s - 0.5f);
	return (int16_t)(q < -2048 ? -2048 : q > 2047 ? 2047 : q);
}

static double still_ms(uint64_t since);
static void still_each(size_t n, void *context, void (*run)(void *, size_t));

static void
icp_close(struct icp *icp)
{
	if (icp->fd >= 0) {
		(void)close(icp->fd);
		icp->fd = -1;
	}
	free(icp->laid);
	free(icp->image);
	icp->laid = icp->image = NULL;
}

static bool
icp_open(struct icp *icp)
{
	if (icp->fd < 0 && !icp_absent && (icp->fd = open("/dev/hakios-icp", O_RDWR)) < 0) {
		icp_absent = errno == ENOENT;
		say("the photograph: no ICP (%s)", strerror(errno));
	}
	if (icp->fd >= 0 && icp->laid == NULL) {
		icp->laid = malloc((size_t)ICP_STRIDE * ICP_HEIGHT);
	}
	if (icp->fd >= 0 && icp->image == NULL) {
		icp->image = malloc(ICP_IMAGE_BYTES);
	}
	return icp->fd >= 0 && icp->laid != NULL && icp->image != NULL;
}

/* the firmware up before a photograph wants it */
static void
icp_warm(struct icp *icp)
{
	const struct icp_raw_header h = { .magic = "ICPRAW12" };
	const uint64_t began = mach_absolute_time();

	if (icp_open(icp) && write(icp->fd, &h, offsetof(struct icp_raw_header, digital_gain_q12)) > 0) {
		say("the photograph: ICP ready in %.0f ms", still_ms(began));
	}
}

/* the frame's part at `place' through it: the picture of that, 4000 x 3008, in icp->image (*made) */
static bool
icp_run(struct icp *icp, const struct isp *isp, const struct hakios_camera_frame *f, const struct icp_place *place, const uint8_t *raw,
    struct nv12_part *made)
{
	if (!icp_open(icp)) {
		return false;
	}
	struct isp_params params = {
		.sequence = f->sequence,
		.exposure_lines = f->exposure_lines,
		.analog_gain = f->gain,
		.gain_unity = f->gain_unity,
		.digital_gain = isp->digital,
		.wb = { isp->wb[0], isp->wb[1], isp->wb[2] },
		.cct = colour_temperature(isp),
	};
	memcpy(params.ccm, isp->ccm, sizeof(params.ccm));
	say("the photograph: ICP frame %llu, exposure %u lines, analog gain %u/%u, digital gain %.3f, WB RGB %.3f/%.3f/%.3f, CCT %.0fK%s",
	    (unsigned long long)params.sequence, params.exposure_lines, params.analog_gain, params.gain_unity,
	    params.digital_gain, params.wb[0], params.wb[1], params.wb[2], params.cct,
	    isp->tuning != NULL ? " (tuned CCM)" : "");
	float dg = params.digital_gain > 0.25f ? (params.digital_gain < 15.999f ? params.digital_gain : 15.999f) : 0.25f;
	float wr = params.wb[0] > 0.5f ? (params.wb[0] < 7.999f ? params.wb[0] : 7.999f) : 0.5f;
	float wg = params.wb[1] > 0.5f ? (params.wb[1] < 7.999f ? params.wb[1] : 7.999f) : 0.5f;
	float wb = params.wb[2] > 0.5f ? (params.wb[2] < 7.999f ? params.wb[2] : 7.999f) : 0.5f;
	struct icp_raw_header h = {
		"ICPRAW12", ICP_WIDTH, ICP_HEIGHT, ICP_STRIDE,
		ICP_IQ_GAINS | ICP_IQ_SHADING | (isp->tuning != NULL ? ICP_IQ_CCM : 0u),
		(uint32_t)(dg * 4096.0f + 0.5f),
		(uint32_t)(wr * 4096.0f + 0.5f),
		(uint32_t)(wg * 4096.0f + 0.5f),
		(uint32_t)(wb * 4096.0f + 0.5f),
		{
			ccm_to_q7(params.ccm[0][0]), ccm_to_q7(params.ccm[0][1]), ccm_to_q7(params.ccm[0][2]),
			ccm_to_q7(params.ccm[1][0]), ccm_to_q7(params.ccm[1][1]), ccm_to_q7(params.ccm[1][2]),
			ccm_to_q7(params.ccm[2][0]), ccm_to_q7(params.ccm[2][1]), ccm_to_q7(params.ccm[2][2]),
		},
		0,
	};
	const uint64_t began = mach_absolute_time();

	icp_shading(isp, f, place, h.shading);
	icp_lay(f, place, raw, icp->laid, still_each);
	const double laid = still_ms(began);
	struct iovec iov[2] = { { &h, sizeof(h) }, { icp->laid, (size_t)ICP_STRIDE * ICP_HEIGHT } };

	if (writev(icp->fd, iov, 2) < 0) {
		say("the photograph: ICP failed (%s)", strerror(errno));
		icp_close(icp);
		return false;
	}
	const double processed = still_ms(began);
	const ssize_t got = pread(icp->fd, icp->image, ICP_IMAGE_BYTES, 0);
	const struct icp_nv12_header *n = (const void *)icp->image;

	if (got < (ssize_t)sizeof(*n) || memcmp(n->magic, "NV12BPS1", 8) != 0 || n->width != ICP_WIDTH || n->height != ICP_HEIGHT ||
	    n->stride < n->width || (size_t)got < sizeof(*n) + (size_t)n->luma + n->chroma || n->luma != n->stride * n->height ||
	    n->chroma != n->stride * (n->height / 2)) {
		say("the photograph: ICP image unreadable (%zd bytes)", got);
		return false;
	}
	const uint8_t *planes = icp->image + sizeof(*n);

	*made = (struct nv12_part){ planes, planes + n->luma, n->stride, n->width, n->height };
	say("the photograph: ICP BPS and IPE in %.0f ms (laid in %.1f, processed in %.1f, read in %.1f)", still_ms(began), laid,
	    processed - laid, still_ms(began) - processed);
	return true;
}

/* the frame as a picture, STILL_WIDTH by STILL_HEIGHT NV12, in out */
static bool
icp_still(struct icp *icp, const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, uint8_t *out,
    uint32_t width, uint32_t height)
{
	struct icp_place place;
	struct nv12_part all;

	if (!icp_place(f, &place) || !icp_run(icp, isp, f, &place, raw, &all)) {
		return false;
	}
	/* the sensor's part of it, and of that the middle of the picture's shape */
	uint32_t w = place.width, high = place.height;

	if ((uint64_t)w * height > (uint64_t)high * width) {
		w = (uint32_t)((uint64_t)high * width / height) & ~3u;
	} else {
		high = (uint32_t)((uint64_t)w * height / width) & ~3u;
	}
	const uint32_t x = place.x + ((place.width - w) / 2 & ~1u), y = place.y + ((place.height - high) / 2 & ~1u);
	const struct nv12_part part = { all.luma + (size_t)y * all.stride + x, all.chroma + (size_t)(y / 2) * all.stride + x, all.stride, w, high };

	return nv12_scale(&part, out, out + (size_t)width * height, width, width, height, still_each);
}

/*
 * A frame larger than it takes, in four parts that lie over each other in the middle (blue is first in f, as it wants it), as a
 * picture of f's middle, into planes `stride' apart.
 */
#define ICP_SOFT 128            /* how gently one part goes over into the next, in pixels */
static bool
icp_still_large(struct icp *icp, const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, uint8_t *luma,
    uint8_t *chroma, size_t stride, uint32_t width, uint32_t height)
{
	const uint64_t began = mach_absolute_time();
	const uint32_t right = (f->width - ICP_WIDTH) & ~3u, low = (f->height - ICP_HEIGHT) & ~1u;
	const int32_t x0 = (int32_t)((f->width - width) / 2 & ~1u), y0 = (int32_t)((f->height - height) / 2 & ~1u);

	for (unsigned i = 0; i < 4; i++) {
		const struct icp_place place = { i & 1 ? right : 0, i & 2 ? low : 0, 0, 0, ICP_WIDTH, ICP_HEIGHT };
		const struct nv12_seam at = { (int32_t)place.from_x - x0, (int32_t)place.from_y - y0,
			i & 1 ? ((right + ICP_WIDTH) / 2 - x0 - ICP_SOFT / 2) & ~1u : 0,
			i & 2 ? ((low + ICP_HEIGHT) / 2 - y0 - ICP_SOFT / 2) & ~1u : 0, ICP_SOFT };
		struct nv12_part part;

		if (!icp_run(icp, isp, f, &place, raw, &part)) {
			return false;
		}
		nv12_lay(&part, &at, luma, chroma, stride, width, height, still_each);
	}
	say("the photograph: %ux%u through the ICP in four parts in %.0f ms", width, height, still_ms(began));
	return true;
}

struct render_job {
	const struct isp *isp;
	const struct hakios_camera_frame *f;
	const uint8_t *raw;
	CVPixelBufferRef pb;
	uint32_t format, width, height, pieces;
	bool still;                     /* the photograph: every pixel of the sensor (isp_render_still_nv12) */
	bool letterbox;
	volatile uint32_t done;         /* pieces finished (see the wait after dispatch_apply_f) */
	const uint8_t *preview;
	const uint8_t *preview_luma;
	const uint8_t *preview_chroma;
	uint8_t *shadow_y;
	uint8_t *shadow_uv;
};

#ifdef __aarch64__
static inline uint8x16x4_t
neon_load4(const uint8_t *p)
{
	uint8x16x4_t t;
	t.val[0] = vld1q_u8(p);
	t.val[1] = vld1q_u8(p + 16);
	t.val[2] = vld1q_u8(p + 32);
	t.val[3] = vld1q_u8(p + 48);
	return t;
}

static inline uint8x16_t
neon_lut256(uint8x16_t idx, uint8x16x4_t t0, uint8x16x4_t t1, uint8x16x4_t t2, uint8x16x4_t t3)
{
	uint8x16_t r0 = vqtbl4q_u8(t0, idx);
	uint8x16_t r1 = vqtbl4q_u8(t1, vsubq_u8(idx, vdupq_n_u8(64)));
	uint8x16_t r2 = vqtbl4q_u8(t2, vsubq_u8(idx, vdupq_n_u8(128)));
	uint8x16_t r3 = vqtbl4q_u8(t3, vsubq_u8(idx, vdupq_n_u8(192)));
	return vorrq_u8(vorrq_u8(r0, r1), vorrq_u8(r2, r3));
}

static inline void
neon_apply_lut256(const uint8_t *src, uint8_t *dst, uint32_t n, const uint8_t *lut,
    uint8x16x4_t t0, uint8x16x4_t t1, uint8x16x4_t t2, uint8x16x4_t t3)
{
	uint32_t x = 0;
	for (; x + 16 <= n; x += 16) {
		vst1q_u8(dst + x, neon_lut256(vld1q_u8(src + x), t0, t1, t2, t3));
	}
	for (; x < n; x++) {
		dst[x] = lut[src[x]];
	}
}

static inline uint8x16_t
neon_chroma_420v_vec(uint8x16_t v)
{
	uint8x8_t v224 = vdup_n_u8(224);
	uint16x8_t v127 = vdupq_n_u16(127);
	uint16x8_t v1 = vdupq_n_u16(1);
	uint8x16_t v16 = vdupq_n_u8(16);
	uint16x8_t lo = vmlal_u8(v127, vget_low_u8(v), v224);
	uint16x8_t hi = vmlal_u8(v127, vget_high_u8(v), v224);
	lo = vshrq_n_u16(vaddq_u16(vaddq_u16(lo, vshrq_n_u16(lo, 8)), v1), 8);
	hi = vshrq_n_u16(vaddq_u16(vaddq_u16(hi, vshrq_n_u16(hi, 8)), v1), 8);
	return vaddq_u8(vcombine_u8(vmovn_u16(lo), vmovn_u16(hi)), v16);
}

static inline void
neon_apply_chroma_420v(const uint8_t *src, uint8_t *dst, uint32_t n, const uint8_t *clut)
{
	uint32_t x = 0;
	for (; x + 16 <= n; x += 16) {
		vst1q_u8(dst + x, neon_chroma_420v_vec(vld1q_u8(src + x)));
	}
	for (; x < n; x++) {
		dst[x] = clut[src[x]];
	}
}
#endif

extern bool hakios_iris_movie_active(void);

uint32_t
hakios_camera_target_fps(void)
{
	return __atomic_load_n(&g_target_fps, __ATOMIC_ACQUIRE);
}

/* Resize the paired IFE NV12 frame into the graph's own buffer. Chroma is sampled as UV pairs. */
static void
render_preview(const struct render_job *j, const uint8_t *preview, uint32_t first, uint32_t end)
{
	const struct hakios_camera_frame *f = j->f;
	uint32_t sw = f->preview_width, sh = f->preview_height, stride = f->preview_stride;
	uint32_t cw = sw, ch = sh;
	if ((uint64_t)j->width * sh > (uint64_t)j->height * sw) {
		ch = (uint32_t)((uint64_t)sw * j->height / j->width);
	} else {
		cw = (uint32_t)((uint64_t)sh * j->width / j->height);
	}
	if (!j->isp->fit_preview && !j->still && j->width > j->height) {
		/*
		 * The Preview Scaler (cropMode 0) rotates PrimaryScaler's 4:3 buffer 90 deg and stretches it into the
		 * 828x1792 portrait image queue (1080x2412 panel). Pre-crop the sensor's short axis to match 1080/2412
		 * so the preview has square pixels without stretching.
		 */
		uint32_t match_h = (uint32_t)((uint64_t)cw * 1080 / 2412);
		if (match_h < ch) {
			ch = match_h;
		}
	}
	float zoom = fmaxf(1.0f, j->isp->zoom);
	cw = (uint32_t)fmaxf(2.0f, cw / zoom) & ~1u;
	ch = (uint32_t)fmaxf(2.0f, ch / zoom) & ~1u;
	if (!j->still && zoom <= 1.01f && cw >= j->width && ch >= j->height &&
	    cw * 15u <= j->width * 16u && ch * 15u <= j->height * 16u) {
		/* Avoid 1.04x nearest-neighbor aliasing (e.g. 4000x2250 -> 3840x2160): exact 1:1 center crop. */
		cw = j->width;
		ch = j->height;
	}
	uint32_t x0 = ((sw - cw) / 2) & ~1u, y0 = ((sh - ch) / 2) & ~1u;
	const uint8_t *ylut = j->preview_luma;
	const uint8_t *clut = j->preview_chroma;
	const bool turned = j->isp->turned;
	uint8_t line[8192];
	uint16_t xmap[8192];
	const bool use_line = j->width <= sizeof(line);
#ifdef __aarch64__
	uint16_t vbase[512];
	uint8x16_t vshuf[512];
	uint8x16x4_t yt0, yt1, yt2, yt3;
	if (ylut) {
		yt0 = neon_load4(ylut);
		yt1 = neon_load4(ylut + 64);
		yt2 = neon_load4(ylut + 128);
		yt3 = neon_load4(ylut + 192);
	}
#endif

	for (unsigned plane = 0; plane < 2; plane++) {
		uint32_t scale = 1u << plane;
		uint32_t w = j->width / scale, h = j->height / scale;
		uint32_t src_w = cw / scale, src_h = ch / scale;
		uint32_t dx = (src_w << 16) / w;
		uint8_t *dst = CVPixelBufferGetBaseAddressOfPlane(j->pb, plane);
		size_t dst_stride = CVPixelBufferGetBytesPerRowOfPlane(j->pb, plane);
		const uint8_t *src = preview + (plane ? (size_t)stride * sh : 0) + (size_t)(y0 / scale) * stride + x0;
		if (src_w == w && src_h == h && !turned && dst_stride == stride &&
		    (plane == 0 ? !ylut : !clut)) {
			uint32_t y0_p = first / scale, y1_p = end / scale;
			memcpy(dst + (size_t)y0_p * dst_stride, src + (size_t)y0_p * stride,
			    (size_t)(y1_p - y0_p) * dst_stride);
			continue;
		}
		const bool have_xmap = use_line && (src_w != w || turned);
		if (have_xmap) {
			if (!turned) {
				for (uint32_t x = 0, sx_fp = dx / 2; x < w; x++, sx_fp += dx) {
					xmap[x] = (uint16_t)(sx_fp >> 16);
				}
			} else {
				for (uint32_t x = 0, sx_fp = dx / 2; x < w; x++, sx_fp += dx) {
					xmap[x] = (uint16_t)(src_w - 1 - (sx_fp >> 16));
				}
			}
		}
#ifdef __aarch64__
		uint32_t neon_mode = 0, neon_blocks = 0;
		if (have_xmap && !turned && src_w <= w * 2u) {
			neon_mode = src_w <= w ? 1u : 2u;
			uint32_t max_span = neon_mode == 1u ? 15u : 31u;
			uint32_t load_bytes = neon_mode == 1u ? 16u : 32u;
			if (plane == 0) {
				uint32_t nb = w / 16u;
				if (nb > 512u) {
					nb = 512u;
				}
				for (uint32_t b = 0; b < nb; b++) {
					uint32_t x = b * 16u;
					uint32_t base = xmap[x];
					uint32_t last = xmap[x + 15u];
					if (base + load_bytes > src_w || last - base > max_span) {
						break;
					}
					uint8_t idx[16];
					for (uint32_t k = 0; k < 16u; k++) {
						idx[k] = (uint8_t)(xmap[x + k] - base);
					}
					vbase[b] = (uint16_t)base;
					vshuf[b] = vld1q_u8(idx);
					neon_blocks = b + 1u;
				}
			} else {
				uint32_t nb = w / 8u;
				if (nb > 512u) {
					nb = 512u;
				}
				for (uint32_t b = 0; b < nb; b++) {
					uint32_t x = b * 8u;
					uint32_t base = (uint32_t)xmap[x] * 2u;
					uint32_t last = (uint32_t)xmap[x + 7u] * 2u + 1u;
					if (base + load_bytes > src_w * 2u || last - base > max_span) {
						break;
					}
					uint8_t idx[16];
					for (uint32_t k = 0; k < 8u; k++) {
						uint8_t off = (uint8_t)((uint32_t)xmap[x + k] * 2u - base);
						idx[2u * k] = off;
						idx[2u * k + 1u] = (uint8_t)(off + 1u);
					}
					vbase[b] = (uint16_t)base;
					vshuf[b] = vld1q_u8(idx);
					neon_blocks = b + 1u;
				}
			}
		}
#endif
		uint32_t prev_sy = UINT32_MAX;
		const uint8_t *prev_out = NULL;
		for (uint32_t y = first / scale; y < end / scale; y++) {
			uint32_t sy = y * src_h / h;
			if (turned) {
				sy = src_h - 1 - sy;
			}
			uint8_t *out = dst + (size_t)y * dst_stride;
			if (sy == prev_sy && prev_out != NULL) {
				memcpy(out, prev_out, j->width);
				continue;
			}
			const uint8_t *row = src + (size_t)sy * stride;
			prev_sy = sy;
			prev_out = out;
			if (src_w == w && !turned) {
				if (plane == 0) {
					if (!ylut) {
						memcpy(out, row, j->width);
					} else {
#ifdef __aarch64__
						neon_apply_lut256(row, out, w, ylut, yt0, yt1, yt2, yt3);
#else
						for (uint32_t x = 0; x < w; x++) {
							out[x] = ylut[row[x]];
						}
#endif
					}
				} else {
					if (!clut) {
						memcpy(out, row, j->width);
					} else {
#ifdef __aarch64__
						neon_apply_chroma_420v(row, out, w * 2, clut);
#else
						for (uint32_t x = 0; x < w * 2; x++) {
							out[x] = clut[row[x]];
						}
#endif
					}
				}
				continue;
			}
#ifdef __aarch64__
			if (neon_blocks > 0) {
				if (plane == 0) {
					if (neon_mode == 1u) {
						if (!ylut) {
							for (uint32_t b = 0; b < neon_blocks; b++) {
								vst1q_u8(out + b * 16u, vqtbl1q_u8(vld1q_u8(row + vbase[b]), vshuf[b]));
							}
						} else {
							for (uint32_t b = 0; b < neon_blocks; b++) {
								uint8x16_t v = vqtbl1q_u8(vld1q_u8(row + vbase[b]), vshuf[b]);
								vst1q_u8(out + b * 16u, neon_lut256(v, yt0, yt1, yt2, yt3));
							}
						}
					} else {
						if (!ylut) {
							for (uint32_t b = 0; b < neon_blocks; b++) {
								uint8x16x2_t s2;
								s2.val[0] = vld1q_u8(row + vbase[b]);
								s2.val[1] = vld1q_u8(row + vbase[b] + 16u);
								vst1q_u8(out + b * 16u, vqtbl2q_u8(s2, vshuf[b]));
							}
						} else {
							for (uint32_t b = 0; b < neon_blocks; b++) {
								uint8x16x2_t s2;
								s2.val[0] = vld1q_u8(row + vbase[b]);
								s2.val[1] = vld1q_u8(row + vbase[b] + 16u);
								uint8x16_t v = vqtbl2q_u8(s2, vshuf[b]);
								vst1q_u8(out + b * 16u, neon_lut256(v, yt0, yt1, yt2, yt3));
							}
						}
					}
					for (uint32_t x = neon_blocks * 16u; x < w; x++) {
						out[x] = ylut ? ylut[row[xmap[x]]] : row[xmap[x]];
					}
				} else {
					if (neon_mode == 1u) {
						if (!clut) {
							for (uint32_t b = 0; b < neon_blocks; b++) {
								vst1q_u8(out + b * 16u, vqtbl1q_u8(vld1q_u8(row + vbase[b]), vshuf[b]));
							}
						} else {
							for (uint32_t b = 0; b < neon_blocks; b++) {
								uint8x16_t v = vqtbl1q_u8(vld1q_u8(row + vbase[b]), vshuf[b]);
								vst1q_u8(out + b * 16u, neon_chroma_420v_vec(v));
							}
						}
					} else {
						if (!clut) {
							for (uint32_t b = 0; b < neon_blocks; b++) {
								uint8x16x2_t s2;
								s2.val[0] = vld1q_u8(row + vbase[b]);
								s2.val[1] = vld1q_u8(row + vbase[b] + 16u);
								vst1q_u8(out + b * 16u, vqtbl2q_u8(s2, vshuf[b]));
							}
						} else {
							for (uint32_t b = 0; b < neon_blocks; b++) {
								uint8x16x2_t s2;
								s2.val[0] = vld1q_u8(row + vbase[b]);
								s2.val[1] = vld1q_u8(row + vbase[b] + 16u);
								uint8x16_t v = vqtbl2q_u8(s2, vshuf[b]);
								vst1q_u8(out + b * 16u, neon_chroma_420v_vec(v));
							}
						}
					}
					for (uint32_t x = neon_blocks * 8u; x < w; x++) {
						uint32_t sx = xmap[x];
						out[2u * x] = clut ? clut[row[2u * sx]] : row[2u * sx];
						out[2u * x + 1u] = clut ? clut[row[2u * sx + 1u]] : row[2u * sx + 1u];
					}
				}
				continue;
			}
#endif
			uint8_t *buf = use_line ? line : out;
			if (plane == 0) {
				if (have_xmap) {
					if (!ylut) {
						uint32_t x = 0;
						for (; x + 8 <= w; x += 8) {
							out[x] = row[xmap[x]];
							out[x + 1] = row[xmap[x + 1]];
							out[x + 2] = row[xmap[x + 2]];
							out[x + 3] = row[xmap[x + 3]];
							out[x + 4] = row[xmap[x + 4]];
							out[x + 5] = row[xmap[x + 5]];
							out[x + 6] = row[xmap[x + 6]];
							out[x + 7] = row[xmap[x + 7]];
						}
						for (; x < w; x++) {
							out[x] = row[xmap[x]];
						}
					} else {
						uint32_t x = 0;
						for (; x + 8 <= w; x += 8) {
							buf[x] = row[xmap[x]];
							buf[x + 1] = row[xmap[x + 1]];
							buf[x + 2] = row[xmap[x + 2]];
							buf[x + 3] = row[xmap[x + 3]];
							buf[x + 4] = row[xmap[x + 4]];
							buf[x + 5] = row[xmap[x + 5]];
							buf[x + 6] = row[xmap[x + 6]];
							buf[x + 7] = row[xmap[x + 7]];
						}
						for (; x < w; x++) {
							buf[x] = row[xmap[x]];
						}
#ifdef __aarch64__
						neon_apply_lut256(buf, out, w, ylut, yt0, yt1, yt2, yt3);
#else
						for (uint32_t i = 0; i < w; i++) {
							out[i] = ylut[buf[i]];
						}
#endif
					}
					continue;
				}
				for (uint32_t x = 0, sx_fp = dx / 2; x < w; x++, sx_fp += dx) {
					uint32_t sx = turned ? src_w - 1 - (sx_fp >> 16) : (sx_fp >> 16);
					unsigned v = row[sx];
					buf[x] = ylut ? ylut[v] : (uint8_t)v;
				}
			} else {
				const uint16_t *row16 = (const uint16_t *)row;
				uint16_t *buf16 = (uint16_t *)buf;
				if (have_xmap) {
					if (!clut) {
						uint16_t *out16 = (uint16_t *)out;
						uint32_t x = 0;
						for (; x + 8 <= w; x += 8) {
							out16[x] = row16[xmap[x]];
							out16[x + 1] = row16[xmap[x + 1]];
							out16[x + 2] = row16[xmap[x + 2]];
							out16[x + 3] = row16[xmap[x + 3]];
							out16[x + 4] = row16[xmap[x + 4]];
							out16[x + 5] = row16[xmap[x + 5]];
							out16[x + 6] = row16[xmap[x + 6]];
							out16[x + 7] = row16[xmap[x + 7]];
						}
						for (; x < w; x++) {
							out16[x] = row16[xmap[x]];
						}
					} else {
						uint32_t x = 0;
						for (; x + 8 <= w; x += 8) {
							buf16[x] = row16[xmap[x]];
							buf16[x + 1] = row16[xmap[x + 1]];
							buf16[x + 2] = row16[xmap[x + 2]];
							buf16[x + 3] = row16[xmap[x + 3]];
							buf16[x + 4] = row16[xmap[x + 4]];
							buf16[x + 5] = row16[xmap[x + 5]];
							buf16[x + 6] = row16[xmap[x + 6]];
							buf16[x + 7] = row16[xmap[x + 7]];
						}
						for (; x < w; x++) {
							buf16[x] = row16[xmap[x]];
						}
#ifdef __aarch64__
						neon_apply_chroma_420v(buf, out, w * 2, clut);
#else
						for (uint32_t i = 0; i < w * 2; i++) {
							out[i] = clut[buf[i]];
						}
#endif
					}
					continue;
				}
				for (uint32_t x = 0, sx_fp = dx / 2; x < w; x++, sx_fp += dx) {
					uint32_t sx = turned ? src_w - 1 - (sx_fp >> 16) : (sx_fp >> 16);
					if (clut) {
						buf[2 * x] = clut[row[sx * 2]];
						buf[2 * x + 1] = clut[row[sx * 2 + 1]];
					} else {
						buf16[x] = row16[sx];
					}
				}
			}
			if (use_line) {
				memcpy(out, buf, j->width);
			}
		}
	}
}

/*
 * An HDR picture (P010) of another: what is left of the zoom and the shape cut out of its middle, turned if the sensor is. Which
 * sample goes where along a row is reckoned once, sixteen bytes of the row at a time as one look into a table; the rows are for
 * several processors. (One, sample by sample, took 26 to 32 ms for one of 4K: a movie of the 3x lens, which has to be made
 * larger, came down to 14 pictures a second.)
 */
#define WIDE_PIECES 4u
struct wide_block {
	uint32_t from;          /* where in the source's row its bytes are ... */
	uint8_t which[16];      /* ... and which of the thirty-two from there on */
};
struct wide_job {
	struct wide_plane {
		uint8_t *to;
		const uint8_t *from;
		size_t stride, from_stride;
		uint32_t rows, columns, src_w, src_h, x0, y0, unit;
		struct wide_block *blocks;      /* NULL: a plain copy of each row, or sample by sample */
	} plane[2];
	uint32_t step;
	bool turned;
	volatile uint32_t done;
};

static inline uint32_t
wide_column(const struct wide_job *j, const struct wide_plane *p, uint32_t x)
{
	uint32_t sx = p->x0 + (uint32_t)(((uint64_t)x * j->step + j->step / 2) >> 16);

	sx = sx < p->src_w ? sx : p->src_w - 1;
	return j->turned ? p->src_w - 1 - sx : sx;
}

static void
wide_piece(void *context, size_t piece)
{
	struct wide_job *j = context;

	for (unsigned k = 0; k < 2; k++) {
		const struct wide_plane *p = &j->plane[k];
		const uint32_t end = (uint32_t)(p->rows * (piece + 1) / WIDE_PIECES);
		const uint8_t *last = NULL;

		for (uint32_t y = (uint32_t)(p->rows * piece / WIDE_PIECES); y < end; y++) {
			uint32_t sy = p->y0 + (uint32_t)(((uint64_t)y * j->step + j->step / 2) >> 16), x = 0;

			sy = sy < p->src_h ? sy : p->src_h - 1;
			const uint8_t *row = p->from + (size_t)(j->turned ? p->src_h - 1 - sy : sy) * p->from_stride;
			uint8_t *line = p->to + y * p->stride;

			if (j->step == 65536 && !j->turned) {
				memcpy(line, row + (size_t)p->x0 * p->unit, (size_t)p->columns * p->unit);
				continue;
			}
			if (row == last) {
				memcpy(line, line - p->stride, (size_t)p->columns * p->unit);
				continue;
			}
			last = row;
#ifdef __aarch64__
			if (p->blocks != NULL) {
				const uint32_t each = 16 / p->unit;

				for (; x + each <= p->columns; x += each) {
					const struct wide_block *b = &p->blocks[x / each];

					vst1q_u8(line + (size_t)x * p->unit, vqtbl2q_u8(vld1q_u8_x2(row + b->from), vld1q_u8(b->which)));
				}
			}
#endif
			for (; x < p->columns; x++) {
				const uint32_t sx = wide_column(j, p, x);

				if (p->unit == 4) {
					((uint32_t *)line)[x] = ((const uint32_t *)row)[sx];
				} else {
					((uint16_t *)line)[x] = ((const uint16_t *)row)[sx];
				}
			}
		}
	}
	__atomic_fetch_add(&j->done, 1, __ATOMIC_RELEASE);
}

/* The looks for one plane's row, false where sixteen bytes made come from further apart than thirty-two. */
static bool
wide_blocks(const struct wide_job *j, const struct wide_plane *p, struct wide_block *b)
{
	const uint32_t each = 16 / p->unit, bytes = p->src_w * p->unit;

	if (bytes < 32) {
		return false;
	}
	for (uint32_t x = 0; x + each <= p->columns; x += each, b++) {
		uint32_t first = UINT32_MAX;

		for (uint32_t i = 0; i < each; i++) {
			const uint32_t at = wide_column(j, p, x + i) * p->unit;

			first = at < first ? at : first;
		}
		b->from = first + 32 <= bytes ? first : bytes - 32;
		for (uint32_t i = 0; i < 16; i++) {
			const uint32_t at = wide_column(j, p, x + i / p->unit) * p->unit + i % p->unit - b->from;

			if (at >= 32) {
				return false;
			}
			b->which[i] = (uint8_t)at;
		}
	}
	return true;
}

static void
render_p010(CVPixelBufferRef pb, const struct hakios_camera_frame *f, const uint8_t *from, const struct isp *isp)
{
	const uint32_t w = (uint32_t)CVPixelBufferGetWidth(pb), h = (uint32_t)CVPixelBufferGetHeight(pb);
	const float zoom = fmaxf(1, isp->zoom), cover = fminf((float)f->preview_width / w, (float)f->preview_height / h) / zoom;
	const float cw = w * cover, ch = h * cover;
	struct wide_job j = { .step = (uint32_t)(cover * 65536 + 0.5f), .turned = isp->turned };
	struct wide_block *blocks = malloc(2 * (w / 8 + 1) * sizeof(*blocks));

	for (unsigned k = 0; k < 2; k++) {
		struct wide_plane *p = &j.plane[k];

		*p = (struct wide_plane){ .to = CVPixelBufferGetBaseAddressOfPlane(pb, k), .stride = CVPixelBufferGetBytesPerRowOfPlane(pb, k),
		    .from = from + (k ? (size_t)f->preview_stride * f->preview_height : 0), .from_stride = f->preview_stride,
		    .rows = h >> k, .columns = w >> k, .src_w = f->preview_width >> k, .src_h = f->preview_height >> k,
		    .x0 = (uint32_t)((f->preview_width - cw) / 2) >> k, .y0 = (uint32_t)((f->preview_height - ch) / 2) >> k, .unit = 2u << k };
		if (blocks != NULL && wide_blocks(&j, p, blocks + k * (w / 8 + 1))) {
			p->blocks = blocks + k * (w / 8 + 1);
		}
	}
	dispatch_apply_f(WIDE_PIECES, dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), &j, wide_piece);
	/* (the pieces' writes before those of whoever reads the picture next: see render_job's) */
	while (__atomic_load_n(&j.done, __ATOMIC_ACQUIRE) < WIDE_PIECES) {
		usleep(100);
	}
	free(blocks);
}

static void
letterbox_preview(const struct render_job *j, uint32_t first, uint32_t end)
{
	uint8_t source[8192];
	/* After the 90-degree rotation, Photo's visible window is between panel rows 360 and 1847. */
	const uint32_t panel_width = 1080, panel_height = 2412, top = 360, bottom = 1847;
	uint32_t picture = (uint32_t)((uint64_t)j->width * j->width * panel_width / ((uint64_t)j->height * panel_height)) & ~3u;
	uint32_t window = (j->width * (bottom - top) / panel_height) & ~3u;
	if (picture > window) {
		picture = window;
	}
	if (picture < 4 || picture >= j->width) {
		return;
	}
	uint32_t center = j->width * (top + bottom) / (2 * panel_height);
	uint32_t left = (center - picture / 2) & ~1u;
	uint32_t right = j->width - left - picture;
	for (unsigned plane = 0; plane < 2; plane++) {
		uint32_t group = 1u << plane;
		uint32_t step = (j->width << 16) / picture;
		uint8_t black = plane ? 128 : j->format == PF_420V ? 16 : 0;
		uint8_t *base = CVPixelBufferGetBaseAddressOfPlane(j->pb, plane);
		size_t stride = CVPixelBufferGetBytesPerRowOfPlane(j->pb, plane);
		for (uint32_t y = first / group; y < end / group; y++) {
			uint8_t *row = base + (size_t)y * stride;
			memcpy(source, row, j->width);
			memset(row, black, left);
			memset(row + left + picture, black, right);
			for (uint32_t x = 0, pos = step / 2; x < picture; x += group, pos += step) {
				uint32_t from = (pos >> 16) * group;
				memcpy(row + left + x, source + from, group);
			}
		}
	}
}

static void
render_piece(void *context, size_t i)
{
	struct render_job *j = context;
	uint32_t rows = (j->height + j->pieces - 1) / j->pieces, first = (uint32_t)i * rows, end = first + rows;

	first &= ~1u;
	end = i + 1 == j->pieces ? j->height : end & ~1u;
	if (j->preview) {
		render_preview(j, j->preview, first, end);
	} else if (j->format == PF_BGRA) {
		isp_render_bgra(j->isp, j->f, j->raw, CVPixelBufferGetBaseAddress(j->pb), CVPixelBufferGetBytesPerRow(j->pb), j->width,
		    j->height, first, end);
	} else if (j->still) {
		isp_render_still_nv12(j->isp, j->f, j->raw, CVPixelBufferGetBaseAddressOfPlane(j->pb, 0),
		    CVPixelBufferGetBytesPerRowOfPlane(j->pb, 0), CVPixelBufferGetBaseAddressOfPlane(j->pb, 1),
		    CVPixelBufferGetBytesPerRowOfPlane(j->pb, 1), j->width, j->height, first, end, j->format == PF_420V);
	} else if (j->shadow_y != NULL) {
		isp_render_nv12(j->isp, j->f, j->raw, j->shadow_y, j->width, j->shadow_uv, j->width,
		    j->width, j->height, first, end, j->format == PF_420V);
		uint8_t *dy = CVPixelBufferGetBaseAddressOfPlane(j->pb, 0);
		size_t dys = CVPixelBufferGetBytesPerRowOfPlane(j->pb, 0);
		for (uint32_t row = first; row < end && row < j->height; row++) {
			memcpy(dy + (size_t)row * dys, j->shadow_y + (size_t)row * j->width, j->width);
		}
		uint8_t *duv = CVPixelBufferGetBaseAddressOfPlane(j->pb, 1);
		size_t duvs = CVPixelBufferGetBytesPerRowOfPlane(j->pb, 1);
		for (uint32_t row = first / 2; row < end / 2 && row < j->height / 2; row++) {
			memcpy(duv + (size_t)row * duvs, j->shadow_uv + (size_t)row * j->width, j->width);
		}
	} else {
		isp_render_nv12(j->isp, j->f, j->raw, CVPixelBufferGetBaseAddressOfPlane(j->pb, 0), CVPixelBufferGetBytesPerRowOfPlane(j->pb, 0),
		    CVPixelBufferGetBaseAddressOfPlane(j->pb, 1), CVPixelBufferGetBytesPerRowOfPlane(j->pb, 1), j->width, j->height, first, end,
		    j->format == PF_420V);
	}
	if (j->letterbox) {
		letterbox_preview(j, first, end);
	}
	__atomic_fetch_add(&j->done, 1, __ATOMIC_RELEASE);
}

static CVPixelBufferRef
output_buffer(struct output *out)
{
	CVPixelBufferPoolRef pool = NULL;
	CVPixelBufferRef pb = NULL;
	CFTypeRef value = out->config != NULL ? CFDictionaryGetValue(out->config, CFSTR("BufferPool")) : NULL;

	/*
	 * The graph makes the pool itself and hands it over in the output's configuration
	 * (kFigCaptureStreamVideoOutputConfigurationKey_BufferPool), sized and laid out as the node
	 * behind the output wants it (an IOSurface each, extra rows at the bottom where a scaler wants
	 * them, as few buffers as the node holds at once) -- there is nothing for this side to choose,
	 * and a buffer of our own making is not one the graph would take. The configuration carries no
	 * width or height: the pool's buffers have them.
	 */
	if (value != NULL && CFGetTypeID(value) == CVPixelBufferPoolGetTypeID()) {
		pool = (CVPixelBufferPoolRef)value;
	}
	if (pool == NULL) {
		if (strcmp(out->name, "StillImage") == 0) {
			int64_t w = 4032, h = 3024, pf = PF_420F;
			if (out->config != NULL) {
				CFTypeRef v;
				if ((v = CFDictionaryGetValue(out->config, CFSTR("Width"))) != NULL && CFGetTypeID(v) == CFNumberGetTypeID()) {
					CFNumberGetValue(v, kCFNumberSInt64Type, &w);
				}
				if ((v = CFDictionaryGetValue(out->config, CFSTR("Height"))) != NULL && CFGetTypeID(v) == CFNumberGetTypeID()) {
					CFNumberGetValue(v, kCFNumberSInt64Type, &h);
				}
				if ((v = CFDictionaryGetValue(out->config, CFSTR("PixelFormat"))) != NULL && CFGetTypeID(v) == CFNumberGetTypeID()) {
					CFNumberGetValue(v, kCFNumberSInt64Type, &pf);
				}
			}
			CFDictionaryRef empty = CFDictionaryCreate(NULL, NULL, NULL, 0,
			    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
			const void *ak[1] = { kCVPixelBufferIOSurfacePropertiesKey };
			const void *av[1] = { empty };
			CFDictionaryRef attrs = CFDictionaryCreate(NULL, ak, av, 1,
			    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
			CVReturn rc = CVPixelBufferCreate(NULL, (size_t)w, (size_t)h, (OSType)pf, attrs, &pb);
			CFRelease(attrs);
			CFRelease(empty);
			if (!out->said_shape) {
				out->said_shape = true;
				say("StillImage: no graph pool, allocated %lldx%lld %c%c%c%c IOSurface buffer (rc=%d)",
				    (long long)w, (long long)h, (int)((pf >> 24) & 255), (int)((pf >> 16) & 255),
				    (int)((pf >> 8) & 255), (int)(pf & 255), (int)rc);
			}
			return rc == kCVReturnSuccess ? pb : NULL;
		}
		if (!out->said_shape) {
			out->said_shape = true;
			say("%s: no pool of the graph's in the configuration: no pictures", out->name);
		}
		return NULL;
	}
	if (out->most != 0) {
		/*
		 * Portrait's blur waits for the GPU several times a picture. What it does not keep up with waited in a row without
		 * an end, 2.5 MB each and 7 more for the GPU's copy, until the memory was gone: past `most' a picture is left out, as
		 * an iPhone's ISP leaves it out for want of a buffer.
		 *
		 * And they are not the graph's own: it has five in all, counted for an ISP that holds on to one or two, and the
		 * blur draws into the same ones. With OFFERS and HELD of them here it found one now and then; once it had not, there
		 * was none ever again, and the viewfinder stood still (a light chosen, and nobody there when Camera was opened).
		 */
		if (out->own_like != pool) {
			CVPixelBufferPoolRelease(out->own);
			CVPixelBufferPoolRelease(out->own_like);
			out->own = NULL;
			out->own_like = CVPixelBufferPoolRetain(pool);
			(void)CVPixelBufferPoolCreate(NULL, CVPixelBufferPoolGetAttributes(pool), CVPixelBufferPoolGetPixelBufferAttributes(pool),
			    &out->own);
		}
		pool = out->own != NULL ? out->own : pool;

		CFNumberRef most = number_i(out->most);
		const void *key[] = { kCVPixelBufferPoolAllocationThresholdKey }, *is[] = { most };
		CFDictionaryRef limit = CFDictionaryCreate(NULL, key, is, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);

		if (CVPixelBufferPoolCreatePixelBufferWithAuxAttributes(NULL, pool, limit, &pb) != kCVReturnSuccess) {
			pb = NULL;
			out->refused++;
		}
		CFRelease(limit);
		CFRelease(most);
		return pb;
	}
	for (unsigned i = 0; CVPixelBufferPoolCreatePixelBuffer(NULL, pool, &pb) != kCVReturnSuccess && i < HELD; i++) {
		/* a pool that will not grow that far: the oldest picture kept is the one to have */
		unsigned oldest = (out->held_next + i) % HELD;

		if (out->held[oldest] != NULL) {
			CVPixelBufferRelease(out->held[oldest]);
			out->held[oldest] = NULL;
		}
		if (!out->said_pool) {
			out->said_pool = true;
			say("%s: the graph's pool will not grow by %u: fewer pictures kept", out->name, HELD);
		}
	}
	if (pb == NULL) {
		/*
		 * The preview pool holds one buffer (MinimumBufferCount 1): while the graph still has it,
		 * there is none to be had, and this frame is not given out. Said at most every 300th frame.
		 */
		if (out->refused++ % 300 == 0) {
			say("%s: the graph's pool has no buffer to spare (%llu frames so)", out->name,
			    (unsigned long long)out->refused);
		}
		return NULL;
	}
	return pb;
}

typedef void (^pixel_buffer_handler)(CVPixelBufferRef, CMTime);

static void
let_go(struct output *out)
{
	out->video_range = false;
	out->last_w = 0;
	out->last_h = 0;
	for (unsigned i = 0; i < HELD; i++) {
		if (out->held[i] != NULL) {
			CVPixelBufferRelease(out->held[i]);
			out->held[i] = NULL;
		}
	}
	CVPixelBufferPoolRelease(out->own);
	CVPixelBufferPoolRelease(out->own_like);
	out->own = out->own_like = NULL;
}

static void
md_put(CFMutableDictionaryRef m, int key, CFTypeRef value)
{
	if (md_key[key] != NULL && value != NULL) {
		CFDictionarySetValue(m, md_key[key], value);
	}
	if (value != NULL) {
		CFRelease(value);
	}
}

/* the focal length of a sensor's lens for a picture as wide as its usual mode is: 23, 14, 77 and 26 mm of a small-picture camera
 * (the ultra-wide's by its picture against the main one's: 1.775 times as wide) */
static float
lens_focal(const struct hakios_camera_frame *f)
{
	return f->sensor == f->darwin_front ? 0.751f : f->sensor == sensor_uw ? 0.383f : f->sensor == sensor_tele ? 2.110f : 0.679f;
}

static CFDictionaryRef
rect_dict(double x, double y, double w, double h)
{
	CFMutableDictionaryRef d = (CFMutableDictionaryRef)new_dict();

	put(d, "X", number_f(x));
	put(d, "Y", number_f(y));
	put(d, "Width", number_f(w));
	put(d, "Height", number_f(h));
	return d;
}

static uint64_t
ticks_of_ns(uint64_t ns)
{
	static mach_timebase_info_data_t base;

	if (base.denom == 0) {
		mach_timebase_info(&base);
	}
	return ns * base.denom / base.numer;
}

/*
 * What a picture's motion is known by: the phone's while it was exposed, how long its rows were read one after another,
 * which part of the sensor's frame it is and how long the lens is in its pixels. The graph takes a frame's time for the
 * end of its first row; ours is the last row's (the frame done), and the motion's times are moved on by the readout to go
 * with it.
 */
static void
motion_metadata(CFMutableDictionaryRef m, int output, const struct output *out, CVPixelBufferRef pb, const struct hakios_camera_frame *f)
{
	const uint64_t readout = (uint64_t)f->height * f->line_ns, exposure = (uint64_t)f->exposure_lines * f->line_ns;
	const double width = (double)CVPixelBufferGetWidth(pb), height = (double)CVPixelBufferGetHeight(pb);
	/* its pixels for one of the frame's */
	const double much = fmax(width / f->width, height / f->height) * fmaxf(1, out->cut);
	const double w = fmin(f->width, width / much), h = fmin(f->height, height / much);
	/* (turned by us, its first row is the last that was read: as if all were read at once, in the middle) */
	const bool turned = f->upside_down == 1;
	const int64_t skew = turned ? 0 : (int64_t)(readout / 1000);

	if (much <= 0 || f->line_ns == 0) {
		return;
	}
	md_put(m, MD_MOTION, hakios_motion_copy(output, f->time - ticks_of_ns(readout + exposure), f->time - ticks_of_ns(exposure / 2),
	    ticks_of_ns(turned ? readout / 2 : readout), __atomic_load_n(&steadied, __ATOMIC_ACQUIRE)));
	md_put(m, MD_ROWS_SKEW, number_i(skew));
	md_put(m, MD_FRAME_SKEW, number_i((int64_t)(skew * h / f->height)));
	md_put(m, MD_RAW_WIDTH, number_i(f->width));
	md_put(m, MD_RAW_HEIGHT, number_i(f->height));
	md_put(m, MD_RAW_CROP, rect_dict((f->width - w) / 2, (f->height - h) / 2, w, h));
	md_put(m, MD_READOUT, rect_dict(0, 0, f->width, f->height));
	md_put(m, MD_QUADRA, number_i(1));
	md_put(m, MD_LENS, number_f(lens_focal(f) * (f->full_width != 0 && f->area_width != 0 ?
	    (double)f->full_width / f->area_width : 1) * f->width * much));
}

/* the frame's metadata, as H10ISP's stream gives them (see md_names) */
static CFDictionaryRef
frame_metadata(const struct isp *isp, const struct hakios_camera_frame *f, const struct isp_stats *st, CFStringRef port,
    bool ae_locked, bool af_locked, bool focusing, struct exposure_bias bias, float reported_zoom)
{
	CFMutableDictionaryRef m;
	double exposure = f->exposure_lines * (double)f->line_ns / 1e9, analog = f->gain_unity ? (double)f->gain / f->gain_unity : 1;
	double total = analog * isp->digital, fps = f->frame_lines && f->line_ns ? 1e9 / ((double)f->frame_lines * f->line_ns) : 30;
	/* (green's level for a second at 1x, a quarter of it: a room's 70 or so, daylight's tens of thousands) */
	double lux = exposure > 0 && total > 0 ? st->mean[1] / (exposure * total) / 4 : 0;

	if (md_attachment == NULL) {
		return NULL;
	}
	m = (CFMutableDictionaryRef)new_dict();
	md_put(m, MD_PORT, CFRetain(port));
	md_put(m, MD_PTS, CMTimeCopyAsDictionary(CMClockMakeHostTimeFromSystemUnits(f->time), NULL));
	md_put(m, MD_EXPOSURE, number_f(exposure));
	md_put(m, MD_AGC, number_i((int64_t)(analog * 256 + 0.5)));
	md_put(m, MD_ISP_DGAIN, number_i((int64_t)(isp->digital * 256 + 0.5)));
	md_put(m, MD_ISP_DGAIN_RANGE, number_f(1));     /* (Portrait's blur has no gain to go by without it) */
	md_put(m, MD_SENSOR_DGAIN, number_i(256));
	md_put(m, MD_ISO_BASE, number_f(32));
	md_put(m, MD_FRAME_RATE, number_f(fps));
	md_put(m, MD_LUX, number_i((int64_t)(lux + 0.5)));
	md_put(m, MD_SNR, number_f(40 - 10 * log10(total < 1 ? 1 : total)));
	/* 2 while it looks for the focus, 4 once the lens has settled: until then iOS has no portrait ("Unsupported"), nor takes the
	 * focus for stable (-[BWFigVideoCaptureDevice _focusIsStable:]). */
	md_put(m, MD_AF_STATUS, number_i(f->focus == HAKIOS_CAMERA_NO_FOCUS ? 0 : focusing ? 2 : 4));
	md_put(m, MD_FOCUSING, number_i(0));
	/* (in centimetres, 150 the most: Portrait says "Move farther away" by it, under 21) */
	const double metres = focus_metres(f);
	md_put(m, MD_FOCUS_DISTANCE, number_f(metres > 0 && metres < 1.5 ? 100 * metres : 150));
	md_put(m, MD_FOCUS_AT, number_i(f->focus == HAKIOS_CAMERA_NO_FOCUS ? 0 : f->focus * 255 / 1023));     /* (of 255) */
	/*
	 * Whether the lens is at rest and how sharp it is there: without both, iOS (_FigImageControl_Focus) never takes a focus it
	 * asked for as done, and every tap after a session's first waits for that for good. A photograph's sharpest picture is
	 * chosen by the second (-[BWStillImageTimeMachine copyBestFrame]).
	 */
	CFNumberRef sharpness = number_i((int64_t)(focus_sharpness * 100000));
	md_put(m, MD_AF_STABLE, CFRetain(focusing ? kCFBooleanFalse : kCFBooleanTrue));
	md_put(m, MD_FOCUS_PEAKS, CFArrayCreate(NULL, (const void **)&sharpness, 1, &kCFTypeArrayCallBacks));
	CFRelease(sharpness);
	if (focus_done.focus != 0) {
		md_put(m, MD_FOCUS_ID, number_i(focus_done.focus));
	}
	if (focus_done.manual != 0) {
		md_put(m, MD_MANUAL_FOCUS_ID, number_i(focus_done.manual));
	}
	md_put(m, MD_AE_STABLE, CFRetain(ae_locked || !isp->asked ? kCFBooleanTrue : kCFBooleanFalse));
	md_put(m, MD_AE_LOCKED, CFRetain(ae_locked ? kCFBooleanTrue : kCFBooleanFalse));
	md_put(m, MD_EXPOSURE_BIAS, number_i(bias.gain));
	if (bias.command_id != 0) {
		md_put(m, MD_EXPOSURE_BIAS_ID, number_i(bias.command_id));
	}
	md_put(m, MD_AWB_STABLE, CFRetain(isp->wb_locked || isp->wb_settled ? kCFBooleanTrue : kCFBooleanFalse));
	md_put(m, MD_AWB_LOCKED, CFRetain(isp->wb_locked ? kCFBooleanTrue : kCFBooleanFalse));
	md_put(m, MD_AF_LOCKED, CFRetain(af_locked ? kCFBooleanTrue : kCFBooleanFalse));
	/*
	 * The zoom the picture was made with: the source node takes it for what the ISP applied
	 * (-[BWMultiStreamCameraSourceNode _ispAppliedZoomFactorFromSampleBufferMetadataDictionary:outputIndex:])
	 * and would make up the rest of what was asked for itself; without it, a zoomed preview stood still.
	 */
	md_put(m, MD_ZOOM, number_f(reported_zoom));
	return m;
}

/* a locked buffer's planes, as render_piece() writes them: each there, with the rows and the bytes of a row drawn */
static bool
planes_drawable(CVPixelBufferRef pb, uint32_t pf, uint32_t width, uint32_t height)
{
	if (pf == PF_BGRA) {
		return CVPixelBufferGetBaseAddress(pb) != NULL && CVPixelBufferGetBytesPerRow(pb) >= 4 * (size_t)width;
	}
	return CVPixelBufferGetPlaneCount(pb) >= 2 && CVPixelBufferGetBaseAddressOfPlane(pb, 0) != NULL &&
	    CVPixelBufferGetBaseAddressOfPlane(pb, 1) != NULL && CVPixelBufferGetBytesPerRowOfPlane(pb, 0) >= (size_t)width << (pf == PF_X420) &&
	    CVPixelBufferGetBytesPerRowOfPlane(pb, 1) >= ((size_t)width + 1) / 2 * 2 << (pf == PF_X420) && CVPixelBufferGetHeightOfPlane(pb, 0) >= height &&
	    CVPixelBufferGetHeightOfPlane(pb, 1) >= ((size_t)height + 1) / 2;
}

static int
output_number(const struct output *out)
{
	for (int i = 0; i < OUTPUTS; i++) {
		if (strcmp(out->name, output_names[i]) == 0) {
			return i;
		}
	}
	return 0;
}

/*
 * From one lens of the back to the next (camera_blend.c): the last pictures of the old one, and since when the new one's come.
 * The frames' thread alone has to do with it. Which picture is how long: a lens's length and the zoom it is cut at, so that a
 * thing at some place in a picture of 1 is twice as far from the middle in one of 2.
 */
#define MIX_NS          500000000.0     /* the new lens's light and place are its own after this */
#define MIX_OVER_NS     170000000.0     /* the old picture is gone after this */
#define MIX_MARGIN      1.12f           /* that much more is cut of the new lens meanwhile, for its picture to be moved in */
static struct {
	bool on, found;
	CVPixelBufferRef last[OUTPUTS];
	float last_long;                /* the old pictures', had nothing been left to the graph ... */
	float last_left[OUTPUTS];       /* ... and what was */
	uint64_t since;                 /* the first new frame's time */
	uint32_t sensor;
	struct blend_place place;       /* in the first new picture, cut at place_cut */
	float place_cut, place_left;    /* ... beside an old one with that left */
	float shown;                    /* the cut wanted for the zoom there is now */
	float crop_was, crop;           /* what the graph takes of the old and of this picture: its zoom, where the frame's is behind */
	unsigned given;
	double worst_ms;
} mix;

static float
lens_length(const struct hakios_camera_frame *f)
{
	const float mode = f->full_width != 0 && f->area_width != 0 ? (float)f->full_width / f->area_width : 1;

	return lens_focal(f) * mode * lens_longer[f->sensor == sensor_uw ? 1 : f->sensor == sensor_tele ? 2 : 0];
}

/*
 * The part of the lens's own picture for a zoom as the application has it (1: the main lens's whole; with the ultra-wide beside
 * it, that one's whole, and 1.92896 where the main one takes over: there both have to show the same).
 */
static float
lens_cut(const struct hakios_camera_frame *f, float shown, bool beside)
{
	if (f->sensor == sensor_tele && sensor_tele != HAKIOS_CAMERA_NONE) {
		return tele_zoom(f, shown);
	}
	if (beside && f->sensor == sensor_uw && sensor_uw != HAKIOS_CAMERA_NONE) {
		struct hakios_camera_frame main_one = { .sensor = f->darwin_back, .darwin_front = f->darwin_front };

		return fmaxf(1, powf(shown, logf(lens_length(&main_one) / lens_length(f)) / logf(1.92896f)));
	}
	return shown;
}

static void
mix_end(void)
{
	for (int i = 0; i < OUTPUTS; i++) {
		if (mix.last[i] != NULL) {
			CVPixelBufferRelease(mix.last[i]);
			mix.last[i] = NULL;
		}
	}
	if (mix.on && mix.given != 0) {
		say("from lens to lens: %u pictures, the slowest %.1f ms", mix.given, mix.worst_ms);
	}
	mix.on = false;
}

static double
mix_ns(uint64_t from, uint64_t to)
{
	static mach_timebase_info_data_t tb;

	if (tb.denom == 0) {
		mach_timebase_info(&tb);
	}
	return to > from ? (double)(to - from) * tb.numer / tb.denom : 0;
}

/* The first frame of another lens: `was' the stream the last pictures went to, of a length. */
static void
mix_begin(struct stream *was, const struct hakios_camera_frame *f, float last_long, float last_crop)
{
	mix_end();
	mix.crop_was = last_crop;
	pthread_mutex_lock(&was->lock);
	for (int i = 0; i < OUTPUTS; i++) {
		CVPixelBufferRef pb = was->out[i].held[(was->out[i].held_next + HELD - 1) % HELD];

		if (pb != NULL) {
			mix.last[i] = CVPixelBufferRetain(pb);
			mix.last_left[i] = fmaxf(1, was->out[i].left);
			mix.on = true;
		}
	}
	pthread_mutex_unlock(&was->lock);
	mix.found = false;
	mix.given = 0;
	mix.worst_ms = 0;
	mix.since = f->time;
	mix.sensor = f->sensor;
	mix.last_long = last_long;
}

static struct blend_picture
mix_picture(CVPixelBufferRef pb)
{
	return (struct blend_picture){ .luma = CVPixelBufferGetBaseAddressOfPlane(pb, 0), .chroma = CVPixelBufferGetBaseAddressOfPlane(pb, 1),
	    .width = (uint32_t)CVPixelBufferGetWidth(pb), .height = (uint32_t)CVPixelBufferGetHeight(pb),
	    .luma_stride = (uint32_t)CVPixelBufferGetBytesPerRowOfPlane(pb, 0),
	    .chroma_stride = (uint32_t)CVPixelBufferGetBytesPerRowOfPlane(pb, 1), .wide = CVPixelBufferGetPixelFormatType(pb) == PF_X420 };
}

static void
mix_at_once(size_t n, void *context, void (*piece)(void *, size_t))
{
	dispatch_apply_f(n, dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), context, piece);
}

/* Where the old picture lies in the first new one, cut at `cut'; and with it how long the lenses are against one another. */
static void
mix_find(const struct blend_picture *from, const struct blend_picture *to, const struct hakios_camera_frame *f, float cut, float left)
{
	const float reckoned = lens_length(f) * cut / (mix.last_long / left);
	const uint64_t t0 = mach_absolute_time();
	const int lens = f->sensor == sensor_uw ? 1 : f->sensor == sensor_tele ? 2 : 0;

	mix.place = blend_find(from, to, reckoned, mix_at_once);
	mix.place_cut = cut;
	mix.place_left = left;
	mix.found = true;
	say("from lens to lens: the last picture is at %.3f %.3f, %.3f of its size (%.3f reckoned), alike %.2f%s, %.1f ms", mix.place.dx,
	    mix.place.dy, mix.place.scale, reckoned, mix.place.alike, mix.place.sure ? "" : ": as reckoned", mix_ns(t0, mach_absolute_time()) / 1e6);
	/* (what is near is moved, and larger for the lens that is nearer to it: only what is some way off tells the lenses' lengths) */
	if (mix.place.sure && mix.place.alike > 0.9f && lens != 0 && fabsf(mix.place.dx) < 0.03f && fabsf(mix.place.dy) < 0.03f) {
		const float seen = lens_longer[lens] * mix.place.scale / reckoned;

		lens_longer[lens] = fminf(fmaxf((lens_longer[lens] + seen) / 2, 0.85f), 1.18f);
	}
}

struct mix_job {
	const struct blend_mix *m;
	const struct blend_picture *from, *to, *made;
};
#define MIX_PIECES      16
static void
mix_piece(void *context, size_t i)
{
	const struct mix_job *j = context;
	const uint32_t each = (j->made->height / MIX_PIECES + 1) & ~1u, first = (uint32_t)i * each;

	if (first < j->made->height) {
		blend_rows(j->m, j->from, j->to, j->made, first, i == MIX_PIECES - 1 || first + each > j->made->height ? j->made->height : first + each);
	}
}

/* The new lens's picture PB as it goes over from the old one's: another buffer, or PB itself when there is none or it is over. */
static CVPixelBufferRef
mix_apply(struct output *out, CVPixelBufferRef pb, const struct hakios_camera_frame *f)
{
	const double ns = mix_ns(mix.since, f->time);
	const int number = output_number(out);
	const uint64_t t0 = mach_absolute_time();
	CVPixelBufferRef last = number < OUTPUTS ? mix.last[number] : NULL, made;

	if (!mix.on || f->sensor != mix.sensor) {
		return pb;
	}
	const float want = mix.shown, cut = out->cut > 0 ? out->cut : 1, more = want / cut;
	if (ns > MIX_NS && (more < 1.005f || ns > 2 * MIX_NS)) {
		mix_end();
		return pb;
	}
	const OSType format = CVPixelBufferGetPixelFormatType(pb);
	if (format != PF_420V && format != PF_420F && format != PF_X420) {
		return pb;
	}
	if (last != NULL && (CVPixelBufferGetWidth(last) != CVPixelBufferGetWidth(pb) || CVPixelBufferGetHeight(last) != CVPixelBufferGetHeight(pb) ||
	    CVPixelBufferGetPixelFormatType(last) != format)) {
		last = NULL;
	}
	if ((last == NULL && !mix.found) || (made = output_buffer(out)) == NULL) {
		return pb;
	}
	CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
	CVPixelBufferLockBaseAddress(made, 0);
	if (last != NULL) {
		CVPixelBufferLockBaseAddress(last, kCVPixelBufferLock_ReadOnly);
	}
	const struct blend_picture to = mix_picture(pb), into = mix_picture(made), from = last != NULL ? mix_picture(last) : to;

	if (!mix.found) {
		mix_find(&from, &to, f, cut, mix.last_left[number]);
	}
	/*
	 * Where the old picture is in this one, whose cut may be another. What was shown of it is where the picture goes on from:
	 * the zoom may have gone on further than that lens could follow (from 1x to 0.5x the application takes four frames, and
	 * the main lens has nothing wider).
	 */
	struct blend_mix m = { .place = mix.place, .light = 1, .black = format == PF_420F ? 0 : 16 };
	const float grown = cut / mix.place_cut, w = (float)fmin(1, fmax(0, 1 - ns / MIX_NS)), gone = (float)fmin(1, (ns + 33e6) / MIX_OVER_NS);

	m.place.scale *= grown * (last != NULL ? mix.last_left[number] / mix.place_left : 1);
	m.place.dx *= grown;
	m.place.dy *= grown;
	m.crop_was = mix.crop_was * (last != NULL ? mix.last_left[number] : 1);
	m.crop = mix.crop;
	m.fill = last != NULL;
	blend_ease(&m, w, last != NULL ? 1 - gone * gone * (3 - 2 * gone) : 0, more);
	if (last != NULL) {
		blend_match(&m, &from, &to);
		m.light = 1 + (m.light - 1) * w;
		m.cb *= w;
		m.cr *= w;
	}
	struct mix_job job = { &m, last != NULL ? &from : NULL, &to, &into };
	dispatch_apply_f(MIX_PIECES, dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), &job, mix_piece);
	if (last != NULL) {
		CVPixelBufferUnlockBaseAddress(last, kCVPixelBufferLock_ReadOnly);
	}
	CVPixelBufferUnlockBaseAddress(made, 0);
	CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
	CVPixelBufferRelease(pb);
	mix.given++;
	mix.worst_ms = fmax(mix.worst_ms, mix_ns(t0, mach_absolute_time()) / 1e6);
	return made;
}

static CFStringRef
depth_attachment(void)
{
	static CFStringRef name;

	if (name == NULL) {
		const CFStringRef *there = dlsym(RTLD_DEFAULT, "kFigCaptureSampleBufferAttachmentKey_DepthData");
		name = there != NULL ? *there : CFSTR("DepthData");
	}
	return name;
}

/*
 * How near each part of a picture is, with it, for Portrait: what an iPhone's ISP has of two lenses or of the front's dots
 * ("NormalizedDX", in the picture's DepthData). Called with the stream's lock held.
 */
static void
depth_attach(struct stream *s, CVPixelBufferRef pb, bool moving)
{
	if (moving) {
		hakios_depth_see(pb, hakios_motion_turn(s->camera->front));
	}
	/* (the last one again until the mask is another or the person has moved) */
	const unsigned number = hakios_depth_number();

	if (s->depth_data == NULL || s->depth_number != number || fabsf(s->depth_distance / s->person_distance - 1) > 0.01f) {
		const uint32_t width = (uint32_t)dict_number(s->depth_configuration, "OutputWidth", 320);
		const uint32_t height = (uint32_t)dict_number(s->depth_configuration, "OutputHeight", 240);
		CFMutableDictionaryRef buffer = (CFMutableDictionaryRef)new_dict();
		CVPixelBufferRef map = NULL;

		CFDictionarySetValue(buffer, kCVPixelBufferIOSurfacePropertiesKey, CFAutorelease(new_dict()));
		const CVReturn error = CVPixelBufferCreate(NULL, width, height, PF_DISPARITY, buffer, &map);
		CFRelease(buffer);
		if (map == NULL) {
			static bool said;
			if (!said) {
				said = true;
				say("depth: no buffer of %ux%u (%d)", width, height, error);
			}
			return;
		}
		hakios_depth_fill(map, s->person_distance);
		CFMutableDictionaryRef d = (CFMutableDictionaryRef)new_dict();
		put(d, "NormalizedDX", map);
		put(d, "DisparityNormalizationMultiplier", number_f(HAKIOS_DEPTH_UNIT));
		put(d, "DisparityNormalizationOffset", number_f(0));
		/* (for a photograph's: bravo_disparity_render(); the focal length in the picture's widths, a dot in millimetres) */
		put(d, "hakios.focal-length", number_f(0.5 / tan(s->camera->fov * M_PI / 360)));
		put(d, "hakios.pixel-size", number_f(s->camera->pixel_size / 1000));
		put(d, "hakios.turn", number_f(hakios_motion_turn(s->camera->front)));
		if (s->depth_data != NULL) {
			CFRelease(s->depth_data);
		}
		s->depth_data = d;
		s->depth_number = number;
		s->depth_distance = s->person_distance;
	}
	CVBufferSetAttachment(pb, depth_attachment(), s->depth_data, kCVAttachmentMode_ShouldPropagate);
	if (!moving) {
		/* (once more for inject_capture.c's ub_render(): of a camera alone CMCapture takes the other for its own) */
		CVBufferSetAttachment(pb, CFSTR("hakios.DepthData"), s->depth_data, kCVAttachmentMode_ShouldPropagate);
	}
}

/*
 * Where to focus, of the frame: where iOS says; and in Portrait on who is seen, as long as nobody has tapped (until then it asks
 * for the middle, or a face), as an iPhone does by the faces its ISP finds.
 */
static void
focus_window(const struct stream *s, float window[4])
{
	const float *w = s->af_window;
	float who[4];

	memcpy(window, w, 4 * sizeof(float));
	if (s->depth_configuration == NULL) {
		return;
	}
	/* (the picture is the frame's middle) */
	const float cut = fmaxf(1, s->out[0].cut);
	if (s->af_strict || !hakios_depth_subject(who)) {
		for (int i = 0; i < 4; i++) {
			who[i] = fminf(1, fmaxf(0, 0.5f + (w[i] - 0.5f) * cut));
		}
		hakios_depth_narrow(who);
	}
	for (int i = 0; i < 4; i++) {
		window[i] = 0.5f + (who[i] - 0.5f) / cut;
	}
}

/*
 * A picture to the graph, with what goes along with it; takes over the hold on PB. Of a photograph's zoom, still_zoom is left for
 * the graph to cut, and by still_zoomed it is cut already: the graph counts what it cuts itself to that for the photograph's EXIF.
 */
static void
hand_over(struct stream *s, struct output *out, CVPixelBufferRef pb, const struct hakios_camera_frame *f, CFDictionaryRef metadata, bool still,
    float still_zoom, float still_zoomed)
{
	if (mix.on && !still) {
		pb = mix_apply(out, pb, f);
	}
	const bool hdr = CVPixelBufferGetPixelFormatType(pb) == PF_X420;

	CVBufferSetAttachment(pb, kCVImageBufferYCbCrMatrixKey, hdr ? kCVImageBufferYCbCrMatrix_ITU_R_2020 :
	    kCVImageBufferYCbCrMatrix_ITU_R_601_4, kCVAttachmentMode_ShouldPropagate);
	CVBufferSetAttachment(pb, kCVImageBufferColorPrimariesKey, hdr ? kCVImageBufferColorPrimaries_ITU_R_2020 :
	    kCVImageBufferColorPrimaries_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
	CVBufferSetAttachment(pb, kCVImageBufferTransferFunctionKey, hdr ? kCVImageBufferTransferFunction_ITU_R_2100_HLG :
	    kCVImageBufferTransferFunction_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);

	if (s->depth_configuration != NULL && strcmp(out->name, "SecondaryScaler") != 0) {
		depth_attach(s, pb, !still);
	}
	float focus[4];
	focus_window(s, focus);
	if (metadata != NULL) {
		CFMutableDictionaryRef m = CFDictionaryCreateMutableCopy(NULL, 0, metadata);

		if (still) {
			CFNumberRef left = number_f(still_zoom);

			CVBufferSetAttachment(pb, still_zoom_attachment, left, kCVAttachmentMode_ShouldNotPropagate);
			md_put(m, MD_ZOOM, left);
			if (still_zoomed > 1) {
				md_put(m, MD_ZOOMED, number_f(still_zoomed));
			}
		} else if (out->left > 1) {
			md_put(m, MD_ZOOM, number_f(out->zoom_said));
		}
		/* (where it is focused, of the whole frame: what is as far as this Portrait leaves sharp; 1: not a face's) */
		const CGRect at = CGRectMake(focus[0], focus[1], focus[2] - focus[0], focus[3] - focus[1]);
		CFDictionaryRef region = CGRectCreateDictionaryRepresentation(at);
		md_put(m, MD_FOCUS_REGION, CFArrayCreate(NULL, (const void **)&region, 1, &kCFTypeArrayCallBacks));
		md_put(m, MD_FOCUS_REGION_TYPE, number_i(1));
		CFRelease(region);
		motion_metadata(m, output_number(out), out, pb, f);
		CVBufferSetAttachment(pb, md_attachment, m, kCVAttachmentMode_ShouldPropagate);
		CFRelease(m);
	}

	CMTime pts = CMClockMakeHostTimeFromSystemUnits(f->time);

	((pixel_buffer_handler)out->handler)(pb, pts);
	/*
	 * The moving picture's buffers are kept for HELD frames after they are given. The preview's pool
	 * would otherwise hand a buffer straight back -- the graph lets go of it as soon as it has passed
	 * it on -- while it is still on its way to the screen (the preview sink, Camera.app's image queue,
	 * the window server copying it), and the next frame drawn into it showed as bands of two frames,
	 * torn across. Kept, they make the pool take others. (One kept was not enough.)
	 */
	if (!still) {
		if (out->held[out->held_next] != NULL) {
			CVPixelBufferRelease(out->held[out->held_next]);
		}
		out->held[out->held_next] = pb;
		out->held_next = (out->held_next + 1) % HELD;
	} else {
		CVPixelBufferRelease(pb);
	}
	out->delivered++;
}

/*
 * True: a picture went to the output (no buffer free, or one of a shape this does not draw: false). Called with the
 * stream's lock held; `beside' (the photographs' thread) lets it go while the picture is drawn, for the worker's frames
 * to go on, and gives nothing if the graph stopped meanwhile.
 */
static __thread CVPixelBufferRef large_with;    /* the 24 megapixels of the photograph being given */

static bool
deliver(struct stream *s, struct output *out, const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw,
    const uint8_t *preview, bool from_icp, bool beside, CFDictionaryRef metadata)
{
	CVPixelBufferRef pb = output_buffer(out);
	uint32_t pf, width, height;

	if (pb == NULL) {
		return false;
	}
	pf = CVPixelBufferGetPixelFormatType(pb);
	out->video_range = video_format(pf);
	width = (uint32_t)CVPixelBufferGetWidth(pb);
	height = (uint32_t)CVPixelBufferGetHeight(pb);
	out->last_w = width;
	out->last_h = height;
	if (width == 0 || height == 0 || (pf != PF_420F && pf != PF_420V && pf != PF_BGRA && pf != PF_X420)) {
		if (out->delivered == 0 && out->said_shape == false) {
			out->said_shape = true;
			say("%s: %ux%u %c%c%c%c buffers are not for this ISP", out->name, width, height, pf >> 24, pf >> 16 & 255,
			    pf >> 8 & 255, pf & 255);
		}
		CVPixelBufferRelease(pb);
		return false;
	}
	/*
	 * (the planes the pieces will write, there and as large as they are drawn: a buffer that cannot be locked,
	 * or whose planes are not, would have them write through a null or short plane -- it is let go, and the frame
	 * is not given to this output)
	 */
	/* (an HDR picture is made of the IFE's own alone, and nothing else of that: until the kernel's are as this output's, none) */
	const bool hdr = pf == PF_X420;
	if (strcmp(out->name, "StillImage") == 0) {
		preview = f->preview_format != 0 ? NULL : preview;
	} else if (hdr != (f->preview_format == 1) || (hdr && preview == NULL)) {
		CVPixelBufferRelease(pb);
		return false;
	}
	bool locked = CVPixelBufferLockBaseAddress(pb, 0) == kCVReturnSuccess;

	if (!locked || !planes_drawable(pb, pf, width, height)) {
		if (!out->said_lock) {
			out->said_lock = true;
			say("%s: a %ux%u buffer %s: frames not given to it", out->name, width, height,
			    locked ? "with a plane missing or too small" : "that cannot be locked");
		}
		if (locked) {
			CVPixelBufferUnlockBaseAddress(pb, 0);
		}
		CVPixelBufferRelease(pb);
		return false;
	}

	const bool still = strcmp(out->name, "StillImage") == 0;
	/*
	 * A photograph goes out as the whole of the sensor: the graph cuts the zoom out of it itself (3088x2316 of a selfie
	 * at 1.31x). Cut here too, it was zoomed twice. What is left to cut is the zoom of the sensor in hand, none for the
	 * telephoto at 3x: hakios_camera_still_crop() gives the graph that.
	 */
	const float still_zoom = isp->zoom;
	struct isp whole;

	if (still) {
		out->cut = 1;
	}

	if (still) {
		whole = *isp;
		whole.zoom = 1;
		isp = &whole;
	}
	const bool use_preview = preview && pf != PF_BGRA && width >= 2 && height >= 2 && !(width & 1) && !(height & 1);
	/*
	 * Native BWPreviewStitcherNode now handles 4:3 portrait framing (dr=0,268 828x1106 inside 828x1792)
	 * and rotation; keep isp->fit_preview=true so we don't pre-crop to 1080/2412, and skip manual
	 * letterboxing so the image isn't double-squished vertically.
	 */
	const bool letterbox = false;
	(void)letterbox_preview;
	/* (the photographs' thread may be here for one stream while the worker is for the other: the shadow is the worker's) */
	const bool from_shadow = !still && preview_from_shadow;
	const bool sw_digital = !from_icp && !from_shadow && !preview_hw_iq && isp->digital != 1;
	uint8_t luma[256];
	static uint8_t chroma_420v[256];
	static bool chroma_420v_ready;
	if (use_preview && !from_shadow && pf == PF_420V && !chroma_420v_ready) {
		for (unsigned i = 0; i < 256; i++) {
			chroma_420v[i] = (uint8_t)(16 + (224 * i + 127) / 255);
		}
		chroma_420v_ready = true;
	}
	bool remap = use_preview && !from_shadow && (sw_digital || pf == PF_420V);
	if (remap) {
		/* the IFE's luma is gamma encoded already: the digital gain approximated in linear light */
		for (unsigned i = 0; i < sizeof(luma); i++) {
			unsigned v = i;
			if (sw_digital) {
				float y = i / 255.0f;
				float linear = y <= 0.04045f ? y / 12.92f : powf((y + 0.055f) / 1.055f, 2.4f);
				linear = fminf(1, linear * isp->digital);
				y = linear <= 0.0031308f ? 12.92f * linear : 1.055f * powf(linear, 1 / 2.4f) - 0.055f;
				v = (unsigned)(y * 255 + 0.5f);
			}
			luma[i] = pf == PF_420V ? (uint8_t)(16 + (219 * v + 127) / 255) : (uint8_t)v;
		}
	}
	uint8_t *shadow_y = NULL, *shadow_uv = NULL;
	if (!use_preview && !still && out == &s->out[0] && (pf == PF_420V || pf == PF_420F) &&
	    !(width & 1) && !(height & 1) &&
	    s->out[1].handler != NULL && s->out[1].config != NULL && s->out[1].enabled) {
		size_t need = (size_t)width * height * 3 / 2;
		if (need > cpu_shadow_cap) {
			uint8_t *nb = realloc(cpu_shadow, need);
			if (nb != NULL) {
				cpu_shadow = nb;
				cpu_shadow_cap = need;
			}
		}
		if (cpu_shadow != NULL && cpu_shadow_cap >= need) {
			shadow_y = cpu_shadow;
			shadow_uv = cpu_shadow + (size_t)width * height;
			cpu_shadow_w = width;
			cpu_shadow_h = height;
			cpu_shadow_pf = pf;
		}
	}
	struct render_job job = { .isp = isp, .f = f, .raw = raw, .pb = pb, .format = pf, .width = width, .height = height,
	    .pieces = height >= 48 ? 24 : 8, .still = still && pf != PF_BGRA, .letterbox = letterbox,
	    .preview = use_preview ? preview : NULL, .preview_luma = remap ? luma : NULL,
	    .preview_chroma = (use_preview && !from_shadow && pf == PF_420V) ? chroma_420v : NULL,
	    .shadow_y = shadow_y, .shadow_uv = shadow_uv };
	uint64_t began = mach_absolute_time();

	if (beside) {
		pthread_mutex_unlock(&s->lock);
	}
	if (hdr) {
		render_p010(pb, f, preview, isp);
	} else if (use_preview && !letterbox) {
		/*
		 * Run the NEON / memcpy IFE preview path directly on the camera worker thread to avoid
		 * 24-slice GCD wakeup & barrier stalls during video recording (especially 1080p60 / 4K30).
		 */
		render_preview(&job, job.preview, 0, job.height);
	} else {
		/* (a photograph's pieces give way to the moving picture's) */
		dispatch_apply_f(job.pieces, dispatch_get_global_queue(still ? QOS_CLASS_USER_INITIATED : QOS_CLASS_USER_INTERACTIVE, 0),
		    &job, render_piece);
		/*
		 * Under iOS 27 here the preview showed the picture in bands, the rest of each frame black, at 6.5 frames a second;
		 * with one piece the whole picture, at 0.9. The pieces now count themselves, each with a release as it ends and
		 * this thread with an acquire, and wait here if any is not done: with that the whole picture shows, at 8 a second
		 * (logs/085827-run.log in hakios-sm7325) -- and the wait was never needed, dispatch_apply_f came back with every
		 * piece done. What the bands were is then the order of the pieces' writes as the frame's next readers see them,
		 * the window server and the kernel's display reading the same pages; the release and acquire put them in order.
		 */
		for (unsigned waited = 0; __atomic_load_n(&job.done, __ATOMIC_ACQUIRE) < job.pieces && waited < 1000; waited++) {
			static int told;

			if (waited == 0 && !told) {
				told = 1;
				say("%s: dispatch_apply came back with %u of %u pieces done: the rest waited for", out->name,
				    __atomic_load_n(&job.done, __ATOMIC_ACQUIRE), job.pieces);
			}
			usleep(200);
		}
	}
	if (beside) {
		pthread_mutex_lock(&s->lock);
		if (!s->graph_running || out->handler == NULL || out->config == NULL) {
			CVPixelBufferUnlockBaseAddress(pb, 0);
			CVPixelBufferRelease(pb);
			return false;
		}
	}
	{
		static mach_timebase_info_data_t tb;
		uint64_t elapsed_ns;

		if (tb.denom == 0) {
			mach_timebase_info(&tb);
		}
		elapsed_ns = (uint64_t)((double)(mach_absolute_time() - began) * tb.numer / tb.denom);
		out->render_ns += elapsed_ns;
		out->render_count++;
		if (still) {
			say("%s: %ux%u via %s in %.0f ms", out->name, width, height,
			    !use_preview ? "CPU ISP" : from_icp ? "ICP NV12" : "native IFE NV12", (double)elapsed_ns / 1e6);
		}
	}
	if (use_preview && !hdr && out == &s->out[0] && (out->delivered == 0 || isp->exposure_bias != out->measured_bias)) {
		const uint8_t *luma_plane = CVPixelBufferGetBaseAddressOfPlane(pb, 0);
		size_t stride = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
		uint64_t sum = 0, count = 0;
		for (uint32_t y = 0; y < height; y += 32) {
			const uint8_t *row = luma_plane + (size_t)y * stride;
			for (uint32_t x = 0; x < width; x += 32) {
				sum += row[x];
				count++;
			}
		}
		out->measured_bias = isp->exposure_bias;
		say("preview output: mean Y %.1f/255 at %+.2f EV (digital gain %.2fx)", (double)sum / count,
		    isp->exposure_bias, isp->digital);
	}
	CVPixelBufferUnlockBaseAddress(pb, 0);
	if (out->delivered == 0) {
		say("%s: the first picture given (%ux%u %c%c%c%c, %s)", out->name, width, height, pf >> 24, pf >> 16 & 255,
		    pf >> 8 & 255, pf & 255, from_icp ? "ICP NV12" : use_preview ? "IFE NV12" : "CPU ISP");
	}
	if (still) {
		int number = (int)((STILL_PICTURES - s->stills_wanted % STILL_PICTURES) % STILL_PICTURES);
		CFNumberRef which = CFNumberCreate(NULL, kCFNumberIntType, &number);

		CVBufferSetAttachment(pb, still_number_attachment, which, kCVAttachmentMode_ShouldPropagate);
		CFRelease(which);
		/* (the buffers come again: the last one's is taken off) */
		if (large_with != NULL && beside && number == 0) {
			CVBufferSetAttachment(pb, HAKIOS_STILL_LARGE, large_with, kCVAttachmentMode_ShouldNotPropagate);
		} else {
			CVBufferRemoveAttachment(pb, HAKIOS_STILL_LARGE);
		}
	}
	hand_over(s, out, pb, f, metadata, still, still_zoom, isp->zoomed);
	return true;
}

/*
 * The scene's light as the cameras' tuning measures it (Qualcomm's lux index, higher is darker): about
 * 46 a doubling of exposure times gain, 197 at a 33 ms exposure and 1x -- the black level's ranges in
 * the tuning of the wide camera pair lux indexes with gains, 195-200 with 1-1.1x and 380-385 with
 * 15.9-16x, at the longest exposure a frame at 30 a second allows.
 */
static float
lux_index(const struct isp *isp, const struct hakios_camera_frame *f)
{
	double exposure = f->exposure_lines * (double)f->line_ns / 1e9 * f->gain / f->gain_unity * isp->digital * isp->headroom;

	return (float)(197 + 46 * log2(exposure > 1e-6 ? exposure / 0.0333 : 1e-6 / 0.0333));
}

/*
 * The light's colour temperature: where the white balance is on the line of the tuning's reference
 * lights; without them, guessed from how much more the blue is raised than the red, by what is typical of a phone's sensor --
 * blue's gain over red's about 0.8 in daylight (6500 K), 1.3 under a fluorescent tube (4000 K), 2 under
 * a filament lamp (2850 K) -- between those on the logarithm of the ratio, and no further.
 */
static float
colour_temperature(const struct isp *isp)
{
	static const float ratio[3] = { 0.8f, 1.3f, 2.0f }, kelvin[3] = { 6500, 4000, 2850 };
	float r = isp->wb[0] > 0 ? isp->wb[2] / isp->wb[0] : 1, cct = isp_cct(isp);

	if (cct > 0) {
		return cct;     /* (by the tuning's reference lights) */
	}

	if (r <= ratio[0]) {
		return kelvin[0];
	}
	for (int i = 1; i < 3; i++) {
		if (r <= ratio[i]) {
			float t = logf(r / ratio[i - 1]) / logf(ratio[i] / ratio[i - 1]);

			return kelvin[i - 1] + t * (kelvin[i] - kelvin[i - 1]);
		}
	}
	return kelvin[2];
}

/*
 * Focus, where the camera has a lens motor (the frames' focus is a position, not HAKIOS_CAMERA_NO_FOCUS:
 * the wide camera's): by contrast, as there is nothing else to go by -- the sensor's phase-detection
 * pixels are not read. A search climbs from where the lens is: a step of AF_STEP one way, on that way
 * while the middle of the picture gets sharper, back the other way if the first step was not, until
 * two steps in a row are less sharp than the sharpest (or the travel, AF_NEAR to AF_FAR, ends); then
 * around the sharpest in steps of AF_FINE, and there it stays. A position is measured once the frame
 * metadata confirms the lens got there and it had time to settle. The lens is only ever moved a step at a
 * time: thrown across its travel it knocked, audibly, against its stop at 0. In focus, it stays until
 * the middle's contrast or brightness changes for about half a second and stays steady for another
 * quarter second: no searching while the phone is being moved.
 * A focus asked for (a tap: AutoFocusNow, on the window AFWindowParams gave) sweeps instead: the
 * lens is walked to the nearer end of its travel, then measured towards the other in steps of
 * AF_STEP until it is past the sharpest (two steps in a row well under it), then around the sharpest
 * -- it finds what was tapped however far out of focus it was, where the climb gave up on the flat
 * of the curve.
 */
enum { AF_WATCH, AF_STEADY, AF_CLIMB, AF_SWEEP, AF_FINE_SEARCH, AF_SETTLE };
/*
 * The travel: the whole of 0..1023 (the IMX789's AK7377 codes; it focuses far at about 200 and near
 * towards 900), except on the POCO's s5khm2sd lens: 16 (off the stop at 0) to 768 (its module file's actuator region
 * goes to 700; near 1023 the PM8008i's LDO5 said over-current).
 */
static int AF_NEAR = 0, AF_FAR = 1023;
#define AF_STEP         48
#define AF_FINE         12

struct af {
	int             state;
	bool            known;          /* at has been taken from the frames */
	uint32_t        at, target;     /* confirmed position and final target */
	uint32_t        commanded;
	unsigned        waiting;        /* frame reads since a position was requested */
	bool            pending;
	int             way;            /* +1 nearer, -1 further */
	bool            turned;
	unsigned        worse;          /* steps in a row less sharp than the sharpest */
	uint32_t        start, best, fine_to;
	float           best_sharpness;
	float           sharpness, level;       /* in focus: the middle's, to watch */
	float           last_sharpness, last_level;
	uint64_t        unlike_ns, steady_ns;
	uint64_t        sequence, span_ns;      /* the last frame seen; the time since the last whole measurement */
	uint64_t        began;          /* the frame a search began at */
	bool            walk;           /* on the way to where a sweep begins: nothing to measure, longer steps */
	bool            of_preview;     /* what the last measurement was of: the IFE's picture, or the RAW10 frame */
	unsigned        steps;
	bool            now;            /* asked for: no waiting for the picture to keep still */
	bool            sweep;          /* ... and the whole travel measured */
	float           sum_sharpness, sum_level;
	unsigned        measured;
};

static void
af_go(int device, struct af *af, uint32_t target)
{
	struct hakios_camera_command c = { .command = HAKIOS_CAMERA_FOCUS };

	af->target = target < AF_NEAR ? AF_NEAR : target > AF_FAR ? AF_FAR : target;
	const uint32_t most = af->walk ? 3 * AF_STEP : AF_STEP;
	c.a = af->at < af->target ? (af->target - af->at > most ? af->at + most : af->target) :
	    (af->at - af->target > most ? af->at - most : af->target);
	af->commanded = c.a;
	af->pending = true;
	af->waiting = 0;
	af->steps++;
	af->sum_sharpness = af->sum_level = 0;
	af->measured = 0;
	(void)write(device, &c, sizeof(c));
}

static void
af_frame(int device, struct af *af, const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw,
    const uint8_t *luma, const struct hakios_camera_frame *luma_frame, const float luma_window[4], const float window[4],
    bool locked, bool requested)
{
	float level, sharpness;
	uint64_t frame_ns = (uint64_t)f->frame_lines * f->line_ns;
	unsigned needed = f->gain >= 16 * f->gain_unity ? 2 : 1;      /* (in the dark, two frames to a measurement) */

	if (f->focus == HAKIOS_CAMERA_NO_FOCUS || (luma == NULL && raw == NULL)) {
		return;
	}
	/* (by the frames' own time: some may have been missed, or not measured) */
	uint64_t passed = af->sequence != 0 && f->sequence > af->sequence ? f->sequence - af->sequence : 1;
	af->span_ns += (passed > 4 ? 4 : passed) * frame_ns;
	af->sequence = f->sequence;
	{
		const char *name = f->chip;
		bool full = strncmp(f->chip, "S5KHM2SD", sizeof(f->chip)) != 0;
		static uint32_t said_sensor = ~0u;

		if (said_sensor != f->sensor) {
			char cal[128] = "";
			size_t cal_len = sizeof(cal) - 1;
			unsigned cmin = 0, cmax = 0;

			AF_NEAR = full ? 0 : 16;
			AF_FAR = full ? 1023 : 768;
			if (full && sysctlbyname("kern.hakios.cam_af_cal", cal, &cal_len, NULL, 0) == 0 &&
			    sscanf(cal, "min=%u max=%u", &cmin, &cmax) == 2 && cmin < cmax && cmax <= 1023) {
				AF_NEAR = (int)cmin;
				AF_FAR = (int)cmax;
				say("focus: the %.12s lens (sensor %u): travel %d..%d (%s)", name[0] ? name : "unnamed",
				    f->sensor, AF_NEAR, AF_FAR, cal);
			} else {
				say("focus: the %.12s lens (sensor %u): travel %d..%d", name[0] ? name : "unnamed",
				    f->sensor, AF_NEAR, AF_FAR);
			}
			said_sensor = f->sensor;
		}
	}
	af->at = f->focus;
	if (locked) {
		af->known = false;
		af->pending = false;
		af->now = false;
		af->state = AF_WATCH;
		return;
	}
	if (!af->known || requested) {
		af->known = true;
		af->target = af->at;
		af->pending = false;
		af->sum_sharpness = af->sum_level = 0;
		af->measured = 0;
	}
	if (requested) {
		af->state = AF_STEADY;
		af->steady_ns = 0;
		af->now = true;
		af->sweep = true;
	}
	if (af->pending) {
		if (af->at != af->commanded) {
			if (++af->waiting < 5) {
				return;
			}
			say("focus: lens stayed at %u when asked for %u", af->at, af->commanded);
			af->target = af->at;
			af->state = AF_WATCH;
			af->pending = false;
			return;
		}
		af->pending = false;
		if (af->waiting == 0 && af->at == af->target) {
			return; /* give the lens a frame to settle after the move */
		}
	}
	if (af->at != af->target) {
		af_go(device, af, af->target);          /* (the next step of a longer way) */
		return;
	}
	af->walk = false;
	if (af->state == AF_WATCH && af->span_ns < 90000000 && af->sharpness > 0) {
		return;         /* (in focus: ten looks a second are enough) */
	}
	if (af->state == AF_STEADY && af->span_ns < needed * 30000000ull) {
		return;         /* (till the picture is still: at 60 frames a second as many looks as at 30) */
	}
	sharpness = luma != NULL ? isp_sharpness_preview(isp, luma_frame, luma, luma_window[0], luma_window[1],
	    luma_window[2], luma_window[3], &level) :
	    isp_sharpness(f, raw, window[0], window[1], window[2], window[3], &level);
	if (af->of_preview != (luma != NULL)) {
		/* the two measure alike, not the same: the new one's is what is watched from here */
		af->of_preview = luma != NULL;
		af->sum_sharpness = af->sum_level = 0;
		af->measured = 0;
		if (af->state == AF_WATCH && af->sharpness > 0) {
			af->sharpness = sharpness;
			af->level = level;
			return;
		}
	}
	focus_sharpness = sharpness;
	af->sum_sharpness += sharpness;
	af->sum_level += level;
	if (++af->measured < needed) {
		return;
	}
	sharpness = af->sum_sharpness / af->measured;
	level = af->sum_level / af->measured;
	af->sum_sharpness = af->sum_level = 0;
	af->measured = 0;
	const uint64_t span = af->span_ns;
	af->span_ns = 0;
	switch (af->state) {
	case AF_WATCH:
		if (af->sharpness > 0 && sharpness > af->sharpness * 0.72f && sharpness < af->sharpness * 1.6f &&
		    fabsf(level - af->level) < fmaxf(4.0f, af->level * 0.35f)) {
			af->unlike_ns = 0;
			return;
		}
		af->unlike_ns += span;
		if (af->sharpness > 0 && af->unlike_ns < 550000000) {
			return;
		}
		af->state = AF_STEADY;
		af->steady_ns = 0;
		af->last_sharpness = sharpness;
		af->last_level = level;
		return;
	case AF_STEADY:
		if (fabsf(sharpness - af->last_sharpness) < fmaxf(0.01f, 0.20f * af->last_sharpness) &&
		    fabsf(level - af->last_level) < fmaxf(3.0f, 0.15f * af->last_level)) {
			af->steady_ns += span;
		} else {
			af->steady_ns = 0;
		}
		af->last_sharpness = sharpness;
		af->last_level = level;
		if (af->steady_ns < 280000000 && !af->now) {
			return;
		}
		af->now = false;
		af->began = f->sequence;
		if (af->sweep) {
			af->sweep = false;
			af->state = AF_SWEEP;
			af->best_sharpness = -1;
			af->worse = 0;
			af->steps = 0;
			af->way = af->at - AF_NEAR < AF_FAR - af->at ? 1 : -1;
			af->walk = true;
			af_go(device, af, af->way > 0 ? AF_NEAR : AF_FAR);     /* (walked there a step at a time) */
			return;
		}
		af->state = AF_CLIMB;
		say("focus: continuous scan from %u (sharpness %.3f)", af->at, sharpness);
		af->best = af->start = af->at;
		af->best_sharpness = sharpness;
		af->way = af->at + AF_STEP > AF_FAR ? -1 : 1;
		af->turned = false;
		af->worse = 0;
		af->steps = 0;
		af_go(device, af, (uint32_t)((int)af->at + af->way * AF_STEP));
		return;
	case AF_CLIMB: {
		int next = (int)af->at + af->way * AF_STEP;
		bool end = next < AF_NEAR || next > AF_FAR;

		if (sharpness > af->best_sharpness * 1.02f) {
			af->best = af->at;
			af->best_sharpness = sharpness;
			af->worse = 0;
		} else {
			af->worse++;
		}
		if (af->worse < 2 && !end) {
			af_go(device, af, (uint32_t)next);
			return;
		}
		next = (int)af->best - af->way * AF_STEP;
		if (!af->turned && af->best == af->start && next >= AF_NEAR && next <= AF_FAR) {
			/* not sharper that way at all: the other way, from where it started */
			af->turned = true;
			af->way = -af->way;
			af->worse = 0;
			af_go(device, af, (uint32_t)next);
			return;
		}
		af->state = AF_FINE_SEARCH;
		af->fine_to = af->best + 2 * AF_FINE > AF_FAR ? AF_FAR : af->best + 2 * AF_FINE;
		af_go(device, af, af->best > 2 * AF_FINE + AF_NEAR ? af->best - 2 * AF_FINE : AF_NEAR);
		return;
	}
	case AF_SWEEP:
		say("focus: sweep: %u %.4f", af->at, sharpness);
		if (sharpness > af->best_sharpness) {
			af->best = af->at;
			af->best_sharpness = sharpness;
			af->worse = 0;
		} else if (sharpness < af->best_sharpness * 0.85f) {
			af->worse++;
		}
		if (af->worse < 2 && (int)af->at + af->way * AF_STEP >= AF_NEAR && (int)af->at + af->way * AF_STEP <= AF_FAR) {
			af_go(device, af, (uint32_t)((int)af->at + af->way * AF_STEP));
			return;
		}
		af->state = AF_FINE_SEARCH;
		af->fine_to = af->best + 2 * AF_FINE > AF_FAR ? AF_FAR : af->best + 2 * AF_FINE;
		af_go(device, af, af->best > 2 * AF_FINE + AF_NEAR ? af->best - 2 * AF_FINE : AF_NEAR);
		return;
	case AF_FINE_SEARCH:
		if (sharpness > af->best_sharpness) {
			af->best = af->at;
			af->best_sharpness = sharpness;
		}
		if (af->at + AF_FINE <= af->fine_to) {
			af_go(device, af, af->at + AF_FINE);
			return;
		}
		af->state = AF_SETTLE;
		af_go(device, af, af->best);
		return;
	case AF_SETTLE:
		af->state = AF_WATCH;
		af->sharpness = sharpness;
		af->level = level;
		af->unlike_ns = 0;
		say("focus: the lens at %u after %u moves, %.1f s (sharpness %.3f, of the %s)", af->at, af->steps,
		    (double)(f->sequence - af->began) * frame_ns / 1e9, sharpness, luma != NULL ? "preview" : "RAW10");
		return;
	}
}

/* this very module's difference from the one its tuning is for, as the kernel read it from the module (sm8450's camera) */
static void
module_lights(struct isp *isp, const char *chip)
{
	char all[200] = "", name[sizeof(((struct hakios_camera_frame *)0)->chip) + 1] = "";
	size_t length = sizeof(all) - 1;
	unsigned v[4];

	if (sysctlbyname("kern.hakios.cam_module_light", all, &length, NULL, 0) != 0) {
		return;
	}
	memcpy(name, chip, sizeof(name) - 1);
	for (char *next = all, *one; (one = strsep(&next, ";")) != NULL;) {
		size_t n = strlen(name);

		if (n == 0 || strncasecmp(one, name, n) != 0 || sscanf(one + n, " %u %u %u %u", &v[0], &v[1], &v[2], &v[3]) != 4) {
			continue;
		}
		isp_module_lights(isp, (const float[2]){ v[0] / 4096.0f, v[1] / 4096.0f }, (const float[2]){ v[2] / 4096.0f, v[3] / 4096.0f });
		say("this %s against the tuning's: red %.3f blue %.3f by daylight, red %.3f blue %.3f by a bulb", name, v[0] / 4096.0,
		    v[1] / 4096.0, v[2] / 4096.0, v[3] / 4096.0);
	}
}

/* the sensor's colour tuning, when the image has one (fw/camera-<chip>.isp, components/camera/tools/camtuning.py: the chip in lower case) */
static void
load_tuning(struct isp *isp, const struct hakios_camera_frame *f)
{
	char chip[sizeof(f->chip) + 1] = "", path[96];

	for (size_t i = 0; i < sizeof(f->chip) && f->chip[i] != '\0'; i++) {
		chip[i] = (char)tolower((unsigned char)f->chip[i]);
	}
	snprintf(path, sizeof(path), "/hakios/fw/camera-%s.isp", chip);
	isp->shading_turned = f->upside_down == 2;
	if (isp_load_tuning(isp, path)) {
		say("the %s's colour tuning from %s: %u colour matrices' lights, %u lens shadings'", f->chip, path,
		    isp->tuning->ccm.lights, isp->tuning->lsc.lights);
		module_lights(isp, f->chip);
	} else {
		say("no colour tuning for the %s (%s): no colour matrix, no lens shading", chip, path);
		isp_set_ccm(isp, (const float[9]){ 1, 0, 0, 0, 1, 0, 0, 0, 1 });
		isp->lsc.on = false;
	}
}

/*
 * The lens shading of every camera that has a tuning, for the kernel: with it the IFE makes the pictures of the
 * ultra-wide, the front and the telephoto camera too, not the processors. One light's, a room's, for a session to begin
 * with: ife_push_shading() gives it that of the light there is.
 */
static void
give_shadings(int device)
{
	DIR *dir = opendir("/hakios/fw");
	struct dirent *e;
	unsigned given = 0;

	while (dir != NULL && (e = readdir(dir)) != NULL) {
		struct {
			struct hakios_camera_command c;
			struct hakios_camera_shading s;
		} packet = { .c = { .command = HAKIOS_CAMERA_IFE_SHADING, .bytes = sizeof(packet.s) } };
		static struct isp one;
		char path[300];
		const size_t length = strlen(e->d_name);

		if (strncmp(e->d_name, "camera-", 7) != 0 || length <= 11 || length - 11 >= sizeof(packet.s.chip) ||
		    strcmp(e->d_name + length - 4, ".isp") != 0) {
			continue;
		}
		memcpy(packet.s.chip, e->d_name + 7, length - 11);
		snprintf(path, sizeof(path), "/hakios/fw/%s", e->d_name);
		if (isp_load_tuning(&one, path)) {
			if (isp_shading_table(&one, 240, 4500, packet.s.gain) &&
			    write(device, &packet, sizeof(packet)) == (ssize_t)sizeof(packet)) {
				given++;
			}
			free(one.tuning->file);
			free(one.tuning);
			one.tuning = NULL;
		}
	}
	if (dir != NULL) {
		closedir(dir);
	}
	say("the lens shading of %u cameras is the IFE's", given);
}

static int shadings_device;

static void
give_shadings_once(void)
{
	give_shadings(shadings_device);
}

/* a frame's header as the one its buffer was sized by: whatever the buffer's size and the ISP's reading follow from */
static bool
same_shape(const struct hakios_camera_frame *f, const struct hakios_camera_frame *head)
{
	return f->header_bytes == head->header_bytes && f->sensor == head->sensor && f->format == head->format &&
	    f->width == head->width && f->height == head->height && f->stride == head->stride && f->area_width == head->area_width;
}

/*
 * The kernel's camera has had a fault (EIO): it stays off for the rest of the run (sys/board/camera.h), so no worker is
 * made again -- each would fail at once, at every RequestStreams -- and the graph's start is told so.
 */
static bool kernel_fault;

struct ife_iq_state {
	bool unsupported;
	bool sent;
	uint32_t wb_r_q12, wb_g_q12, wb_b_q12;
	bool has_ccm;
	int16_t ccm_q7[9];
	bool has_shading;
	uint16_t shading[4][HAKIOS_CAMERA_SHADING_H][HAKIOS_CAMERA_SHADING_W];
};

/*
 * The lens shading by the light there is, as the photos have it: a lens darkens each colour to its edges otherwise in
 * daylight than by a lamp, so with one light's for all of them the preview and the videos have a tint that grows to the edges.
 */
static void
ife_push_shading(int device, struct ife_iq_state *q, const struct isp *isp, const char *chip, float lux, float cct)
{
	enum { STEP = 4 };                      /* of 1024: less than that nobody sees */
	struct {
		struct hakios_camera_command c;
		struct hakios_camera_shading s;
	} packet = { .c = { .command = HAKIOS_CAMERA_IFE_SHADING, .bytes = sizeof(packet.s), .a = 1 } };
	const uint16_t *now = &packet.s.gain[0][0][0], *was = &q->shading[0][0][0];
	bool other = !q->has_shading;

	if (q->unsupported || cct <= 0 || !isp_shading_table(isp, lux, cct, packet.s.gain)) {
		return;
	}
	for (size_t i = 0; i < sizeof(q->shading) / sizeof(*was) && !other; i++) {
		other = abs((int)now[i] - (int)was[i]) >= STEP;
	}
	if (!other) {
		return;
	}
	snprintf(packet.s.chip, sizeof(packet.s.chip), "%.*s", (int)sizeof(packet.s.chip) - 1, chip);
	if (write(device, &packet, sizeof(packet)) != (ssize_t)sizeof(packet)) {
		return;
	}
	if (!q->has_shading) {
		say("the lens shading of the %s's preview by the light there is (%.0f K)", packet.s.chip, cct);
	}
	memcpy(q->shading, packet.s.gain, sizeof(q->shading));
	q->has_shading = true;
}

static bool
ife_push_iq(int device, struct ife_iq_state *q, const struct isp *isp)
{
	if (q->unsupported) {
		return false;
	}
	float wr = isp->wb[0] > 0.5f ? (isp->wb[0] < 7.999f ? isp->wb[0] : 7.999f) : 0.5f;
	float wg = isp->wb[1] > 0.5f ? (isp->wb[1] < 7.999f ? isp->wb[1] : 7.999f) : 0.5f;
	float wb = isp->wb[2] > 0.5f ? (isp->wb[2] < 7.999f ? isp->wb[2] : 7.999f) : 0.5f;
	uint32_t wb_r_q12 = (uint32_t)(wr * 4096.0f + 0.5f);
	uint32_t wb_g_q12 = (uint32_t)(wg * 4096.0f + 0.5f);
	uint32_t wb_b_q12 = (uint32_t)(wb * 4096.0f + 0.5f);
	/* (HDR's colours are BT.2020's: from sRGB's by this) */
	static const float wide[3][3] = { { 0.6274f, 0.3293f, 0.0433f }, { 0.0691f, 0.9195f, 0.0114f }, { 0.0164f, 0.0880f, 0.8956f } };
	const bool hdr = isp->headroom > 1;
	bool want_ccm = isp->tuning != NULL || hdr || q->has_ccm;
	int16_t ccm_q7[9];
	if (want_ccm) {
		for (int i = 0; i < 9; i++) {
			const float *row = wide[i / 3];

			ccm_q7[i] = ccm_to_q7(hdr ? row[0] * isp->ccm[0][i % 3] + row[1] * isp->ccm[1][i % 3] + row[2] * isp->ccm[2][i % 3] :
			    isp->ccm[i / 3][i % 3]);
		}
	}
	uint32_t flags = 0;
	if (!q->sent || wb_r_q12 != q->wb_r_q12 || wb_g_q12 != q->wb_g_q12 || wb_b_q12 != q->wb_b_q12) {
		flags |= HAKIOS_CAMERA_IQ_GAINS;
	}
	if (want_ccm && (!q->has_ccm || memcmp(ccm_q7, q->ccm_q7, sizeof(ccm_q7)) != 0)) {
		flags |= HAKIOS_CAMERA_IQ_CCM;
	}
	if (flags == 0) {
		return q->sent;
	}
	struct {
		struct hakios_camera_command c;
		int16_t ccm[9];
	} __attribute__((packed)) pkt;
	pkt.c = (struct hakios_camera_command){
		.command = HAKIOS_CAMERA_IQ,
		.bytes = (flags & HAKIOS_CAMERA_IQ_CCM) ? (uint32_t)sizeof(ccm_q7) : 0u,
		.a = flags,
		.c = (wb_r_q12 & 0xffffu) | (wb_b_q12 << 16),
		.d = wb_g_q12,
	};
	size_t len = sizeof(pkt.c);
	if (flags & HAKIOS_CAMERA_IQ_CCM) {
		memcpy(pkt.ccm, ccm_q7, sizeof(ccm_q7));
		len += sizeof(ccm_q7);
	}
	if (write(device, &pkt, len) != (ssize_t)len) {
		if (!q->sent) {
			q->unsupported = true;
			say("IFE0 live IQ unavailable (%s); keeping preview fallback", strerror(errno));
		}
		return q->sent;
	}
	if (!q->sent) {
		say("IFE0 live IQ active (WB %.2f/%.2f/%.2f%s)",
		    wr, wg, wb, want_ccm ? ", tuned CCM" : "");
	}
	q->sent = true;
	if (flags & HAKIOS_CAMERA_IQ_GAINS) {
		q->wb_r_q12 = wb_r_q12;
		q->wb_g_q12 = wb_g_q12;
		q->wb_b_q12 = wb_b_q12;
	}
	if (flags & HAKIOS_CAMERA_IQ_CCM) {
		memcpy(q->ccm_q7, ccm_q7, sizeof(ccm_q7));
		q->has_ccm = true;
	}
	return true;
}

/* ---- the photo flash ---------------------------------------------------------------------------------- */

/*
 * A photograph with the flash, as Android's camera takes one on this phone: the LED lit at one level, the board's photo
 * flash (flash-ma: the kernel's /dev/hakios-torch gives it, after what is lit, as thousandths of the flashlight's
 * current; bsd/dev/board/torch.c), from before the photograph until it has been given. Android lights it at the frame
 * its capture request is for and keeps it so; there is no high-current flash on this phone. Here the photographs asked
 * for with the flash are held back (flash_stills) while the exposure settles under the light -- at least
 * FLASH_MIN_FRAMES frames, the one being read as it came on lit only in part, until the exposure asks nothing more --
 * then given as any photograph, the LED still lit, and once all are given it goes back to the stream's TorchLevel
 * (dark, but for video's torch).
 */
#define FLASH_MIN_FRAMES        3
#define FLASH_MAX_FRAMES        24      /* (about 0.8 s at 30 fps: then the photograph, settled or not) */
#define FLASH_MAX_LIT           150     /* (lit no longer, whatever: a graph that stopped taking photographs) */

struct flash {
	int             fd;             /* /dev/hakios-torch, opened at the first photograph with the flash */
	uint32_t        level;          /* the board's photo flash, in thousandths of the flashlight's current */
	uint64_t        lit_at;         /* the frame it was lit at; 0: not lit for a photograph */
};

/* the photographs a stream has asked for with the flash and not yet been let have (and, `all', those it has) */
static unsigned
flash_pending(struct stream *s, bool all)
{
	pthread_mutex_lock(&s->lock);
	unsigned n = s->flash_stills + (all ? s->stills_wanted : 0);
	pthread_mutex_unlock(&s->lock);
	return n;
}

static void
flash_let_go(struct stream *s)
{
	if (s != NULL) {
		pthread_mutex_lock(&s->lock);
		s->stills_wanted += s->flash_stills;
		s->flash_stills = 0;
		pthread_mutex_unlock(&s->lock);
	}
}

/* /dev/hakios-torch, and the photo flash's level from it (a kernel that gives none: the flashlight's whole current) */
static bool
flash_open(struct flash *fl)
{
	if (fl->fd < 0) {
		uint32_t levels[2] = { 0, 0 };

		fl->fd = open("/dev/hakios-torch", O_RDWR);
		fl->level = fl->fd >= 0 && read(fl->fd, levels, sizeof(levels)) == (ssize_t)sizeof(levels) && levels[1] > 0 &&
		    levels[1] <= 1000 ? levels[1] : 1000;
	}
	return fl->fd >= 0;
}

static bool
flash_write(struct flash *fl, uint32_t level)
{
	return flash_open(fl) && write(fl->fd, &level, sizeof(level)) == (ssize_t)sizeof(level);
}

/* back to the streams' TorchLevel */
static void
flash_out(struct flash *fl, struct stream *active, struct stream *other)
{
	uint32_t back = __atomic_load_n(&active->torch_level, __ATOMIC_ACQUIRE);

	if (other != NULL && __atomic_load_n(&other->torch_level, __ATOMIC_ACQUIRE) > back) {
		back = __atomic_load_n(&other->torch_level, __ATOMIC_ACQUIRE);
	}
	if (!flash_write(fl, back)) {
		say("the photo flash: the LED could not be put back to %u of 1000", back);
	}
	fl->lit_at = 0;
}

/* a frame, before the photographs are given: lit for those held back, and let go once the exposure has settled under it */
static void
flash_frame(struct flash *fl, struct stream *active, struct stream *other, const struct hakios_camera_frame *f, bool settled)
{
	unsigned held = flash_pending(active, false) + (other != NULL ? flash_pending(other, false) : 0);

	if (held == 0) {
		return;
	}
	if (fl->lit_at == 0) {
		if (!flash_open(fl) || !flash_write(fl, fl->level)) {
			say("the photo flash: NOT LIT (no /dev/hakios-torch: torch=3): the photograph without it");
			flash_let_go(active);
			flash_let_go(other);
			return;
		}
		fl->lit_at = f->sequence != 0 ? f->sequence : 1;
		say("the photo flash: lit at %u of 1000 for %u photograph(s); the exposure settles under it", fl->level, held);
		return;
	}
	uint64_t lit = f->sequence - fl->lit_at;
	if ((settled && lit >= FLASH_MIN_FRAMES) || lit >= FLASH_MAX_FRAMES) {
		say("the photo flash: the exposure %s after %llu frames (%.1f ms, gain %.1fx): the photograph", settled ? "settled" :
		    "still moving", (unsigned long long)lit, f->exposure_lines * (double)f->line_ns / 1e6, (double)f->gain / f->gain_unity);
		flash_let_go(active);
		flash_let_go(other);
	}
}

/* a frame, after the photographs are given: dark again once none is left */
static void
flash_after(struct flash *fl, struct stream *active, struct stream *other, const struct hakios_camera_frame *f)
{
	if (fl->lit_at == 0) {
		return;
	}
	bool given = flash_pending(active, true) == 0 && (other == NULL || flash_pending(other, true) == 0);
	if (given) {
		flash_out(fl, active, other);
		say("the photo flash: the photograph given, the LED out");
	} else if (f->sequence - fl->lit_at >= FLASH_MAX_LIT) {
		flash_out(fl, active, other);
		flash_let_go(active);
		flash_let_go(other);
		say("the photo flash: lit for %d frames and the photograph not given: the LED out", FLASH_MAX_LIT);
	}
}

/* ---- the photographs' own thread ---------------------------------------------------------------------- */

/*
 * Photographs are made beside the moving picture: the worker copies a frame's RAW10 here when one is wanted and reads
 * on, and this thread puts it through the ICP, or draws it on the processors for the sensors the ICP is not set up for
 * (a few hundred milliseconds either way), and gives it. On the worker, that stopped the preview, the recording and
 * Live Photo's movie for as long, and the wide camera's pictures that did not come from the ICP had the kernel start
 * the sensor again at the IFE's whole size and back, half a second each. That way is left for when the ICP does not
 * give a picture (failed).
 *
 * CMCapture ends a photograph only after STILL_PICTURES of them (with one, the next shutter waited for ever) and saves
 * the first. That one is made; the others are the same picture, each with the time and the metadata of a later frame.
 *
 * In the dark that picture is of several frames (camera_merge.c): the one wanted, and those that come after it with the
 * same exposure, 33 ms each. The first is the picture; the others take its noise away.
 *
 * Where the scene has light above white, a few frames of a quarter of the exposure come after them (still_dark_ask()), and
 * give the picture what it has cut off. They are the photograph's alone: nothing is metered by them or shown of them.
 */
#define STILL_WIDTH     4032
#define STILL_HEIGHT    3024
struct still_job {
	pthread_mutex_t lock;
	pthread_cond_t  changed;
	pthread_t       thread;
	bool            started, busy, quit;
	bool            failed;         /* no picture could be made: the worker gives what is still wanted */
	bool            warm;           /* the ICP's firmware wanted up */
	bool            missed;         /* the frames from before the shutter were gone: those after it, for this photograph */
	int             device;         /* the camera, for those frames */
	uint64_t        past[MERGE_MAX]; /* their sequences, the picture's own first ... */
	int             pasts;          /* ... and how many are to be fetched (0: none) */
	bool            whole;          /* ... with which the photograph is complete */
	uint64_t        shutter;
	struct icp      up;             /* the thread's */
	bool            icp;            /* the frame in hand is for the ICP; else for the processors */
	bool            again;          /* the last picture once more, for a later frame */
	struct isp      isp;
	struct hakios_camera_frame frame;
	uint8_t         *raw;
	size_t          capacity;
	uint8_t         *more[MERGE_MAX - 1]; /* the frames after it, for the merge; kept for the one photograph */
	int             burst, have, passed; /* frames the photograph is to be of, those here, those that came */
#define STILL_DARKS     3
#define STILL_DARK_BY   4
	uint8_t         *dark[STILL_DARKS]; /* the darker frames ... */
	int             darks;
	uint32_t        dark_lines, dark_gain; /* ... of this exposure, 0: none asked for ... */
	bool            dark_over;      /* ... or no more of them: the exposure is asked back */
	uint8_t         *drawn;         /* the picture's memory */
	const uint8_t   *made;          /* the last picture's NV12, none: NULL ... */
	struct hakios_camera_frame made_f; /* ... its shape and its frame ... */
	struct isp      made_isp;       /* ... and how it is to be cropped and turned still */
	bool            large;          /* a photograph of 24 megapixels is wanted, and its frames are for one ... */
	CVPixelBufferRef made_large;    /* ... and this is it */
	bool            closer;         /* a zoomed one is to be made of the sensor's middle alone, and its frames are for that ... */
	float           cut;            /* ... and by so much the picture is cut to it already (1: the whole of the sensor) */
	struct stream   *to[2];         /* the streams that want it, and the frame's metadata for each */
	CFDictionaryRef metadata[2];
};

static void
still_piece(void *context, size_t i)
{
	struct still_job *j = context;
	uint32_t rows = STILL_HEIGHT / 24;

	isp_render_still_nv12(&j->isp, &j->frame, j->raw, j->drawn, STILL_WIDTH, j->drawn + (size_t)STILL_WIDTH * STILL_HEIGHT,
	    STILL_WIDTH, STILL_WIDTH, STILL_HEIGHT, (uint32_t)i * rows, ((uint32_t)i + 1) * rows, false);
}

static void
still_each(size_t n, void *context, void (*run)(void *, size_t))
{
	dispatch_apply_f(n, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), context, run);
}

static double
still_ms(uint64_t since)
{
	static mach_timebase_info_data_t tb;

	if (tb.denom == 0) {
		mach_timebase_info(&tb);
	}
	return (double)(mach_absolute_time() - since) * tb.numer / tb.denom / 1e6;
}

static bool large_wanted;               /* hakios_camera_want_large() */
#define LARGE_GAIN      16              /* from here on a frame's noise hides what twelve would add */

void
hakios_camera_want_large(bool wanted)
{
	__atomic_store_n(&large_wanted, wanted, __ATOMIC_RELEASE);
}

/*
 * hakios_camera_hurry_large(): the photographs asked for whose turn has not come. One given up (a press that became a movie)
 * never gets its turn: after some seconds without another they are none.
 */
#define WAITING_MS      6000
static pthread_mutex_t waiting_lock = PTHREAD_MUTEX_INITIALIZER;
static int waiting;
static uint64_t waiting_since;

void
hakios_camera_hurry_large(void)
{
	pthread_mutex_lock(&waiting_lock);
	waiting = still_ms(waiting_since) < WAITING_MS ? waiting + 1 : 1;
	waiting_since = mach_absolute_time();
	pthread_mutex_unlock(&waiting_lock);
}

static void
still_turn(void)
{
	pthread_mutex_lock(&waiting_lock);
	waiting -= waiting > 0;
	pthread_mutex_unlock(&waiting_lock);
}

static bool
large_hurry(void)
{
	pthread_mutex_lock(&waiting_lock);
	const bool hurry = waiting > 0 && still_ms(waiting_since) < WAITING_MS;
	pthread_mutex_unlock(&waiting_lock);
	return hurry;
}

/* still_each(), but what is left is let be once there is a hurry */
struct unhurried {
	void *context;
	void (*run)(void *, size_t);
};

static void
unhurried_run(void *context, size_t i)
{
	const struct unhurried *u = context;

	if (!large_hurry()) {
		u->run(u->context, i);
	}
}

static void
large_each(size_t n, void *context, void (*run)(void *, size_t))
{
	struct unhurried u = { context, run };

	still_each(n, &u, unhurried_run);
}

/* how many frames a photograph is to be of: by the gain, which is what its noise grows with */
static int
still_burst(const struct isp *isp, const struct hakios_camera_frame *f)
{
	const float gain = f->gain_unity != 0 ? (float)f->gain / f->gain_unity * isp->digital : 1;

	return f->format != 1 || gain < 3 ? 1 : gain < 8 ? 4 : 6;
}

/* the frames in hand made one, in raw */
static void
still_merge(struct still_job *j)
{
	uint8_t *raw[MERGE_MAX] = { j->raw };
	/* (gain the picture is to get anyway, given before the merged values are cut to 10 bits again) */
	const float lift = fminf(4, fmaxf(1, j->isp.digital));
	const uint64_t began = mach_absolute_time();
	/* (those of a larger picture that the next one's hurry kept from being made are more than it needs) */
	const int n = (j->large || j->closer) && large_hurry() && j->have > 6 ? 6 : j->have;

	for (int i = 1; i < n; i++) {
		raw[i] = j->more[i - 1];
	}
	const float light = merge_raw(&j->frame, raw, n, lift, still_each);
	if (light > 0) {
		j->isp.digital /= lift;
	}
	say("the photograph: %d frames made one in %.0f ms, the light of %.1f (gain %.1fx, digital %.2fx)", n, still_ms(began),
	    light, (double)j->frame.gain / j->frame.gain_unity, light > 0 ? j->isp.digital * lift : j->isp.digital);
}

/* what raw cut off at white, from the darker frames */
static void
still_highlights(struct still_job *j)
{
	const uint64_t began = mach_absolute_time();
	const float ratio = (float)j->frame.exposure_lines / j->dark_lines * j->frame.gain / j->dark_gain;

	(void)merge_raw(&j->frame, j->dark, j->darks, 1, still_each);
	const float most = merge_highlights(&j->frame, j->raw, j->dark[0], ratio, j->isp.wb, still_each);
	say("the photograph: light up to %.2f of white from %d frames of 1/%.1f the exposure, in %.0f ms%s", most, j->darks,
	    ratio, still_ms(began), most > 0 ? "" : ": none, they are not of that light");
}

static void
still_drop_more(struct still_job *j)
{
	for (int i = 0; i < MERGE_MAX - 1; i++) {
		free(j->more[i]);
		j->more[i] = NULL;
	}
	for (int i = 0; i < STILL_DARKS; i++) {
		free(j->dark[i]);
		j->dark[i] = NULL;
	}
	j->have = j->darks = 0;
}

/* a buffer for the larger picture, as the graph's own are: an IOSurface of 420f */
static CVPixelBufferRef
large_buffer(void)
{
	const void *names[] = { kCVPixelBufferIOSurfacePropertiesKey };
	CFDictionaryRef none = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	const void *values[] = { none };
	CFDictionaryRef with = CFDictionaryCreate(NULL, names, values, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	CVPixelBufferRef pb = NULL;

	if (CVPixelBufferCreate(NULL, HAKIOS_STILL_LARGE_WIDTH, HAKIOS_STILL_LARGE_HEIGHT, PF_420F, with, &pb) != kCVReturnSuccess) {
		pb = NULL;
	}
	CFRelease(with);
	CFRelease(none);
	return pb;
}

/* the memory the picture is drawn in */
static bool
still_canvas(struct still_job *j)
{
	return j->drawn != NULL || (j->drawn = malloc((size_t)STILL_WIDTH * STILL_HEIGHT * 3 / 2)) != NULL;
}

/* a part of the sensor's picture: whole groups of four pixels across, whole pairs of lines */
struct still_part { uint32_t x, y, width, height; };

/*
 * That part of the frames in hand made one frame finer than any, of f's width, height and stride: its RAW10, for the caller to
 * free, and isp as it is right for it. NULL: nothing is changed, the photograph is as the frames are.
 */
#define LARGE_FRAMES    12      /* what one is to be of ... */
#define LARGE_LEAST     8       /* ... and what it can be of: with fewer the colours' own pattern is not told from detail */
static uint8_t *
still_finer(struct still_job *j, const struct still_part *part, const struct hakios_camera_frame *f, struct isp *isp)
{
	const uint64_t began = mach_absolute_time();
	const float lift = fminf(4, fmaxf(1, j->isp.digital));
	const size_t from = (size_t)part->y * j->frame.stride + part->x / 4 * 5;
	struct hakios_camera_frame of = j->frame;
	uint8_t *raw[MERGE_MAX] = { j->raw + from }, *finer, *dark = NULL;
	float spread = 0, unused;

	of.width = part->width;
	of.height = part->height;
	if (!j->icp || j->have < LARGE_LEAST || of.bayer != 3 || (finer = malloc((size_t)f->stride * f->height)) == NULL) {
		say("the photograph: as fine as its frames only (%d of them)", j->have);
		return NULL;
	}
	for (int i = 1; i < j->have; i++) {
		raw[i] = j->more[i - 1] + from;
	}
	const float light = merge_large(&of, raw, j->have, lift, f, finer, &spread, large_each);
	if (large_hurry()) {
		say("the photograph: as fine as its frames, the next is asked for after %.0f ms", still_ms(began));
		free(finer);
		return NULL;
	}
	say("the photograph: %d frames' %ux%u made one of %ux%u in %.0f ms, the light of %.1f, %.2f pixels apart", j->have, of.width,
	    of.height, f->width, f->height, still_ms(began), light, spread);
	if (light <= 0) {
		free(finer);
		return NULL;
	}
	isp->digital /= lift;
	isp->zoom = 1;
	if (j->darks > 0 && (dark = malloc((size_t)f->stride * f->height)) != NULL) {
		uint8_t *const darks[MERGE_MAX] = { j->dark[0] + from, j->dark[j->darks > 1 ? 1 : 0] + from, j->dark[j->darks - 1] + from };
		const float ratio = (float)j->frame.exposure_lines / j->dark_lines * j->frame.gain / j->dark_gain;

		if (merge_large(&of, darks, 3, 1, f, dark, &unused, still_each) > 0) {
			(void)merge_highlights(f, finer, dark, ratio, isp->wb, still_each);
		}
	}
	free(dark);
	return finer;
}

/*
 * The frames in hand made a photograph of 24 megapixels, and that one of 12 in drawn. False: nothing is changed, the
 * photograph is of 12 alone.
 */
static bool
still_make_large(struct still_job *j)
{
	const uint64_t began = mach_absolute_time();
	const struct still_part whole = { 0, 0, j->frame.width, j->frame.height };
	struct hakios_camera_frame f = j->frame;
	struct isp isp = j->isp;
	CVPixelBufferRef pb = NULL;
	bool made = false;

	f.width = HAKIOS_STILL_LARGE_WIDTH;
	f.height = (uint32_t)((uint64_t)f.width * j->frame.height / j->frame.width + 7) & ~7u;
	f.stride = f.width / 4 * 5;
	uint8_t *finer = f.height < HAKIOS_STILL_LARGE_HEIGHT ? NULL : still_finer(j, &whole, &f, &isp);
	if (finer == NULL) {
		return false;
	}
	pb = large_buffer();
	if (pb != NULL && still_canvas(j) && CVPixelBufferLockBaseAddress(pb, 0) == kCVReturnSuccess) {
		uint8_t *luma = CVPixelBufferGetBaseAddressOfPlane(pb, 0), *chroma = CVPixelBufferGetBaseAddressOfPlane(pb, 1);
		const size_t stride = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);

		if (luma != NULL && chroma != NULL && stride == CVPixelBufferGetBytesPerRowOfPlane(pb, 1) &&
		    icp_still_large(&j->up, &isp, &f, finer, luma, chroma, stride, HAKIOS_STILL_LARGE_WIDTH, HAKIOS_STILL_LARGE_HEIGHT)) {
			const struct nv12_part all = { luma, chroma, stride, HAKIOS_STILL_LARGE_WIDTH, HAKIOS_STILL_LARGE_HEIGHT };

			made = nv12_scale(&all, j->drawn, j->drawn + (size_t)STILL_WIDTH * STILL_HEIGHT, STILL_WIDTH, STILL_WIDTH, STILL_HEIGHT,
			    still_each);
		}
		CVPixelBufferUnlockBaseAddress(pb, 0);
	}
	free(finer);
	if (made) {
		j->made_large = pb;
		j->isp.digital = isp.digital;
		say("the photograph: of 24 megapixels in %.0f ms", still_ms(began));
	} else if (pb != NULL) {
		CVPixelBufferRelease(pb);
	}
	return made;
}

/*
 * A zoomed photograph of the main camera: the middle of the frames in hand that the zoom shows, made as many pixels as the whole
 * sensor has, in drawn -- up to twice as fine each way; of a larger zoom the graph cuts the rest. False: nothing is changed, and
 * the graph cuts all of it out of the sensor's picture and makes that larger.
 */
#define CLOSER_FROM     1.5f    /* from this zoom on: under it there is little to be had */
static bool
still_make_closer(struct still_job *j)
{
	const uint64_t began = mach_absolute_time();
	const uint32_t w = j->frame.width, h = j->frame.height;
	struct still_part part = { .width = (uint32_t)(w / fminf(2, j->isp.zoom)) & ~7u };
	struct hakios_camera_frame f = j->frame;
	struct isp isp = j->isp;

	part.height = (part.width * h / w + 1) & ~1u;
	part.x = (w - part.width) / 2 & ~3u;
	part.y = (h - part.height) / 2 & ~1u;
	f.width = ICP_WIDTH;
	f.height = ICP_HEIGHT;
	f.stride = f.width / 4 * 5;
	uint8_t *finer = still_canvas(j) ? still_finer(j, &part, &f, &isp) : NULL;
	if (finer == NULL) {
		return false;
	}
	/* (what the merge has softened: all of it at twice as fine, less the less finer it is) */
	uint8_t *crisp = malloc((size_t)f.stride * f.height);
	if (crisp != NULL) {
		merge_crisp(&f, finer, crisp, MERGE_CRISP * ((float)f.width / part.width - 1), still_each);
		free(finer);
		finer = crisp;
	}
	isp_lsc_part(&isp, (const float[4]){ (float)part.x / w, (float)part.y / h, (float)part.width / w, (float)part.height / h });
	const bool made = icp_still(&j->up, &isp, &f, finer, j->drawn, STILL_WIDTH, STILL_HEIGHT);
	free(finer);
	if (made) {
		j->cut = (float)w / part.width;
		j->isp.digital = isp.digital;
		say("the photograph: at %.2fx of the sensor's middle %ux%u in %.0f ms", j->isp.zoom, part.width, part.height, still_ms(began));
	}
	return made;
}

/* the frame in hand made a picture (made, made_f, made_isp): false without one */
static bool
still_make(struct still_job *j)
{
	bool drawn = false;

	if (j->made_large != NULL) {
		CVPixelBufferRelease(j->made_large);
		j->made_large = NULL;
	}
	j->cut = 1;
	if (j->large && !large_hurry()) {
		drawn = still_make_large(j);
	} else if (j->closer && !large_hurry()) {
		drawn = still_make_closer(j);
	}
	if (!drawn && j->have > 1) {
		still_merge(j);
	}
	if (!drawn && j->darks > 0) {
		still_highlights(j);
	}
	still_drop_more(j);
	j->made_isp = j->isp;
	if (j->cut > 1) {
		/* (what is left to cut; a hundredth is not worth drawing it all anew) */
		j->made_isp.zoom = j->isp.zoom / j->cut < 1.01f ? 1 : j->isp.zoom / j->cut;
		j->made_isp.zoomed = j->isp.zoom / j->made_isp.zoom;
	}
	j->isp.zoom = 1;                /* (the whole of the sensor; made_isp keeps the zoom for deliver()) */
	j->made = NULL;
	if (!still_canvas(j)) {
		say("the photograph: no memory to draw it in, given with the frames");
		return false;
	}
	uint64_t began = mach_absolute_time();

	if (!drawn && (!j->icp || !icp_still(&j->up, &j->isp, &j->frame, j->raw, j->drawn, STILL_WIDTH, STILL_HEIGHT))) {
		dispatch_apply_f(24, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), j, still_piece);
		say("the photograph: drawn by the processors in %.0f ms", still_ms(began));
		j->made_isp.turned = false;
	}
	j->made_isp.digital = 1;
	j->made_f = j->frame;
	j->made_f.preview_width = j->made_f.preview_stride = STILL_WIDTH;
	j->made_f.preview_height = STILL_HEIGHT;
	j->made = j->drawn;
	return true;
}

/* the photograph to one stream, if it wants one still and its graph runs */
static void
still_give(struct still_job *j, int i)
{
	struct stream *s = j->to[i];

	pthread_mutex_lock(&s->lock);
	for (int o = 0; s->graph_running && s->stills_wanted > 0 && o < OUTPUTS; o++) {
		struct output *out = &s->out[o];

		if (strcmp(out->name, "StillImage") != 0 || out->handler == NULL || out->config == NULL) {
			continue;
		}
		large_with = j->large && !j->made_isp.turned ? j->made_large : NULL;
		/* (one dropped -- no buffer free -- is wanted still) */
		if (deliver(s, out, &j->made_isp, &j->made_f, j->raw, j->made, j->icp, true, j->metadata[i])) {
			s->stills_wanted--;
			say("the photograph is given (%llu so far, %s), %.0f ms after the shutter", (unsigned long long)++s->stills_given,
			    s->camera->name, still_ms(j->shutter));
		}
		large_with = NULL;
	}
	pthread_mutex_unlock(&s->lock);
}

/* the kernel's frame of this sequence, if it has it yet: its header, and its RAW10 with raw */
static bool
still_past_read(int device, uint64_t sequence, struct hakios_camera_frame *f, uint8_t *raw, size_t bytes)
{
	const struct hakios_camera_past r = { .sequence = sequence, .header = (uintptr_t)f, .raw = (uintptr_t)raw,
	    .header_size = sizeof(*f), .raw_size = (uint32_t)bytes };

	return ioctl(device, HAKIOS_CAMERA_PAST, &r) == 0;
}

/* the frames from before the shutter into raw and more: false if the picture's own is gone */
static bool
still_fetch(struct still_job *j)
{
	const size_t bytes = (size_t)j->frame.stride * j->frame.height;
	const uint64_t began = mach_absolute_time();
	struct hakios_camera_frame f;

	j->have = 0;
	if (!still_past_read(j->device, j->past[0], &f, j->raw, bytes)) {
		return false;
	}
	j->have = 1;
	/* (the oldest first, which goes soonest) */
	for (int i = j->pasts - 1; i > 0; i--) {
		uint8_t **more = &j->more[j->have - 1];

		if ((*more != NULL || (*more = malloc(bytes)) != NULL) && still_past_read(j->device, j->past[i], &f, *more, bytes)) {
			j->have++;
		}
	}
	say("the photograph: %d of %d frames from before the shutter in %.1f ms", j->have, j->pasts, still_ms(began));
	return true;
}

static void *
still_thread(void *context)
{
	struct still_job *j = context;

	pthread_setname_np("hakios-photograph");
	pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
	pthread_mutex_lock(&j->lock);
	for (;;) {
		while (!j->busy && !j->quit && !j->warm) {
			struct timespec until;

			if (j->up.fd < 0) {
				pthread_cond_wait(&j->changed, &j->lock);
				continue;
			}
			clock_gettime(CLOCK_REALTIME, &until);
			until.tv_sec += ICP_IDLE_SECONDS;
			if (pthread_cond_timedwait(&j->changed, &j->lock, &until) == ETIMEDOUT && !j->busy && !j->warm) {
				pthread_mutex_unlock(&j->lock);
				icp_close(&j->up);
				pthread_mutex_lock(&j->lock);
			}
		}
		if (j->quit && !j->busy) {
			break;
		}
		if (!j->busy) {
			j->warm = false;
			pthread_mutex_unlock(&j->lock);
			icp_warm(&j->up);
			pthread_mutex_lock(&j->lock);
			continue;
		}
		pthread_mutex_unlock(&j->lock);

		if (j->pasts > 0) {
			const bool fetched = still_fetch(j);

			j->pasts = 0;
			if (!fetched || !j->whole) {
				/* (the worker goes on: with the frames after the shutter, or the darker ones) */
				pthread_mutex_lock(&j->lock);
				j->missed = !fetched;
				j->passed = j->have;
				j->busy = false;
				pthread_cond_broadcast(&j->changed);
				continue;
			}
		}
		const bool made = j->again || still_make(j);
		for (int i = 0; i < 2; i++) {
			if (made && j->to[i] != NULL) {
				still_give(j, i);
			}
			if (j->metadata[i] != NULL) {
				CFRelease(j->metadata[i]);
				j->metadata[i] = NULL;
			}
		}

		pthread_mutex_lock(&j->lock);
		j->failed = !made;
		j->busy = false;
		pthread_cond_broadcast(&j->changed);
	}
	pthread_mutex_unlock(&j->lock);
	icp_close(&j->up);
	return NULL;
}

static bool
still_busy(struct still_job *j)
{
	pthread_mutex_lock(&j->lock);
	bool busy = j->busy;
	pthread_mutex_unlock(&j->lock);
	return busy;
}

/* until the photograph in hand is given: before what it uses (the tuning) goes */
static void
still_wait(struct still_job *j)
{
	pthread_mutex_lock(&j->lock);
	while (j->busy) {
		pthread_cond_wait(&j->changed, &j->lock);
	}
	pthread_mutex_unlock(&j->lock);
}

static bool
still_failed(struct still_job *j)
{
	pthread_mutex_lock(&j->lock);
	bool failed = j->failed;
	pthread_mutex_unlock(&j->lock);
	return failed;
}

/* whether how near things are is to come with a stream's pictures (none: no stream) */
static bool
depth_wanted(struct stream *s)
{
	if (s == NULL) {
		return false;
	}
	pthread_mutex_lock(&s->lock);
	const bool wanted = s->depth_configuration != NULL;
	pthread_mutex_unlock(&s->lock);
	return wanted;
}

/* whether what a stream still wants begins a photograph (the first of its STILL_PICTURES) */
static bool
still_first(unsigned wanted)
{
	return wanted > 0 && wanted % STILL_PICTURES == 0;
}

/* the exposure as it was before the darker frames */
static void
still_dark_end(struct still_job *j, int device)
{
	if (j->dark_lines != 0 && !j->dark_over) {
		struct hakios_camera_command c = { .command = HAKIOS_CAMERA_EXPOSURE, .a = j->frame.exposure_lines, .b = j->frame.gain,
		    .c = j->frame.frame_lines };

		(void)write(device, &c, sizeof(c));
		j->dark_over = true;
	}
}

/*
 * The darker exposure of a frame's: of its gain first, which takes no light away (nor lets a lamp on the mains flicker), and
 * what that has not, of its time.
 */
static void
still_dark_of(const struct hakios_camera_frame *f, uint32_t *lines, uint32_t *gain)
{
	*gain = f->gain / STILL_DARK_BY > f->gain_unity ? f->gain / STILL_DARK_BY : f->gain_unity;
	*lines = (uint32_t)((uint64_t)f->exposure_lines * f->gain / STILL_DARK_BY / *gain);
	*lines = *lines < f->exposure_lines ? *lines : f->exposure_lines;
}

/* whether a photograph of this frame is to have darker ones too: its scene has light above white */
static bool
still_bright(const struct isp *isp, const struct hakios_camera_frame *f, const struct isp_stats *st)
{
	uint32_t lines, gain;

	if (st->near_white < 0.003 || isp->asked || isp->digital > 1 || f->format != 1 || f->gain < f->gain_unity || f->gain_unity == 0) {
		return false;
	}
	still_dark_of(f, &lines, &gain);
	return lines >= 8 && lines >= f->exposure_lines_min;
}

/* the darker frames of the photograph just begun */
static void
still_dark_ask(struct still_job *j, int device)
{
	const struct hakios_camera_frame *f = &j->frame;
	struct hakios_camera_command c = { .command = HAKIOS_CAMERA_EXPOSURE, .c = f->frame_lines };

	still_dark_of(f, &c.a, &c.b);
	if (write(device, &c, sizeof(c)) == (ssize_t)sizeof(c)) {
		j->dark_lines = c.a;
		j->dark_gain = c.b;
		j->dark_over = false;
	}
}

/* whether a frame is one of those, which nobody else is to have; kept if it is wanted */
static bool
still_dark_frame(struct still_job *j, int device, const struct hakios_camera_frame *f, const uint8_t *raw)
{
	if (j->dark_lines == 0 || f->sensor != j->frame.sensor || f->exposure_lines != j->dark_lines ||
	    f->gain != j->dark_gain) {
		return false;
	}
	/* (what was asked takes some two frames to come, so the first of them asks the exposure back) */
	still_dark_end(j, device);
	if (raw != NULL && !still_busy(j) && j->have > 0 && j->darks < STILL_DARKS && f->stride == j->frame.stride &&
	    f->height == j->frame.height) {
		size_t bytes = (size_t)f->stride * f->height;

		if ((j->dark[j->darks] = malloc(bytes)) != NULL) {
			memcpy(j->dark[j->darks++], raw, bytes);
		}
	}
	return true;
}

static void
still_start(struct still_job *j)
{
	if (!j->started) {
		j->started = pthread_create(&j->thread, NULL, still_thread, j) == 0;
	}
}

/* a photograph may come: the ICP's firmware up for it */
static void
still_warm(struct still_job *j)
{
	still_start(j);
	pthread_mutex_lock(&j->lock);
	j->warm = true;
	pthread_cond_broadcast(&j->changed);
	pthread_mutex_unlock(&j->lock);
}

/* to whom the thread is to give the picture */
static void
still_for(struct still_job *j, struct stream *const to[2], const CFDictionaryRef metadata[2])
{
	for (int i = 0; i < 2; i++) {
		j->to[i] = to[i];
		j->metadata[i] = to[i] != NULL && metadata[i] != NULL ? CFRetain(metadata[i]) : NULL;
	}
}

/* a frame's exposure as light: its time by its gain */
static float
still_light(const struct hakios_camera_frame *f)
{
	return (float)f->exposure_lines * f->gain;
}

/*
 * The photograph begun with the frames the kernel still has: the last one done when the shutter was pressed is the picture,
 * those before it (and those since) of the same exposure and focus take its noise away, up to `burst' of them. The thread
 * fetches them; if they are enough and no darker ones are to come it goes on by itself. f: the newest frame. False: there is
 * none (gone, or of another exposure than now), or no memory; the photograph is of the frames to come.
 */
static bool
still_past(struct still_job *j, int device, const struct isp *isp, const struct hakios_camera_frame *f, uint64_t shutter, bool icp,
    int burst, bool dark, struct stream *const to[2], const CFDictionaryRef metadata[2])
{
	const size_t bytes = (size_t)f->stride * f->height;
	struct hakios_camera_frame h[MERGE_MAX], *of = NULL;
	int n = 0, pasts = 0;

	for (uint64_t at = f->sequence; at > 0 && at + MERGE_MAX > f->sequence && n < MERGE_MAX; at--) {
		if (still_past_read(device, at, &h[n], NULL, 0) && h[n].sensor == f->sensor && h[n].stride == f->stride &&
		    h[n].width == f->width && h[n].height == f->height) {
			/* (not one of the last photograph's darker frames, nor one from before the exposure found the scene) */
			const float light = still_light(&h[n]) / still_light(f);

			if (light > 0.7f && light < 1.4f) {
				of = of == NULL && h[n].time <= shutter ? &h[n] : of;
				n++;
			}
		}
	}
	if (of == NULL) {
		return false;
	}
	if (j->capacity < bytes) {
		free(j->raw);
		j->raw = malloc(bytes);
		j->capacity = j->raw != NULL ? bytes : 0;
	}
	still_start(j);
	if (j->raw == NULL || !j->started) {
		return false;
	}
	j->past[pasts++] = of->sequence;
	/* (from the picture's own back in time, then those since) */
	for (int pass = 0; pass < 2; pass++) {
		for (int i = 0; i < n; i++) {
			const bool older = &h[i] > of;

			if (&h[i] != of && older == (pass == 0) && pasts < burst && h[i].exposure_lines == of->exposure_lines &&
			    h[i].gain == of->gain && h[i].focus == of->focus) {
				j->past[pasts++] = h[i].sequence;
			}
		}
	}
	j->isp = *isp;
	j->frame = *of;
	j->icp = icp;
	j->burst = burst;
	j->have = j->passed = 0;
	j->dark_lines = 0;
	j->again = false;
	j->device = device;
	j->shutter = shutter;
	j->whole = !dark && pasts >= burst;
	say("the photograph: frame %llu, done %.0f ms before the shutter, %d with it of %d wanted", (unsigned long long)of->sequence,
	    still_ms(of->time) - still_ms(shutter), pasts, burst);
	if (j->whole) {
		j->frame.sequence = f->sequence;
		j->frame.time = f->time;
		still_for(j, to, metadata);
	}
	pthread_mutex_lock(&j->lock);
	j->pasts = pasts;
	j->busy = true;
	pthread_cond_broadcast(&j->changed);
	pthread_mutex_unlock(&j->lock);
	return true;
}

/* a frame for the thread, which has none in hand (still_busy()) */
static void
still_submit(struct still_job *j, const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw,
    bool icp, bool first, int burst, struct stream *const to[2], const CFDictionaryRef metadata[2])
{
	size_t bytes = (size_t)f->stride * f->height;

	/* (the thread has nothing in hand and waits for busy: what is gathered is the worker's until then) */
	if (first && j->have > 0 && f->sensor == j->frame.sensor && f->stride == j->frame.stride && f->height == j->frame.height) {
		/* (no more than wanted: they go on coming while the darker ones are awaited) */
		if (j->have < j->burst && j->have < MERGE_MAX && f->exposure_lines == j->frame.exposure_lines && f->gain == j->frame.gain) {
			uint8_t **more = &j->more[j->have - 1];

			if (*more != NULL || (*more = malloc(bytes)) != NULL) {
				memcpy(*more, raw, bytes);
				j->have++;
			}
		}
		/* (one of another exposure is passed over, and a few of them end it; so does a dark one that does not come) */
		j->passed++;
		if ((j->have < j->burst && j->darks == 0 && j->passed < j->burst + 3) ||
		    (j->dark_lines != 0 && j->darks == 0 && j->passed < j->burst + 8)) {
			return;
		}
		goto give;
	}
	j->have = 0;
	if (j->capacity < bytes) {
		free(j->raw);
		j->raw = malloc(bytes);
		j->capacity = j->raw != NULL ? bytes : 0;
	}
	still_start(j);
	pthread_mutex_lock(&j->lock);
	if (j->raw == NULL || !j->started) {
		say("the photograph: no memory or thread for it, given with the frames");
		j->failed = true;
		pthread_mutex_unlock(&j->lock);
		return;
	}
	j->again = !first && j->made != NULL && j->icp == icp && j->made_f.sensor == f->sensor;
	if (j->again) {
		j->made_f.sequence = f->sequence;
		j->made_f.time = f->time;
	} else {
		memcpy(j->raw, raw, bytes);
		j->isp = *isp;
		j->frame = *f;
		j->icp = icp;
		j->burst = burst;
		j->have = j->passed = 1;
		j->dark_lines = 0;
		if (burst > 1) {
			pthread_mutex_unlock(&j->lock);
			return;
		}
	}
	pthread_mutex_unlock(&j->lock);
give:
	pthread_mutex_lock(&j->lock);
	if (!j->again) {                /* (the picture is given with the time of its last frame) */
		j->frame.sequence = f->sequence;
		j->frame.time = f->time;
	}
	still_for(j, to, metadata);
	j->busy = true;
	pthread_cond_broadcast(&j->changed);
	pthread_mutex_unlock(&j->lock);
}

static void
still_end(struct still_job *j)
{
	pthread_mutex_lock(&j->lock);
	j->quit = true;
	pthread_cond_broadcast(&j->changed);
	pthread_mutex_unlock(&j->lock);
	if (j->started) {
		pthread_join(j->thread, NULL);
	}
	still_drop_more(j);
	if (j->made_large != NULL) {
		CVPixelBufferRelease(j->made_large);
		j->made_large = NULL;
	}
	free(j->raw);
	free(j->drawn);
}

static unsigned
stills_pending(struct stream *s)
{
	pthread_mutex_lock(&s->lock);
	unsigned n = s->graph_running ? s->stills_wanted : 0;
	pthread_mutex_unlock(&s->lock);
	return n;
}

/*
 * The IFE's pictures made as the graph's moving outputs want them -- one, or a recording's and its preview -- their size, their
 * colours' range, the zoom and the shape of them cut out by the IFE (HAKIOS_CAMERA_IFE_VIEW), and written into the graph's own
 * buffers, a few of them offered ahead (HAKIOS_CAMERA_OFFER). A frame none was there for, or one the IFE cannot finish -- a
 * picture larger than the sensor's pixels at that zoom, one to be turned round -- comes as a copy of the first picture, and
 * is drawn from there as before.
 */
#define OFFERS  5       /* the IFE has two ahead; with three, one that came 17 ms late meant a copy, and that made the next one late */
#define HDR_HEADROOM 3.77f      /* SDR's white at 0.265 of HLG's brightest light, where BT.2408 has it */
struct direct {
	struct hakios_camera_view view;         /* as last sent; id 0: none in force */
	float           cut[256];               /* ... and the zoom of the sensor's own that it is */
	float           shown[256], rest[256];  /* by a view's id: the zoom to report with it, and what the first picture is short of it */
	float           left[256][2];           /* ... and what of that the graph is to do, for each output (1: nothing) */
	uint64_t        sent[256];              /* ... and the last frame there was as it was sent */
	uint32_t        seen;                   /* the view of the last frame that had one */
	uint32_t        refused_w, refused_h, refused_w2;       /* sizes the kernel would not take: as before for those */
	struct direct_output {
		struct output   *out;           /* [0]: the larger picture's */
		CFTypeRef       pool;
		CVPixelBufferRef spare;         /* from the pool, still to be offered */
		unsigned        n;
		struct {
			CVPixelBufferRef pb;
			uint32_t        sid;
		} offered[OFFERS];
	} o[2];
	uint64_t        given, copied;
	uint8_t         last_id;                /* the last view asked for, of any sensor */
	uint8_t         fitted;                 /* the view another sensor began with: the kernel's, of its whole frame */
	char            why[160];               /* no view: what was said of it last */
};

static CFTypeRef
output_pool(const struct output *out)
{
	return out->config != NULL ? CFDictionaryGetValue(out->config, CFSTR("BufferPool")) : NULL;
}

/*
 * The next buffer of each pool, made on a thread of its own. As a movie begins its pool grows by the 37 pictures the graph looks
 * ahead by, in two thirds of a second: each was made as it was wanted, 27 MB of memory cleared in 10 ms, by the thread that has 16
 * for a frame, and the movie's first second had 40 frames.
 */
static struct {
	pthread_mutex_t lock;
	pthread_cond_t wanted, made;
	struct {
		CVPixelBufferPoolRef pool;
		CVPixelBufferRef ready;
		bool refused;                   /* the pool gave none: asked again once one was wanted */
	} of[2];
	bool runs;
} ahead = { .lock = PTHREAD_MUTEX_INITIALIZER, .wanted = PTHREAD_COND_INITIALIZER, .made = PTHREAD_COND_INITIALIZER };

static void *
ahead_thread(__unused void *context)
{
	pthread_setname_np("camera: buffers ahead");
	pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
	pthread_mutex_lock(&ahead.lock);
	for (;;) {
		int k = 0;

		while (k < 2 && (ahead.of[k].pool == NULL || ahead.of[k].ready != NULL || ahead.of[k].refused)) {
			k++;
		}
		if (k == 2) {
			pthread_cond_wait(&ahead.wanted, &ahead.lock);
			continue;
		}
		CVPixelBufferPoolRef pool = (CVPixelBufferPoolRef)CFRetain(ahead.of[k].pool);
		CVPixelBufferRef made = NULL;

		pthread_mutex_unlock(&ahead.lock);
		if (CVPixelBufferPoolCreatePixelBuffer(NULL, pool, &made) != kCVReturnSuccess) {
			made = NULL;
		}
		pthread_mutex_lock(&ahead.lock);
		if (ahead.of[k].pool == pool && ahead.of[k].ready == NULL) {
			ahead.of[k].ready = made;
			ahead.of[k].refused = made == NULL;
			made = NULL;
		}
		if (made != NULL) {
			CVPixelBufferRelease(made);     /* (the outputs have other pools by now) */
		}
		CFRelease(pool);
		pthread_cond_broadcast(&ahead.made);
	}
}

/* From now on for these two pools, either of them NULL: none. */
static void
ahead_for(CFTypeRef first, CFTypeRef second)
{
	const CFTypeRef pools[2] = { first, second };

	pthread_mutex_lock(&ahead.lock);
	for (int k = 0; k < 2; k++) {
		CVPixelBufferPoolRef pool = pools[k] != NULL && CFGetTypeID(pools[k]) == CVPixelBufferPoolGetTypeID() ?
		    (CVPixelBufferPoolRef)pools[k] : NULL;

		if (ahead.of[k].pool == pool) {
			continue;
		}
		if (ahead.of[k].ready != NULL) {
			CVPixelBufferRelease(ahead.of[k].ready);
			ahead.of[k].ready = NULL;
		}
		if (ahead.of[k].pool != NULL) {
			CFRelease(ahead.of[k].pool);
		}
		ahead.of[k].pool = pool != NULL ? (CVPixelBufferPoolRef)CFRetain(pool) : NULL;
		ahead.of[k].refused = false;
		if (pool != NULL && !ahead.runs) {
			pthread_t thread;

			ahead.runs = pthread_create(&thread, NULL, ahead_thread, NULL) == 0;
			if (ahead.runs) {
				pthread_detach(thread);
			}
		}
	}
	pthread_cond_signal(&ahead.wanted);
	pthread_cond_broadcast(&ahead.made);
	pthread_mutex_unlock(&ahead.lock);
}

/* A buffer for an output, the one made ahead where there is one: with one free in the pool that is at once. */
static CVPixelBufferRef
ahead_buffer(struct output *out)
{
	const CFTypeRef pool = output_pool(out);
	CVPixelBufferRef pb = NULL;

	/* (Portrait's has a limit of its own: output_buffer()) */
	pthread_mutex_lock(&ahead.lock);
	for (int k = 0; pool != NULL && out->most == 0 && ahead.runs && k < 2; k++) {
		if (ahead.of[k].pool != pool) {
			continue;
		}
		while (ahead.of[k].pool == pool && ahead.of[k].ready == NULL && !ahead.of[k].refused) {
			pthread_cond_wait(&ahead.made, &ahead.lock);
		}
		if (ahead.of[k].pool == pool) {
			pb = ahead.of[k].ready;
			ahead.of[k].ready = NULL;
			ahead.of[k].refused = false;
			pthread_cond_signal(&ahead.wanted);
		}
		break;
	}
	pthread_mutex_unlock(&ahead.lock);
	return pb != NULL ? pb : output_buffer(out);
}

static void
direct_take_back(struct direct *d, int device)
{
	struct hakios_camera_offer none = { 0 };

	if (d->o[0].n != 0 || d->o[1].n != 0) {
		(void)ioctl(device, HAKIOS_CAMERA_OFFER, &none);
	}
	for (int k = 0; k < 2; k++) {
		while (d->o[k].n != 0) {
			CVPixelBufferRelease(d->o[k].offered[--d->o[k].n].pb);
		}
		if (d->o[k].spare != NULL) {
			CVPixelBufferRelease(d->o[k].spare);
			d->o[k].spare = NULL;
		}
	}
}

/*
 * The zoom for a frame drawn here: NOW, but while views are on their way, made at zooms asked for before, the first of theirs.
 * The frames' zooms are to come in the order they were asked for: at 7.2x, then once more at the 4x of the moment the
 * telephoto took over, the zoom's number in Camera stayed at 4x.
 */
static float
direct_zoom(const struct direct *d, const struct hakios_camera_frame *f, float now)
{
	if (f->view != 0 || d->view.id == 0) {
		return now;
	}
	for (uint32_t id = d->seen; id != d->view.id;) {
		id = id % 255 + 1;
		if (d->sent[id] + 4 >= f->sequence) {
			return d->shown[id];
		}
	}
	return now;
}

/* No view from here on; said when the reason is another one. */
static bool __attribute__((format(printf, 3, 4)))
direct_none(struct direct *d, int device, const char *why, ...)
{
	char now[sizeof(d->why)];
	va_list ap;

	va_start(ap, why);
	vsnprintf(now, sizeof(now), why, ap);
	va_end(ap);
	if (strcmp(now, d->why) != 0) {
		strlcpy(d->why, now, sizeof(d->why));
		say("no view from the IFE: %s", now);
	}
	direct_take_back(d, device);
	ahead_for(NULL, NULL);
	memset(d->o, 0, sizeof(d->o));
	d->view.id = 0;
	return false;
}

/* The cut for a WIDTH x HEIGHT picture of F's sensor at ZOOM; *rest: how much larger still it is to be made. */
static struct hakios_camera_cut
direct_cut(const struct hakios_camera_frame *f, uint32_t width, uint32_t height, uint32_t stride, float zoom, float *rest)
{
	/* the scale at which the picture is just covered, then the zoom, as far as there are pixels */
	float cover = fmaxf((float)width / f->width, (float)height / f->height), scale = cover * fmaxf(1, zoom);
	struct hakios_camera_cut v = { .width = width, .height = height, .stride = stride };

	*rest = fmaxf(1, scale);
	scale = fminf(1, scale);
	v.scaled_width = ((uint32_t)(f->width * scale + 0.5f) + 1) & ~1u;
	v.scaled_height = ((uint32_t)(f->height * scale + 0.5f) + 1) & ~1u;
	v.scaled_width = v.scaled_width < width ? width : v.scaled_width > f->width ? f->width : v.scaled_width;
	v.scaled_height = v.scaled_height < height ? height : v.scaled_height > f->height ? f->height : v.scaled_height;
	v.x = ((v.scaled_width - width) / 2) & ~1u;
	v.y = ((v.scaled_height - height) / 2) & ~1u;
	return v;
}

/*
 * Before a frame is read: the view as it is to be now, and buffers offered up to OFFERS an output. True while the kernel's
 * pictures are, or are about to be, a view's. `whole': something needs the whole frame. Called with the stream's lock held.
 *
 * The IFE makes no picture larger than the sensor has it, and 4K has all of its pixels at 1x. A movie's frame says so then, and
 * the graph takes the rest of the zoom from its middle, which it steadies on the GPU all the same (GRAPH_MOST at the most).
 * Enlarged here by the processors, with a copy before it, a frame took 20 ms: of 60 a second in 4K, zoomed, 44 were recorded.
 */
#define GRAPH_MOST      4.0f
static bool
direct_offer(struct direct *d, struct stream *s, int device, const struct hakios_camera_frame *f, float zoom, float shown, bool whole)
{
	struct output *outs[OUTPUTS];
	CVPixelBufferRef like[2] = { NULL, NULL };
	struct hakios_camera_view v = { .id = d->view.id };
	unsigned moving = 0;
	bool smaller = false;
	float rest = 1, left[2] = { 1, 1 };
	OSType pf = 0;

	for (int i = 0; s->graph_running && i < OUTPUTS; i++) {
		struct output *o = &s->out[i];

		if (strcmp(o->name, "StillImage") != 0 && o->handler != NULL && output_pool(o) != NULL && (o->enabled || i == 0)) {
			outs[moving++] = o;
		}
	}
	if (whole || moving == 0 || moving > 2) {
		return direct_none(d, device, "%s, %u moving outputs", whole ? "the whole frame is needed" : "drawn", moving);
	}
	for (unsigned k = 0; k < 2; k++) {
		const struct direct_output *a = &d->o[k];
		bool there = a->out == NULL ? moving < 2 && k == 1 : false;

		for (unsigned i = 0; i < moving; i++) {
			there |= a->out == outs[i] && a->pool == output_pool(outs[i]);
		}
		if (!there) {
			direct_take_back(d, device);
			memset(d->o, 0, sizeof(d->o));
			for (unsigned i = 0; i < moving; i++) {
				d->o[i].out = outs[i];
				d->o[i].pool = output_pool(outs[i]);
			}
			break;
		}
	}
	ahead_for(d->o[0].pool, d->o[1].pool);
	for (unsigned k = 0; k < moving; k++) {
		struct direct_output *a = &d->o[k];

		if (a->n < OFFERS && a->spare == NULL) {
			a->spare = ahead_buffer(a->out);
		}
		like[k] = a->spare != NULL ? a->spare : a->n != 0 ? a->offered[0].pb : NULL;
		if (like[k] == NULL) {
			if (d->view.id == 0) {
				return direct_none(d, device, "no buffer of %s's to be had", a->out->name);
			}
			return d->view.id != 0;         /* (none to spare: the frame comes as a copy) */
		}
	}
	if (moving == 2 && CVPixelBufferGetWidth(like[1]) > CVPixelBufferGetWidth(like[0])) {
		if (d->o[0].n != 0 || d->o[1].n != 0) {
			return direct_none(d, device, "the larger picture is the other one now");
		}
		struct direct_output a = d->o[0];
		CVPixelBufferRef l = like[0];

		d->o[0] = d->o[1];
		d->o[1] = a;
		like[0] = like[1];
		like[1] = l;
	}
	for (unsigned k = 0; k < moving; k++) {
		OSType its = CVPixelBufferGetPixelFormatType(like[k]);
		uint32_t width = (uint32_t)CVPixelBufferGetWidth(like[k]), height = (uint32_t)CVPixelBufferGetHeight(like[k]);
		uint32_t stride = (uint32_t)CVPixelBufferGetBytesPerRowOfPlane(like[k], 0);

		if ((its != PF_420F && its != PF_420V && its != PF_X420) || (k != 0 && its != pf) || CVPixelBufferGetIOSurface(like[k]) == NULL ||
		    CVPixelBufferGetBytesPerRowOfPlane(like[k], 1) != stride) {
			return direct_none(d, device, "%s's %ux%u, format %08x, strides %u and %zu, beside format %08x", d->o[k].out->name, width,
			    height, (unsigned)its, stride, CVPixelBufferGetBytesPerRowOfPlane(like[k], 1), (unsigned)pf);
		}
		pf = its;
		if (pf == PF_X420 && (width > f->width || height > f->height)) {
			/* (4K of the front and the 3x lens: the view without one is in eight bits. As large as the sensor has it, then,
			 * and made larger here) */
			const float fits = fminf((float)f->width / width, (float)f->height / height);

			width = (uint32_t)(width * fits / 2 + 0.01f) * 2;
			height = (uint32_t)(height * fits / 2 + 0.01f) * 2;
			stride = (width * 2 + 63) & ~63u;
			smaller = true;
		}
		v.cut[k] = direct_cut(f, width, height, stride, zoom, &left[k]);
		rest = fmaxf(rest, left[k]);
	}
	/* (not from one lens to another, where the pictures are laid over one another as they are shown) */
	const bool graph = video_format(pf) && !smaller && !mix.on && rest <= GRAPH_MOST && __atomic_load_n(&steadied, __ATOMIC_ACQUIRE);
	if (!graph) {
		left[0] = left[1] = 1;
	}
	v.flags = pf == PF_X420 ? HAKIOS_CAMERA_VIEW_VIDEO_RANGE | HAKIOS_CAMERA_VIEW_HDR : pf == PF_420V ? HAKIOS_CAMERA_VIEW_VIDEO_RANGE : 0;
	if (v.cut[0].width > f->width || v.cut[0].height > f->height) {
		return direct_none(d, device, "%ux%u is larger than the sensor's %ux%u", v.cut[0].width, v.cut[0].height, f->width, f->height);
	}
	if (v.cut[0].width == d->refused_w && v.cut[0].height == d->refused_h && v.cut[1].width == d->refused_w2) {
		return direct_none(d, device, "%ux%u and %ux%u refused before", v.cut[0].width, v.cut[0].height, v.cut[1].width,
		    v.cut[1].height);
	}
	if (v.id == 0 || memcmp(&v, &d->view, sizeof(v)) != 0 || d->rest[v.id] != rest || d->shown[v.id] != shown || d->cut[v.id] != zoom ||
	    memcmp(d->left[v.id], left, sizeof(left)) != 0) {
		struct {
			struct hakios_camera_command c;
			struct hakios_camera_view v;
		} send = { { .command = HAKIOS_CAMERA_IFE_VIEW, .bytes = sizeof(v) }, v };
		_Static_assert(sizeof(send) == sizeof(send.c) + sizeof(send.v), "what the kernel reads");
		bool other = v.id == 0 || v.flags != d->view.flags;

		if (v.id == 0) {
			d->seen = 0;
		}
		for (int k = 0; k < 2; k++) {
			other |= v.cut[k].width != d->view.cut[k].width || v.cut[k].height != d->view.cut[k].height ||
			    v.cut[k].stride != d->view.cut[k].stride;
		}
		/* (on from the last sensor's, whose last one is still at work, fitted to this) */
		send.v.id = v.id = (v.id != 0 ? v.id : d->last_id) % 255 + 1;
		d->last_id = (uint8_t)v.id;
		d->shown[v.id] = shown;
		d->cut[v.id] = zoom;
		d->rest[v.id] = rest;
		memcpy(d->left[v.id], left, sizeof(left));
		d->sent[v.id] = f->sequence;
		if (write(device, &send, sizeof(send)) != (ssize_t)sizeof(send)) {
			say("no %ux%u and %ux%u view from the kernel (%s): drawn from the whole frame", v.cut[0].width, v.cut[0].height,
			    v.cut[1].width, v.cut[1].height, strerror(errno));
			d->refused_w = v.cut[0].width;
			d->refused_h = v.cut[0].height;
			d->refused_w2 = v.cut[1].width;
			return direct_none(d, device, "refused");
		}
		for (unsigned k = 0; other && k < moving; k++) {
			say("%s: %ux%u stride %u %s from the IFE at %u,%u of %ux%u", d->o[k].out->name, v.cut[k].width, v.cut[k].height,
			    v.cut[k].stride, pf == PF_X420 ? "HDR" : pf == PF_420V ? "video range" : "full range", v.cut[k].x, v.cut[k].y, v.cut[k].scaled_width,
			    v.cut[k].scaled_height);
		}
		d->view = v;
		d->why[0] = 0;
	}
	for (unsigned k = 0; k < moving; k++) {
		d->o[k].out->video_range = video_format(pf);
		d->o[k].out->last_w = (uint32_t)CVPixelBufferGetWidth(like[k]);
		d->o[k].out->last_h = (uint32_t)CVPixelBufferGetHeight(like[k]);
	}
	if ((rest > 1.001f && !graph) || f->upside_down == 1 || smaller) {
		/* (a frame or two that are on their way into them are lost) */
		direct_take_back(d, device);
		return true;
	}
	for (unsigned k = 0; k < moving; k++) {
		struct direct_output *a = &d->o[k];

		while (a->n < OFFERS && (a->spare != NULL || (a->spare = ahead_buffer(a->out)) != NULL)) {
			struct hakios_camera_offer offer = { .surface = IOSurfaceGetID(CVPixelBufferGetIOSurface(a->spare)), .cut = k };

			if (ioctl(device, HAKIOS_CAMERA_OFFER, &offer) != 0) {
				if (errno == EBUSY || errno == EINVAL) {
					CVPixelBufferRelease(a->spare);
					a->spare = NULL;
				}
				return true;            /* (else the session with that view is still to begin) */
			}
			a->offered[a->n].pb = a->spare;
			a->offered[a->n++].sid = offer.surface;
			a->spare = NULL;
			if (offer.held < a->n) {
				/* a session ended with some of them */
				direct_take_back(d, device);
				return true;
			}
		}
	}
	return true;
}

/* The buffer of that surface, taken off those offered for that picture. */
static CVPixelBufferRef
direct_taken(struct direct *d, int k, uint32_t sid)
{
	struct direct_output *a = &d->o[k];

	for (unsigned i = 0; sid != 0 && i < a->n; i++) {
		if (a->offered[i].sid == sid) {
			CVPixelBufferRef pb = a->offered[i].pb;

			a->offered[i] = a->offered[--a->n];
			return pb;
		}
	}
	return NULL;
}

static void *
worker(void *context)
{
	CMBaseObjectRef o = context;
	struct stream *s = stream_of(o);
	struct hakios_camera_frame head;
	struct isp isp;
	struct isp_stats st = { 0 }, preview_stats = { 0 };
	/* the main lens's colours, of all its picture and where the 3x one's is, its white balance, length and light: until the first of
	 * another's */
	float parts[2][ISP_PARTS][2] = { { { 0 } } }, parts_wb[3] = { 0 }, parts_length = 0, parts_light = 0;
	uint8_t *buffer = NULL;
	uint64_t prof_offer = 0, prof_read = 0, prof_isp = 0, prof_deliv = 0, prof_frames = 0;
	size_t bytes = 0, raw_cap = 0, preview_cap = 0;
	uint32_t tuned_for = ~0u;
	uint32_t switched_to = HAKIOS_CAMERA_NONE;
	struct stream *last_stream = NULL;      /* ... the last delivered picture's, and its lens's length with the zoom */
	float last_long = 0, last_crop = 1, zoom_before = 1;
	struct stream *held = NULL;             /* whose pictures the last were: they go on until another lens's come */
	uint32_t ife_scale_sent = 0, beside_sent = HAKIOS_CAMERA_NONE;
	uint32_t fps_sent = 30u;                /* the mode asked of the kernel: frames a second, and a video's shape << 16 */
	bool has_preview = false, preview_using_raw = false, ioctl_read_ok = true;
	struct ife_iq_state ife_iq = { 0 };
	float lux = -1, cct = -1;
	uint64_t a3_sequence = 0, a3_ns = 0, wb_age_ns = 0;     /* the last frame; since exposure and white balance ran; since the sensor's first */
	struct af af = { 0 };
	struct exposure_bias current_bias = { .gain = 256 }, applied_bias = current_bias;
	uint64_t bias_sequence = 0;
	float locked_base_bias = 0, locked_digital = 1;
	bool was_ae_locked = false;
	struct flash flash = { .fd = -1 };
	struct direct direct = { 0 };
	CVPixelBufferRef taken[2] = { NULL, NULL };     /* the graph's buffers that the frame in hand was written into */
	struct still_job still_job = { .lock = PTHREAD_MUTEX_INITIALIZER, .changed = PTHREAD_COND_INITIALIZER,
	    .up = { .fd = -1 } };
	bool warmed = false;                    /* the ICP asked up for the sensor in use */
	bool lens_still = false;                /* HAKIOS_CAMERA_STILL_LENS as last sent */
	int device = open(HAKIOS_CAMERA_DEVICE, O_RDWR), failures = 0, faults = 0;

	pthread_setname_np("hakios-camera");
	pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
	if (device < 0) {
		if (errno == EIO) {
			__atomic_store_n(&kernel_fault, true, __ATOMIC_RELEASE);
		}
		say("no %s (%s): no frames", HAKIOS_CAMERA_DEVICE, strerror(errno));
		/* (the next start takes this one back and makes a worker anew: not taken for one still running) */
		__atomic_store_n(&s->worker_done, true, __ATOMIC_RELEASE);
		return NULL;
	}
	static pthread_once_t shadings_once = PTHREAD_ONCE_INIT;
	shadings_device = device;
	(void)pthread_once(&shadings_once, give_shadings_once);
	int tap_token = -1, tap_changed;
	if (notify_register_check(HAKIOS_CAMERA_TAP_NAME, &tap_token) == NOTIFY_STATUS_OK) {
		(void)notify_check(tap_token, &tap_changed); /* drain the initial notification */
	}
	isp_init(&isp);
#ifdef HAKIOS_IOS27
	char board[32] = { 0 };
	size_t board_size = sizeof(board);
	isp.fit_preview = sysctlbyname("hw.board.name", board, &board_size, NULL, 0) == 0 && strcmp(board, "negroni") == 0;
#endif
	CMBaseObjectRef partner_obj = (o == all_streams[0]) ? all_streams[2] : (o == all_streams[2]) ? all_streams[0] : NULL;
	struct stream *partner = partner_obj != NULL ? stream_of(partner_obj) : NULL;

	while (__atomic_load_n(&s->running, __ATOMIC_ACQUIRE) && failures < 5) {
		ssize_t n;

		for (int k = 0; k < 2; k++) {
			if (taken[k] != NULL) {
				CVPixelBufferRelease(taken[k]);
				taken[k] = NULL;
			}
		}
		bool co_running = partner != NULL && __atomic_load_n(&partner->running, __ATOMIC_ACQUIRE);
		struct stream *active = s;
		if (co_running) {
			int sel = __atomic_load_n(&dual_selected, __ATOMIC_ACQUIRE);
			active = (sel == 2 && all_streams[2] != NULL) ? stream_of(all_streams[2]) : stream_of(all_streams[0]);
		}
		/*
		 * From one lens of the back to another the kernel goes over between two frames, the other running already
		 * (HAKIOS_CAMERA_BESIDE): asked for here, and the pictures are the last lens's, for the stream they were for,
		 * until the first of the other's.
		 */
		struct stream *const chosen = active;
		bool pending = false;
		if (buffer != NULL && held != NULL && head.sensor != head.darwin_front && !chosen->camera->front) {
			const float zoom = effective_zoom(chosen, co_running);
			const uint32_t to = sensor_of(chosen->camera, &head, zoom);

			pending = to != head.sensor;
			if (pending ? switched_to != to : switched_to != HAKIOS_CAMERA_NONE) {
				struct hakios_camera_command c = { .command = HAKIOS_CAMERA_SENSOR, .a = to, .b = ~0u };

				switched_to = pending ? to : HAKIOS_CAMERA_NONE;
				say("stream: %s zoom %.2fx (eff %.2fx) switching sensor %u -> %u", chosen->camera->name, chosen->zoom, zoom,
				    head.sensor, to);
				(void)write(device, &c, sizeof(c));
			}
			if (pending) {
				active = held;
			}
		}
		held = active;

		if (buffer == NULL) {
			/* (another sensor, or another start: its views begin anew) */
			direct_take_back(&direct, device);
			direct.view.id = 0;
			direct.refused_w = direct.refused_h = direct.refused_w2 = 0;
			n = read(device, &head, sizeof(head));
			if (n != (ssize_t)sizeof(head)) {
				failures += n < 0 && errno == EAGAIN ? 0 : 1;
				if (n < 0 && errno == EIO && ++faults >= 3) {
					say("the kernel's camera has had a fault: no frames");
					__atomic_store_n(&kernel_fault, true, __ATOMIC_RELEASE);
					break;
				}
				continue;
			}
			float eff_zoom = effective_zoom(active, co_running);
			uint32_t want = sensor_of(active->camera, &head, eff_zoom);
			if (head.sensor != want) {
				/* another camera's frames (the kernel's last sensor): changed, and the next ones are this one's */
				if (switched_to != want) {
					struct hakios_camera_command c = { .command = HAKIOS_CAMERA_SENSOR, .a = want, .b = ~0u };

					switched_to = want;
					say("the kernel's frames are camera %u's: to %u, the %s", head.sensor, c.a, active->camera->name);
					(void)write(device, &c, sizeof(c));
				}
				usleep(2000);   /* (a look at a frame does not use it up: the same one would be there at once) */
				continue;
			}
			switched_to = HAKIOS_CAMERA_NONE;
			/*
			 * (a header that no buffer is to be sized from, or whose frame the ISP would read past the end of: anything
			 * but RAW10, too small, or lines too short for their pixels -- any stride of at least the width was taken
			 * here, where RAW10 takes five bytes for four pixels)
			 */
			if (head.header_bytes < sizeof(head) || head.header_bytes > 4096 || !isp_frame_readable(&head) ||
			    (uint64_t)head.stride * head.height > (64u << 20)) {
				failures++;
				continue;
			}
			raw_cap = (size_t)head.stride * head.height;
			preview_cap = 0;
			has_preview = false;
			if (head.preview_width >= 2 && !(head.preview_width & 1) && head.preview_height >= 2 &&
			    !(head.preview_height & 1) && head.preview_stride >= head.preview_width) {
				size_t pbytes = (size_t)head.preview_stride * head.preview_height * 3 / 2;
				/* (the largest there is: later frames may have a larger picture than this one; HDR's samples are two bytes) */
				size_t max_ife = (size_t)4096 * 2 * 3008 * 3 / 2;
				preview_cap = pbytes > max_ife ? pbytes : max_ife;
				has_preview = true;
			}
			bytes = head.header_bytes + raw_cap + preview_cap;
			buffer = malloc(bytes);
			if (buffer == NULL) {
				say("could not allocate %zu bytes for a camera frame", bytes);
				break;
			}
			say("frames of %ux%u from the kernel (the %s)", head.width, head.height, active->camera->name);
			continue;
		}
		pthread_mutex_lock(&active->lock);
		bool graph_now = active->graph_running;
		uint32_t out0_w = active->out[0].last_w, out0_h = active->out[0].last_h;
		const bool wide = active->out[0].video_range && out0_w > 0 && out0_w * 9 == out0_h * 16;
		unsigned stills_now = active->stills_wanted + active->flash_stills;
		double max_fps_now = active->max_fps;
		pthread_mutex_unlock(&active->lock);
		/*
		 * photographs on their own thread, from the RAW10: through the ICP, whatever size the IFE's picture is, or for a
		 * sensor whose IFE gives no picture of its whole size, by the processors
		 */
		const bool icp_size = head.width == 4000 && head.height == 3008;
		struct icp_place icp_at;
		const bool icp_stills = !icp_absent && icp_place(&head, &icp_at);
		const bool beside = !still_failed(&still_job) && (icp_stills || (!icp_size));
		const unsigned ife_stills = beside ? 0 : stills_now;
		pthread_mutex_lock(&s->controls_lock);
		bool af_now_peek = s->af_now;
		pthread_mutex_unlock(&s->controls_lock);

		uint32_t want_fps = max_fps_now >= 200 ? 240u : max_fps_now >= 100 ? 120u : max_fps_now >= 50 ? 60u : 30u;
		__atomic_store_n(&g_target_fps, want_fps, __ATOMIC_RELEASE);     /* (sensor_of() goes by it, and the encoder) */
		/* (a partner's stream is given its first picture from the frame in hand, further below: copied for that) */
		bool prime = false;
		if (co_running) {
			struct stream *other = active == s ? partner : s;

			pthread_mutex_lock(&other->lock);
			prime = other->graph_running && other->out[0].delivered == 0 && other->out[0].handler != NULL &&
			    other->out[0].config != NULL && other->graph_frames == 0;
			pthread_mutex_unlock(&other->lock);
		}
		const float shown_now = effective_zoom(active, co_running);
		pthread_mutex_lock(&active->lock);
		/* (a photograph has the middle 4000 of the ultra-wide's 4080 pixels: the preview shows the same) */
		const float inner = icp_stills && !active->out[0].video_range ?
		    fmaxf(1, fminf(head.width, head.height * 4 / 3.0f) / fminf(icp_at.width, icp_at.height * 4 / 3.0f)) : 1;
		const float cut_now = lens_cut(&head, shown_now, co_running);
		const uint64_t offering = mach_absolute_time();
		const bool viewing = direct_offer(&direct, active, device, &head, inner *
		    (mix.on && head.sensor == mix.sensor && mix_ns(mix.since, mach_absolute_time()) < MIX_NS ? fmaxf(1, cut_now / MIX_MARGIN) : cut_now), shown_now,
		    !has_preview || !ife_iq.sent || !ioctl_read_ok || ife_stills > 0 || preview_using_raw || (prime && active->graph_frames < 30 && isp.headroom <= 1));
		const uint64_t offered = mach_absolute_time();
		pthread_mutex_unlock(&active->lock);
		if (viewing) {
			ife_scale_sent = 0;
		}
		const bool steady = __atomic_load_n(&hakios_camera_steady, __ATOMIC_ACQUIRE) && active->out[0].video_range && active->max_fps <= 60;

		__atomic_store_n(&steadied, steady, __ATOMIC_RELEASE);
		if (steady != lens_still) {
			struct hakios_camera_command lc = { .command = HAKIOS_CAMERA_STILL_LENS, .a = steady };

			lens_still = steady;
			(void)write(device, &lc, sizeof(lc));
			say("the picture is %s", steady ? "steadied by the graph: the lens is held in its middle" : "no more steadied: the lens moves again");
		}
		if (has_preview && graph_now && out0_w > 0) {
			const uint32_t mode = want_fps | (uint32_t)wide << 16;

			if (fps_sent != mode) {
				struct hakios_camera_command fc = {
					.command = HAKIOS_CAMERA_FPS, .a = want_fps, .b = wide,
				};
				if (write(device, &fc, sizeof(fc)) == (ssize_t)sizeof(fc)) {
					say("stream: a mode for %u fps%s asked for (max_fps=%.1f)", want_fps, wide ? ", 16:9," : "", max_fps_now);
					fps_sent = mode;
				}
			}
			/* (4K video: the whole width made 3840 by the IFE; of 4000 the middle was cut out, a view 4 % narrower) */
			uint32_t want_w = ife_stills != 0 ? 4000u : out0_w <= 1920 ? 1920u : out0_w <= 2304 ? 2304u : out0_w == 3840 ? 3840u : 4000u;
			/* (no more than the sensor's frame, and in its shape: a mode for video is 16:9) */
			want_w = (want_w < head.width ? want_w : head.width) & ~15u;
			uint32_t want_h = ((uint32_t)((uint64_t)want_w * head.height / head.width) + 4) & ~7u;
			want_h = want_h < head.height ? want_h : head.height & ~7u;
			/* (another sensor's first frames have the last one's view already, fitted to it: the same sizes, no new start) */
			const bool fitted = head.view != 0 && direct.view.id == 0 && !ife_iq.sent;
			if (!viewing && !fitted && ife_scale_sent != want_w) {
				struct hakios_camera_command sc = {
					.command = HAKIOS_CAMERA_IFE_SCALE, .a = want_w, .b = want_h,
				};
				if (write(device, &sc, sizeof(sc)) == (ssize_t)sizeof(sc)) {
					ife_scale_sent = want_w;
				}
			}
		}

		/*
		 * The lens the zoom comes to next runs already: from 1x the ultra-wide, where the graph has it, from 2x on the
		 * telephoto; beside either of those the main one. Nothing beside the front camera, nor beside Slo-mo.
		 */
		uint32_t next = HAKIOS_CAMERA_NONE;
		if (graph_now && !active->camera->front && want_fps <= 60) {
			const bool far = shown_now >= (beside_sent == sensor_tele ? 1.8f : 2.0f);

			next = head.sensor != head.darwin_back ? head.darwin_back : far ? sensor_tele : co_running ? sensor_uw : HAKIOS_CAMERA_NONE;
		}
		if (next != beside_sent && !pending) {
			struct hakios_camera_command bc = { .command = HAKIOS_CAMERA_BESIDE, .a = next };

			beside_sent = next;
			(void)write(device, &bc, sizeof(bc));
		}

		bool recording_now = hakios_iris_movie_active();
		/*
		 * Exposure and white balance need the RAW10 frame, 19 MB to copy: ten times a second, five while a movie is
		 * recorded, and sooner while an exposure asked for has not come. What they keep level goes by the time that
		 * passed (isp_share()), not by how often they are run; focus goes by the IFE's picture, of every frame.
		 */
		const uint64_t a3_every = recording_now ? 200000000 : isp.asked ? 60000000 : 100000000;
		bool next_3a = !graph_now || s->frames < 15 || af_now_peek || stills_now > 0 || a3_ns >= a3_every;
		bool want_raw = !has_preview || !ife_iq.sent || preview_using_raw || next_3a || stills_now > 0;
		bool crop_16_9 = has_preview && !viewing && ife_stills == 0 &&
		    out0_w > 0 && out0_h > 0 && out0_w * 9 == out0_h * 16;
		bool got_raw = true;

		uint64_t t0 = mach_absolute_time();
		if (ioctl_read_ok) {
			struct hakios_camera_read req = {
				.header = (uintptr_t)buffer,
				.raw = want_raw ? (uintptr_t)(buffer + head.header_bytes) : 0,
				.preview = has_preview ? (uintptr_t)(buffer + head.header_bytes + raw_cap) : 0,
				.header_size = (uint32_t)head.header_bytes,
				.raw_size = want_raw ? (uint32_t)raw_cap : 0,
				.preview_size = has_preview ? (uint32_t)preview_cap : 0,
				.flags = (crop_16_9 ? HAKIOS_CAMERA_READ_CROP_16_9 : 0) | HAKIOS_CAMERA_READ_SURFACE |
				    /* (a movie's all, one after the other; else the newest: a preview is not to lag) */
				    (viewing && active->out[0].video_range ? HAKIOS_CAMERA_READ_IN_TURN : 0),
			};
			if (ioctl(device, HAKIOS_CAMERA_READ, &req) == 0) {
				n = (ssize_t)bytes;
				got_raw = want_raw;
				for (int k = 0; k < 2; k++) {
					taken[k] = direct_taken(&direct, k, ((const struct hakios_camera_frame *)buffer)->surface[k]);
				}
			} else if (errno == ENOTTY) {
				ioctl_read_ok = false;
				n = read(device, buffer, head.header_bytes + raw_cap +
				    (has_preview ? (size_t)head.preview_stride * head.preview_height * 3 / 2 : 0));
			} else {
				n = -1;
			}
		} else {
			size_t rbytes = head.header_bytes + raw_cap +
			    (has_preview ? (size_t)head.preview_stride * head.preview_height * 3 / 2 : 0);
			n = read(device, buffer, rbytes);
			if (n == (ssize_t)rbytes) {
				n = (ssize_t)bytes;
			}
		}
		uint64_t t1 = mach_absolute_time();

		const struct hakios_camera_frame *f = (const void *)buffer;

		/*
		 * (each frame the shape the buffer was sized for: a sensor or mode changed meanwhile -- another opener's
		 * HAKIOS_CAMERA_SENSOR -- would have the ISP read past the buffer's end. Back to the header, sized anew.
		 * A smaller frame comes as a short read, its header whole: that is a change of shape too, not a failure --
		 * five of them in a row ended the frames for good)
		 */
		if (n >= (ssize_t)sizeof(head) && !same_shape(f, &head)) {
			say("the kernel's frames changed shape (%ux%u, camera %u): sized again", f->width, f->height, f->sensor);
			if (f->sensor != head.sensor) {
				has_preview = false;
				memset(&ife_iq, 0, sizeof(ife_iq));
			}
			ife_scale_sent = 0;
			isp.asked = false;      /* (an exposure in the other mode's lines) */
			free(buffer);
			buffer = NULL;
			continue;
		}
		if (n != (ssize_t)bytes) {
			if (n < 0 && errno == EIO) {
				/* (the session ended; the next read begins another. Three in a row, or the camera is off: it is the camera) */
				if (++faults >= 3) {
					say("the kernel's camera has had a fault: no more frames");
					__atomic_store_n(&kernel_fault, true, __ATOMIC_RELEASE);
					break;
				}
				say("the kernel's camera session failed: another one");
				free(buffer);
				buffer = NULL;
				has_preview = false;
				ife_scale_sent = 0;
				memset(&ife_iq, 0, sizeof(ife_iq));
				continue;
			}
			failures += n < 0 && errno == EAGAIN ? 0 : 1;
			continue;
		}
		failures = 0;
		faults = 0;

		const uint8_t *raw = buffer + f->header_bytes;
		const uint8_t *preview = has_preview ? raw + raw_cap : NULL;
		bool native_ife = preview != NULL && icp_size && f->preview_width == f->width && f->preview_height == f->height;
		struct hakios_camera_command c;

		float window[4];
		pthread_mutex_lock(&s->controls_lock);
		uint64_t tap;
		if (tap_token >= 0 && notify_check(tap_token, &tap_changed) == NOTIFY_STATUS_OK && tap_changed &&
		    notify_get_state(tap_token, &tap) == NOTIFY_STATUS_OK) {
			float x = (float)(tap >> 16) / HAKIOS_CAMERA_TAP_SCALE;
			float y = (float)(tap & HAKIOS_CAMERA_TAP_SCALE) / HAKIOS_CAMERA_TAP_SCALE;
			if (x <= 1) {
				/* The same 187 x 250 thousandths window that the capture service uses for a tap. */
				s->af_window[0] = fminf(0.813f, fmaxf(0, x - 0.0935f));
				s->af_window[1] = fminf(0.75f, fmaxf(0, y - 0.125f));
				s->af_window[2] = s->af_window[0] + 0.187f;
				s->af_window[3] = s->af_window[1] + 0.25f;
				s->af_strict = true;
				s->af_now = true;
				s->af_locked = s->ae_locked = false;
				s->ae_spot = true;
				say("focus: repeated tap at %.3f %.3f", x, y);
			}
		}
		focus_window(s, window);
		if (f->upside_down == 1) {
			/* (it is a place in the picture as given, turned half round; what is measured is the sensor's) */
			float w[4];

			memcpy(w, window, sizeof(w));
			window[0] = 1 - w[2];
			window[1] = 1 - w[3];
			window[2] = 1 - w[0];
			window[3] = 1 - w[1];
		}
		bool af_now = s->af_now, af_locked = s->af_locked, ae_locked = s->ae_locked, ae_spot = s->ae_spot,
		    awb_locked = s->awb_locked;
		s->af_now = false;
		struct exposure_bias requested_bias = s->exposure_bias;
		pthread_mutex_unlock(&s->controls_lock);

		/*
		 * In BackWideDual (N104), CMCapture applies the FES-to-output scale (4032 / 2304 = 1.75x)
		 * to Back Camera's ZoomFactor at 1x because Apple's ISP runs PrimaryScaler on the overscanned
		 * FES buffer. Our pipeline renders directly from the full sensor, so divide that out for
		 * sensor selection and ISP digital crop while still echoing raw active->zoom in metadata.
		 */
		float eff_zoom = effective_zoom(active, co_running);
		uint32_t want = sensor_of(active->camera, f, eff_zoom);
		/* (of the back's lenses the start of this loop sees to it) */
		if (f->sensor != want && (active->camera->front || f->sensor == f->darwin_front)) {
			struct hakios_camera_command c = { .command = HAKIOS_CAMERA_SENSOR, .a = want, .b = ~0u };
			say("stream: %s zoom %.2fx (eff %.2fx) switching sensor %u -> %u", active->camera->name, active->zoom, eff_zoom, f->sensor, want);
			(void)write(device, &c, sizeof(c));
			free(buffer);
			buffer = NULL;
			has_preview = false;
			ife_scale_sent = 0;
			memset(&ife_iq, 0, sizeof(ife_iq));
			switched_to = want;
			continue;
		}
		{
			static uint64_t last_time;
			static uint32_t last_sensor = HAKIOS_CAMERA_NONE;

			if (f->sensor != last_sensor && last_time != 0 && f->time > last_time) {
				say("another lens: no picture for %u ms (camera %u to %u)", (unsigned)(still_ms(last_time) - still_ms(f->time)), last_sensor, f->sensor);
				if (last_stream != NULL && last_sensor != f->darwin_front && f->sensor != f->darwin_front && last_long > 0 &&
				    mix_ns(last_time, f->time) < 450e6) {
					mix_begin(last_stream, f, last_long, last_crop);
				}
			}
			if (f->sensor != last_sensor && !mix.on) {
				last_long = 0;
			}
			last_time = f->time;
			last_sensor = f->sensor;
			mix.shown = lens_cut(f, eff_zoom, co_running);
		}
		if (f->view != 0 && (direct.view.id == 0 || f->view == direct.fitted)) {
			/*
			 * A view the kernel fitted to this sensor, of all of its frame: the rest of the zoom is drawn. The zoom is the one
			 * the graph counts on for this picture (see zoom_before), so that it has nothing to add.
			 */
			if (!active->camera->super_wide && mix.on) {
				eff_zoom = fmaxf(1, zoom_before / (co_running ? 1.92896f : 1));
				mix.shown = lens_cut(f, eff_zoom, co_running);
			}
			direct.fitted = f->view;
			const float z = mix.on ? fmaxf(1, mix.shown / MIX_MARGIN) : mix.shown;

			direct.shown[f->view] = eff_zoom;
			direct.cut[f->view] = direct.rest[f->view] = z;
			direct.left[f->view][0] = direct.left[f->view][1] = 1;
		} else if (f->view != 0) {
			direct.seen = f->view;
			direct.fitted = 0;
		}
		eff_zoom = direct_zoom(&direct, f, eff_zoom);
		if (f->full_width != 0) {
			const float area[4] = { (float)f->area_x / f->full_width, (float)f->area_y / f->full_height,
				(float)f->area_width / f->full_width, (float)f->area_height / f->full_height };

			if (memcmp(area, isp.area, sizeof(area)) != 0) {
				memcpy(isp.area, area, sizeof(area));
				a3_ns = 1000000000;     /* (its lens shading with the next frame) */
			}
		}
		bool first_of_lens = false;

		isp_exposed(&isp, f);
		if (f->sensor != tuned_for) {
			const uint32_t last = tuned_for;

			tuned_for = f->sensor;
			still_wait(&still_job);
			still_job.dark_lines = 0;       /* (its exposure went with it) */
			still_drop_more(&still_job);    /* (as did a photograph half gathered) */
			warmed = false;
			lux = -1;
			cct = -1;
			wb_age_ns = a3_ns = 0;          /* (the last lens's frames are not this one's time) */
			a3_sequence = 0;
			isp.asked = false;
			if (f->digital == 0 && !mix.on) {
				isp.digital = 1;        /* (the driver knows none) */
			}
			/* (an exposure held goes on from what this one begins with) */
			locked_digital = isp.digital / exp2f(isp.exposure_bias - locked_base_bias);
			/*
			 * (one that ran beside the last begins with an exposure reckoned from that one's. What is wrong with it is put
			 * right at once and in one go, while the last one's picture and light still lie over it: mix_apply())
			 */
			first_of_lens = mix.on;
			isp.anew = isp.anew || mix.on;
			memset(&af, 0, sizeof(af));
			const float light = isp.tuning != NULL && isp.wb_settled ? isp_cct(&isp) : 0;
			load_tuning(&isp, f);
			if (isp.tuning != NULL && isp.tuning->refs >= 4 && isp.tuning->ref[3][0] > 0 && isp.tuning->ref[3][1] > 0) {
				/* The sensor's D50 reference light, or the light the last lens was found to be in. */
				float r0 = 1.0f / isp.tuning->ref[3][0], b0 = 1.0f / isp.tuning->ref[3][1];
				isp.wb[0] = r0 < 0.5f ? 0.5f : r0 > 4.0f ? 4.0f : r0;
				isp.wb[1] = 1.0f;
				isp.wb[2] = b0 < 0.5f ? 0.5f : b0 > 4.0f ? 4.0f : b0;
				isp_light(&isp, light);
			} else {
				isp.wb[0] = isp.wb[1] = isp.wb[2] = 1.0f;
			}
			/*
			 * (the main lens's white balance for the other two of the back: the 3x one sees a ninth of its view and counts
			 * for that; the 0.5x one three times of it)
			 */
			isp.around = 0;
			if (light > 0 && f->sensor != f->darwin_back && f->sensor != f->darwin_front && last != f->darwin_front) {
				isp_around(&isp, &st, f->sensor == sensor_tele ? 8 : 3);
			}
			parts_light = isp.around > 0 && last == f->darwin_back ? light : 0;
			if (light > 0) {
				isp_tune(&isp, lux_index(&isp, f), light);      /* (measured with its own shading from the first frame on) */
			}
		}

		if (still_dark_frame(&still_job, device, f, got_raw ? raw : NULL)) {
			continue;
		}
		const uint64_t this_frame_ns = (uint64_t)f->frame_lines * f->line_ns;
		uint64_t passed = a3_sequence != 0 && f->sequence > a3_sequence ? f->sequence - a3_sequence : 1;

		a3_sequence = f->sequence;
		a3_ns += (passed > 30 ? 30 : passed) * this_frame_ns;
		bool run_3a = got_raw && (next_3a || af_now || first_of_lens);
		isp.wb_locked = awb_locked;
		if (run_3a) {
			const uint64_t since = a3_ns;
			const float headroom = f->preview_format == 1 ? HDR_HEADROOM : 1;

			if (isp.headroom != headroom) {
				isp.headroom = headroom;
				isp.anew = true;
			}
			a3_ns = 0;
			wb_age_ns += since;
			isp_measure(&isp, f, raw, ae_spot ? window : NULL, &st);
			memset(&preview_stats, 0, sizeof(preview_stats));
			if (preview != NULL && f->view == 0) {
				isp_measure_preview(&isp, f, preview, ae_spot ? window : NULL, &preview_stats);
				if (ife_iq.sent) {
					preview_using_raw = false;
				} else {
					bool overbright = isp_preview_overbright(&st, &preview_stats, preview_using_raw);
					if (overbright != preview_using_raw) {
						say("preview: switching to %s (IFE/RAW10 mean %.0f/%.0f, near white %.1f%%/%.1f%%)",
						    overbright ? "RAW10" : "IFE", preview_stats.mean[1], st.mean[1], 100 * preview_stats.near_white,
						    100 * st.near_white);
						preview_using_raw = overbright;
					}
				}
			}
			/* (quickly in a camera's first second: from D50 to the light there is, before anyone looks) */
			const bool fresh = wb_age_ns < 1000000000;
			isp.lux = lux_index(&isp, f);
			if (fresh) {
				isp.around_lux = isp.lux;       /* (by this lens's exposure, once it has found it) */
			}
			if (f->sensor == f->darwin_back) {
				const struct hakios_camera_frame longer = { .sensor = sensor_tele, .darwin_back = f->darwin_back,
					.darwin_front = f->darwin_front };

				/* (of its lines the middle at 60 frames a second: sensor_of()) */
				const float middle = __atomic_load_n(&g_target_fps, __ATOMIC_ACQUIRE) > 30 ? 3264.0f / 2400 : 1;

				parts_length = lens_length(f);
				isp_parts(&isp, f, raw, 1, parts[0]);
				isp_parts(&isp, f, raw, middle * lens_length(&longer) / parts_length, parts[1]);
				memcpy(parts_wb, isp.wb, sizeof(parts_wb));
			} else if (parts_light > 0) {
				const float was[3] = { isp.wb[0], isp.wb[1], isp.wb[2] };
				float own[ISP_PARTS][2], by[2] = { 1, 1 };

				isp_parts(&isp, f, raw, parts_length / lens_length(f), own);
				const int same = isp_match(&isp, parts_light, parts_wb, parts[f->sensor == sensor_tele], own, by);

				/* (its first frames are too dark for it where it takes less light, until its exposure is found) */
				if (same > 0 || wb_age_ns > (same < 0 ? 600000000 : 3000000000)) {
					say("white balance: by the same parts of the scene as the main lens's: %s, the lights' red x%.3f blue x%.3f (%.0f K), "
					    "after %llu ms", same > 0 ? "matched" : same < 0 ? "they do not agree" : "too dark", by[0], by[1], parts_light,
					    (unsigned long long)(wb_age_ns / 1000000));
					parts_light = 0;
				}
				if (same > 0) {
					if (wb_age_ns > 300000000) {
						memcpy(isp.wb, was, sizeof(was));       /* (seen by now: isp_awb() goes there, no jump) */
					}
					isp_measure(&isp, f, raw, ae_spot ? window : NULL, &st);
				}
			}
			isp_awb(&isp, &st, isp_share(since, fresh ? 0.1f : 0.5f));
			/*
			 * Slowly, a second or so: the colour temperature is guessed from the white balance, the tuning it
			 * picks changes what the white balance sees, and the colour matrix makes every swing of it plain.
			 */
			lux = lux < 0 ? lux_index(&isp, f) : lux + (lux_index(&isp, f) - lux) * isp_share(since, fresh ? 0.1f : 0.3f);
			cct = cct < 0 ? colour_temperature(&isp) : cct + (colour_temperature(&isp) - cct) * isp_share(since, fresh ? 0.2f : 1.0f);
			isp_tune(&isp, lux, cct);
		}
		isp.zoom = lens_cut(f, eff_zoom, co_running);
		isp.turned = f->upside_down == 1;
		float bias = log2f(requested_bias.gain / 256.0f);
		if (ae_locked && !was_ae_locked) {
			locked_base_bias = isp.exposure_bias;
			locked_digital = isp.asked ? isp.asked_digital / 4096.0f : isp.digital;
		}
		was_ae_locked = ae_locked;
		isp.exposure_bias = bias;
		if (requested_bias.gain != current_bias.gain || requested_bias.command_id != current_bias.command_id) {
			current_bias = requested_bias;
			bias_sequence = f->sequence;
		}
		if (af_now) {
			say("tap controls: focus %u, exposure %u lines gain %u/%u, spot %s (green %.0f of frame mean %.0f), bias %+.2f EV",
			    f->focus, f->exposure_lines, f->gain, f->gain_unity, ae_spot ? "on" : "off", st.spot_green, st.mean[1], bias);
		}
		bool exposure_arrived = isp.asked && f->sequence > isp.asked_sequence && isp_arrived(&isp, f);
		/* Both preview paths share the RAW10 exposure used by still capture. */
		/* Camera.app requests video-range NV12 for movies (including
		 * single-scaler WideBravo), full-range NV12 for photo preview. */
		pthread_mutex_lock(&active->lock);
		bool video = active->out[0].video_range;
		pthread_mutex_unlock(&active->lock);
		isp.max_frame_lines = (video || crop_16_9 || recording_now || want_fps >= 50u) ? f->frame_lines_min : 0;
		/* (24 frames a second: the sensor's 30, each frame longer) */
		isp.min_frame_lines = max_fps_now >= 20 && max_fps_now < 29.5 && f->line_ns ? (uint32_t)(1e9 / (max_fps_now * f->line_ns)) : 0;
		/* (locked, a slider's movement trims the exposure without the scene being measured again) */
		if (still_job.dark_lines == 0 && (ae_locked ? isp_hold(&isp, f, locked_digital * exp2f(bias - locked_base_bias), &c) :
		    run_3a && isp_ae(&isp, f, &st, &c)) && write(device, &c, sizeof(c)) != (ssize_t)sizeof(c)) {
			isp.asked = false;
		}
		/* (nothing asked of the sensor that has not arrived, and nothing more asked: this frame is the exposure it is to be) */
		bool exposure_settled = ae_locked || !isp.asked;
		if (ae_locked || !isp.asked || (exposure_arrived && f->sequence > bias_sequence)) {
			if (applied_bias.gain != current_bias.gain || applied_bias.command_id != current_bias.command_id) {
				say("exposure bias applied: %+.2f EV at frame %llu (meter level %.1f)", bias,
				    (unsigned long long)f->sequence, st.mean[1]);
			}
			applied_bias = current_bias;
		}
		if (preview != NULL) {
			if (run_3a || !ife_iq.sent) {
				preview_hw_iq = ife_push_iq(device, &ife_iq, &isp);
				ife_push_shading(device, &ife_iq, &isp, f->chip, lux, cct);
			}
		} else {
			preview_hw_iq = false;
		}
		{
			const uint8_t *luma = preview != NULL && ife_iq.sent && !preview_using_raw ? preview : NULL;
			struct hakios_camera_frame lf = *f;
			CVPixelBufferRef looked_at = NULL;
			float lw[4];

			memcpy(lw, window, sizeof(lw));
			if (f->view != 0 && luma != NULL) {
				/* the window is of the whole frame, the picture a piece of it: as if the sensor were that piece */
				const bool whole = direct.view.id == 0;
				/* (the smaller one of two: it says the same by a quarter of a 4K one's pixels, which took 5 ms at every step) */
				const int of = !whole && taken[1] != NULL ? 1 : 0;
				const struct hakios_camera_cut *v = &direct.view.cut[of];
				const float sw = whole ? f->preview_width : v->scaled_width, sh = whole ? f->preview_height : v->scaled_height;

				looked_at = taken[of];
				if (of == 1) {
					lf.preview_width = (uint32_t)CVPixelBufferGetWidth(looked_at);
					lf.preview_height = (uint32_t)CVPixelBufferGetHeight(looked_at);
					lf.preview_stride = (uint32_t)CVPixelBufferGetBytesPerRowOfPlane(looked_at, 0);
				}

				for (int i = 0; i < 4; i++) {
					float at = i & 1 ? (window[i] * sh - (whole ? 0 : v->y)) / lf.preview_height :
					    (window[i] * sw - (whole ? 0 : v->x)) / lf.preview_width;

					lw[i] = fminf(1, fmaxf(0, at));
				}
				lf.width = (uint32_t)(f->width * (lf.preview_width / sw) + 0.5f);
				lf.height = (uint32_t)((uint64_t)lf.width * lf.preview_height / lf.preview_width);
				luma = f->surface[0] == 0 ? preview : NULL;
				if (looked_at != NULL && CVPixelBufferLockBaseAddress(looked_at, kCVPixelBufferLock_ReadOnly) == kCVReturnSuccess) {
					luma = CVPixelBufferGetBaseAddressOfPlane(looked_at, 0);
				}
			}
			af_frame(device, &af, &isp, f, got_raw ? raw : NULL, luma, &lf, lw, window, af_locked, af_now);
			if (looked_at != NULL && luma != NULL) {
				CVPixelBufferUnlockBaseAddress(looked_at, kCVPixelBufferLock_ReadOnly);
			}
		}
		pthread_mutex_lock(&s->controls_lock);
		if (!s->af_now && !af.now && af.state < AF_CLIMB) {
			if (s->lock_after_focus) {
				s->lock_after_focus = false;
				s->af_locked = af_locked = true;
			}
			focus_done.focus = s->focus_command;
		}
		focus_done.manual = s->manual_focus_command;
		pthread_mutex_unlock(&s->controls_lock);
		s->frames++;

		person_at(active, f, af.state >= AF_CLIMB);
		CFDictionaryRef metadata = frame_metadata(&isp, f, &st, active->port, ae_locked, af_locked, af.state >= AF_CLIMB, applied_bias,
		    f->view != 0 ? direct.shown[f->view] : eff_zoom);

		/*
		 * Only once the graph has started the stream. Its PixelBufferHandler blocks hand the buffer
		 * to multiStreamCameraSourceNode_sendBufferToBufferServicingThread, which reaches into the
		 * source node's innards: called before the graph is started (or after it has been torn down)
		 * it walks a pointer that is not there yet and mediaserverd dies of SIGSEGV. The frames
		 * before that are read and thrown away, which is also what settles the exposure.
		 */
		if (metadata != NULL) {
			pthread_mutex_lock(&active->metadata_lock);
			if (active->metadata != NULL) {
				CFRelease(active->metadata);
			}
			active->metadata = CFRetain(metadata);
			pthread_mutex_unlock(&active->metadata_lock);
		}
		struct stream *other = co_running ? (active == s ? partner : s) : NULL;
		flash_frame(&flash, active, other, f, exposure_settled);
		unsigned wanted = stills_pending(active), other_wanted = other != NULL ? stills_pending(other) : 0;
		if (!warmed && graph_now && !video && icp_stills && s->frames >= 15) {
			warmed = true;
			still_warm(&still_job);
		}
		if (wanted + other_wanted == 0 && !still_busy(&still_job)) {
			/* (the next photograph tries the ICP again) */
			pthread_mutex_lock(&still_job.lock);
			still_job.failed = still_job.missed = false;
			pthread_mutex_unlock(&still_job.lock);
			/* (a photograph given up while its frames were gathered, or one that is done) */
			still_dark_end(&still_job, device);
			still_job.dark_lines = 0;
			still_drop_more(&still_job);
		} else if (beside && wanted + other_wanted > 0 && !still_busy(&still_job)) {
			struct stream *to[2] = { wanted > 0 ? active : NULL, other_wanted > 0 ? other : NULL };
			/* (a photograph is as bright as ever) */
			struct isp sisp = isp;

			sisp.digital *= sisp.headroom;
			sisp.headroom = 1;
			CFDictionaryRef md[2] = { metadata, to[1] == NULL ? NULL : frame_metadata(&isp, f, &st, other->port, ae_locked,
			    af_locked, af.state >= AF_CLIMB, applied_bias, other->zoom) };

			const bool dark = !video && flash.lit_at == 0 && still_bright(&isp, f, &st);
			int burst = video ? 1 : still_burst(&isp, f);
			if (still_job.have == 0 && (still_first(wanted) || still_first(other_wanted))) {
				say("the photograph: %.2f%% of the scene at white, the brightest hundredth at %.0f of 959%s", 100 * st.near_white,
				    st.bright, dark ? ": darker frames for it" : "");
			}

			if (still_job.have == 0) {
				still_dark_end(&still_job, device); /* (asked for by the last one, and never come) */
			}
			/* (two come anyway before a darker one can) */
			burst = dark && burst < 3 ? 3 : burst;
			/*
			 * One of 24 megapixels is of the main camera's whole picture, as it is with an iPhone, and wants light: a frame
			 * must show the detail its neighbours are to add to. So does a zoomed one, of its middle. (Not for Portrait, whose
			 * depth is of the whole picture.)
			 */
			const bool finer = !video && icp_stills && f->bayer == 3 && f->width == ICP_WIDTH && f->height == ICP_HEIGHT &&
			    flash.lit_at == 0 && !isp.turned && !large_hurry() &&
			    (float)f->gain / f->gain_unity * sisp.digital < LARGE_GAIN && strcmp(f->chip, "IMX789") == 0;
			const bool large = finer && __atomic_load_n(&large_wanted, __ATOMIC_ACQUIRE) && sisp.zoom < 1.01f;
			const bool closer = finer && sisp.zoom >= CLOSER_FROM && !depth_wanted(to[0]) && !depth_wanted(to[1]);

			burst = large || closer ? LARGE_FRAMES : burst;
			const bool first = still_first(wanted) || still_first(other_wanted);
			struct stream *asker = wanted > 0 ? active : other;
			pthread_mutex_lock(&asker->lock);
			const uint64_t shutter = asker->shutter;
			pthread_mutex_unlock(&asker->lock);
			/* (with the flash the frames of before are not of its light) */
			if (first && still_job.have == 0) {
				still_job.large = large;
				still_job.closer = closer;
			}
			if (first && still_job.have == 0 && !still_job.missed && flash.lit_at == 0 &&
			    still_past(&still_job, device, &sisp, f, shutter, icp_stills, burst, dark, to, md)) {
				if (dark) {
					still_dark_ask(&still_job, device);
				}
			} else if (got_raw) {
				if (first && still_job.have == 0) {
					still_job.shutter = shutter;
				}
				still_submit(&still_job, &sisp, f, raw, icp_stills, first, burst, to, md);
				if (dark && !still_busy(&still_job) && still_job.have == 1 && still_job.passed == 1) {
					still_dark_ask(&still_job, device);
				}
			}
			if (md[1] != NULL) {
				CFRelease(md[1]);
			}
		}
		/*
		 * The graph sets a step of its zoom with each picture it is given, and counts on it two pictures later, whatever the
		 * frame says of itself: what is between the two it takes from the picture's middle. (To the ultra-wide no zoom is
		 * ever set, all of it is done so; the main one's is in its own numbers where they run together.)
		 */
		{
			const float says = (f->view != 0 ? direct.shown[f->view] : eff_zoom) * (co_running && !active->camera->super_wide ? 1.92896f : 1);

			mix.crop = fminf(fmaxf(zoom_before / says, 1), 4);
			zoom_before = co_running ? stream_of(all_streams[0])->zoom : active->zoom;
		}
		uint64_t t2 = mach_absolute_time();
		pthread_mutex_lock(&active->lock);
		if (active->graph_running) {
			if (active->graph_first_seq == 0) {
				active->graph_first_seq = f->sequence;
				active->graph_started_at = mach_absolute_time();
				prof_offer = prof_read = prof_isp = prof_deliv = prof_frames = 0;
			}
			active->graph_last_seq = f->sequence;
			active->graph_frames++;
		}
		cpu_shadow_w = 0;
		for (int i = 0; active->graph_running && i < OUTPUTS; i++) {
			struct output *out = &active->out[i];

			/*
			 * The scalers' outputs are the moving picture and are given every frame. The still image
			 * output is the whole sensor (4032x3024) and is the photograph: a frame goes to it only
			 * when the graph has asked for one, which is not something to make thirty times a second.
			 */
			bool still = strcmp(out->name, "StillImage") == 0;

			if (out->handler == NULL || out->config == NULL || !(out->enabled || i == 0)) {
				continue;
			}
			if (still && (active->stills_wanted == 0 || beside)) {
				continue;
			}
			/* (a photograph is given only when it went: one asked for and dropped -- no buffer free -- is asked for still) */
			/* the CPU's stills where the IFE would blow out the same frame's highlights */
			const uint8_t *processed = preview_using_raw || (still && !native_ife) ? NULL : preview;
			bool delivered;
			out->cut = f->view != 0 ? direct.cut[f->view] : isp.zoom;
			out->left = 1;
			if (!still && f->view != 0) {
				const int k = out == direct.o[0].out ? 0 : out == direct.o[1].out ? 1 : -1;

				if (k >= 0 && direct.left[f->view][k] > 1) {
					out->left = direct.left[f->view][k];
					out->cut /= out->left;
					out->zoom_said = direct.shown[f->view] / out->left;
				}
				if (k >= 0 && taken[k] != NULL) {
					/* (written where it is to be: nothing to draw; kept until the next frame, for the other output) */
					hand_over(active, out, (CVPixelBufferRef)CFRetain(taken[k]), f, metadata, false, 1, 1);
					delivered = true;
					direct.given++;
				} else if (f->surface[0] != 0 && taken[0] == NULL) {
					continue;       /* (into a buffer taken back meanwhile) */
				} else {
					/* from the first picture, wherever it is */
					const uint8_t *from = preview;
					struct isp visp = isp;

					if (taken[0] != NULL) {
						if (CVPixelBufferLockBaseAddress(taken[0], kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) {
							continue;
						}
						from = CVPixelBufferGetBaseAddressOfPlane(taken[0], 0);
					}
					visp.zoom = direct.rest[f->view] / out->left;
					preview_from_shadow = true;     /* its colours are done, their range too */
					/* (its chroma follows its luma without a gap, or it is not drawn from) */
					delivered = (taken[0] == NULL || (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(taken[0], 1) ==
					    from + (size_t)f->preview_stride * f->preview_height) &&
					    deliver(active, out, &visp, f, raw, from, false, false, metadata);
					preview_from_shadow = false;
					if (taken[0] != NULL) {
						CVPixelBufferUnlockBaseAddress(taken[0], kCVPixelBufferLock_ReadOnly);
					}
					direct.copied++;
				}
			} else if (!still && i > 0 && processed == NULL && cpu_shadow != NULL && cpu_shadow_w > 0) {
				struct hakios_camera_frame sf = *f;
				struct isp sisp = isp;
				sf.preview_width = cpu_shadow_w;
				sf.preview_height = cpu_shadow_h;
				sf.preview_stride = cpu_shadow_w;
				sisp.turned = false;
				sisp.zoom = 1.0f;
				preview_from_shadow = true;
				delivered = deliver(active, out, &sisp, &sf, raw, cpu_shadow, false, false, metadata);
				preview_from_shadow = false;
			} else {
				delivered = deliver(active, out, &isp, f, raw, processed, false, false, metadata);
			}
			if (still && delivered) {
				active->stills_wanted--;
				say("the photograph is given (%llu so far, %s)", (unsigned long long)++active->stills_given, active->camera->name);
			}
		}
		if (active->graph_running && active->out[0].delivered != 0) {
			/* (for the next change of lens) */
			last_stream = active;
			last_long = lens_length(f) * mix.shown;
			last_crop = mix.crop;
		}
		uint64_t t3 = mach_absolute_time();
		if (active->graph_running) {
			prof_offer += offered - offering;
			prof_read += t1 - t0;
			prof_isp += t2 - t1;
			prof_deliv += t3 - t2;
			prof_frames++;
		}
		if (active->graph_running && active->graph_frames > 0 && active->graph_frames % 150 == 0) {
			static mach_timebase_info_data_t tb;
			if (tb.denom == 0) {
				mach_timebase_info(&tb);
			}
			double tick_ms = (double)tb.numer / tb.denom / 1e6;
			double secs = (double)(mach_absolute_time() - active->graph_started_at) * tb.numer / tb.denom / 1e9;
			uint64_t deliv = active->out[0].delivered - active->graph_delivered_at_start;
			uint64_t ref = active->out[0].refused - active->graph_refused_at_start;
			uint64_t rns = active->out[0].render_ns - active->graph_render_ns_at_start;
			uint64_t rcnt = active->out[0].render_count - active->graph_render_count_at_start;
			uint64_t span = active->graph_last_seq >= active->graph_first_seq ? active->graph_last_seq - active->graph_first_seq + 1 : active->graph_frames;
			uint64_t skipped = span > active->graph_frames ? span - active->graph_frames : 0;
			double nprof = prof_frames > 0 ? (double)prof_frames : 1.0;
			say("preview: %.2f fps over %.2f s (%llu delivered, %llu skipped, %llu refused, seq %llu..%llu, render avg %.1f ms; offer %.1f read %.1f isp %.1f deliv %.1f ms; "
			    "%llu by the IFE itself, %llu copied from it)",
			    secs > 0 ? (double)deliv / secs : 0.0, secs, (unsigned long long)deliv, (unsigned long long)skipped,
			    (unsigned long long)ref, (unsigned long long)active->graph_first_seq, (unsigned long long)active->graph_last_seq,
			    rcnt > 0 ? (double)rns / (double)rcnt / 1e6 : 0.0,
			    prof_offer * tick_ms / nprof, prof_read * tick_ms / nprof, prof_isp * tick_ms / nprof, prof_deliv * tick_ms / nprof, (unsigned long long)direct.given, (unsigned long long)direct.copied);
			direct.given = direct.copied = 0;
			prof_offer = prof_read = prof_isp = prof_deliv = prof_frames = 0;
		}
		pthread_mutex_unlock(&active->lock);
		if (other != NULL) {
			pthread_mutex_lock(&other->lock);
			if (other->graph_running) {
				bool need_prime = other->out[0].delivered == 0 && other->out[0].handler != NULL && other->out[0].config != NULL;
				bool need_other_still = other->stills_wanted > 0 && !beside;
				if (need_prime || need_other_still) {
					CFDictionaryRef omd = frame_metadata(&isp, f, &st, other->port, ae_locked, af_locked,
					    af.state >= AF_CLIMB, applied_bias, other->zoom);
					if (omd != NULL) {
						pthread_mutex_lock(&other->metadata_lock);
						if (other->metadata != NULL) {
							CFRelease(other->metadata);
						}
						other->metadata = CFRetain(omd);
						pthread_mutex_unlock(&other->metadata_lock);
					}
					const bool from_taken = need_prime && f->preview_format == 1 && f->surface[0] != 0 && taken[0] != NULL &&
					    CVPixelBufferLockBaseAddress(taken[0], kCVPixelBufferLock_ReadOnly) == kCVReturnSuccess;
					const uint8_t *its = from_taken ? CVPixelBufferGetBaseAddressOfPlane(taken[0], 0) : preview;

					if (need_prime && (f->surface[0] == 0 || (from_taken &&
					    (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(taken[0], 1) == its + (size_t)f->preview_stride * f->preview_height))) {
						const uint8_t *processed = preview_using_raw ? NULL : its;
						struct isp visp = isp;
						visp.zoom = f->view != 0 ? direct.rest[f->view] : isp.zoom;
						preview_from_shadow = f->view != 0;
						other->out[0].cut = f->view != 0 ? direct.cut[f->view] : isp.zoom;
						(void)deliver(other, &other->out[0], &visp, f, raw, processed, false, false, omd);
						preview_from_shadow = false;
					}
					if (from_taken) {
						CVPixelBufferUnlockBaseAddress(taken[0], kCVPixelBufferLock_ReadOnly);
					}
					if (need_other_still) {
						for (int i = 0; i < OUTPUTS; i++) {
							struct output *out = &other->out[i];
							if (strcmp(out->name, "StillImage") != 0 || out->handler == NULL || out->config == NULL) {
								continue;
							}
							const uint8_t *processed = preview_using_raw || !native_ife ? NULL : preview;
							if (deliver(other, out, &isp, f, raw, processed, false, false, omd)) {
								other->stills_wanted--;
								say("the photograph is given (%llu so far, %s)", (unsigned long long)++other->stills_given, other->camera->name);
							}
						}
					}
					if (omd != NULL) {
						CFRelease(omd);
					}
				}
			}
			pthread_mutex_unlock(&other->lock);
		}
		flash_after(&flash, active, other, f);
		if (metadata != NULL) {
			CFRelease(metadata);
		}
		if (s->frames == 1 || s->frames % 300 == 0) {
			say("frame %llu: exposure %.1f ms, gain %.1fx, digital %.2fx, green %.0f above black; white balance R %.2f "
			    "B %.2f, lux index %.0f, about %.0f K", f->sequence, f->exposure_lines * (double)f->line_ns / 1e6,
			    (double)f->gain / f->gain_unity, isp.digital, st.mean[1], isp.wb[0], isp.wb[2], lux, cct);
			if (preview != NULL) {
				say("IFE preview stats: linearized luma %.0f, spot %.0f, highlight %.0f / 959, near white %.1f%%, bias %+.2f EV",
				    preview_stats.mean[1], preview_stats.spot_green, preview_stats.bright, 100 * preview_stats.near_white, bias);
			}
		}
	}
	for (int k = 0; k < 2; k++) {
		if (taken[k] != NULL) {
			CVPixelBufferRelease(taken[k]);
		}
	}
	direct_take_back(&direct, device);
	ahead_for(NULL, NULL);
	mix_end();
	still_end(&still_job);
	if (tap_token >= 0) {
		notify_cancel(tap_token);
	}
	if (flash.lit_at != 0) {
		flash_out(&flash, s, partner);
		say("the photo flash: the frames stopped, the LED out");
	}
	if (flash.fd >= 0) {
		close(flash.fd);
	}
	free(buffer);
	close(device);
	if (isp.tuning != NULL) {
		/* (isp_load_tuning()'s: else a start of the camera's -- a turn to the other one -- leaves a tuning behind each time) */
		free(isp.tuning->file);
		free(isp.tuning);
	}
	say("the frames stopped (%llu)", s->frames);
	/* (ended by itself -- faults, reads that kept failing -- or asked to: either way ended, so a start starts it again) */
	__atomic_store_n(&s->worker_done, true, __ATOMIC_RELEASE);
	return NULL;
}

/*
 * Reading frames from the kernel and giving them to the graph are two things: the first begins when
 * the capture graph reserves the stream (`graph` false, from the device's RequestStreams: the sensor
 * takes a moment to settle and the exposure longer), the second only when the graph starts the
 * stream itself (`graph` true, the FigCaptureStream start method).
 */
/* (all_streams declared above) */
/*
 * The starts and stops of both streams, one at a time, each whole: they come from the capture graph's threads,
 * the device's RequestStreams and the streams' finalizing, and a start stops the other stream's frames. Two at
 * once, each reading "running" before the other had written it, could make two workers of a stream (one of them
 * never joined, reading frames into a stream freed under it) or join one twice. The workers never take it: a stop
 * waits for its worker with it held. Also all_streams[] is changed only under it.
 */
static pthread_mutex_t run_lock = PTHREAD_MUTEX_INITIALIZER;
static void stream_stop_locked(CMBaseObjectRef o);

static OSStatus
stream_begin(CMBaseObjectRef o, bool graph)
{
	struct stream *s = stream_of(o);
	OSStatus status = 0;

	pthread_mutex_lock(&run_lock);
	if (graph) {
		pthread_mutex_lock(&s->lock);
		s->graph_running = true;
		s->graph_started_at = 0;
		s->graph_first_seq = 0;
		s->graph_last_seq = 0;
		s->graph_frames = 0;
		s->graph_delivered_at_start = s->out[0].delivered;
		s->graph_refused_at_start = s->out[0].refused;
		s->graph_render_ns_at_start = s->out[0].render_ns;
		s->graph_render_count_at_start = s->out[0].render_count;
		pthread_mutex_unlock(&s->lock);
		say("stream: the graph starts the stream (format %d)", s->format_index);
		/*
		 * iOS numbers a session's focus commands from 1 and takes a search for done only once the frames give the last
		 * number it gave out: none yet, here. With the number left from the session before (Video's focus, then Slo-mo,
		 * which gives none out), the first search the lens made by itself never ended for Camera.app: its focus square
		 * stayed and moved, the whole screen drawn 120 times a second for it.
		 */
		pthread_mutex_lock(&s->controls_lock);
		s->focus_command = s->manual_focus_command = 0;
		focus_done.focus = focus_done.manual = 0;
		pthread_mutex_unlock(&s->controls_lock);
	}
	if (s->worker_started && !__atomic_load_n(&s->worker_done, __ATOMIC_ACQUIRE)) {
		pthread_mutex_unlock(&run_lock);
		return 0;               /* (its frames are coming) */
	}
	if (__atomic_load_n(&kernel_fault, __ATOMIC_ACQUIRE)) {
		static bool said;

		if (s->worker_started) {
			pthread_join(s->worker, NULL);
			s->worker_started = false;
		}
		if (!said) {
			said = true;
			say("stream: the kernel's camera has had a fault: no frames for the rest of the run");
		}
		pthread_mutex_unlock(&run_lock);
		return ERR_NOT_AVAILABLE;
	}
	/* BackWideDual: Back + BackSuperWide co-run on a single /dev/hakios-camera worker */
	CMBaseObjectRef partner_obj = (o == all_streams[0]) ? all_streams[2] : (o == all_streams[2]) ? all_streams[0] : NULL;
	struct stream *partner = partner_obj != NULL ? stream_of(partner_obj) : NULL;
	if (graph && partner != NULL && partner->worker_started && !__atomic_load_n(&partner->worker_done, __ATOMIC_ACQUIRE)) {
		pthread_mutex_lock(&s->lock);
		s->graph_running = true;
		s->graph_frames = 0;
		s->graph_first_seq = 0;
		s->graph_last_seq = 0;
		s->graph_started_at = 0;
		s->graph_delivered_at_start = s->out[0].delivered;
		s->graph_refused_at_start = s->out[0].refused;
		s->graph_render_ns_at_start = s->out[0].render_ns;
		s->graph_render_count_at_start = s->out[0].render_count;
		pthread_mutex_unlock(&s->lock);
		__atomic_store_n(&s->running, true, __ATOMIC_RELEASE);
		say("stream: %s co-running with %s (BackWideDual)", s->camera->name, partner->camera->name);
		pthread_mutex_unlock(&run_lock);
		return 0;
	}
	/* one camera at a time: the kernel gives one sensor's frames (the other stream's worker stopped first) */
	for (int i = 0; i < 3; i++) {
		struct stream *other = all_streams[i] != NULL && all_streams[i] != o ? stream_of(all_streams[i]) : NULL;

		if (other != NULL && other->worker_started && !__atomic_load_n(&other->worker_done, __ATOMIC_ACQUIRE)) {
			say("stream: the %s's frames stop for the %s's", other->camera->name, s->camera->name);
			stream_stop_locked(all_streams[i]);
		}
	}
	if (o == all_streams[0]) {
		/* (named before the start and not again: the ultra-wide stays the one through a change of format) */
		__atomic_store_n(&dual_selected, dual_streams == 2 ? dual_primary : 0, __ATOMIC_RELEASE);
	}
	if (s->worker_started) {
		/* (a worker that ended by itself: taken back before the next is made) */
		pthread_join(s->worker, NULL);
		s->worker_started = false;
	}
	__atomic_store_n(&s->running, true, __ATOMIC_RELEASE);
	__atomic_store_n(&s->worker_done, false, __ATOMIC_RELEASE);
	s->frames = 0;
	say("stream: frames begin (format %d)", s->format_index);
	if (pthread_create(&s->worker, NULL, worker, o) != 0) {
		__atomic_store_n(&s->running, false, __ATOMIC_RELEASE);
		status = ERR_UNSUPPORTED;
	} else {
		s->worker_started = true;
	}
	pthread_mutex_unlock(&run_lock);
	return status;
}

static OSStatus
stream_start(CMBaseObjectRef o)
{
	return stream_begin(o, true);
}

/* a stop, with run_lock held (by a stop, or by a start stopping the other stream's frames) */
static void
stream_stop_locked(CMBaseObjectRef o)
{
	struct stream *s = stream_of(o);

	pthread_mutex_lock(&s->lock);
	if (s->graph_frames > 0 && s->graph_started_at != 0) {
		static mach_timebase_info_data_t tb;
		if (tb.denom == 0) {
			mach_timebase_info(&tb);
		}
		double secs = (double)(mach_absolute_time() - s->graph_started_at) * tb.numer / tb.denom / 1e9;
		uint64_t deliv = s->out[0].delivered - s->graph_delivered_at_start;
		uint64_t ref = s->out[0].refused - s->graph_refused_at_start;
		uint64_t rns = s->out[0].render_ns - s->graph_render_ns_at_start;
		uint64_t rcnt = s->out[0].render_count - s->graph_render_count_at_start;
		uint64_t span = s->graph_last_seq >= s->graph_first_seq ? s->graph_last_seq - s->graph_first_seq + 1 : s->graph_frames;
		uint64_t skipped = span > s->graph_frames ? span - s->graph_frames : 0;
		say("stream: stop (%llu frames, %llu pictures given; session %.2f fps over %.2f s, %llu delivered, %llu skipped, "
		    "%llu refused, render avg %.1f ms)", (unsigned long long)s->frames, (unsigned long long)s->out[0].delivered,
		    secs > 0 ? (double)deliv / secs : 0.0, secs, (unsigned long long)deliv, (unsigned long long)skipped,
		    (unsigned long long)ref, rcnt > 0 ? (double)rns / (double)rcnt / 1e6 : 0.0);
	} else {
		say("stream: stop (%llu frames, %llu pictures given)", (unsigned long long)s->frames,
		    (unsigned long long)s->out[0].delivered);
	}
	s->graph_running = false;
	for (int i = 0; i < OUTPUTS; i++) {
		let_go(&s->out[i]);
	}
	pthread_mutex_unlock(&s->lock);
	__atomic_store_n(&s->running, false, __ATOMIC_RELEASE);
	if (s->worker_started) {
		pthread_join(s->worker, NULL);
		s->worker_started = false;
	}
}

static OSStatus
stream_stop(CMBaseObjectRef o)
{
	pthread_mutex_lock(&run_lock);
	stream_stop_locked(o);
	pthread_mutex_unlock(&run_lock);
	return 0;
}

static void
add_absent(const void *key, const void *value, void *context)
{
	if (!CFDictionaryContainsKey(context, key)) {
		CFDictionarySetValue(context, key, value);
	}
}

/*
 * A photograph as the source node gives it to the graph: the node has written the part to be kept ("FinalCropRect") by
 * the zoom that was asked for, counted on the wide camera, and knows nothing of the telephoto behind the same stream --
 * a photograph at 3x was cut 3.11 times over. The part is what is left to cut of the sensor the picture is from.
 */
void
hakios_camera_still_crop(CMSampleBufferRef sbuf)
{
	CVImageBufferRef image = CMSampleBufferGetImageBuffer(sbuf);
	CFTypeRef left = image != NULL ? CVBufferGetAttachment(image, still_zoom_attachment, NULL) : NULL;
	CFTypeRef old = left != NULL && md_attachment != NULL ? CMGetAttachment(sbuf, md_attachment, NULL) : NULL;
	double zoom = 1;

	if (old == NULL || CFGetTypeID(old) != CFDictionaryGetTypeID() || !CFNumberGetValue(left, kCFNumberDoubleType, &zoom)) {
		return;
	}
	double size = 1 / fmax(1, zoom), origin = (1 - size) / 2;
	const void *keys[] = { CFSTR("X"), CFSTR("Y"), CFSTR("Width"), CFSTR("Height") };
	const void *values[] = { CFNumberCreate(NULL, kCFNumberDoubleType, &origin), CFNumberCreate(NULL, kCFNumberDoubleType, &origin),
	    CFNumberCreate(NULL, kCFNumberDoubleType, &size), CFNumberCreate(NULL, kCFNumberDoubleType, &size) };
	CFDictionaryRef part = CFDictionaryCreate(NULL, keys, values, 4, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	CFMutableDictionaryRef m = CFDictionaryCreateMutableCopy(NULL, 0, old);

	CFDictionaryReplaceValue(m, CFSTR("FinalCropRect"), part);
	CFDictionaryReplaceValue(m, CFSTR("FinalCropRectFromSource"), part);
	CMSetAttachment(sbuf, md_attachment, m, kCMAttachmentMode_ShouldPropagate);
	CFRelease(m);
	CFRelease(part);
	for (int i = 0; i < 4; i++) {
		CFRelease(values[i]);
	}
	/* (once: the nodes after the source write what they cut themselves) */
	CVBufferRemoveAttachment(image, still_zoom_attachment);
}

/*
 * The frame's metadata into the sample buffer the graph made of our pixel buffer: the pixel buffer's
 * own dictionary (deliver()), the same object, else the last frame's; whatever the graph has put in a
 * dictionary of the sample buffer's already stays as it is.
 */
static OSStatus
stream_add_attachments(CMBaseObjectRef o, CMSampleBufferRef sbuf, CFDictionaryRef options)
{
	struct stream *s = stream_of(o);
	static bool said;
	CVImageBufferRef image = sbuf != NULL ? CMSampleBufferGetImageBuffer(sbuf) : NULL;
	CFTypeRef ours = image != NULL && md_attachment != NULL ? CVBufferGetAttachment(image, md_attachment, NULL) : NULL, theirs;
	CFMutableDictionaryRef m;

	if (!said) {
		said = true;
		say("stream: AddAttachmentsToSampleBuffer (options %s): the frames' metadata %s", options ? "given" : "none",
		    md_attachment != NULL ? "attached" : "NOT THERE");
	}
	/* (how near things are, too: the graph makes a buffer of its own of it, and takes it off this one) */
	CFTypeRef depth = image != NULL ? CVBufferGetAttachment(image, depth_attachment(), NULL) : NULL;
	if (depth != NULL) {
		CMSetAttachment(sbuf, depth_attachment(), depth, kCMAttachmentMode_ShouldPropagate);
	}
	if (md_attachment == NULL || sbuf == NULL) {
		return 0;
	}
	if (ours != NULL && CFGetTypeID(ours) == CFDictionaryGetTypeID()) {
		CFRetain(ours);
	} else {
		pthread_mutex_lock(&s->metadata_lock);
		ours = s->metadata != NULL ? CFDictionaryCreateMutableCopy(NULL, 0, s->metadata) : NULL;
		pthread_mutex_unlock(&s->metadata_lock);
	}
	if (ours == NULL) {
		return 0;
	}
	theirs = CMGetAttachment(sbuf, md_attachment, NULL);
	if (theirs == ours) {
		CFRelease(ours);
		return 0;
	}
	if (theirs != NULL && CFGetTypeID(theirs) == CFDictionaryGetTypeID()) {
		m = CFDictionaryCreateMutableCopy(NULL, 0, theirs);
		CFDictionaryApplyFunction(ours, add_absent, m);
	} else {
		m = (CFMutableDictionaryRef)CFRetain(ours);
	}
	CMSetAttachment(sbuf, md_attachment, m, kCMAttachmentMode_ShouldPropagate);
	CFRelease(m);
	CFRelease(ours);
	return 0;
}

static OSStatus
stream_invalidate(CMBaseObjectRef o)
{
	(void)stream_stop(o);
	return 0;
}

static void
stream_finalize(CMBaseObjectRef o)
{
	struct stream *s = stream_of(o);

	/* (stopped and out of the streams' list in one go: the other stream's next start would look at it after it is freed) */
	pthread_mutex_lock(&run_lock);
	stream_stop_locked(o);
	for (int i = 0; i < 3; i++) {
		if (all_streams[i] == o) {
			all_streams[i] = NULL;
		}
	}
	pthread_mutex_unlock(&run_lock);
	for (int i = 0; i < OUTPUTS; i++) {
		if (s->out[i].config) {
			CFRelease(s->out[i].config);
		}
		if (s->out[i].handler) {
			CFRelease(s->out[i].handler);
		}
	}
	if (s->formats) {
		CFRelease(s->formats);
	}
	if (s->supported) {
		CFRelease(s->supported);
	}
	if (s->colour_info) {
		CFRelease(s->colour_info);
	}
	if (s->metadata) {
		CFRelease(s->metadata);
	}
	if (s->torch >= 0) {
		close(s->torch);
	}
}

static CFStringRef
stream_description(CMBaseObjectRef o)
{
	struct stream *s = stream_of(o);

	if (s && s->camera) {
		return CFStringCreateWithFormat(NULL, NULL, CFSTR("<HakiosCaptureStream: %s>"), s->camera->name);
	}
	return CFRetain(CFSTR("<HakiosCaptureStream: camera>"));
}

static const struct base_class stream_base = {
	1, sizeof(struct stream), NULL, stream_invalidate, stream_finalize, stream_description, stream_copy_property, stream_set_property,
	NULL, NULL, NULL
};
static const struct stream_class stream_derived = { 2, stream_start, stream_stop, stream_add_attachments };
static const struct vtable stream_vtable = { NULL, &stream_base, &stream_derived };

static CMBaseObjectRef
stream_create(CFAllocatorRef allocator, const struct camera *camera, CFStringRef port)
{
	CMBaseObjectRef o = NULL;
	struct stream *s;

	if (derived_create(allocator, &stream_vtable, stream_class_id(), &o) != 0 || o == NULL) {
		say("the stream cannot be made");
		return NULL;
	}
	s = stream_of(o);
	memset(s, 0, sizeof(*s));
	pthread_mutex_init(&s->lock, NULL);
	pthread_mutex_init(&s->metadata_lock, NULL);
	pthread_mutex_init(&s->controls_lock, NULL);
	s->torch = -1;
	s->exposure_bias.gain = 256;
	s->min_fps = 2;
	s->zoom = 1;
	s->af_window[0] = s->af_window[1] = 0.3f;
	s->af_window[2] = s->af_window[3] = 0.7f;
	s->max_fps = 30;
	s->camera = camera;
	s->port = port;
	for (int i = 0; i < OUTPUTS; i++) {
		s->out[i].name = output_names[i];
	}

	CFDictionaryRef f[FORMATS];
	int n = 0;

	for (; n < FORMATS && camera->formats[n].width != 0; n++) {
		f[n] = format(&camera->formats[n], camera->fov);
	}
	s->formats = CFArrayCreate(NULL, (const void **)f, n, &kCFTypeArrayCallBacks);
	s->supported = supported(stream_props, sizeof(stream_props) / sizeof(stream_props[0]));
	for (int i = 0; i < n; i++) {
		CFRelease(f[i]);
	}
	return o;
}

/* ---- the synchronized streams group (BackWideDual: Back + BackSuperWide) ---------------------------- */

static const struct prop sync_group_props[] = {
	{ "SupportedStreams", "Collection", "ReadOnly" },
	{ "ActiveStreams", "Collection", "ReadWrite" },
	{ "BaseZoomFactorsByPortType", "Collection", "ReadWrite" },
	{ "AFWindowParamsByPortType", "Collection", "ReadWrite" },
	{ "SynchronizationPrimaryStream", "Object", "ReadWrite" },
	{ "PrimaryStreamConfiguration", "Collection", "ReadWrite" },
	{ "PrimaryStreamConfigurationSupportedKeys", "Collection", "ReadOnly" },
	{ "Extrinsics", "Collection", "ReadOnly" },
	{ "CameraControlsMasterStream", "Object", "ReadWrite" },
	{ "SupportedPropertiesDictionary", "Collection", "ReadOnly" },
};

struct sync_group {
	CFArrayRef      supported_streams;
	CFArrayRef      active_streams;
	CFDictionaryRef base_zoom_factors;
	CFDictionaryRef supported;
	CMBaseObjectRef sync_master;
	CMBaseObjectRef master_stream;
	CFDictionaryRef master_config;
	CFTypeRef       controls_master;
};

static OSStatus
sync_group_copy_property(CMBaseObjectRef o, CFStringRef key, CFAllocatorRef allocator, void *out)
{
	struct sync_group *g = derived_storage(o);
	CFTypeRef value = NULL;

	(void)allocator;
	if (key_is(key, "SupportedStreams")) {
		value = CFRetain(g->supported_streams);
	} else if (key_is(key, "ActiveStreams")) {
		value = CFRetain(g->active_streams);
	} else if (key_is(key, "BaseZoomFactorsByPortType")) {
		value = CFRetain(g->base_zoom_factors);
	} else if (key_is(key, "SynchronizationPrimaryStream")) {
		value = g->sync_master ? CFRetain(g->sync_master) : NULL;
		if (value == NULL) {
			return ERR_NOT_AVAILABLE;
		}
	} else if (key_is(key, "PrimaryStreamConfiguration")) {
		value = g->master_config ? CFRetain(g->master_config) : CFDictionaryCreate(NULL, NULL, NULL, 0,
		    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	} else if (key_is(key, "PrimaryStreamConfigurationSupportedKeys")) {
		const void *k[1] = { CFSTR("SecondaryStreamConfigurationByPortType") };
		value = CFArrayCreate(NULL, k, 1, &kCFTypeArrayCallBacks);
	} else if (key_is(key, "Extrinsics")) {
		static const float eye4x3[12] = { 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0 };
		CFMutableDictionaryRef ext = CFDictionaryCreateMutable(NULL, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
		CFDataRef d = CFDataCreate(NULL, (const UInt8 *)eye4x3, sizeof(eye4x3));
		if (port_back != NULL && port_super_wide != NULL && d != NULL) {
			CFMutableDictionaryRef m_back = CFDictionaryCreateMutable(NULL, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
			CFMutableDictionaryRef m_uw = CFDictionaryCreateMutable(NULL, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
			CFDictionarySetValue(m_back, port_super_wide, d);
			CFDictionarySetValue(m_uw, port_back, d);
			CFDictionarySetValue(ext, port_back, m_back);
			CFDictionarySetValue(ext, port_super_wide, m_uw);
			CFRelease(m_back);
			CFRelease(m_uw);
		}
		if (d != NULL) {
			CFRelease(d);
		}
		value = ext;
	} else if (key_is(key, "CameraControlsMasterStream")) {
		value = g->controls_master ? CFRetain(g->controls_master) : (g->master_stream ? CFRetain(g->master_stream) : NULL);
		if (value == NULL) {
			return ERR_NOT_AVAILABLE;
		}
	} else if (key_is(key, "SupportedPropertiesDictionary")) {
		value = CFRetain(g->supported);
	} else {
		say_once("sync_group: no answer for", key, NULL);
		return ERR_NOT_AVAILABLE;
	}
	*(CFTypeRef *)out = value;
	say_once("sync_group: copied", key, NULL);
	return 0;
}

static CMBaseObjectRef
sync_group_find_stream_in_dict(struct sync_group *g, CFDictionaryRef dict)
{
	if (dict == NULL || CFGetTypeID(dict) != CFDictionaryGetTypeID()) {
		return NULL;
	}
	CFIndex n = CFDictionaryGetCount(dict);
	if (n <= 0 || n > 16) {
		return NULL;
	}
	const void *keys[16], *vals[16];
	CFDictionaryGetKeysAndValues(dict, keys, vals);
	CFIndex sn = CFArrayGetCount(g->supported_streams);
	for (CFIndex i = 0; i < n; i++) {
		for (CFIndex j = 0; j < sn; j++) {
			const void *st = CFArrayGetValueAtIndex(g->supported_streams, j);
			if (vals[i] == st) {
				return (CMBaseObjectRef)st;
			}
		}
	}
	return NULL;
}

static OSStatus
sync_group_set_property(CMBaseObjectRef o, CFStringRef key, CFTypeRef value)
{
	struct sync_group *g = derived_storage(o);

	if (key_is(key, "ActiveStreams")) {
		if (g->active_streams) {
			CFRelease(g->active_streams);
			g->active_streams = NULL;
		}
		if (value == NULL) {
			g->active_streams = CFArrayCreate(NULL, NULL, 0, &kCFTypeArrayCallBacks);
			say("sync_group: ActiveStreams (null -> 0)");
			return 0;
		}
		CMBaseObjectRef items[4];
		CFIndex n = 0;
		if (CFGetTypeID(value) == CFArrayGetTypeID()) {
			g->active_streams = CFRetain(value);
			n = CFArrayGetCount(g->active_streams);
			for (CFIndex i = 0; i < n && i < 4; i++) {
				items[i] = (CMBaseObjectRef)CFArrayGetValueAtIndex(g->active_streams, i);
			}
		} else if (CFGetTypeID(value) == CFSetGetTypeID()) {
			n = CFSetGetCount((CFSetRef)value);
			if (n > 4) {
				n = 4;
			}
			CFSetGetValues((CFSetRef)value, (const void **)items);
			g->active_streams = CFArrayCreate(NULL, (const void **)items, n, &kCFTypeArrayCallBacks);
		} else {
			g->active_streams = CFArrayCreate(NULL, NULL, 0, &kCFTypeArrayCallBacks);
			say_once("sync_group: ActiveStreams unexpected type", key, value);
			return 0;
		}
		say("sync_group: ActiveStreams (%ld)", (long)n);
		dual_streams = (long)n;
		if (n == 1 && items[0] != NULL) {
			g->master_stream = items[0];
			dual_primary = items[0] == all_streams[2] ? 2 : 0;
			__atomic_store_n(&dual_selected, dual_primary, __ATOMIC_RELEASE);
		}
		return 0;
	}
	if (key_is(key, "AFWindowParamsByPortType")) {
		/*
		 * Where to focus, for each lens in its own frame. Without this property iOS gives one window for all of them, of the
		 * widest's frame: a tap came out halfway to the middle of the main camera's.
		 */
		if (value != NULL && CFGetTypeID(value) == CFDictionaryGetTypeID()) {
			for (CFIndex i = 0; i < CFArrayGetCount(g->supported_streams); i++) {
				struct stream *s = stream_of((CMBaseObjectRef)CFArrayGetValueAtIndex(g->supported_streams, i));
				CFTypeRef windows = CFDictionaryGetValue(value, s->port);

				if (windows != NULL) {
					pthread_mutex_lock(&s->controls_lock);
					af_window(s, windows, 1);
					pthread_mutex_unlock(&s->controls_lock);
				}
			}
		}
		return 0;
	}
	if (key_is(key, "BaseZoomFactorsByPortType")) {
		if (value != NULL && CFGetTypeID(value) == CFDictionaryGetTypeID()) {
			if (g->base_zoom_factors) {
				CFRelease(g->base_zoom_factors);
			}
			g->base_zoom_factors = CFRetain(value);
		}
		return 0;
	}
	if (key_is(key, "PrimaryStreamConfiguration")) {
		say_once("sync_group: PrimaryStreamConfiguration", key, value);
		if (g->master_config) {
			CFRelease(g->master_config);
			g->master_config = NULL;
		}
		if (value != NULL && CFGetTypeID(value) == CFDictionaryGetTypeID()) {
			g->master_config = CFRetain(value);
			CMBaseObjectRef st = sync_group_find_stream_in_dict(g, g->master_config);
			if (st != NULL && st != g->master_stream) {
				g->master_stream = st;
				dual_primary = (st == all_streams[2]) ? 2 : 0;
				__atomic_store_n(&dual_selected, dual_primary, __ATOMIC_RELEASE);
				say("sync_group: master stream -> %s", stream_of(st)->camera->name);
			}
		}
		return 0;
	}
	if (key_is(key, "SynchronizationPrimaryStream")) {
		if (value != NULL) {
			g->sync_master = (CMBaseObjectRef)value;
		}
		return 0;
	}
	if (key_is(key, "CameraControlsMasterStream")) {
		if (g->controls_master) {
			CFRelease(g->controls_master);
		}
		g->controls_master = value ? CFRetain(value) : NULL;
		return 0;
	}
	say_once("sync_group: set (not used)", key, value);
	return 0;
}

static OSStatus
sync_group_stop(CMBaseObjectRef o)
{
	struct sync_group *g = derived_storage(o);
	CFIndex n = g->supported_streams ? CFArrayGetCount(g->supported_streams) : 0;

	say("sync_group: stop");
	for (CFIndex i = 0; i < n; i++) {
		CMBaseObjectRef st = (CMBaseObjectRef)CFArrayGetValueAtIndex(g->supported_streams, i);
		if (st != NULL) {
			(void)stream_stop(st);
		}
	}
	return 0;
}

static OSStatus
sync_group_invalidate(CMBaseObjectRef o)
{
	(void)o;
	return 0;
}

static void
sync_group_finalize(CMBaseObjectRef o)
{
	struct sync_group *g = derived_storage(o);

	if (g->supported_streams) {
		CFRelease(g->supported_streams);
	}
	if (g->active_streams) {
		CFRelease(g->active_streams);
	}
	if (g->base_zoom_factors) {
		CFRelease(g->base_zoom_factors);
	}
	if (g->supported) {
		CFRelease(g->supported);
	}
	if (g->master_config) {
		CFRelease(g->master_config);
	}
	if (g->controls_master) {
		CFRelease(g->controls_master);
	}
}

static CFStringRef
sync_group_description(CMBaseObjectRef o)
{
	(void)o;
	return CFRetain(CFSTR("<HakiosSynchronizedStreamsGroup: BackWideDual>"));
}

static const struct base_class sync_group_base = {
	1, sizeof(struct sync_group), NULL, sync_group_invalidate, sync_group_finalize, sync_group_description,
	sync_group_copy_property, sync_group_set_property, NULL, NULL, NULL
};
static const struct sync_group_class sync_group_derived = { 1, sync_group_stop };
static const struct vtable sync_group_vtable = { NULL, &sync_group_base, &sync_group_derived };

static CMBaseObjectRef
sync_group_create(CFAllocatorRef allocator, CMBaseObjectRef wide, CMBaseObjectRef super_wide)
{
	CMBaseObjectRef o = NULL;
	struct sync_group *g;

	if (sync_group_class_id == NULL ||
	    derived_create(allocator, &sync_group_vtable, sync_group_class_id(), &o) != 0 || o == NULL) {
		return NULL;
	}
	g = derived_storage(o);
	memset(g, 0, sizeof(*g));
	const void *both[2] = { wide, super_wide };
	g->supported_streams = CFArrayCreate(NULL, both, 2, &kCFTypeArrayCallBacks);
	const void *initial[1] = { wide };
	g->active_streams = CFArrayCreate(NULL, initial, 1, &kCFTypeArrayCallBacks);
	g->sync_master = wide;
	g->master_stream = wide;
	CFMutableDictionaryRef zooms = CFDictionaryCreateMutable(NULL, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	CFNumberRef z1 = number_f(1.0);
	CFNumberRef z2 = number_f(2.0);
	if (port_super_wide != NULL && z1 != NULL) {
		CFDictionarySetValue(zooms, port_super_wide, z1);
	}
	if (port_back != NULL && z2 != NULL) {
		CFDictionarySetValue(zooms, port_back, z2);
	}
	if (z1) {
		CFRelease(z1);
	}
	if (z2) {
		CFRelease(z2);
	}
	g->base_zoom_factors = zooms;
	g->supported = supported(sync_group_props, sizeof(sync_group_props) / sizeof(sync_group_props[0]));
	return o;
}

/* ---- the device ------------------------------------------------------------------------------------- */

struct device {
	CFArrayRef      streams;
	CFArrayRef      sync_groups;
	CFDictionaryRef supported;
};

static OSStatus
device_copy_property(CMBaseObjectRef o, CFStringRef key, CFAllocatorRef allocator, void *out)
{
	struct device *d = derived_storage(o);
	CFTypeRef value = NULL;

	(void)allocator;
	if (key_is(key, "StreamArray")) {
		value = CFRetain(d->streams);
	} else if (key_is(key, "Clock")) {
		value = CFRetain(CMClockGetHostTimeClock());
	} else if (key_is(key, "SupportedPropertiesDictionary")) {
		value = CFRetain(d->supported);
	} else if (key_is(key, "SupportedSynchronizedStreamsGroups")) {
		value = d->sync_groups ? CFRetain(d->sync_groups) : CFArrayCreate(NULL, NULL, 0, &kCFTypeArrayCallBacks);
	} else if (key_is(key, "SupportedISPProcessionSessionTypes")) {
		/*
		 * (Apple's spelling.) iOS 26/27's -[BWFigCaptureDevice supportsISPProcessingSessionType:error:] asks,
		 * and an error but "not supported" fails the camera pipeline's configuration: there are none.
		 */
		value = CFArrayCreate(NULL, NULL, 0, &kCFTypeArrayCallBacks);
	} else {
		say_once("device: no answer for", key, NULL);
		return ERR_NOT_AVAILABLE;
	}
	*(CFTypeRef *)out = value;
	return 0;
}

static OSStatus
device_set_property(CMBaseObjectRef o, CFStringRef key, CFTypeRef value)
{
	(void)o;
	say_once("device: set (not used)", key, value);
	return 0;
}

static unsigned requests, relinquishes;

static bool only_super_wide;            /* the streams asked for last are the ultra-wide's alone */

/* the widest picture of the camera: the ultra-wide is by itself for 4K60 alone, beside the main one for all else */
double
hakios_camera_widest(void)
{
	return __atomic_load_n(&only_super_wide, __ATOMIC_ACQUIRE) ? 3840 : 4000;
}

bool
hakios_camera_has_large(void)
{
	char cams[128] = "";
	size_t length = sizeof(cams);

	return sysctlbyname("kern.hakios.cameras", cams, &length, NULL, 0) == 0 && strstr(cams, "imx789") != NULL;
}

static OSStatus
device_request_streams(CMBaseObjectRef o, CFArrayRef streams, CFDictionaryRef options)
{
	(void)o;
	if (requests++ < 3) {
		say("device: streams asked for (%ld)%s", streams ? (long)CFArrayGetCount(streams) : 0L, options ? ", with options" : "");
		if (options != NULL) {
			say_once("device: the request's options", CFSTR("RequestStreams"), options);
		}
	}
	/*
	 * Requesting a stream is this device's cue to begin producing: mediaserverd's capture graph
	 * configures the stream (it installs the PrimaryScaler PixelBufferHandler) and then reserves the
	 * streams through here, but it never calls the FigCaptureStream start method, so start the stream's
	 * frame worker from the reservation. stream_start is idempotent (it no-ops when already running),
	 * and relinquish does not stop the worker, so the reservation thrash does not tear it down.
	 */
	if (streams != NULL) {
		CFIndex n = CFArrayGetCount(streams);

		if (n == 1) {
			CMBaseObjectRef st = (CMBaseObjectRef)CFArrayGetValueAtIndex(streams, 0);

			__atomic_store_n(&only_super_wide, st != NULL && stream_of(st)->camera->super_wide, __ATOMIC_RELEASE);

			if (st != NULL) {
				(void)stream_begin(st, false);
			}
		} else if (n > 1) {
			__atomic_store_n(&only_super_wide, false, __ATOMIC_RELEASE);
			/* Multi-stream request (BackWideDual): start the Wide stream initially; ActiveStreams / MasterStream switches lenses. */
			CMBaseObjectRef pick = (CMBaseObjectRef)CFArrayGetValueAtIndex(streams, 0);
			for (CFIndex i = 0; i < n; i++) {
				CMBaseObjectRef st = (CMBaseObjectRef)CFArrayGetValueAtIndex(streams, i);
				if (st != NULL && !stream_of(st)->camera->front && !stream_of(st)->camera->super_wide) {
					pick = st;
					break;
				}
			}
			if (pick != NULL) {
				(void)stream_begin(pick, false);
			}
		}
	}
	return 0;
}

static OSStatus
device_relinquish_streams(CMBaseObjectRef o, CFArrayRef streams, CFDictionaryRef options)
{
	(void)o;
	(void)options;
	if (relinquishes++ < 3) {
		say("device: streams given back (%ld)", streams ? (long)CFArrayGetCount(streams) : 0L);
	} else if (relinquishes % 1000 == 0) {
		say("device: streams given back %u times", relinquishes);
	}
	return 0;
}

static OSStatus
device_invalidate(CMBaseObjectRef o)
{
	(void)o;
	return 0;
}

static void
device_finalize(CMBaseObjectRef o)
{
	struct device *d = derived_storage(o);

	if (d->streams) {
		CFRelease(d->streams);
	}
	if (d->sync_groups) {
		CFRelease(d->sync_groups);
	}
	if (d->supported) {
		CFRelease(d->supported);
	}
}

static CFStringRef
device_description(CMBaseObjectRef o)
{
	(void)o;
	return CFRetain(CFSTR("<HakiosCaptureDevice: the back camera>"));
}

static const struct base_class device_base = {
	1, sizeof(struct device), NULL, device_invalidate, device_finalize, device_description, device_copy_property, device_set_property,
	NULL, NULL, NULL
};
static const struct device_class device_derived = { 3, NULL, device_request_streams, device_relinquish_streams, NULL };
static const struct vtable device_vtable = { NULL, &device_base, &device_derived };

/* The vendor's device create function (as H10ISPCaptureDeviceCreate is called). */
OSStatus hakios_camera_device_create(CFAllocatorRef allocator, CFDictionaryRef options, CMBaseObjectRef *out);

OSStatus
hakios_camera_device_create(CFAllocatorRef allocator, CFDictionaryRef options, CMBaseObjectRef *out)
{
	static bool found, usable;
	CMBaseObjectRef device = NULL, stream[3] = { NULL, NULL, NULL };
	CFIndex stream_count = 2;
	struct device *d;

	(void)options;
	if (!found) {
		found = true;
		usable = find_functions();
	}
	if (!usable || out == NULL) {
		return ERR_UNSUPPORTED;
	}
	if ((stream[0] = stream_create(allocator, &cameras[0], port_back)) == NULL) {
		return ERR_UNSUPPORTED;
	}
	if ((stream[1] = stream_create(allocator, &cameras[1], port_front)) == NULL) {
		CFRelease(stream[0]);
		return ERR_UNSUPPORTED;
	}
	if (port_super_wide != NULL && sensor_uw != HAKIOS_CAMERA_NONE) {
		stream[2] = stream_create(allocator, &cameras[2], port_super_wide);
		if (stream[2] != NULL) {
			stream_count = 3;
		}
	}
	if (derived_create(allocator, &device_vtable, device_class_id(), &device) != 0 || device == NULL) {
		for (CFIndex i = 0; i < stream_count; i++) {
			CFRelease(stream[i]);
		}
		say("the device cannot be made");
		return ERR_UNSUPPORTED;
	}
	d = derived_storage(device);
	memset(d, 0, sizeof(*d));
	d->streams = CFArrayCreate(NULL, (const void **)stream, stream_count, &kCFTypeArrayCallBacks);
	if (stream_count == 3) {
		CMBaseObjectRef grp = sync_group_create(allocator, stream[0], stream[2]);
		if (grp != NULL) {
			const void *garr[1] = { grp };
			d->sync_groups = CFArrayCreate(NULL, garr, 1, &kCFTypeArrayCallBacks);
			CFRelease(grp);
		}
	}
	pthread_mutex_lock(&run_lock);
	for (CFIndex i = 0; i < 3; i++) {
		all_streams[i] = i < stream_count ? stream[i] : NULL;
	}
	/* (the main lens is a new group's primary, and named only when it is to be another: not the last device's, which may have been
	 * let go at 0.5x) */
	dual_primary = 0;
	__atomic_store_n(&dual_selected, 0, __ATOMIC_RELEASE);
	pthread_mutex_unlock(&run_lock);
	d->supported = supported(device_props, sizeof(device_props) / sizeof(device_props[0]));
	for (CFIndex i = 0; i < stream_count; i++) {
		CFRelease(stream[i]);
	}
	*out = device;
	say("the device made: %ld streams (back, front%s; uw=%u tele=%u, sync_groups=%ld)", (long)stream_count,
	    stream_count == 3 ? ", back ultra-wide" : "", sensor_uw, sensor_tele,
	    d->sync_groups ? (long)CFArrayGetCount(d->sync_groups) : 0L);
	return 0;
}

void
hakios_camera_trigger_uw_still(void)
{
	if (all_streams[2] == NULL) {
		return;
	}
	struct stream *s = stream_of(all_streams[2]);
	pthread_mutex_lock(&s->lock);
	s->stills_wanted += STILL_PICTURES;
	s->shutter = mach_absolute_time();
	unsigned w = s->stills_wanted;
	pthread_mutex_unlock(&s->lock);
	say("stream: BackSuperWide still triggered (stills_wanted=%u)", w);
}
