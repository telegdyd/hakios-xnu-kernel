/*
 * hevc_encoder.c: an HEVC encoder registered with VideoToolbox in the program this is loaded in. VideoToolbox here has
 * only the iPhone's hardware HEVC encoders. Apple's software codec (VCPHEVC.videocodec) has an encoder its own
 * registration leaves out; it is registered here, as the codec registers its decoder. Where the kernel has the phone's
 * video encoder (/dev/hakios-iris, video-iris2), each encoder it makes has Iris2 in front of its HEIC tiles and movies
 * (iris_tiles.c), the software one answering whatever Iris2 does not.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <dlfcn.h>
#include <stdbool.h>
#include <unistd.h>

typedef OSStatus (*hevc_create_fn)(const void *, CFAllocatorRef, void **);
extern void hakios_iris_wrap_encoder(void *encoder, void (*log)(const char *, ...));
static hevc_create_fn software_hevc_create;
static void (*say)(const char *, ...);

static OSStatus
iris_hevc_create(const void *specification, CFAllocatorRef allocator, void **encoder)
{
	OSStatus status = software_hevc_create(specification, allocator, encoder);

	if (status == noErr && encoder != NULL && *encoder != NULL) {
		hakios_iris_wrap_encoder(*encoder, say);
	}
	return status;
}

void
hakios_register_hevc_encoder(const char *program, void (*log)(const char *, ...))
{
	void *codec = dlopen("/System/Library/VideoCodecs/VCPHEVC.videocodec", RTLD_NOW | RTLD_LOCAL);
	void *vt = dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", RTLD_NOW | RTLD_GLOBAL);
	void *create = codec != NULL ? dlsym(codec, "HEVCVideoEncoder_CreateInstance") : NULL;
	int (*register_encoder)(uint32_t, CFDictionaryRef, void *) = vt != NULL ? dlsym(vt, "VTRegisterVideoEncoderWithInfo") : NULL;
	CFStringRef *id_key = vt != NULL ? dlsym(vt, "kVTVideoEncoderList_EncoderID") : NULL;
	CFStringRef *name_key = vt != NULL ? dlsym(vt, "kVTVideoEncoderList_EncoderName") : NULL;
	CFStringRef *hardware_key = vt != NULL ? dlsym(vt, "kVTVideoEncoderList_IsHardwareAccelerated") : NULL;

	say = log;
	if (create == NULL || register_encoder == NULL || id_key == NULL || name_key == NULL || hardware_key == NULL) {
		say("hakios: %s: no software HEVC encoder to register\n", program);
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

	CFRelease(info);
	say("hakios: %s: the software HEVC encoder registered for 'hvc1' (%d)%s\n", program, status,
	    iris ? ", Iris2 (/dev/hakios-iris) in front of it" : "");
}
