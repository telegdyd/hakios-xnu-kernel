// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * libhakios-icloud.dylib — iCloud NAC/Absinthe, BAA/cdpd guards, Settings sign-in & clean Sign-Out.
 *
 * Adapted from NamiOS phone/store/sweet_icloud_shim.m and sweet_mescal_shim.m (GPL-3.0-or-later,
 * itself adapted in part from tiann/iauth src/auth_compat.mm), tailored for HakiOS where:
 *  - stock adid + FairPlayIOKit (drivers/iokit/FairPlayKext.cpp) provide native GSA Anisette,
 *  - on-device native ARM64 sapd (127.0.0.1:8099/absinthe-sign) provides NAC/Absinthe signatures.
 *
 * Target processes (via kern.exec_inject):
 *   Preferences accountsd appleaccountd akd cdpd cloudd ind familycircled Setup
 */
#import <Foundation/Foundation.h>
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <netinet/in.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <os/lock.h>
#include <os/log.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define SAPD_PORT   8099
#define LOG_PATH    "/private/var/tmp/hakios_icloud.log"

static os_unfair_lock g_hook_lock = OS_UNFAIR_LOCK_INIT;
static const char *g_prog = "?";
static bool g_is_auth = false;
static bool g_is_prefs = false;
static bool g_is_accountsd = false;
static bool g_is_appleaccountd = false;
static bool g_is_akd = false;
static bool g_is_cdpd = false;
static bool g_wants_aa = false;
static bool g_wants_baa = false;
static _Atomic int g_in_add_image_register = 0;

static int64_t
mono_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
}

static void icloud_logf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void
icloud_logf(const char *fmt, ...)
{
	char buf[512];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);

	os_log(OS_LOG_DEFAULT, "hakios-icloud[%{public}s]: %{public}s", g_prog, buf);

	int fd = open(LOG_PATH, O_WRONLY | O_CREAT | O_APPEND, 0666);
	if (fd >= 0) {
		fchmod(fd, 0666);
		char line[600];
		struct timespec ts;
		clock_gettime(CLOCK_REALTIME, &ts);
		int n = snprintf(line, sizeof(line), "[%ld.%03ld %s:%d] %s\n",
		    (long)ts.tv_sec, (long)(ts.tv_nsec / 1000000L), g_prog, (int)getpid(), buf);
		if (n > 0) {
			if (n > (int)sizeof(line) - 1) n = (int)sizeof(line) - 1;
			write(fd, line, (size_t)n);
		}
		close(fd);
	}
}

/* --- Plain POSIX loopback HTTP client for sapd /absinthe-sign (never re-enters NSURLSession) --- */
static _Atomic int64_t g_nac_dead_until_ms = 0;

static NSData *
fetch_nac_sig(NSData *body)
{
	int64_t now = mono_ms();
	if (now < atomic_load_explicit(&g_nac_dead_until_ms, memory_order_acquire)) return nil;

	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) {
		atomic_store_explicit(&g_nac_dead_until_ms, now + 5000LL, memory_order_release);
		return nil;
	}

	struct timeval tv;
	tv.tv_sec = 30;
	tv.tv_usec = 0;
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

	struct sockaddr_in sin;
	memset(&sin, 0, sizeof(sin));
	sin.sin_family = AF_INET;
	sin.sin_port = htons(SAPD_PORT);
	sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

	if (connect(fd, (struct sockaddr *)&sin, sizeof(sin)) != 0) {
		close(fd);
		atomic_store_explicit(&g_nac_dead_until_ms, now + 5000LL, memory_order_release);
		return nil;
	}

	const uint8_t *bptr = (body && body.length > 0) ? (const uint8_t *)body.bytes : (const uint8_t *)"";
	size_t blen = (body && body.length > 0) ? (size_t)body.length : 0;

	char hdr[256];
	int hlen = snprintf(hdr, sizeof(hdr),
	    "POST /absinthe-sign HTTP/1.1\r\n"
	    "Host: 127.0.0.1:%d\r\n"
	    "Content-Type: application/octet-stream\r\n"
	    "Content-Length: %zu\r\n"
	    "Connection: close\r\n\r\n",
	    SAPD_PORT, blen);
	if (hlen <= 0 || (size_t)hlen >= sizeof(hdr)) {
		close(fd);
		return nil;
	}

	const uint8_t *parts[2] = { (const uint8_t *)hdr, bptr };
	size_t plens[2] = { (size_t)hlen, blen };
	for (int pi = 0; pi < 2; pi++) {
		size_t sent = 0;
		while (sent < plens[pi]) {
			ssize_t w = send(fd, parts[pi] + sent, plens[pi] - sent, 0);
			if (w <= 0) {
				close(fd);
				atomic_store_explicit(&g_nac_dead_until_ms, now + 5000LL, memory_order_release);
				return nil;
			}
			sent += (size_t)w;
		}
	}

	NSMutableData *raw = [NSMutableData dataWithCapacity:4096];
	uint8_t buf[4096];
	for (;;) {
		ssize_t r = recv(fd, buf, sizeof(buf), 0);
		if (r > 0) {
			if (raw.length + (NSUInteger)r > 65536) { close(fd); return nil; }
			[raw appendBytes:buf length:(NSUInteger)r];
		} else if (r == 0) {
			break;
		} else {
			if (errno == EINTR) continue;
			break;
		}
	}
	close(fd);

	const uint8_t *p = (const uint8_t *)raw.bytes;
	size_t n = (size_t)raw.length;
	if (n < 16 || memcmp(p, "HTTP/1.", 7) != 0) {
		atomic_store_explicit(&g_nac_dead_until_ms, now + 5000LL, memory_order_release);
		return nil;
	}
	int status = atoi((const char *)p + 9);
	const uint8_t *sep = NULL;
	for (size_t i = 0; i + 4 <= n; i++) {
		if (p[i] == '\r' && p[i + 1] == '\n' && p[i + 2] == '\r' && p[i + 3] == '\n') {
			sep = p + i + 4;
			break;
		}
	}
	if (!sep || status != 200) {
		icloud_logf("sapd /absinthe-sign HTTP status=%d raw=%zu", status, n);
		atomic_store_explicit(&g_nac_dead_until_ms, now + 5000LL, memory_order_release);
		return nil;
	}
	size_t rlen = n - (size_t)(sep - p);
	if (rlen == 0 || rlen > 16384) return nil;
	return [NSData dataWithBytes:sep length:rlen];
}

/* --- Zero-PII helpers --- */
static NSString *
join_dict_keys(NSDictionary *d)
{
	if (![d isKindOfClass:[NSDictionary class]] || d.count == 0) return @"none";
	NSArray *keys = [[d allKeys] sortedArrayUsingComparator:^NSComparisonResult(id a, id b) {
		return [[a description] compare:[b description]];
	}];
	NSMutableString *out = [NSMutableString string];
	for (id k in keys) {
		if (out.length > 0) [out appendString:@","];
		[out appendString:[k description]];
		if (out.length > 240) { [out appendString:@",..."]; break; }
	}
	return out;
}

static NSString *
acct_type_ident(id account)
{
	if (!account || ![account respondsToSelector:@selector(accountType)]) return nil;
	id at = ((id (*)(id, SEL))objc_msgSend)(account, @selector(accountType));
	if (!at || ![at respondsToSelector:@selector(identifier)]) return nil;
	id ident = ((id (*)(id, SEL))objc_msgSend)(at, @selector(identifier));
	return [ident isKindOfClass:[NSString class]] ? (NSString *)ident : nil;
}

static NSString *
acct_ident(id account)
{
	if (!account || ![account respondsToSelector:@selector(identifier)]) return nil;
	id ident = ((id (*)(id, SEL))objc_msgSend)(account, @selector(identifier));
	return ([ident isKindOfClass:[NSString class]] && [(NSString *)ident length] > 0) ? (NSString *)ident : nil;
}

static NSString *
acct_parent_type_ident(id account)
{
	if (!account || ![account respondsToSelector:@selector(parentAccount)]) return nil;
	id parent = ((id (*)(id, SEL))objc_msgSend)(account, @selector(parentAccount));
	return acct_type_ident(parent);
}

/* ==========================================================================
 * 1. Absinthe / NAC hooks -> sapd (127.0.0.1:8099/absinthe-sign) + HSA fallback
 * ========================================================================== */

static void (*orig_aa_absinthe_hdrs)(id, SEL, id, id, void (^)(NSDictionary *, NSError *));
static void
hook_aa_absinthe_hdrs(id self, SEL _cmd, id data, id flowID, void (^completion)(NSDictionary *, NSError *))
{
	(void)self; (void)_cmd;
	if (!completion) return;
	void (^cb)(NSDictionary *, NSError *) = [completion copy];
	NSData *bodyCopy = [data isKindOfClass:[NSData class]] ? [(NSData *)data copy] : [NSData data];
	int hasFlow = (flowID != nil) ? 1 : 0;
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		@autoreleasepool {
			NSData *sig = fetch_nac_sig(bodyCopy);
			if (sig.length > 0) {
				NSString *b64 = [sig base64EncodedStringWithOptions:0];
				icloud_logf("AAURLSessionContext NAC OK data=%lu flow=%d sig=%lu",
				    (unsigned long)bodyCopy.length, hasFlow, (unsigned long)sig.length);
				cb(@{ @"X-MMe-Nas-Qualify": b64 }, nil);
			} else {
				/* Skip local Absinthe rather than emitting X-MMe-Nas-E: -42184 poison header */
				icloud_logf("AAURLSessionContext NAC unavailable -> skip (data=%lu flow=%d)",
				    (unsigned long)bodyCopy.length, hasFlow);
				cb(nil, nil);
			}
		}
	});
}

static void (*orig_aa_absinthe_sig)(id, SEL, NSData *, void (^)(NSData *, NSError *));
static void
hook_aa_absinthe_sig(id self, SEL _cmd, NSData *data, void (^completion)(NSData *, NSError *))
{
	(void)self; (void)_cmd;
	if (!completion) return;
	void (^cb)(NSData *, NSError *) = [completion copy];
	NSData *bodyCopy = [data isKindOfClass:[NSData class]] ? [data copy] : [NSData data];
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		@autoreleasepool {
			NSData *sig = fetch_nac_sig(bodyCopy);
			icloud_logf("AAAbsintheSigner data=%lu -> sig=%lu",
			    (unsigned long)bodyCopy.length, (unsigned long)sig.length);
			cb(sig, nil);
		}
	});
}

static NSString *(*orig_ak_absinthe_sync)(id, SEL, NSURLRequest *);
static NSString *
hook_ak_absinthe_sync(id self, SEL _cmd, NSURLRequest *req)
{
	(void)self; (void)_cmd;
	NSData *sig = fetch_nac_sig(req.HTTPBody ?: [NSData data]);
	if (sig.length > 0) {
		icloud_logf("AKAbsintheSigner sync OK path=%s sig=%lu",
		    req.URL.path.UTF8String ?: "none", (unsigned long)sig.length);
		return [sig base64EncodedStringWithOptions:0];
	}
	icloud_logf("AKAbsintheSigner sync skip path=%s", req.URL.path.UTF8String ?: "none");
	return nil;
}

static void (*orig_ak_absinthe_async)(id, SEL, NSURLRequest *, void (^)(NSString *, NSError *));
static void
hook_ak_absinthe_async(id self, SEL _cmd, NSURLRequest *req, void (^completion)(NSString *, NSError *))
{
	(void)self; (void)_cmd;
	if (!completion) return;
	void (^cb)(NSString *, NSError *) = [completion copy];
	NSData *bodyCopy = req.HTTPBody ? [req.HTTPBody copy] : [NSData data];
	NSString *pathCopy = [req.URL.path copy];
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		@autoreleasepool {
			NSData *sig = fetch_nac_sig(bodyCopy);
			if (sig.length > 0) {
				icloud_logf("AKAbsintheSigner async OK path=%s sig=%lu",
				    pathCopy.UTF8String ?: "none", (unsigned long)sig.length);
				cb([sig base64EncodedStringWithOptions:0], nil);
			} else {
				icloud_logf("AKAbsintheSigner async skip path=%s", pathCopy.UTF8String ?: "none");
				cb(nil, nil);
			}
		}
	});
}

/*
 * AADeviceProvisioningSession.deviceProvisioningInfo:
 * When local HSA returns nil (-45061 on a SEP-less device), fall back to live native
 * AKAnisetteProvisioningController (backed by FairPlayIOKit + adid) for mid_data / otp_data.
 */
static NSDictionary *(*orig_aa_dev_prov_info)(id, SEL);
static NSDictionary *
hook_aa_dev_prov_info(id self, SEL _cmd)
{
	NSDictionary *orig = orig_aa_dev_prov_info ? orig_aa_dev_prov_info(self, _cmd) : nil;
	if ([orig isKindOfClass:[NSDictionary class]] && orig.count > 0) {
		return orig;
	}
	Class cls = object_getClass(self);
	Ivar dsidIvar = cls ? class_getInstanceVariable(cls, "_dsid") : NULL;
	if (dsidIvar && ivar_getOffset(dsidIvar) > 0 && object_getIvar(self, dsidIvar) == nil) {
		return nil;
	}
	Class apcCls = objc_getClass("AKAnisetteProvisioningController");
	if (!apcCls) return nil;
	id apc = [[apcCls alloc] init];
	SEL fetchSel = sel_registerName("anisetteDataWithError:");
	if (!apc || ![apc respondsToSelector:fetchSel]) return nil;
	NSError *err = nil;
	id adata = ((id (*)(id, SEL, NSError **))objc_msgSend)(apc, fetchSel, &err);
	if (!adata) return nil;
	SEL midSel = sel_registerName("machineID");
	SEL otpSel = sel_registerName("oneTimePassword");
	NSString *mid = [adata respondsToSelector:midSel]
	    ? ((id (*)(id, SEL))objc_msgSend)(adata, midSel) : nil;
	NSString *otp = [adata respondsToSelector:otpSel]
	    ? ((id (*)(id, SEL))objc_msgSend)(adata, otpSel) : nil;
	if ([mid isKindOfClass:[NSString class]] && mid.length > 0 &&
	    [otp isKindOfClass:[NSString class]] && otp.length > 0) {
		icloud_logf("AADeviceProvisioningSession fallback via native AKAnisette mid=%lu otp=%lu",
		    (unsigned long)mid.length, (unsigned long)otp.length);
		return @{ @"mid_data": mid, @"otp_data": otp };
	}
	return nil;
}

/* Zero-PII AAResponse tracer (host, path, HTTP status, plist status, key names only) */
typedef id (*aa_resp_init_fn)(__attribute__((ns_consumed)) id, SEL, id, id, id)
    __attribute__((ns_returns_retained));
static aa_resp_init_fn orig_aa_resp_init;
__attribute__((ns_returns_retained))
static id
hook_aa_resp_init(__attribute__((ns_consumed)) id self, SEL _cmd, id httpResponse, id data, id mediaType)
{
	if (!orig_aa_resp_init) return nil;
	id ret = orig_aa_resp_init(self, _cmd, httpResponse, data, mediaType);
	if (ret && [httpResponse isKindOfClass:[NSHTTPURLResponse class]]) {
		NSHTTPURLResponse *hr = (NSHTTPURLResponse *)httpResponse;
		long httpSt = (long)hr.statusCode;
		long plistSt = -9999;
		SEL stSel = sel_registerName("status");
		if ([ret respondsToSelector:stSel]) {
			id stObj = ((id (*)(id, SEL))objc_msgSend)(ret, stSel);
			if ([stObj respondsToSelector:@selector(integerValue)]) plistSt = [stObj integerValue];
		}
		NSString *mmeErr = [hr valueForHTTPHeaderField:@"X-MMe-Error"] ?: @"none";
		NSString *nasErr = [hr valueForHTTPHeaderField:@"X-MMe-Nas-Error"] ?:
		                   [hr valueForHTTPHeaderField:@"x-apple-reason-code"] ?: @"none";
		NSString *bkeys = @"none";
		if ([data isKindOfClass:[NSData class]] && [(NSData *)data length] > 0 && [(NSData *)data length] < 131072) {
			id pl = [NSPropertyListSerialization propertyListWithData:(NSData *)data options:0 format:NULL error:nil];
			if (![pl isKindOfClass:[NSDictionary class]]) {
				pl = [NSJSONSerialization JSONObjectWithData:(NSData *)data options:0 error:nil];
			}
			if ([pl isKindOfClass:[NSDictionary class]]) bkeys = join_dict_keys((NSDictionary *)pl);
		}
		icloud_logf("AAResponse host=%s path=%s http=%ld status=%ld bytes=%lu mmeErr=%s nasErr=%s bkeys=[%s]",
		    hr.URL.host.UTF8String ?: "?", hr.URL.path.UTF8String ?: "/",
		    httpSt, plistSt,
		    [data isKindOfClass:[NSData class]] ? (unsigned long)[(NSData *)data length] : 0UL,
		    mmeErr.UTF8String ?: "none", nasErr.UTF8String ?: "none",
		    bkeys.UTF8String ?: "none");
	}
	return ret;
}

/* ==========================================================================
 * 2. AuthKit BAA / non-SEP guards (skip 10-30 s BAA/SEP attestation stalls)
 * ========================================================================== */

static BOOL (*orig_ak_strong_id)(id, SEL);
static BOOL
hook_ak_strong_id(id self, SEL _cmd)
{
	(void)self; (void)_cmd;
	return NO;
}

static BOOL (*orig_ak_vm_baa_exempt)(id, SEL);
static BOOL
hook_ak_vm_baa_exempt(id self, SEL _cmd)
{
	(void)self; (void)_cmd;
	return YES;
}

static void (*orig_ak_excl_baa)(id, SEL, id, id, void (^)(BOOL, NSError *));
static void
hook_ak_excl_baa(id self, SEL _cmd, id procName, id hostName, void (^completion)(BOOL, NSError *))
{
	(void)self; (void)_cmd; (void)procName; (void)hostName;
	if (!completion) return;
	void (^cb)(BOOL, NSError *) = [completion copy];
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ cb(YES, nil); });
}

/* ==========================================================================
 * 3. cdpd non-SEP guards (stop interactive CDP/escrow repair loops in Settings)
 * ========================================================================== */

static void (*orig_cdpd_handle_state)(id, SEL, id, id, void (^)(BOOL, BOOL, NSError *));
static void
hook_cdpd_handle_state(id self, SEL _cmd, id ctx, id uiProvider, void (^completion)(BOOL, BOOL, NSError *))
{
	if (uiProvider != nil) {
		icloud_logf("cdpd: handleCloudDataProtectionState interactive -> short-circuit (YES, NO, nil)");
		if (completion) {
			void (^cb)(BOOL, BOOL, NSError *) = [completion copy];
			dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ cb(YES, NO, nil); });
		}
		return;
	}
	if (orig_cdpd_handle_state) orig_cdpd_handle_state(self, _cmd, ctx, uiProvider, completion);
}

static void (*orig_cdpd_repair_cdp)(id, SEL, id, id, void (^)(BOOL, NSError *));
static void
hook_cdpd_repair_cdp(id self, SEL _cmd, id ctx, id uiProvider, void (^completion)(BOOL, NSError *))
{
	if (uiProvider != nil) {
		icloud_logf("cdpd: repairCloudDataProtectionState interactive -> short-circuit (YES, nil)");
		if (completion) {
			void (^cb)(BOOL, NSError *) = [completion copy];
			dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ cb(YES, nil); });
		}
		return;
	}
	if (orig_cdpd_repair_cdp) orig_cdpd_repair_cdp(self, _cmd, ctx, uiProvider, completion);
}

static void (*orig_cdpd_repair_pdp)(id, SEL, id, id, void (^)(BOOL, NSError *));
static void
hook_cdpd_repair_pdp(id self, SEL _cmd, id ctx, id uiProvider, void (^completion)(BOOL, NSError *))
{
	if (uiProvider != nil) {
		icloud_logf("cdpd: repairPDPState interactive -> short-circuit (YES, nil)");
		if (completion) {
			void (^cb)(BOOL, NSError *) = [completion copy];
			dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ cb(YES, nil); });
		}
		return;
	}
	if (orig_cdpd_repair_pdp) orig_cdpd_repair_pdp(self, _cmd, ctx, uiProvider, completion);
}

static void (*orig_cdpd_should_repair)(id, SEL, id, BOOL, void (^)(BOOL, NSError *));
static void
hook_cdpd_should_repair(id self, SEL _cmd, id ctx, BOOL forceFetch, void (^completion)(BOOL, NSError *))
{
	(void)self; (void)_cmd; (void)ctx; (void)forceFetch;
	if (completion) {
		void (^cb)(BOOL, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ cb(NO, nil); });
	}
}

static void (*orig_cdpd_should_auth_repair)(id, SEL, id, BOOL, void (^)(BOOL, NSError *));
static void
hook_cdpd_should_auth_repair(id self, SEL _cmd, id ctx, BOOL forceFetch, void (^completion)(BOOL, NSError *))
{
	(void)self; (void)_cmd; (void)ctx; (void)forceFetch;
	if (completion) {
		void (^cb)(BOOL, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ cb(NO, nil); });
	}
}

static void (*orig_cdpd_should_silent_escrow)(id, SEL, id, BOOL, void (^)(BOOL, NSError *));
static void
hook_cdpd_should_silent_escrow(id self, SEL _cmd, id ctx, BOOL useCache, void (^completion)(BOOL, NSError *))
{
	(void)self; (void)_cmd; (void)ctx; (void)useCache;
	if (completion) {
		void (^cb)(BOOL, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ cb(NO, nil); });
	}
}

static BOOL (*orig_cdpd_allow_enroll)(id, SEL);
static BOOL
hook_cdpd_allow_enroll(id self, SEL _cmd)
{
	(void)self; (void)_cmd;
	return NO;
}

/* ==========================================================================
 * 4. Smooth Settings sign-in (IDS APNs stall guard), AppleAccount save & Sign-Out
 * ========================================================================== */

static double (*orig_ids_timeout)(id, SEL);
static double
hook_ids_timeout(id self, SEL _cmd)
{
	(void)self; (void)_cmd;
	return 10.0;
}

static void (*orig_ids_signin_cred)(id, SEL, id, id, unsigned long long, BOOL, id);
static void
hook_ids_signin_cred(id self, SEL _cmd, id user, id cred, unsigned long long svc, BOOL waitReg, id comp)
{
	if (waitReg) {
		icloud_logf("IDSSignInController svc=%llu waitUntilRegistered=1 -> NO", svc);
		waitReg = NO;
	}
	if (orig_ids_signin_cred) orig_ids_signin_cred(self, _cmd, user, cred, svc, waitReg, comp);
}

static void (*orig_ids_signin_user)(id, SEL, id, unsigned long long, BOOL, id);
static void
hook_ids_signin_user(id self, SEL _cmd, id user, unsigned long long svc, BOOL waitReg, id comp)
{
	if (waitReg) {
		icloud_logf("IDSSignInController(noCred) svc=%llu waitUntilRegistered=1 -> NO", svc);
		waitReg = NO;
	}
	if (orig_ids_signin_user) orig_ids_signin_user(self, _cmd, user, svc, waitReg, comp);
}

static void (*orig_aida_signin_svc)(id, SEL, id, id, id);
static void
hook_aida_signin_svc(id self, SEL _cmd, id service, id ctx, id comp)
{
	NSString *svcName = [service description] ?: @"?";
	int64_t t0 = mono_ms();
	void (^origCb)(BOOL, NSError *) = [comp copy];
	void (^wrap)(BOOL, NSError *) = ^(BOOL ok, NSError *err) {
		icloud_logf("AIDASignIn svc=%s ok=%d err=%s:%ld ms=%lld",
		    svcName.UTF8String ?: "?", ok ? 1 : 0,
		    (err && err.domain.UTF8String) ? err.domain.UTF8String : "none",
		    err ? (long)err.code : 0L, (long long)(mono_ms() - t0));
		if (origCb) origCb(ok, err);
	};
	if (orig_aida_signin_svc) orig_aida_signin_svc(self, _cmd, service, ctx, wrap);
}

static void (*orig_aa_so_start)(id, SEL, id, id);
static void
hook_aa_so_start(id self, SEL _cmd, id acct, id comp)
{
	icloud_logf("SignOut signOutAppleAccount:start");
	if (!orig_aa_so_start) return;
	void (^origCb)(BOOL, NSError *) = [comp copy];
	void (^wrap)(BOOL, NSError *) = ^(BOOL ok, NSError *err) {
		icloud_logf("SignOut signOutAppleAccount:done ok=%d err=%s:%ld",
		    ok ? 1 : 0,
		    (err && err.domain.UTF8String) ? err.domain.UTF8String : "none",
		    err ? (long)err.code : 0L);
		if (origCb) origCb(ok, err);
	};
	orig_aa_so_start(self, _cmd, acct, wrap);
}

static void (*orig_aaui_completed_restore)(id, SEL, id);
static void
hook_aaui_completed_restore(id self, SEL _cmd, id comp)
{
	(void)self; (void)_cmd;
	icloud_logf("SignOut _completedRestoreFromiCloud -> YES");
	void (^cb)(BOOL) = comp;
	if (cb) cb(YES);
}

static void (*orig_aaui_conv_completed_restore)(id, SEL, id);
static void
hook_aaui_conv_completed_restore(id self, SEL _cmd, id comp)
{
	(void)self; (void)_cmd;
	icloud_logf("SignOut conv._completedRestoreFromiCloud -> YES");
	void (^cb)(BOOL) = comp;
	if (cb) cb(YES);
}

static BOOL (*orig_aaui_dls_state_known)(id, SEL);
static BOOL
hook_aaui_dls_state_known(id self, SEL _cmd)
{
	(void)self; (void)_cmd;
	return YES;
}

static BOOL (*orig_aaui_dls_enabled)(id, SEL);
static BOOL
hook_aaui_dls_enabled(id self, SEL _cmd)
{
	(void)self; (void)_cmd;
	return NO;
}

static BOOL (*orig_aa_better_signout)(id, SEL);
static BOOL
hook_aa_better_signout(id self, SEL _cmd)
{
	(void)self; (void)_cmd;
	return NO;
}

static BOOL (*orig_aaui_signout_redesign)(id, SEL);
static BOOL
hook_aaui_signout_redesign(id self, SEL _cmd)
{
	(void)self; (void)_cmd;
	return NO;
}

static id (*orig_aaui_so_dataclass_opts)(id, SEL);
static id
hook_aaui_so_dataclass_opts(id self, SEL _cmd)
{
	(void)self; (void)_cmd;
	return @{};
}

static BOOL (*orig_aa_cansave)(id, SEL, id, id);
static BOOL
hook_aa_cansave(id self, SEL _cmd, id account, id store)
{
	NSString *acctType = acct_type_ident(account);
	if ([acctType isEqualToString:@"com.apple.account.AppleAccount"]) {
		icloud_logf("AAAccountNotificationPlugin canSaveAccount AppleAccount -> YES");
		return YES;
	}
	return orig_aa_cansave ? orig_aa_cansave(self, _cmd, account, store) : YES;
}

static BOOL (*orig_acd_can_remove)(id, SEL, id, id, NSError **);
static BOOL
hook_acd_can_remove(id self, SEL _cmd, id account, id store, NSError **error)
{
	NSError *localErr = nil;
	BOOL ok = orig_acd_can_remove ? orig_acd_can_remove(self, _cmd, account, store, &localErr) : YES;
	NSString *acctType = acct_type_ident(account);
	if (!ok &&
	    [acctType isEqualToString:@"com.apple.account.AppleAccount"] &&
	    localErr && [localErr.domain isEqualToString:@"com.apple.accounts"] &&
	    localErr.code == 17L) {
		icloud_logf("ACDAccountNotifier.canRemoveAccount override AppleAccount ACErrorDeniedByPlugin(17) -> YES");
		if (error) *error = nil;
		return YES;
	}
	if (error) *error = localErr;
	return ok;
}

/* Rate-limit duplicate background credential renewal storms on AppleAccount / child accounts */
static os_unfair_lock g_renew_lock = OS_UNFAIR_LOCK_INIT;
static NSMutableDictionary<NSString *, NSArray<NSNumber *> *> *g_renew_cache = nil;

static void (*orig_acd_renew)(id, SEL, id, id, id);
static void
hook_acd_renew(id self, SEL _cmd, id account, id options, id comp)
{
	if (!orig_acd_renew) return;
	NSString *acctType = acct_type_ident(account);
	NSString *parentType = acct_parent_type_ident(account);
	bool isAA = [acctType isEqualToString:@"com.apple.account.AppleAccount"] ||
	            [parentType isEqualToString:@"com.apple.account.AppleAccount"];
	if (!isAA) {
		orig_acd_renew(self, _cmd, account, options, comp);
		return;
	}
	BOOL interactive = NO;
	if ([options isKindOfClass:[NSDictionary class]]) {
		id p = ((NSDictionary *)options)[@"ShouldPromptForPassword"];
		if ([p respondsToSelector:@selector(boolValue)] && [p boolValue]) interactive = YES;
	}
	if (!interactive && [acctType isEqualToString:@"com.apple.account.FindMyFriends"]) {
		void (^cb)(NSNumber *, NSError *) = comp;
		if (cb) cb(@(1) /* ACAccountCredentialRenewResultRejected */, nil);
		return;
	}
	NSString *aid = acct_ident(account);
	if (!interactive && aid.length > 0) {
		int64_t now = mono_ms();
		os_unfair_lock_lock(&g_renew_lock);
		if (!g_renew_cache) g_renew_cache = [NSMutableDictionary dictionary];
		NSArray<NSNumber *> *rec = g_renew_cache[aid];
		if (rec && (now - [rec[0] longLongValue]) < 60000LL) {
			long long hits = [rec[1] longLongValue] + 1;
			g_renew_cache[aid] = @[ rec[0], @(hits) ];
			os_unfair_lock_unlock(&g_renew_lock);
			void (^cb)(NSNumber *, NSError *) = comp;
			if (cb) cb(@((hits <= 5) ? 0 /* Renewed */ : 1 /* Rejected */), nil);
			return;
		}
		g_renew_cache[aid] = @[ @(now), @(0) ];
		os_unfair_lock_unlock(&g_renew_lock);
	}
	orig_acd_renew(self, _cmd, account, options, comp);
}

/* ==========================================================================
 * 5. Dynamic hook installer (NSBundle + dyld add-image safe, capture-before-set)
 * ========================================================================== */

static void
try_hook(bool isClass, const char *clsName, const char *selName, IMP replacement, IMP *origOut, bool *doneFlag)
{
	if (*doneFlag) return;
	Class cls = objc_getClass(clsName);
	if (cls == Nil) return;
	SEL sel = sel_registerName(selName);
	Method m = isClass ? class_getClassMethod(cls, sel) : class_getInstanceMethod(cls, sel);
	if (m == NULL) return;
	IMP prev = method_getImplementation(m);
	if (prev == replacement) {
		*doneFlag = true;
		return;
	}
	if (origOut) *origOut = prev;
	method_setImplementation(m, replacement);
	*doneFlag = true;
	os_log(OS_LOG_DEFAULT, "hakios-icloud[%{public}s]: hooked %c[%{public}s %{public}s]",
	    g_prog, isClass ? '+' : '-', clsName, selName);
}

static bool g_h_aa_abs_hdrs, g_h_aa_abs_sig, g_h_ak_abs_sync, g_h_ak_abs_async;
static bool g_h_aa_dev_prov, g_h_aa_resp_init;
static bool g_h_ak_strong, g_h_ak_vm_baa, g_h_ak_excl_baa;
static bool g_h_cdp_handle, g_h_cdp_rep_cdp, g_h_cdp_rep_pdp;
static bool g_h_cdp_sh_rep, g_h_cdp_sh_auth, g_h_cdp_sh_esc, g_h_cdp_allow;
static bool g_h_ids_to, g_h_ids_cred, g_h_ids_user, g_h_aida_svc;
static bool g_h_so_start, g_h_so_rest1, g_h_so_rest2, g_h_dls_known, g_h_dls_en;
static bool g_h_aa_bso, g_h_aaui_sor, g_h_aaui_dco, g_h_aa_cansave, g_h_acd_rem, g_h_acd_ren;

static void
install_hooks(void)
{
	os_unfair_lock_lock(&g_hook_lock);

	if (g_is_auth) {
		if (g_wants_baa) {
			try_hook(false, "AKDevice", "isStrongDeviceIdentitySupported",
			    (IMP)hook_ak_strong_id, (IMP *)&orig_ak_strong_id, &g_h_ak_strong);
			try_hook(false, "AKNativeAnisetteService", "_isProcessExemptedFromVMBAA",
			    (IMP)hook_ak_vm_baa_exempt, (IMP *)&orig_ak_vm_baa_exempt, &g_h_ak_vm_baa);
			try_hook(false, "AKStrongDeviceIdentitySigner", "_shouldExcludeBAAForProcessName:requestHostName:completion:",
			    (IMP)hook_ak_excl_baa, (IMP *)&orig_ak_excl_baa, &g_h_ak_excl_baa);
		}

		try_hook(false, "AKAbsintheSigner", "signatureForURLRequest:",
		    (IMP)hook_ak_absinthe_sync, (IMP *)&orig_ak_absinthe_sync, &g_h_ak_abs_sync);
		try_hook(false, "AKAbsintheSigner", "signatureForURLRequest:completionHandler:",
		    (IMP)hook_ak_absinthe_async, (IMP *)&orig_ak_absinthe_async, &g_h_ak_abs_async);

		if (g_wants_aa) {
			try_hook(false, "AAURLSessionContext", "_additionalAbsintheHeadersForData:withFlowID:completion:",
			    (IMP)hook_aa_absinthe_hdrs, (IMP *)&orig_aa_absinthe_hdrs, &g_h_aa_abs_hdrs);
			try_hook(false, "AAAbsintheSigner", "signatureForData:completion:",
			    (IMP)hook_aa_absinthe_sig, (IMP *)&orig_aa_absinthe_sig, &g_h_aa_abs_sig);
			try_hook(false, "AADeviceProvisioningSession", "deviceProvisioningInfo",
			    (IMP)hook_aa_dev_prov_info, (IMP *)&orig_aa_dev_prov_info, &g_h_aa_dev_prov);
			try_hook(false, "AAResponse", "initWithHTTPResponse:data:mediaType:",
			    (IMP)hook_aa_resp_init, (IMP *)&orig_aa_resp_init, &g_h_aa_resp_init);

			try_hook(false, "AASignOutFlowController", "signOutAppleAccount:completion:",
			    (IMP)hook_aa_so_start, (IMP *)&orig_aa_so_start, &g_h_so_start);
			try_hook(false, "AAUISignOutFlowControllerDelegate", "_completedRestoreFromiCloud:",
			    (IMP)hook_aaui_completed_restore, (IMP *)&orig_aaui_completed_restore, &g_h_so_rest1);
			try_hook(false, "AAUIAccountConversionSignOutFlowControllerDelegate", "_completedRestoreFromiCloud:",
			    (IMP)hook_aaui_conv_completed_restore, (IMP *)&orig_aaui_conv_completed_restore, &g_h_so_rest2);
			try_hook(false, "AAUIDeviceLocatorService", "isStateKnown",
			    (IMP)hook_aaui_dls_state_known, (IMP *)&orig_aaui_dls_state_known, &g_h_dls_known);
			try_hook(false, "AAUIDeviceLocatorService", "isEnabled",
			    (IMP)hook_aaui_dls_enabled, (IMP *)&orig_aaui_dls_enabled, &g_h_dls_en);
			try_hook(true,  "AAFeatureFlags", "isBetterSignOutEnabled",
			    (IMP)hook_aa_better_signout, (IMP *)&orig_aa_better_signout, &g_h_aa_bso);
			try_hook(true,  "AAUIFeatureFlags", "isSignOutRedesignEnabled",
			    (IMP)hook_aaui_signout_redesign, (IMP *)&orig_aaui_signout_redesign, &g_h_aaui_sor);
			try_hook(false, "AAUISignOutController", "_dataclassOptions",
			    (IMP)hook_aaui_so_dataclass_opts, (IMP *)&orig_aaui_so_dataclass_opts, &g_h_aaui_dco);
		}

		if (g_is_prefs) {
			try_hook(false, "IDSSignInController", "signInTimeout",
			    (IMP)hook_ids_timeout, (IMP *)&orig_ids_timeout, &g_h_ids_to);
			try_hook(false, "IDSSignInController", "signInUsername:withProvidedCredential:onService:waitUntilRegistered:completion:",
			    (IMP)hook_ids_signin_cred, (IMP *)&orig_ids_signin_cred, &g_h_ids_cred);
			try_hook(false, "IDSSignInController", "signInUsername:onService:waitUntilRegistered:withCompletion:",
			    (IMP)hook_ids_signin_user, (IMP *)&orig_ids_signin_user, &g_h_ids_user);
			try_hook(false, "AIDAServiceOwnersManager", "signInService:withContext:completion:",
			    (IMP)hook_aida_signin_svc, (IMP *)&orig_aida_signin_svc, &g_h_aida_svc);
		}

		if (g_is_accountsd) {
			try_hook(false, "AAAccountNotificationPlugin", "canSaveAccount:inStore:",
			    (IMP)hook_aa_cansave, (IMP *)&orig_aa_cansave, &g_h_aa_cansave);
			try_hook(false, "ACDAccountNotifier", "canRemoveAccount:inStore:error:",
			    (IMP)hook_acd_can_remove, (IMP *)&orig_acd_can_remove, &g_h_acd_rem);
			try_hook(false, "ACDAccountStore", "renewCredentialsForAccount:options:completion:",
			    (IMP)hook_acd_renew, (IMP *)&orig_acd_renew, &g_h_acd_ren);
		}
	}

	if (g_is_cdpd) {
		try_hook(false, "CDPDClientHandler", "handleCloudDataProtectionStateWithContext:uiProvider:completion:",
		    (IMP)hook_cdpd_handle_state, (IMP *)&orig_cdpd_handle_state, &g_h_cdp_handle);
		try_hook(false, "CDPDClientHandler", "repairCloudDataProtectionStateWithContext:uiProvider:completion:",
		    (IMP)hook_cdpd_repair_cdp, (IMP *)&orig_cdpd_repair_cdp, &g_h_cdp_rep_cdp);
		try_hook(false, "CDPDClientHandler", "repairPDPStateWithContext:uiProvider:completion:",
		    (IMP)hook_cdpd_repair_pdp, (IMP *)&orig_cdpd_repair_pdp, &g_h_cdp_rep_pdp);
		try_hook(false, "CDPDClientHandler", "shouldPerformRepairForContext:forceFetch:completion:",
		    (IMP)hook_cdpd_should_repair, (IMP *)&orig_cdpd_should_repair, &g_h_cdp_sh_rep);
		try_hook(false, "CDPDClientHandler", "shouldPerformAuthenticatedRepairForContext:forceFetch:completion:",
		    (IMP)hook_cdpd_should_auth_repair, (IMP *)&orig_cdpd_should_auth_repair, &g_h_cdp_sh_auth);
		try_hook(false, "CDPDClientHandler", "shouldPerformSilentEscrowRecordRepairWithContext:usingCache:completion:",
		    (IMP)hook_cdpd_should_silent_escrow, (IMP *)&orig_cdpd_should_silent_escrow, &g_h_cdp_sh_esc);
		try_hook(false, "CDPDStateMachine", "shouldAllowCDPEnrollment",
		    (IMP)hook_cdpd_allow_enroll, (IMP *)&orig_cdpd_allow_enroll, &g_h_cdp_allow);
	}

	os_unfair_lock_unlock(&g_hook_lock);
}

static BOOL (*orig_bundle_load)(id, SEL);
static BOOL
hook_bundle_load(id self, SEL _cmd)
{
	BOOL ok = orig_bundle_load ? orig_bundle_load(self, _cmd) : NO;
	if (ok) install_hooks();
	return ok;
}

static BOOL (*orig_bundle_load_err)(id, SEL, NSError **);
static BOOL
hook_bundle_load_err(id self, SEL _cmd, NSError **err)
{
	BOOL ok = orig_bundle_load_err ? orig_bundle_load_err(self, _cmd, err) : NO;
	if (ok) install_hooks();
	return ok;
}

static Class (*orig_bundle_principal)(id, SEL);
static Class
hook_bundle_principal(id self, SEL _cmd)
{
	Class c = orig_bundle_principal ? orig_bundle_principal(self, _cmd) : Nil;
	if (c != Nil) install_hooks();
	return c;
}

static void
on_image_added(const struct mach_header *mh, intptr_t slide)
{
	(void)mh;
	(void)slide;
	if (atomic_load_explicit(&g_in_add_image_register, memory_order_acquire) != 0) return;
	install_hooks();
}

static bool g_h_bnd_load, g_h_bnd_load_err, g_h_bnd_prin;

__attribute__((constructor))
static void
hakios_icloud_init(void)
{
	const char *p = getprogname();
	g_prog = (p && p[0]) ? p : "?";

	g_is_prefs = (strcmp(g_prog, "Preferences") == 0);
	g_is_accountsd = (strcmp(g_prog, "accountsd") == 0);
	g_is_appleaccountd = (strcmp(g_prog, "appleaccountd") == 0);
	g_is_akd = (strcmp(g_prog, "akd") == 0);
	g_is_cdpd = (strcmp(g_prog, "cdpd") == 0);
	bool is_cloudd = (strcmp(g_prog, "cloudd") == 0);
	bool is_ind = (strcmp(g_prog, "ind") == 0);
	bool is_family = (strcmp(g_prog, "familycircled") == 0);
	bool is_setup = (strcmp(g_prog, "Setup") == 0);

	g_is_auth = g_is_prefs || g_is_accountsd || g_is_appleaccountd || g_is_akd ||
	            is_cloudd || is_ind || is_family || is_setup;
	g_wants_aa = g_is_prefs || g_is_accountsd || g_is_appleaccountd || is_ind || is_family || is_setup;
	g_wants_baa = g_is_akd || g_is_prefs || g_is_appleaccountd || g_is_accountsd || is_setup;

	if (!g_is_auth && !g_is_cdpd) return;

	os_log(OS_LOG_DEFAULT, "hakios-icloud[%{public}s]: loaded (pid=%d uid=%u auth=%d cdpd=%d)",
	    g_prog, (int)getpid(), (unsigned)getuid(), g_is_auth ? 1 : 0, g_is_cdpd ? 1 : 0);

	install_hooks();
	os_unfair_lock_lock(&g_hook_lock);
	try_hook(false, "NSBundle", "load", (IMP)hook_bundle_load, (IMP *)&orig_bundle_load, &g_h_bnd_load);
	try_hook(false, "NSBundle", "loadAndReturnError:", (IMP)hook_bundle_load_err, (IMP *)&orig_bundle_load_err, &g_h_bnd_load_err);
	try_hook(false, "NSBundle", "principalClass", (IMP)hook_bundle_principal, (IMP *)&orig_bundle_principal, &g_h_bnd_prin);
	os_unfair_lock_unlock(&g_hook_lock);

	atomic_store_explicit(&g_in_add_image_register, 1, memory_order_release);
	_dyld_register_func_for_add_image(on_image_added);
	atomic_store_explicit(&g_in_add_image_register, 0, memory_order_release);
	install_hooks();
}
