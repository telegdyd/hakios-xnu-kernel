/*
 * libhakios-installd.dylib: makes a third-party .app put in /var/jb/Applications register with
 * LaunchServices (uicache -p -> -[LSApplicationWorkspace registerApplicationDictionary:]), so appdb
 * apps install live over USB.
 *
 * This port registers applications only by lsd's boot-time walk of /Applications; a runtime register
 * of an arbitrary bundle fails ("Unable to register"). The bundle validation that rejects it --
 * MISValidateSignatureAndCopyInfo (libmis) on an ad-hoc / unsigned .app, which has no Apple CMS chain
 * -- is run in-process by whoever registers (uicache for registerApplicationDictionary:, or lsd). The
 * kernel here runs any binary regardless of signature; this extends that into that one userland gate:
 * it inline-hooks MISValidateSignatureAndCopyInfo (MSHookFunction from the prefix's substrate, because
 * the real call is into libmis in the shared cache, which dyld __interpose does not catch -- the same
 * reason inject_kc.c gives) and, when the real check fails, answers success. A genuinely Apple-signed
 * bundle is left untouched. getprogname() guards it to the registering processes alone.
 *
 * registerApplicationDictionary: is also wrapped, only to log its result while the gate is found.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <objc/runtime.h>
#include <objc/message.h>
#include <ptrauth.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static void
say(const char *format, ...)
{
	char line[640];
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
		/* Per-process log file (0666), so lsd as _launchservices and uicache as root never clash
		 * over one file's owner/permissions. */
		char path[256];
		const char *pn = getprogname();
		int fd;

		snprintf(path, sizeof(path), "/private/var/tmp/hakios_installd_%s.log",
		    pn != NULL ? pn : "unknown");
		fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0666);
		if (fd >= 0) {
			write(fd, line, (size_t)n);
			close(fd);
		}
	}
}

/* libmis.dylib, resolved at run time (-Wl,-undefined,dynamic_lookup); inline-hooked below. */
extern int MISValidateSignatureAndCopyInfo(CFStringRef path, CFDictionaryRef options,
    CFDictionaryRef *outInfo);

typedef void (*MSHookFunction_t)(void *symbol, void *replace, void **result);
typedef void (*MSHookMessageEx_t)(Class cls, SEL sel, IMP replace, IMP *result);

static int (*orig_MISValidate)(CFStringRef, CFDictionaryRef, CFDictionaryRef *);
static int hook_fired;

/* benign cache-function hook, to test whether ElleKit inline-hooking works at all on this kernel */
static long (*orig_len)(CFStringRef);
static long
hooked_len(CFStringRef s)
{
	return orig_len ? orig_len(s) : 0;
}

static int
hooked_MISValidate(CFStringRef path, CFDictionaryRef options, CFDictionaryRef *outInfo)
{
	char p[1024];
	int rc;

	hook_fired++;
	p[0] = 0;
	if (path != NULL && CFGetTypeID(path) == CFStringGetTypeID()) {
		CFStringGetCString(path, p, sizeof(p), kCFStringEncodingUTF8);
	}
	rc = orig_MISValidate ? orig_MISValidate(path, options, outInfo) : -1;
	say("hakios: installd: MISValidate(\"%s\") orig rc=%d%s\n", p, rc, rc == 0 ? "" : " -> forcing 0");
	if (rc == 0) {
		return 0;
	}
	if (outInfo != NULL && *outInfo == NULL) {
		*outInfo = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks,
		    &kCFTypeDictionaryValueCallBacks);
	}
	return 0;
}

/* -[LSApplicationWorkspace registerApplicationDictionary:] -- logged only, to see lsd's verdict. */
static char (*orig_regdict)(id, SEL, id);
static char
hooked_regdict(id self, SEL _cmd, id dict)
{
	char r;
	long n = dict != NULL ? ((long (*)(id, SEL))objc_msgSend)(dict, sel_registerName("count")) : -1;

	/* Dump the dictionary uicache sends, so lsd's rejection reason (a path, a signer/cdhash key, a
	 * flag) can be read off what is in it. CFShow-style: key = description, truncated. */
	if (dict != NULL) {
		CFDictionaryRef d = (CFDictionaryRef)dict;
		CFIndex count = CFDictionaryGetCount(d), i;
		const void **keys = malloc((size_t)count * sizeof(*keys));
		const void **vals = malloc((size_t)count * sizeof(*vals));

		if (keys != NULL && vals != NULL) {
			CFDictionaryGetKeysAndValues(d, keys, vals);
			for (i = 0; i < count; i++) {
				char k[128], v[220];
				CFStringRef vs = CFCopyDescription(vals[i]);

				k[0] = v[0] = 0;
				if (CFGetTypeID(keys[i]) == CFStringGetTypeID()) {
					CFStringGetCString(keys[i], k, sizeof(k), kCFStringEncodingUTF8);
				}
				if (vs != NULL) {
					CFStringGetCString(vs, v, sizeof(v), kCFStringEncodingUTF8);
					CFRelease(vs);
				}
				say("hakios: installd:   dict[%ld] %s = %s\n", (long)i, k, v);
			}
		}
		free(keys);
		free(vals);
	}
	r = orig_regdict ? orig_regdict(self, _cmd, dict) : 0;
	say("hakios: installd: registerApplicationDictionary:(%ld keys) -> %d (original)\n", n, (int)r);

	/* PROBE: if lsd rejected, retry with single-field mutations to find what it objects to. */
	if (r == 0 && orig_regdict != NULL && dict != NULL) {
		struct { const char *key; CFTypeRef val; const char *note; } tries[] = {
			{ "ApplicationType", CFSTR("User"), "type=User" },
			{ "Path", CFSTR("/var/jb/Applications/Sileo.app"), "path=/var/jb" },
			{ "IsAdHocSigned", kCFBooleanFalse, "adhoc=false" },
			{ "SignerIdentity", CFSTR("Apple iPhone OS Application Signing"), "keep-signer" },
		};
		unsigned i;

		for (i = 0; i < sizeof(tries) / sizeof(tries[0]); i++) {
			CFMutableDictionaryRef m = CFDictionaryCreateMutableCopy(NULL, 0, (CFDictionaryRef)dict);
			char rr;

			if (m == NULL) {
				continue;
			}
			CFDictionarySetValue(m, CFSTR("ApplicationType"), CFSTR("User"));   /* baseline for all */
			CFDictionarySetValue(m, CFStringCreateWithCString(NULL, tries[i].key, kCFStringEncodingUTF8),
			    tries[i].val);
			rr = orig_regdict(self, _cmd, (id)m);
			say("hakios: installd:   probe [%s] -> %d\n", tries[i].note, (int)rr);
			CFRelease(m);
		}
	}
	return r;
}

static void
install_hooks(const char *who)
{
	void *h;
	MSHookFunction_t MSHookFunction;
	MSHookMessageEx_t MSHookMessageEx;

	say("hakios: installd: [%s] install_hooks entry\n", who);
	h = dlopen("/var/jb/usr/lib/libsubstrate.dylib", RTLD_LAZY);
	say("hakios: installd: [%s] dlopen libsubstrate h=%p\n", who, h);
	if (h == NULL) {
		h = dlopen("/var/jb/Library/Frameworks/CydiaSubstrate.framework/CydiaSubstrate", RTLD_LAZY);
		say("hakios: installd: [%s] dlopen CydiaSubstrate h=%p\n", who, h);
	}
	if (h == NULL) {
		say("hakios: installd: dlopen(libsubstrate) failed: %s\n", dlerror());
		return;
	}
	MSHookFunction = (MSHookFunction_t)dlsym(h, "MSHookFunction");
	MSHookMessageEx = (MSHookMessageEx_t)dlsym(h, "MSHookMessageEx");
	say("hakios: installd: [%s] MSHookFunction=%p MSHookMessageEx=%p\n", who,
	    (void *)MSHookFunction, (void *)MSHookMessageEx);
	/* MISValidate is hooked only where the registration validation actually runs (lsd/installd);
	 * uicache links libmis but doesn't validate there, and hooking that stub address crashes it. */
	{
		int reg = who != NULL && (strcmp(who, "lsd") == 0 || strcmp(who, "installd") == 0
		    || strcmp(who, "com.apple.MobileInstallationHelperService") == 0
		    || strcmp(who, "MobileInstallationHelperService") == 0);
		void *mis = reg ? dlsym(RTLD_DEFAULT, "MISValidateSignatureAndCopyInfo") : NULL;

		if (mis != NULL) {
			mis = ptrauth_strip(mis, ptrauth_key_function_pointer);
		}
		say("hakios: installd: [%s] mis=%p reg=%d (about to hook)\n", who, mis, reg);
		if (MSHookFunction != NULL && mis != NULL) {
			MSHookFunction(mis, (void *)hooked_MISValidate, (void **)&orig_MISValidate);
			say("hakios: installd: [%s] MISValidate hook mis=%p orig=%p\n", who, mis,
			    (void *)orig_MISValidate);
			{
				int before = hook_fired;
				CFDictionaryRef info = NULL;
				int (*call)(CFStringRef, CFDictionaryRef, CFDictionaryRef *) = (void *)mis;

				(void)call(CFSTR("/hakios/self-test-x"), NULL, &info);
				say("hakios: installd: [%s] self-test fired %d->%d%s\n", who, before, hook_fired,
				    hook_fired > before ? " (works)" : " (HOOK DID NOT TAKE)");
				if (info != NULL) {
					CFRelease(info);
				}
			}
		} else {
			say("hakios: installd: [%s] MISValidate not present here (mis=%p)\n", who, mis);
		}
	}
	{
		Class ws = objc_getClass("LSApplicationWorkspace");

		if (MSHookMessageEx != NULL && ws != NULL) {
			MSHookMessageEx(ws, sel_registerName("registerApplicationDictionary:"),
			    (IMP)hooked_regdict, (IMP *)&orig_regdict);
			say("hakios: installd: [%s] registerApplicationDictionary: hooked\n", who);
		}
	}
}

__attribute__((constructor))
static void
hakios_installd_init(void)
{
	const char *name = getprogname();
	int ours = name != NULL && (strcmp(name, "installd") == 0
	    || strcmp(name, "com.apple.MobileInstallationHelperService") == 0
	    || strcmp(name, "MobileInstallationHelperService") == 0
	    || strcmp(name, "lsd") == 0
	    || strcmp(name, "uicache") == 0);

	say("hakios: installd: loaded by \"%s\"%s\n", name != NULL ? name : "(null)",
	    ours ? "" : " (watching nothing)");
	if (ours) {
		install_hooks(name);
	}
}
