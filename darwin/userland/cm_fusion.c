/*
 * CoreMotion in-process software sensor fusion (linked into libhakios-statusbar.dylib, which etc/inject.conf gives
 * every application).
 *
 * CoreMotion's capability initializer (unslid 0x1a8771c5c, cached via dispatch_once at 0x1ee1597b8 -> 0x1ee1597c0)
 * builds a hardware capability bitmask from the Apple device model table. For modern iPhones it sets bits 4, 5, 7, 9
 * (hardware SPU 6-axis, 9-axis, always-on, and 3-axis sensor fusion HID services, e.g. usage pair {0xff0c, 4}).
 * On this phone there is no Apple SPU, only raw accel/gyro/mag virtual HID services ({0xff00, 3/9/10}) from
 * backboardd, so apps using CoreMotion in-process (Compass, Measure) fault waiting for {0xff0c, 4} while locationd
 * (Apple Maps) works via software fusion.
 *
 * Clearing bits 4, 5, 7, 9 (0x2b0) in the mask at 0x1a877238c (changing `mov x9, #0xfbff` to `mov x9, #0xf94f`) makes
 * CLDeviceMotion::enableSensorFusionWithMode select CoreMotion's own built-in software 3/6/9-axis fusion on our raw
 * HID services. Every surrounding word is checked first so another build of the shared cache is left alone.
 * Boot-arg cm_spu_fusion=1: left as it is.
 */
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <stdint.h>
#include <string.h>
#include <sys/sysctl.h>

#include "system_cache.h"

extern const void *_dyld_get_shared_cache_range(size_t *length);

#define CM_CACHE_BASE           0x180000000UL
/*
 * In CoreMotion, unslid (system_addresses.h, from darwin/systems/):
 *   CM_CAP_MASK_AT        mov x9, #0xfbff in the capability table's dispatch_once block
 *   CM_CAP_ONCE_AT        dispatch_once_t for the table
 *   CM_CAP_BITS_AT        the cached 64-bit capability mask
 *   CM_COMPASS_GEOMAG_AT  CLCompassNotifier::CLCompassNotifier -> CLGeomagneticModelProvider
 */
#define CM_SPU_FUSION_BITS      0x2f0ULL        /* bits 4, 5, 6, 7, 9: SPU 6/9/ao/3-axis fusion + CLCompass7 */

static void
cm_patch_word(uintptr_t addr, const uint32_t *was, size_t nwords, uint32_t now)
{
	uint32_t *at = (uint32_t *)addr;
	vm_address_t page;
	vm_size_t len;

	if (at[0] == now || memcmp(at, was, nwords * sizeof(uint32_t)) != 0) {
		return;
	}
	page = (vm_address_t)at & ~(vm_address_t)(vm_page_size - 1);
	len = (vm_size_t)((((uintptr_t)at + sizeof(now) + vm_page_size - 1) & ~(uintptr_t)(vm_page_size - 1)) - page);
	if (vm_protect(mach_task_self(), page, len, FALSE, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) != KERN_SUCCESS) {
		return;
	}
	at[0] = now;
	vm_protect(mach_task_self(), page, len, FALSE, VM_PROT_READ | VM_PROT_EXECUTE);
	sys_icache_invalidate(at, sizeof(now));
}

__attribute__((constructor))
static void
cm_fusion_init(void)
{
	static const uint32_t cap_was[5] = {
		0xd29f7fe9,     /* mov  x9, #0xfbff */
		0xf2bfefe9,     /* movk x9, #0xff7f, lsl #16 */
		0xf2ddffe9,     /* movk x9, #0xefff, lsl #32 */
		0xf2f9ffe9,     /* movk x9, #0xcfff, lsl #48 */
		0x8a0902a9,     /* and  x9, x21, x9 */
	};
	static const uint32_t geomag_was[5] = {
		0x94000077,     /* bl   0x1a876610c (CLGeomagneticModelProvider silo lookup) */
		0xaa0003e2,     /* mov  x2, x0 */
		0xd0000d70,     /* adrp x16, ... */
		0x912af210,     /* add  x16, x16, #0xabc */
		0xdac123f0,     /* paciza x16 */
	};
	char args[1024] = "";
	size_t size = sizeof(args) - 1, cache_len = 0;
	const void *cache;
	uintptr_t slide;

	if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && strstr(args, "cm_spu_fusion=1") != NULL) {
		return;
	}
	cache = _dyld_get_shared_cache_range(&cache_len);
	/* (the table's two words are data, with nothing to check them by: only in the cache their addresses are from) */
	if (!system_cache_is_ours(cache) || CM_CAP_MASK_AT == 0 || CM_COMPASS_GEOMAG_AT == 0 || CM_CAP_ONCE_AT == 0 || CM_CAP_BITS_AT == 0) {
		return;
	}
	slide = (uintptr_t)cache - CM_CACHE_BASE;
	/* Clear bits 4, 5, 6, 7, 9 (0x2f0): mov x9, #0xfbff -> mov x9, #0xf90f */
	cm_patch_word(CM_CAP_MASK_AT + slide, cap_was, 5, 0xd29f21e9);
	/* Skip CLGeomagneticModelProvider intersilo lookup (locationd-only; aborts in app processes): b +0x50 */
	cm_patch_word(CM_COMPASS_GEOMAG_AT + slide, geomag_was, 5, 0x14000014);
	/* If CoreMotion already initialized its capability table before our constructor ran, clear the bits in place. */
	if (*(volatile int64_t *)(CM_CAP_ONCE_AT + slide) == -1) {
		*(volatile uint64_t *)(CM_CAP_BITS_AT + slide) &= ~CM_SPU_FUSION_BITS;
	}
}
