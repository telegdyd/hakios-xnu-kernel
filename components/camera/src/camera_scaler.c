/*
 * A scaler for Portrait's blur. AppleCVAPhoto, which finds the edge of whoever stands before the background and blurs the
 * rest, makes its small pictures with the iPhone's scaler (IOSurfaceAccelerator, AppleM2ScalerCSCDriver) and is not made at
 * all without one ("Failed to create IOAccelerator", -22900). This phone has none that Darwin knows. Its two functions are
 * answered here for that library alone, the scaling done by vImage on the processors: small pictures, a quarter each way.
 *
 * For it alone, because elsewhere there being no scaler is what has the GPU do the same (VideoToolbox, CMCapture). The
 * callers are in the shared cache, where interposing does not reach, so the functions are made to branch here, as
 * components/island/inject_island.c has it; everyone else hears what he heard before, that there is no such device.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOSurface/IOSurfaceRef.h>
#include <dlfcn.h>
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <ptrauth.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <time.h>

#include "camera_scaler.h"

#define NOT_FOUND       ((int32_t)0xe00002f0)   /* kIOReturnNotFound */
#define UNSUPPORTED     ((int32_t)0xe00002c7)   /* kIOReturnUnsupported */

struct picture {                                /* vImage_Buffer */
	void    *data;
	size_t  height, width, stride;
};

typedef long (*scale_fn)(const struct picture *from, const struct picture *to, void *scratch, uint32_t flags);

static scale_fn scale_8, scale_88, scale_16f, scale_f;

/* from where, in 16.16 of a pixel, and to where, in pixels */
struct places {
	uint64_t        x, y, width, height;
	uint32_t        to_x, to_y, to_width, to_height;
};

/* whom to tell once it is done */
struct done {
	void    (*tell)(void *with, int32_t error);
	void    *with;
};

static bool
for_the_blur(void *caller)
{
	Dl_info who;

	return dladdr(ptrauth_strip(caller, ptrauth_key_return_address), &who) != 0 && who.dli_fname != NULL &&
	    strstr(who.dli_fname, "/AppleCVAPhoto") != NULL;
}

static int32_t
scaler_create(CFAllocatorRef allocator, __unused CFDictionaryRef options, CFTypeRef *out)
{
	if (out == NULL || !for_the_blur(__builtin_return_address(0))) {
		return NOT_FOUND;
	}
	*out = CFDataCreateMutable(allocator, 0);       /* (something to hold and let go of: there is nothing to keep in it) */
	return *out != NULL ? 0 : NOT_FOUND;
}

/* how a plane of a surface is scaled: by its samples */
static scale_fn
scale_of(uint32_t format, size_t bytes)
{
	switch (format) {
	case 'L00h':
	case 'hdis':
	case 'hdep':
		return scale_16f;
	case 'L00f':
	case 'fdis':
	case 'fdep':
		return scale_f;
	case 'L008':
	case '420f':
	case '420v':
		return bytes == 1 ? scale_8 : bytes == 2 ? scale_88 : NULL;
	default:
		return NULL;
	}
}

static int32_t
scale(IOSurfaceRef from, IOSurfaceRef to, const struct places *at)
{
	const uint32_t format = IOSurfaceGetPixelFormat(from);
	const size_t planes = IOSurfaceGetPlaneCount(from), n = planes != 0 ? planes : 1;
	const double w = IOSurfaceGetWidth(from), h = IOSurfaceGetHeight(from);
	const double wide = IOSurfaceGetWidth(to), high = IOSurfaceGetHeight(to);
	int32_t error = 0;

	if (IOSurfaceGetPixelFormat(to) != format || IOSurfaceGetPlaneCount(to) != planes) {
		return UNSUPPORTED;
	}
	IOSurfaceLock(from, kIOSurfaceLockReadOnly, NULL);
	IOSurfaceLock(to, 0, NULL);
	for (size_t i = 0; i < n && error == 0; i++) {
		struct picture a = { IOSurfaceGetBaseAddressOfPlane(from, i), IOSurfaceGetHeightOfPlane(from, i), IOSurfaceGetWidthOfPlane(from, i),
				     IOSurfaceGetBytesPerRowOfPlane(from, i) };
		struct picture b = { IOSurfaceGetBaseAddressOfPlane(to, i), IOSurfaceGetHeightOfPlane(to, i), IOSurfaceGetWidthOfPlane(to, i),
				     IOSurfaceGetBytesPerRowOfPlane(to, i) };
		const size_t bytes = IOSurfaceGetBytesPerElementOfPlane(from, i);
		const scale_fn run = scale_of(format, bytes);

		if (at != NULL) {
			/* (a chroma plane is the picture's half each way) */
			const double ax = a.width / w, ay = a.height / h, bx = b.width / wide, by = b.height / high;
			const size_t x = (size_t)(at->x / 65536.0 * ax), y = (size_t)(at->y / 65536.0 * ay);
			const size_t width = (size_t)(at->width / 65536.0 * ax + 0.5), height = (size_t)(at->height / 65536.0 * ay + 0.5);
			const size_t to_x = (size_t)(at->to_x * bx), to_y = (size_t)(at->to_y * by);
			const size_t to_width = (size_t)(at->to_width * bx + 0.5), to_height = (size_t)(at->to_height * by + 0.5);

			if (x + width > a.width || y + height > a.height || to_x + to_width > b.width || to_y + to_height > b.height) {
				error = UNSUPPORTED;
				break;
			}
			a = (struct picture){ (uint8_t *)a.data + y * a.stride + x * bytes, height, width, a.stride };
			b = (struct picture){ (uint8_t *)b.data + to_y * b.stride + to_x * bytes, to_height, to_width, b.stride };
		}
		error = run == NULL || a.width == 0 || a.height == 0 || run(&a, &b, NULL, 0) != 0 ? UNSUPPORTED : 0;
	}
	IOSurfaceUnlock(to, 0, NULL);
	IOSurfaceUnlock(from, kIOSurfaceLockReadOnly, NULL);
	return error;
}

static int32_t
scaler_transform(__unused CFTypeRef scaler, IOSurfaceRef from, IOSurfaceRef to, CFDictionaryRef options, const struct places *at,
    const struct done *done, __unused void *swap, __unused uint32_t *task)
{
	if (from == NULL || to == NULL || !for_the_blur(__builtin_return_address(0))) {
		return NOT_FOUND;
	}
	extern void try_add(int, uint64_t, uint64_t); const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW), c0 = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
	const int32_t error = scale(from, to, at);
	try_add(3, t0, c0);

	if (error != 0) {
		static unsigned said;

		if (said++ < 4) {
			hakios_camera_say("scaler: %08x %zux%zu to %08x %zux%zu: not done", IOSurfaceGetPixelFormat(from), IOSurfaceGetWidth(from),
			    IOSurfaceGetHeight(from), IOSurfaceGetPixelFormat(to), IOSurfaceGetWidth(to), IOSurfaceGetHeight(to));
		}
	}
	if (done != NULL && done->tell != NULL &&
	    (options == NULL || CFDictionaryGetValue(options, CFSTR("SkipAsyncCallback")) != kCFBooleanTrue)) {
		done->tell(done->with, error);
	}
	return error;
}

/* the function at NAME made to branch to TO: its first four words, made writable as a copy of the page */
static bool
branch(void *library, const char *name, const void *to)
{
	void *at = dlsym(library, name);
	const uint64_t target = (uint64_t)(uintptr_t)ptrauth_strip(to, ptrauth_key_function_pointer);
	const uint32_t words[4] = { 0x58000050, 0xd61f0200, (uint32_t)target, (uint32_t)(target >> 32) };     /* ldr x16, #8; br x16 */

	if (at == NULL) {
		return false;
	}
	const uint64_t where = (uint64_t)(uintptr_t)ptrauth_strip(at, ptrauth_key_function_pointer);
	const vm_address_t page = (vm_address_t)(where & ~(uint64_t)(vm_page_size - 1));
	const vm_size_t size = (vm_size_t)(((where + sizeof(words) + vm_page_size - 1) & ~(uint64_t)(vm_page_size - 1)) - page);

	if (vm_protect(mach_task_self(), page, size, 0, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) != KERN_SUCCESS) {
		return false;
	}
	memcpy((void *)(uintptr_t)where, words, sizeof(words));
	vm_protect(mach_task_self(), page, size, 0, VM_PROT_READ | VM_PROT_EXECUTE);
	sys_icache_invalidate((void *)(uintptr_t)where, sizeof(words));
	return true;
}

void
hakios_camera_scaler(void)
{
	static bool done;
	void *library = done ? NULL : dlopen("/System/Library/PrivateFrameworks/AppleCVAPhoto.framework/AppleCVAPhoto", RTLD_NOLOAD | RTLD_LAZY);
	/* (asked by name: the IOSurface of ours has functions called the same, which would be found first) */
	void *scaler = library == NULL ? NULL :
	    dlopen("/System/Library/PrivateFrameworks/IOSurfaceAccelerator.framework/IOSurfaceAccelerator", RTLD_NOLOAD | RTLD_LAZY);

	if (scaler == NULL) {
		return;
	}
	scale_8 = (scale_fn)dlsym(library, "vImageScale_Planar8");
	scale_88 = (scale_fn)dlsym(library, "vImageScale_CbCr8");
	scale_16f = (scale_fn)dlsym(library, "vImageScale_Planar16F");
	scale_f = (scale_fn)dlsym(library, "vImageScale_PlanarF");
	if (scale_8 == NULL || scale_88 == NULL || scale_16f == NULL || scale_f == NULL) {
		hakios_camera_say("scaler: vImage's functions are not there: no blur in Portrait");
	} else if (!branch(scaler, "IOSurfaceAcceleratorTransformSurface", scaler_transform) ||
	    !branch(scaler, "IOSurfaceAcceleratorCreate", scaler_create)) {
		hakios_camera_say("scaler: IOSurfaceAccelerator is not writable: no blur in Portrait");
	} else {
		hakios_camera_say("scaler: ready for Portrait's blur");
	}
	done = true;
}
