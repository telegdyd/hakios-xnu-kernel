/*
 * libhakios-prof.dylib: code of ours inside profiled, so a configuration profile from an OTA profile
 * service (the kind sideloading stores such as appdb hand out) installs on this never-activated phone.
 *
 * To enrol, profiled builds a "machine info" dictionary of device attributes and CMS-signs it with the
 * device's built-in lockdown identity -- MCLockdownCopyBuiltInIdentity() (ManagedConfiguration) -- then
 * posts it to the service. That identity is the one Apple issues at activation; this phone has none, so
 * the call returns NULL and profiled raises MCInstallationErrorDomain 4014 "Your iPhone is not activated"
 * ("Could not create machine info dictionary"), the error seen on screen. A second, softer gate just
 * before it, MAERecertifyDeviceWithError(), also returns NO here ("Network is unavailable") because it
 * renews the device certificate from Apple's server.
 *
 * Through dyld's interposing (__DATA,__interpose) this image, loaded only into profiled, gives profiled:
 *   - MCLockdownCopyBuiltInIdentity() -> a self-signed device identity of ours (built once from an
 *     embedded PKCS#12, prof_identity.h, generated at build time by inj26.sh). profiled signs the machine
 *     info with it exactly as it would with Apple's; the enrollment service reads the attributes from the
 *     signed blob. No Apple-issued identity, Secure Enclave or network to Apple is involved.
 *   - MAERecertifyDeviceWithError() -> YES with no error, for the fallback path that calls it.
 * Nothing else is touched; the activation state itself is answered in mobileactivationd by libhakios-mad.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>
#include <dispatch/dispatch.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "prof_identity.h"   /* static const unsigned char prof_p12[]; prof_p12_len; PROF_P12_PW */

static void
say(const char *format, ...)
{
	char line[512];
	va_list ap;
	int n;

	va_start(ap, format);
	n = vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 1) {
		n = (int)sizeof(line) - 1;
	}
	write(2, line, (size_t)n);
	{
		int fd = open("/private/var/mobile/hakios_prof.log", O_WRONLY | O_CREAT | O_APPEND, 0644);

		if (fd >= 0) {
			write(fd, line, (size_t)n);
			close(fd);
		}
	}
}

/* ManagedConfiguration; profiled signs the OTA machine info with whatever identity this returns. */
extern SecIdentityRef MCLockdownCopyBuiltInIdentity(void);
/* MobileActivation; the softer recertify gate on the same path. */
extern char MAERecertifyDeviceWithError(void *error);

/* our self-signed device identity, imported from the embedded PKCS#12 once and kept (CF_RETAINED). */
static SecIdentityRef
hakios_identity(void)
{
	static SecIdentityRef identity;
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		CFDataRef p12 = CFDataCreate(NULL, prof_p12, (CFIndex)prof_p12_len);
		CFStringRef pw = CFStringCreateWithCString(NULL, PROF_P12_PW, kCFStringEncodingUTF8);
		const void *keys[] = { kSecImportExportPassphrase };
		const void *vals[] = { pw };
		CFDictionaryRef opts = CFDictionaryCreate(NULL, keys, vals, 1,
		    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
		CFArrayRef items = NULL;
		OSStatus st = SecPKCS12Import(p12, opts, &items);

		if (st == errSecSuccess && items != NULL && CFArrayGetCount(items) > 0) {
			CFDictionaryRef first = CFArrayGetValueAtIndex(items, 0);
			SecIdentityRef id = (SecIdentityRef)CFDictionaryGetValue(first, kSecImportItemIdentity);

			if (id != NULL) {
				identity = (SecIdentityRef)CFRetain(id);
			}
		}
		say("hakios: prof: SecPKCS12Import st=%d identity=%s\n", (int)st, identity ? "yes" : "NO");
		if (items != NULL) {
			CFRelease(items);
		}
		if (opts != NULL) {
			CFRelease(opts);
		}
		CFRelease(pw);
		CFRelease(p12);
	});
	return identity;
}

static SecIdentityRef
new_MCLockdownCopyBuiltInIdentity(void)
{
	SecIdentityRef id = hakios_identity();

	say("hakios: prof: MCLockdownCopyBuiltInIdentity -> %s\n", id ? "our identity" : "NULL");
	return id ? (SecIdentityRef)CFRetain(id) : NULL;   /* Copy: caller releases */
}

static char
new_MAERecertifyDeviceWithError(void *error)
{
	if (error != NULL) {
		*(void **)error = NULL;
	}
	say("hakios: prof: MAERecertifyDeviceWithError -> forced YES\n");
	return 1;
}

__attribute__((used, section("__DATA,__interpose")))
static const struct {
	const void *replacement;
	const void *original;
} interpose_identity = {
	(const void *)new_MCLockdownCopyBuiltInIdentity,
	(const void *)MCLockdownCopyBuiltInIdentity,
}, interpose_recertify = {
	(const void *)new_MAERecertifyDeviceWithError,
	(const void *)MAERecertifyDeviceWithError,
};

__attribute__((constructor))
static void
hakios_prof_init(void)
{
	const char *name = getprogname();

	say("hakios: prof: ours is in, loaded by \"%s\"%s\n", name != NULL ? name : "(null)",
	    (name != NULL && strcmp(name, "profiled") == 0) ? "" : " (watching nothing)");
}
