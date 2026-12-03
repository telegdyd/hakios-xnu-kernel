/*
 * libhakios-prof.dylib: code of ours inside profiled, so a configuration profile from an OTA profile
 * service (the kind sideloading stores such as appdb hand out) installs on this never-activated phone.
 *
 * profiled builds the "machine info" dictionary it posts to the enrollment service, and signs it. The
 * signature uses a certificate profiled GENERATES ITSELF on the spot (-[... ]: "Cannot generate
 * self-signed certificate", MCSelfSignedCertificateErrorDomain) -- no Apple-issued device identity is
 * needed for it. But before it reaches that, the same function calls
 *
 *     BOOL MAERecertifyDeviceWithError(NSError **error)      (MobileActivation.framework)
 *
 * as a gate, and bails to "Could not create machine info dictionary" when it returns NO. On a real device
 * recertify renews the device's activation certificate from Apple's server; here mobileactivationd cannot
 * reach it and returns NO with "Network is unavailable" (-17), so the gate -- not the signing -- is what
 * stops the install.
 *
 * Through dyld's interposing (__DATA,__interpose) this makes profiled's own calls to that symbol return YES
 * with no error, which is what a renewed device would have produced. profiled then builds and self-signs
 * the machine info as usual. Only profiled is told this (getprogname guards the constructor's logging; the
 * interpose binds only in this image). It touches nothing but the recertify gate: the activation state
 * itself is answered in mobileactivationd by libhakios-mad (components/apple-id/src/inject_mad.c).
 */
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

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

/* MobileActivation.framework; profiled binds to this symbol and the interpose below redirects it. */
extern char MAERecertifyDeviceWithError(void *error);

static char
new_MAERecertifyDeviceWithError(void *error)
{
	if (error != NULL) {
		*(void **)error = NULL;    /* NSError **: no error */
	}
	say("hakios: prof: MAERecertifyDeviceWithError -> forced YES\n");
	return 1;
}

__attribute__((used, section("__DATA,__interpose")))
static const struct {
	const void *replacement;
	const void *original;
} interpose_recertify = {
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
