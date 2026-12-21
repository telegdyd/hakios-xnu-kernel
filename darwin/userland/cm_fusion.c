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

extern const void *_dyld_get_shared_cache_range(size_t *length);

#define CM_CACHE_BASE           0x180000000UL
#define CM_CAP_MASK_AT          0x1a877238cUL   /* mov x9, #0xfbff in CoreMotion capability dispatch_once block */
#define CM_CAP_ONCE_AT          0x1ee1597b8UL   /* dispatch_once_t for capability table */
#define CM_CAP_BITS_AT          0x1ee1597c0UL   /* cached 64-bit capability mask */
#define CM_SPU_FUSION_BITS      0x2b0ULL        /* bits 4, 5, 7, 9: SPU 6-axis, 9-axis, always-on, 3-axis fusion */

__attribute__((constructor))
static void
cm_fusion_init(void)
{
	static const uint32_t was[5] = {
		0xd29f7fe9,     /* mov  x9, #0xfbff */
		0xf2bfefe9,     /* movk x9, #0xff7f, lsl #16 */
		0xf2ddffe9,     /* movk x9, #0xefff, lsl #32 */
		0xf2f9ffe9,     /* movk x9, #0xcfff, lsl #48 */
		0x8a0902a9,     /* and  x9, x21, x9 */
	};
	static const uint32_t now = 0xd29f29e9; /* mov x9, #0xf94f (0xfbff & ~0x2b0) */
	char args[1024] = "";
	size_t size = sizeof(args) - 1, cache_len = 0;
	const void *cache;
	uintptr_t slide;
	uint32_t *at;
	vm_address_t page;
	vm_size_t len;

	if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && strstr(args, "cm_spu_fusion=1") != NULL) {
		return;
	}
	cache = _dyld_get_shared_cache_range(&cache_len);
	if (cache == NULL) {
		return;
	}
	slide = (uintptr_t)cache - CM_CACHE_BASE;
	at = (uint32_t *)(CM_CAP_MASK_AT + slide);
	if (at[0] != now) {
		if (memcmp(at, was, sizeof(was)) != 0) {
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
	/* If CoreMotion already initialized its capability table before our constructor ran, clear the bits in place. */
	if (*(volatile int64_t *)(CM_CAP_ONCE_AT + slide) == -1) {
		*(volatile uint64_t *)(CM_CAP_BITS_AT + slide) &= ~CM_SPU_FUSION_BITS;
	}
}
