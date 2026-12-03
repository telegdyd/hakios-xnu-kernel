/*
 * AppleARMBacklight: the service CoreBrightness (in backboardd) sets the display's light through, under the
 * display (MiniIOMobileFramebuffer). From the iOS 16 line's hakios.backlight.cpp (negroni-dev, 11 November); the
 * panel itself is drivers/board/backlight.c's here (any board: DCS through the DSI controller, or the light made in
 * software), so only the service is this file's.
 *
 * CoreBrightness finds it by {IOPropertyMatch: {backlight-control: true}} and a class named AppleARMBacklight.
 * Without "new-backlight-architecture" it takes its older path: it reads IODisplayParameters {brightness {min, max,
 * value}} and sets {brightness: a level in min..max, FadePeriod: seconds as 16.16, backlight-level}; Darwin 27's also
 * reads the light of each level, "backlight-marketing-table" (publishNits()). The range is the
 * kernel's, 0 to 1000 (hw.backlight.level), the panel's numbers are board/backlight.c's. "brightness-nits" is not
 * taken: CoreBrightness sends it as 0 right after the first level (there is no nits calibration here), and taken as a
 * level it left the panel dark on iOS 16. No "digital-dimming-min-nits": with it CoreBrightness would dim by scaling
 * the colours of every frame.
 *
 * setProperties() only notes what was asked; a fade goes from this service's work loop in 16 ms steps, so backboardd
 * never waits for the panel. Display sleep is not here: RequestPowerChange goes to board/backlight.c directly.
 *
 * Boot-arg bl_native=0: no service (the slider's hooks alone, components/brightness/inject_brightness.c).
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <kern/clock.h>
#include <libkern/c++/OSCollectionIterator.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <sys/proc.h>
#include <stdarg.h>

#include "MiniDrivers.h"

extern "C" void loader_log_line(const char * line);
/* drivers/board/backlight.c */
extern "C" bool hakios_backlight_native(void);
extern "C" void hakios_backlight_native_level(uint32_t level);
extern "C" uint32_t hakios_backlight_nits_q16(uint32_t level);

#define BL_NATIVE_MAX           1000            /* the kernel's level (BL_LEVEL_MAX) */
#define BL_STEP_MS              16
#define BL_FADE_MAX_MS          5000
#define BL_TABLE_ENTRIES        33              /* the marketing table: every 1000/32 of a level */
#define BL_PRODUCT_MIN_NITS     2               /* the slider's bottom, in nits */

static void bl_say(const char * format, ...) __printflike(1, 2);

/* into the loader's log too, which the live USB log streams: the console is quiet once user space runs */
static void
bl_say(const char * format, ...)
{
	char line[300];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	loader_log_line(line);
	IOLog("%s", line);
}

class AppleARMBacklight : public IOService
{
	OSDeclareDefaultStructors(AppleARMBacklight);

	IOWorkLoop *            fWorkLoop;
	IOTimerEventSource *    fTimer;
	IOSimpleLock *          fState;         /* the request below */

	/* what was asked (any thread, fState held) */
	uint32_t                fTarget;
	uint32_t                fFadeFrom;
	uint64_t                fFadeStart, fFadePeriod;        /* absolute time */

	uint32_t                fSetLines;      /* setProperties lines said */

	static void timerFired(OSObject * owner, IOTimerEventSource * sender);
	void step(void);
	void publish(uint32_t level);
	void publishNits(void);

public:
	bool startBacklight(void);
	IOReturn setProperties(OSObject * properties) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(AppleARMBacklight, IOService);

static AppleARMBacklight * gBacklight;

void
AppleARMBacklight::publish(uint32_t level)
{
	OSDictionary * brightness = OSDictionary::withCapacity(3);
	OSDictionary * parameters = OSDictionary::withCapacity(1);

	if (brightness != NULL && parameters != NULL) {
		OSNumber * number;
		number = OSNumber::withNumber(0ULL, 32);
		brightness->setObject("min", number);
		OSSafeReleaseNULL(number);
		number = OSNumber::withNumber((unsigned long long) BL_NATIVE_MAX, 32);
		brightness->setObject("max", number);
		OSSafeReleaseNULL(number);
		number = OSNumber::withNumber(level, 32);
		brightness->setObject("value", number);
		OSSafeReleaseNULL(number);
		parameters->setObject("brightness", brightness);
		setProperty("IODisplayParameters", parameters);
	}
	OSSafeReleaseNULL(brightness);
	OSSafeReleaseNULL(parameters);
}

/*
 * Darwin 27's CoreBrightness (DisplayCreateWithCapabilitiesAndID, the older path) needs the panel's light per level:
 * "backlight-marketing-table", 16.16 nits as 32-bit words (-[CBIORegistryParser loadIOFixedArray:...]), from the
 * lowest level to the highest. Without it the table stays NULL and backboardd crashed on every start reading its
 * first entry (24B119, 3 December). iOS 16's did without. "user-accessible-max-nits" (one 16.16 word): the top.
 */
void
AppleARMBacklight::publishNits(void)
{
	uint32_t table[BL_TABLE_ENTRIES];

	for (uint32_t i = 0; i < BL_TABLE_ENTRIES; i++) {
		table[i] = hakios_backlight_nits_q16(i * BL_NATIVE_MAX / (BL_TABLE_ENTRIES - 1));
	}
	OSData * data = OSData::withBytes(table, sizeof(table));
	if (data != NULL) {
		setProperty("backlight-marketing-table", data);
		data->release();
	}
	data = OSData::withBytes(&table[BL_TABLE_ENTRIES - 1], sizeof(table[0]));
	if (data != NULL) {
		setProperty("user-accessible-max-nits", data);
		data->release();
	}
	/*
	 * -[CBBacklightNode getBacklightCalibrationParser:]: "backlight-calibration-parameters", numbers in 16.16 nits.
	 * Without it CoreBrightness takes defaults that read the marketing table before it is loaded: the NULL read above.
	 * Panel: what the panel gives at the lowest, middle and highest level; product: the range the slider spans, its
	 * bottom at BL_PRODUCT_MIN_NITS so the lowest is dim, not black (11 November, on iOS 16: backlight_min).
	 */
	uint32_t mid = hakios_backlight_nits_q16(BL_NATIVE_MAX / 2);
	uint32_t productMin = MAX(table[0], (uint32_t) BL_PRODUCT_MIN_NITS << 16);
	const struct { const char * key; uint32_t value; } calibration[] = {
		{ "lMaxProduct", table[BL_TABLE_ENTRIES - 1] },
		{ "lMidProduct", MAX(mid, productMin) },
		{ "lMinProduct", productMin },
		{ "lMaxPanel", table[BL_TABLE_ENTRIES - 1] },
		{ "lMidPanel", mid },
		{ "lMinPanel", table[0] },
	};
	OSDictionary * parameters = OSDictionary::withCapacity(8);
	if (parameters != NULL) {
		for (uint32_t i = 0; i < sizeof(calibration) / sizeof(calibration[0]); i++) {
			OSNumber * number = OSNumber::withNumber(calibration[i].value, 32);
			if (number != NULL) {
				parameters->setObject(calibration[i].key, number);
				number->release();
			}
		}
		setProperty("backlight-calibration-parameters", parameters);
		parameters->release();
	}
	bl_say("backlight: marketing table %u entries, %u.%03u to %u nits\n", (uint32_t) BL_TABLE_ENTRIES, table[0] >> 16,
	    (uint32_t) (((uint64_t) (table[0] & 0xffff) * 1000) >> 16), table[BL_TABLE_ENTRIES - 1] >> 16);
}

bool
AppleARMBacklight::startBacklight(void)
{
	uint32_t level = 600;

	fState = IOSimpleLockAlloc();
	fWorkLoop = IOWorkLoop::workLoop();
	fTimer = IOTimerEventSource::timerEventSource(this, &AppleARMBacklight::timerFired);
	if (fState == NULL || fWorkLoop == NULL || fTimer == NULL || fWorkLoop->addEventSource(fTimer) != kIOReturnSuccess) {
		return false;
	}
	(void) PE_parse_boot_argn("bl_level", &level, sizeof(level));
	fTarget = fFadeFrom = MIN(level, (uint32_t) BL_NATIVE_MAX);
	setProperty("backlight-control", true);
	publishNits();
	publish(fTarget);
	registerService();
	bl_say("backlight: AppleARMBacklight up, 0..%u, for CoreBrightness (bl_native=0: none)\n", BL_NATIVE_MAX);
	return true;
}

/* the work loop: the level now, along a fade */
void
AppleARMBacklight::step(void)
{
	uint64_t now = mach_absolute_time();
	IOInterruptState is = IOSimpleLockLockDisableInterrupt(fState);
	uint32_t to = fTarget, from = fFadeFrom;
	uint64_t t = now - fFadeStart, period = fFadePeriod;
	IOSimpleLockUnlockEnableInterrupt(fState, is);

	uint32_t level = to;
	bool more = false;
	if (period != 0 && t < period) {
		level = (uint32_t) ((int64_t) from + ((int64_t) to - (int64_t) from) * (int64_t) t / (int64_t) period);
		more = true;
	}
	hakios_backlight_native_level(level);
	if (more) {
		fTimer->setTimeoutMS(BL_STEP_MS);
	}
}

void
AppleARMBacklight::timerFired(OSObject * owner, __unused IOTimerEventSource * sender)
{
	((AppleARMBacklight *) owner)->step();
}

IOReturn
AppleARMBacklight::setProperties(OSObject * properties)
{
	OSDictionary * d = OSDynamicCast(OSDictionary, properties);
	if (d == NULL) {
		return kIOReturnBadArgument;
	}
	OSNumber * b = OSDynamicCast(OSNumber, d->getObject("brightness"));
	OSNumber * f = OSDynamicCast(OSNumber, d->getObject("FadePeriod"));
	if (b == NULL) {
		/* nothing of the light: which keys, a few times (the rest is CoreBrightness's own business) */
		if (fSetLines < 24) {
			char name[32], keys[120] = "";
			OSCollectionIterator * it = OSCollectionIterator::withCollection(d);
			const OSSymbol * key;

			fSetLines++;
			proc_selfname(name, sizeof(name));
			while (it != NULL && (key = OSDynamicCast(OSSymbol, it->getNextObject())) != NULL) {
				strlcat(keys, " ", sizeof(keys));
				strlcat(keys, key->getCStringNoCopy(), sizeof(keys));
			}
			OSSafeReleaseNULL(it);
			bl_say("backlight: %s sets%s (no level)\n", name, keys);
		}
		return kIOReturnSuccess;
	}
	if (fSetLines < 24) {
		char name[32];
		OSNumber * l = OSDynamicCast(OSNumber, d->getObject("backlight-level"));

		fSetLines++;
		proc_selfname(name, sizeof(name));
		bl_say("backlight: %s sets %u keys: brightness %d FadePeriod %#x backlight-level %d\n", name, d->getCount(),
		    (int) b->unsigned32BitValue(), f ? f->unsigned32BitValue() : 0, l ? (int) l->unsigned32BitValue() : -1);
	}
	int32_t v = (int32_t) b->unsigned32BitValue();
	uint32_t to = v < 0 ? 0 : MIN((uint32_t) v, (uint32_t) BL_NATIVE_MAX);
	uint64_t ms = f != NULL ? ((uint64_t) f->unsigned32BitValue() * 1000) >> 16 : 0, period;
	nanoseconds_to_absolutetime(MIN(ms, (uint64_t) BL_FADE_MAX_MS) * NSEC_PER_MSEC, &period);
	uint64_t now = mach_absolute_time();

	IOInterruptState is = IOSimpleLockLockDisableInterrupt(fState);
	uint32_t current = fTarget;                     /* a new fade starts where the one running is now */
	if (fFadePeriod != 0 && now - fFadeStart < fFadePeriod) {
		current = (uint32_t) ((int64_t) fFadeFrom + ((int64_t) fTarget - (int64_t) fFadeFrom) *
		    (int64_t) (now - fFadeStart) / (int64_t) fFadePeriod);
	}
	fFadeFrom = current;
	fTarget = to;
	fFadeStart = now;
	fFadePeriod = period;
	IOSimpleLockUnlockEnableInterrupt(fState, is);
	publish(to);
	fTimer->setTimeoutUS(1);
	return kIOReturnSuccess;
}

/* MiniIOMobileFramebufferStart(): the service, under the display, once the display is up */
void
BoardBacklightStart(IOService * display)
{
	if (gBacklight != NULL || !hakios_backlight_native()) {
		return;
	}
	AppleARMBacklight * bl = OSTypeAlloc(AppleARMBacklight);
	if (bl == NULL || !bl->init()) {
		OSSafeReleaseNULL(bl);
		return;
	}
	if (!bl->attach(display)) {
		bl_say("backlight: AppleARMBacklight not attached to the display; CoreBrightness has no light to set\n");
		bl->release();
		return;
	}
	if (!bl->startBacklight()) {
		bl_say("backlight: AppleARMBacklight has no work loop; CoreBrightness has no light to set\n");
		bl->detach(display);
		bl->release();
		return;
	}
	gBacklight = bl;                                /* keeps the reference */
}
