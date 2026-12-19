/*
 * libhakios-anisette.dylib: userspace Anisette shim for akd / AuthKit on iOS 27.
 *
 * Delegates Anisette generation (AKAnisetteData: machineID, oneTimePassword, routingInfo)
 * to a V1 Anisette HTTP endpoint (default https://ani.sidestore.io/, overrideable via
 * HAKIOS_ANISETTE_URL in /var/hakios-store.conf), bypassing adid / FairPlayIOKit (-43004).
 */
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <os/log.h>
#include <mach-o/dyld.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <os/lock.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>

#define DEFAULT_ANISETTE_URL "http://127.0.0.1:8099/anisette"
#define DEFAULT_AMD_URL "http://127.0.0.1:8099/amd"
#define SAPD_URL "http://127.0.0.1:8099"
#define DEFAULT_GUID @"02484B494F53"	/* sapd's own, config.HardwareID */
#define DEFAULT_STORE_UA @"Configurator/2.21 (Macintosh; OS X 27.0.1; 26A434) AppleWebKit/0625.2.5.11.6"

static os_unfair_lock g_lock = OS_UNFAIR_LOCK_INIT;
static NSDictionary *g_cached_json = nil;
static time_t g_cached_at = 0;
static char g_url[256] = DEFAULT_ANISETTE_URL;
static NSMutableSet *g_hooked_classes = nil;

static void
say(const char *fmt, ...)
{
	char line[512];
	va_list ap;
	int n, fd;
	const char *pn = getprogname();

	va_start(ap, fmt);
	n = vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	if (n <= 0) return;
	if (n > (int)sizeof(line) - 1) n = (int)sizeof(line) - 1;

	char buf[600];
	int m = snprintf(buf, sizeof(buf), "hakios: anisette[%s]: %s", pn ? pn : "?", line);
	if (m > (int)sizeof(buf) - 1) m = (int)sizeof(buf) - 1;

	os_log_error(OS_LOG_DEFAULT, "%{public}s", buf);

	fd = open("/private/var/tmp/hakios_anisette.log", O_WRONLY | O_CREAT | O_APPEND, 0666);
	if (fd >= 0) {
		fchmod(fd, 0666);
		write(fd, buf, (size_t)m);
		close(fd);
	}
}

static void
load_config(void)
{
	int fd = open("/var/hakios-store.conf", O_RDONLY);
	if (fd < 0) return;
	char buf[2048];
	ssize_t got = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (got <= 0) return;
	buf[got] = 0;
	for (char *line = buf; line && *line;) {
		char *end = strchr(line, '\n');
		if (end) *end = 0;
		if (strncmp(line, "HAKIOS_ANISETTE_URL=", 20) == 0) {
			strlcpy(g_url, line + 20, sizeof(g_url));
			g_url[strcspn(g_url, "\r \t")] = 0;
		}
		line = end ? end + 1 : NULL;
	}
}

static NSDictionary *
fetch_anisette_json(void)
{
	os_unfair_lock_lock(&g_lock);
	time_t now = time(NULL);
	if (g_cached_json != nil && (now - g_cached_at) < 15) {
		NSDictionary *ret = g_cached_json;
		os_unfair_lock_unlock(&g_lock);
		return ret;
	}
	os_unfair_lock_unlock(&g_lock);

	NSURL *url = [NSURL URLWithString:[NSString stringWithUTF8String:g_url]];
	NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:url];
	req.HTTPMethod = @"GET";
	req.timeoutInterval = 90.0;
	[req setValue:@"application/json" forHTTPHeaderField:@"Accept"];

	__block NSDictionary *parsed = nil;
	dispatch_semaphore_t sem = dispatch_semaphore_create(0);

	NSURLSessionConfiguration *cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
	cfg.timeoutIntervalForRequest = 15.0;
	NSURLSession *sess = [NSURLSession sessionWithConfiguration:cfg];

	[[sess dataTaskWithRequest:req completionHandler:^(NSData *data, NSURLResponse *resp, NSError *err) {
		long code = [resp isKindOfClass:[NSHTTPURLResponse class]] ? ((NSHTTPURLResponse *)resp).statusCode : 0;
		if (code == 200 && data.length > 0) {
			id obj = [NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
			if ([obj isKindOfClass:[NSDictionary class]]) {
				parsed = (NSDictionary *)obj;
			}
		} else {
			say("HTTP fetch %s failed: status=%ld err=%s\n", g_url, code,
			    err ? err.localizedDescription.UTF8String : "none");
		}
		dispatch_semaphore_signal(sem);
	}] resume];

	dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 95 * NSEC_PER_SEC));
	[sess finishTasksAndInvalidate];

	if (parsed != nil) {
		os_unfair_lock_lock(&g_lock);
		g_cached_json = parsed;
		g_cached_at = time(NULL);
		os_unfair_lock_unlock(&g_lock);
		say("fetched Anisette OK: mid_len=%lu otp_len=%lu rinfo=%s\n",
		    (unsigned long)[parsed[@"X-Apple-I-MD-M"] length],
		    (unsigned long)[parsed[@"X-Apple-I-MD"] length],
		    [parsed[@"X-Apple-I-MD-RINFO"] description].UTF8String ?: "?");
	}
	return parsed;
}

static id
make_anisette_data(void)
{
	NSDictionary *j = fetch_anisette_json();
	if (j == nil) return nil;

	Class cls = objc_getClass("AKAnisetteData");
	if (cls == Nil) {
		say("AKAnisetteData class not found!\n");
		return nil;
	}
	id obj = [[cls alloc] init];
	if (obj == nil) return nil;

	NSString *mid = j[@"X-Apple-I-MD-M"];
	NSString *otp = j[@"X-Apple-I-MD"];
	id rinfoObj = j[@"X-Apple-I-MD-RINFO"];
	unsigned long long rinfo = (rinfoObj && [rinfoObj respondsToSelector:@selector(longLongValue)])
	    ? (unsigned long long)[rinfoObj longLongValue] : 17106176ULL;

	if (mid && [obj respondsToSelector:sel_registerName("setMachineID:")]) {
		((void (*)(id, SEL, id))objc_msgSend)(obj, sel_registerName("setMachineID:"), mid);
	}
	if (otp && [obj respondsToSelector:sel_registerName("setOneTimePassword:")]) {
		((void (*)(id, SEL, id))objc_msgSend)(obj, sel_registerName("setOneTimePassword:"), otp);
	}
	if ([obj respondsToSelector:sel_registerName("setRoutingInfo:")]) {
		((void (*)(id, SEL, unsigned long long))objc_msgSend)(obj, sel_registerName("setRoutingInfo:"), rinfo);
	}
	return obj;
}

static void
imp_fetch_prov_comp(id self, SEL _cmd, BOOL shouldProvision, void (^completion)(id, NSError *))
{
	say("hooked -[%s %s] shouldProv=%d\n", object_getClassName(self), sel_getName(_cmd), (int)shouldProvision);
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		id data = make_anisette_data();
		if (completion) {
			if (data) {
				completion(data, nil);
			} else {
				NSError *e = [NSError errorWithDomain:@"AKAnisetteError" code:-8004 userInfo:nil];
				completion(nil, e);
			}
		}
	});
}

static id
imp_fetch_prov_err(id self, SEL _cmd, BOOL shouldProvision, NSError **error)
{
	say("hooked -[%s %s] shouldProv=%d\n", object_getClassName(self), sel_getName(_cmd), (int)shouldProvision);
	id data = make_anisette_data();
	if (data) {
		if (error) *error = nil;
		return data;
	}
	if (error) *error = [NSError errorWithDomain:@"AKAnisetteError" code:-8004 userInfo:nil];
	return nil;
}

static void
imp_data_req_comp(id self, SEL _cmd, id req, void (^completion)(id, NSError *))
{
	say("hooked -[%s %s]\n", object_getClassName(self), sel_getName(_cmd));
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		id data = make_anisette_data();
		if (completion) {
			if (data) {
				completion(data, nil);
			} else {
				NSError *e = [NSError errorWithDomain:@"AKAnisetteError" code:-8004 userInfo:nil];
				completion(nil, e);
			}
		}
	});
}

static id
imp_data_req_err(id self, SEL _cmd, id req, NSError **error)
{
	say("hooked -[%s %s]\n", object_getClassName(self), sel_getName(_cmd));
	id data = make_anisette_data();
	if (data) {
		if (error) *error = nil;
		return data;
	}
	if (error) *error = [NSError errorWithDomain:@"AKAnisetteError" code:-8004 userInfo:nil];
	return nil;
}

static void
imp_data_comp(id self, SEL _cmd, void (^completion)(id, NSError *))
{
	say("hooked -[%s %s]\n", object_getClassName(self), sel_getName(_cmd));
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		id data = make_anisette_data();
		if (completion) {
			if (data) {
				completion(data, nil);
			} else {
				NSError *e = [NSError errorWithDomain:@"AKAnisetteError" code:-8004 userInfo:nil];
				completion(nil, e);
			}
		}
	});
}

static id
imp_data_err(id self, SEL _cmd, NSError **error)
{
	say("hooked -[%s %s]\n", object_getClassName(self), sel_getName(_cmd));
	id data = make_anisette_data();
	say("imp_data_err returning data=%p\n", (__bridge void *)data);
	if (data) {
		if (error) *error = nil;
		return data;
	}
	if (error) *error = [NSError errorWithDomain:@"AKAnisetteError" code:-8004 userInfo:nil];
	return nil;
}

static void
imp_bool_comp(id self, SEL _cmd, void (^completion)(BOOL, NSError *))
{
	say("hooked -[%s %s] -> YES\n", object_getClassName(self), sel_getName(_cmd));
	if (completion) completion(YES, nil);
}

static void
imp_fetch_prov_dev_comp(id self, SEL _cmd, BOOL shouldProvision, id device, void (^completion)(id, NSError *))
{
	say("hooked -[%s %s] shouldProv=%d\n", object_getClassName(self), sel_getName(_cmd), (int)shouldProvision);
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		id data = make_anisette_data();
		if (completion) {
			if (data) {
				completion(data, nil);
			} else {
				NSError *e = [NSError errorWithDomain:@"AKAnisetteError" code:-8004 userInfo:nil];
				completion(nil, e);
			}
		}
	});
}

static id
imp_data_dev_prov(id self, SEL _cmd, id device, BOOL shouldProvision)
{
	say("hooked -[%s %s] shouldProv=%d\n", object_getClassName(self), sel_getName(_cmd), (int)shouldProvision);
	return make_anisette_data();
}

static id
imp_data_dsid_err(id self, SEL _cmd, unsigned long long dsid, NSError **error)
{
	say("hooked -[%s %s] dsid=%llu\n", object_getClassName(self), sel_getName(_cmd), dsid);
	id data = make_anisette_data();
	if (data) {
		if (error) *error = nil;
		return data;
	}
	if (error) *error = [NSError errorWithDomain:@"AKAnisetteError" code:-8004 userInfo:nil];
	return nil;
}

static NSMutableURLRequest *
align_gsa_request(NSURLRequest *req)
{
	if (req == nil) return nil;
	NSString *host = req.URL.host;
	NSString *u = req.URL.absoluteString;
	if (!host || !u) return nil;
	if (![host isEqualToString:@"gsa.apple.com"] &&
	    ![host isEqualToString:@"idmsa.apple.com"] &&
	    ![host isEqualToString:@"appleid.apple.com"]) {
		return nil;
	}
	NSDictionary *j = fetch_anisette_json();
	if (!j) return nil;
	NSMutableURLRequest *m = [req mutableCopy];
	NSArray *keys = @[@"X-Apple-I-MD", @"X-Apple-I-MD-M", @"X-Apple-I-MD-RINFO",
	                  @"X-Apple-I-MD-LU", @"X-Mme-Device-Id", @"X-Apple-I-SRL-NO",
	                  @"X-Apple-I-Client-Time", @"X-MMe-Client-Info", @"X-Apple-I-TimeZone", @"X-Apple-Locale"];
	for (NSString *k in keys) {
		id v = j[k];
		if (v) [m setValue:[v description] forHTTPHeaderField:k];
	}
	/* Also align cpd / Header inside XML plist POST body for GsService2 */
	NSData *body = req.HTTPBody;
	if (body.length > 0 && body.length < 65536) {
		NSPropertyListFormat fmt = NSPropertyListXMLFormat_v1_0;
		id plist = [NSPropertyListSerialization propertyListWithData:body
		    options:NSPropertyListMutableContainersAndLeaves format:&fmt error:nil];
		if ([plist isKindOfClass:[NSMutableDictionary class]]) {
			NSMutableDictionary *root = (NSMutableDictionary *)plist;
			NSMutableDictionary *reqDict = [root[@"Request"] isKindOfClass:[NSMutableDictionary class]] ? root[@"Request"] : nil;
			NSMutableDictionary *cpd = (reqDict && [reqDict[@"cpd"] isKindOfClass:[NSMutableDictionary class]]) ? reqDict[@"cpd"] : nil;
			if (cpd) {
				for (NSString *k in keys) {
					id v = j[k];
					if (v) {
						cpd[k] = [v description];
					}
				}
				NSData *newBody = [NSPropertyListSerialization dataWithPropertyList:root
				    format:fmt options:0 error:nil];
				if (newBody) {
					m.HTTPBody = newBody;
					[m setValue:[NSString stringWithFormat:@"%lu", (unsigned long)newBody.length]
					    forHTTPHeaderField:@"Content-Length"];
					say("aligned GSA plist cpd on %s (len=%lu)\n", u.UTF8String, (unsigned long)newBody.length);
				}
			}
		}
	}
	say("aligned GSA headers on %s\n", u.UTF8String);
	return m;
}

static id (*orig_plist_parse)(id, SEL, id, NSUInteger, NSPropertyListFormat *, NSError **);
static id
hook_plist_parse(id self, SEL _cmd, NSData *data, NSUInteger opt, NSPropertyListFormat *fmt, NSError **err)
{
	id obj = orig_plist_parse(self, _cmd, data, opt, fmt, err);
	if ([obj isKindOfClass:[NSDictionary class]]) {
		NSDictionary *d = (NSDictionary *)obj;
		NSDictionary *resp = [d[@"Response"] isKindOfClass:[NSDictionary class]] ? d[@"Response"] : d;
		NSDictionary *st = [resp[@"Status"] isKindOfClass:[NSDictionary class]] ? resp[@"Status"] : nil;
		if (st) {
			say("GSA Status: ec=%s em=%s hsc=%s au=%s\n",
			    [st[@"ec"] description].UTF8String ?: "nil",
			    [st[@"em"] description].UTF8String ?: "nil",
			    [st[@"hsc"] description].UTF8String ?: "nil",
			    [st[@"au"] description].UTF8String ?: "nil");
		}
		if (d[@"failureType"] || d[@"customerMessage"] || d[@"action"] || d[@"passwordToken"]) {
			say("STORE PLIST: failureType=%s msg=%s action=%s hasPwdTok=%d dsid=%s\n",
			    [d[@"failureType"] description].UTF8String ?: "nil",
			    [d[@"customerMessage"] description].UTF8String ?: "nil",
			    [d[@"action"] description].UTF8String ?: "nil",
			    d[@"passwordToken"] != nil,
			    [d[@"dsPersonId"] description].UTF8String ?: "nil");
		}
	}
	return obj;
}

static NSData *
gunzip_data(NSData *inData)
{
	if (inData.length < 2) return inData;
	const uint8_t *b = (const uint8_t *)inData.bytes;
	if (b[0] != 0x1f || b[1] != 0x8b) return inData;
	z_stream strm;
	memset(&strm, 0, sizeof(strm));
	if (inflateInit2(&strm, 16 + MAX_WBITS) != Z_OK) return inData;
	NSMutableData *out = [NSMutableData dataWithLength:inData.length * 4 + 256];
	strm.next_in = (Bytef *)inData.bytes;
	strm.avail_in = (uInt)inData.length;
	int status = Z_OK;
	while (status == Z_OK) {
		if (strm.total_out >= out.length) [out increaseLengthBy:4096];
		strm.next_out = (Bytef *)out.mutableBytes + strm.total_out;
		strm.avail_out = (uInt)(out.length - strm.total_out);
		status = inflate(&strm, Z_SYNC_FLUSH);
	}
	inflateEnd(&strm);
	if (status == Z_STREAM_END) {
		out.length = strm.total_out;
		return out;
	}
	return inData;
}

/* One request to sapd; its status, and its body in *out. */
static long
sapd_call(const char *path, NSString *method, NSData *body, double seconds, NSData *__autoreleasing *out)
{
	NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:[NSURL URLWithString:[NSString stringWithFormat:@"%s%s", SAPD_URL, path]]];
	req.HTTPMethod = method;
	req.HTTPBody = body;
	req.timeoutInterval = seconds;
	__block long code = 0;
	__block NSData *got = nil;
	dispatch_semaphore_t sem = dispatch_semaphore_create(0);
	NSURLSession *sess = [NSURLSession sessionWithConfiguration:[NSURLSessionConfiguration ephemeralSessionConfiguration]];
	[[sess dataTaskWithRequest:req completionHandler:^(NSData *d, NSURLResponse *r, NSError *e) {
		(void)e;
		code = [r isKindOfClass:[NSHTTPURLResponse class]] ? ((NSHTTPURLResponse *)r).statusCode : 0;
		got = d;
		dispatch_semaphore_signal(sem);
	}] resume];
	dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)((seconds + 5) * NSEC_PER_SEC)));
	[sess finishTasksAndInvalidate];
	if (out) *out = got;
	return code;
}

/* The device the store is told about: the one sapd makes its proofs for, or the proof does not match the request. */
static NSString *
store_guid(void)
{
	static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
	static NSString *known;
	os_unfair_lock_lock(&lock);
	NSString *guid = known;
	os_unfair_lock_unlock(&lock);
	if (guid) return guid;
	NSData *d = nil;
	if (sapd_call("/guid", @"GET", nil, 90.0, &d) == 200 && d.length == 12) {
		guid = [[NSString alloc] initWithData:d encoding:NSASCIIStringEncoding];
	}
	if (!guid) return DEFAULT_GUID;
	os_unfair_lock_lock(&lock);
	known = guid;
	os_unfair_lock_unlock(&lock);
	return guid;
}

static NSDictionary *
load_store_session(void)
{
	/* Primary: read live native iTunesStore account + credential + ams_cookies directly from ACAccountStore */
	Class clsStore = objc_getClass("ACAccountStore");
	if (clsStore && [clsStore respondsToSelector:sel_registerName("ams_sharedAccountStore")]) {
		id store = ((id (*)(id, SEL))objc_msgSend)((id)clsStore, sel_registerName("ams_sharedAccountStore"));
		id itType = store ? ((id (*)(id, SEL, id))objc_msgSend)(store, sel_registerName("accountTypeWithAccountTypeIdentifier:"), @"com.apple.account.iTunesStore") : nil;
		NSArray *accts = itType ? ((id (*)(id, SEL, id))objc_msgSend)(store, sel_registerName("accountsWithAccountType:"), itType) : nil;
		id acct = nil;
		for (id a in accts) {
			NSString *u = ((id (*)(id, SEL))objc_msgSend)(a, sel_registerName("username"));
			if (u && ![u isEqualToString:@"local"]) { acct = a; break; }
		}
		if (acct) {
			id cred = ((id (*)(id, SEL))objc_msgSend)(acct, sel_registerName("credential"));
			NSString *pw = cred ? ((id (*)(id, SEL))objc_msgSend)(cred, sel_registerName("password")) : nil;
			NSDictionary *props = ((id (*)(id, SEL))objc_msgSend)(acct, sel_registerName("accountProperties"));
			NSString *dsid = [props[@"dsid"] description];
			NSString *sf = [props[@"storefrontID"] description];
			NSArray *acCookies = [acct respondsToSelector:sel_registerName("ams_cookies")]
			    ? ((id (*)(id, SEL))objc_msgSend)(acct, sel_registerName("ams_cookies")) : nil;
			NSMutableArray *ckParts = [NSMutableArray array];
			NSString *mzAt0Fr = nil;
			for (id c in acCookies) {
				if ([c isKindOfClass:[NSHTTPCookie class]]) {
					NSHTTPCookie *hc = (NSHTTPCookie *)c;
					[ckParts addObject:[NSString stringWithFormat:@"%@=%@", hc.name, hc.value]];
					if ([hc.name hasPrefix:@"mz_at0_fr-"] && hc.value.length > 0) {
						mzAt0Fr = hc.value;
					} else if (!mzAt0Fr && [hc.name isEqualToString:@"mz_at0_fr"] && hc.value.length > 0) {
						mzAt0Fr = hc.value;
					}
				}
			}
			if (dsid.length > 0 && (pw.length > 0 || ckParts.count > 0)) {
				NSMutableDictionary *res = [NSMutableDictionary dictionaryWithDictionary:@{
					@"dsid": dsid,
					@"guid": store_guid(),
				}];
				if (pw.length > 0) {
					res[@"x_token"] = pw;
				} else if (mzAt0Fr.length > 0) {
					res[@"x_token"] = mzAt0Fr;
				}
				if (ckParts.count > 0) res[@"cookie"] = [ckParts componentsJoinedByString:@"; "];
				if (sf.length > 0) res[@"storefront"] = sf;
				return res;
			}
		}
	}
	/* Fallback: static session files if present */
	NSData *d = [NSData dataWithContentsOfFile:@"/private/var/tmp/hakios_live_token.json"];
	if (!d.length) {
		d = [NSData dataWithContentsOfFile:@"/private/var/local/sapd/store_session.json"];
	}
	if (d.length > 0) {
		id obj = [NSJSONSerialization JSONObjectWithData:d options:0 error:nil];
		if ([obj isKindOfClass:[NSDictionary class]]) return (NSDictionary *)obj;
	}
	return nil;
}

static NSDictionary *
fetch_amd_headers(NSString *endpointUrl)
{
	if (!endpointUrl.length) return nil;
	NSString *enc = [endpointUrl stringByAddingPercentEncodingWithAllowedCharacters:[NSCharacterSet URLQueryAllowedCharacterSet]];
	NSString *u = [NSString stringWithFormat:@"%s?url=%@", DEFAULT_AMD_URL, enc];
	NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:[NSURL URLWithString:u]];
	req.HTTPMethod = @"GET";
	req.timeoutInterval = 90.0;
	__block NSDictionary *parsed = nil;
	dispatch_semaphore_t sem = dispatch_semaphore_create(0);
	NSURLSession *sess = [NSURLSession sessionWithConfiguration:[NSURLSessionConfiguration ephemeralSessionConfiguration]];
	[[sess dataTaskWithRequest:req completionHandler:^(NSData *d, NSURLResponse *r, NSError *e) {
		long sc = [r isKindOfClass:[NSHTTPURLResponse class]] ? ((NSHTTPURLResponse *)r).statusCode : 0;
		if (sc == 200 && d.length > 0) {
			id obj = [NSJSONSerialization JSONObjectWithData:d options:0 error:nil];
			if ([obj isKindOfClass:[NSDictionary class]]) parsed = (NSDictionary *)obj;
		} else {
			say("AMD proof fetch failed: status=%ld err=%s\n", sc, e ? e.localizedDescription.UTF8String : "none");
		}
		dispatch_semaphore_signal(sem);
	}] resume];
	dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 95 * NSEC_PER_SEC));
	[sess finishTasksAndInvalidate];
	return parsed;
}

static NSString *
sapd_sign_b64(NSData *body)
{
	if (!body.length) return nil;
	NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:[NSURL URLWithString:@"http://127.0.0.1:8099/sign"]];
	req.HTTPMethod = @"POST";
	req.HTTPBody = body;
	req.timeoutInterval = 10.0;
	__block NSData *sig = nil;
	dispatch_semaphore_t sem = dispatch_semaphore_create(0);
	NSURLSession *sess = [NSURLSession sessionWithConfiguration:[NSURLSessionConfiguration ephemeralSessionConfiguration]];
	[[sess dataTaskWithRequest:req completionHandler:^(NSData *d, NSURLResponse *r, NSError *e) {
		long sc = [r isKindOfClass:[NSHTTPURLResponse class]] ? ((NSHTTPURLResponse *)r).statusCode : 0;
		if (sc == 200 && d.length > 0) sig = d;
		dispatch_semaphore_signal(sem);
	}] resume];
	dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 11 * NSEC_PER_SEC));
	[sess finishTasksAndInvalidate];
	return sig ? [sig base64EncodedStringWithOptions:0] : nil;
}

/*
 * The store's own anisette (AMSAnisette type 2, X-Apple-AMD). auth/v1/native answers a device it does not know with
 * X-Apple-AMD-Action "SP" and a challenge: AMS provisions through adid, which cannot finish it here, and the sign-in
 * ends without a word. sapd provisions instead; AMS is given the retry action its own code gives, and sends the
 * request again, which align_store_request then puts the proof on.
 */
#define ANISETTE_STORE 2

static id
ams_retry_action(const char *identifier)
{
	Class cls = objc_getClass("AMSURLAction");
	id act = cls ? ((id (*)(id, SEL))objc_msgSend)((id)cls, sel_registerName("retryAction")) : nil;
	void *sym = dlsym(RTLD_DEFAULT, identifier);
	NSString *name = sym ? *(NSString *const __unsafe_unretained *)sym : nil;
	if (act && name) ((void (*)(id, SEL, id))objc_msgSend)(act, sel_registerName("setRetryIdentifier:"), name);
	return act;
}

static id (*orig_ams_provision)(id, SEL, id, long long, id, id);
static id
hook_ams_provision(id self, SEL _cmd, id data, long long type, id account, id bag)
{
	if (type != ANISETTE_STORE) return orig_ams_provision(self, _cmd, data, type, account, bag);
	NSData *body = [data isKindOfClass:[NSData class]] ? [(NSData *)data base64EncodedDataWithOptions:0]
	    : [[data description] dataUsingEncoding:NSUTF8StringEncoding];
	NSData *why = nil;
	long code = sapd_call("/amd-provision", @"POST", body, 240.0, &why);
	if (code == 204) {
		say("store anisette provisioned by sapd, the request goes again\n");
		return ams_retry_action("AMSURLActionRetryIdAnisetteSP");
	}
	NSString *text = why.length ? [[NSString alloc] initWithData:why encoding:NSUTF8StringEncoding] : nil;
	say("store anisette provisioning failed: status=%ld %s\n", code, text.UTF8String ?: "");
	NSError *err = [NSError errorWithDomain:@"HakiosStoreAnisette" code:code
	    userInfo:@{NSLocalizedDescriptionKey: text ?: @"sapd did not answer"}];
	return ((id (*)(id, SEL, id))objc_msgSend)((id)objc_getClass("AMSURLAction"), sel_registerName("actionWithError:"), err);
}

static id (*orig_ams_erase)(id, SEL, long long, id);
static id
hook_ams_erase(id self, SEL _cmd, long long type, id account)
{
	if (type == ANISETTE_STORE) {
		say("store anisette erased: sapd status=%ld\n", sapd_call("/amd-erase", @"POST", nil, 90.0, NULL));
	}
	return orig_ams_erase(self, _cmd, type, account);
}

static void
hook_ams_anisette(void)
{
	static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
	Class cls = objc_getClass("AMSAnisette");
	if (!cls) return;
	Method mp = class_getClassMethod(cls, sel_registerName("_provisionMachineWithActionData:type:account:bag:"));
	Method me = class_getClassMethod(cls, sel_registerName("_eraseProvisioningForType:account:"));
	os_unfair_lock_lock(&lock);
	bool first = orig_ams_provision == NULL && mp != NULL;
	if (first) {
		orig_ams_provision = (id (*)(id, SEL, id, long long, id, id))method_getImplementation(mp);
		method_setImplementation(mp, (IMP)hook_ams_provision);
	}
	if (orig_ams_erase == NULL && me != NULL) {
		orig_ams_erase = (id (*)(id, SEL, long long, id))method_getImplementation(me);
		method_setImplementation(me, (IMP)hook_ams_erase);
	}
	os_unfair_lock_unlock(&lock);
	if (first) say("hooked +[AMSAnisette _provisionMachineWithActionData:type:account:bag:] (erase %d)\n", me != NULL);
}

static __thread bool g_in_internal = false;
static time_t g_last_auth_ok = 0;

static NSMutableURLRequest *
align_store_request(NSURLRequest *req)
{
	if (req == nil || g_in_internal) return nil;
	NSString *host = req.URL.host;
	NSString *path = req.URL.path;
	if (!host || !path) return nil;

	bool isBuy = ([host isEqualToString:@"buy.itunes.apple.com"] ||
	              [host hasSuffix:@"-buy.itunes.apple.com"] ||
	              [path containsString:@"buyProduct"] ||
	              [path containsString:@"volumeStoreDownloadProduct"]);
	bool isAuth = ([host isEqualToString:@"auth.itunes.apple.com"] &&
	               ([path hasPrefix:@"/auth/v1/native"] || [path containsString:@"/otp/"]));
	bool isPdEnt = ([host isEqualToString:@"pd.itunes.apple.com"] ||
	                [host isEqualToString:@"entitlements.itunes.apple.com"]);
	if (!isBuy && !isAuth && !isPdEnt) return nil;
	hook_ams_anisette();	/* (AMS is loaded by now, and no answer has come yet) */

	NSMutableURLRequest *m = [req mutableCopy];
	/* Align auth.itunes.apple.com/auth/v1/native to Configurator/2.21 + matching guid + StoreAMD + ActionSignature */
	if (isAuth && m.HTTPBody.length > 0) {
		NSData *raw = gunzip_data(m.HTTPBody);
		id bp = [NSPropertyListSerialization propertyListWithData:raw options:NSPropertyListMutableContainersAndLeaves format:NULL error:nil];
		if ([bp isKindOfClass:[NSMutableDictionary class]]) {
			NSMutableDictionary *bd = (NSMutableDictionary *)bp;
			/* Serve duplicate silent auth/v1/native calls from local sapd auth-cache for 5m to prevent 429 / -5000 bursts */
			if ([path hasPrefix:@"/auth/v1/native"] && [bd[@"isSilentAuthentication"] boolValue] &&
			    g_last_auth_ok > 0 && (time(NULL) - g_last_auth_ok) < 300) {
				m.URL = [NSURL URLWithString:@"http://127.0.0.1:8099/auth-cache"];
				m.HTTPMethod = @"POST";
				m.HTTPBody = [NSData data];
				[m setValue:@"0" forHTTPHeaderField:@"Content-Length"];
				say("replaying cached auth/v1/native (age=%lds)\n", (long)(time(NULL) - g_last_auth_ok));
				return m;
			}
			NSDictionary *sess = load_store_session();
			NSString *guid = [sess[@"guid"] isKindOfClass:[NSString class]] && [sess[@"guid"] length] > 0
			    ? sess[@"guid"] : store_guid();
			say("auth/v1/native plist keys=%s origGuid=%s -> guid=%s\n",
			    [[bd.allKeys componentsJoinedByString:@","] UTF8String] ?: "",
			    [bd[@"guid"] description].UTF8String ?: "nil",
			    guid.UTF8String);
			bd[@"guid"] = guid;
			[bd removeObjectForKey:@"deviceOffersCheck"];
			NSData *nb = [NSPropertyListSerialization dataWithPropertyList:bd format:NSPropertyListXMLFormat_v1_0 options:0 error:nil];
			if (nb.length > 0) {
				m.HTTPBody = nb;
				[m setValue:nil forHTTPHeaderField:@"Content-Encoding"];
				[m setValue:@"application/x-apple-plist" forHTTPHeaderField:@"Content-Type"];
				[m setValue:[NSString stringWithFormat:@"%lu", (unsigned long)nb.length] forHTTPHeaderField:@"Content-Length"];
			}
		} else {
			say("auth/v1/native non-plist bodyLen=%lu\n", (unsigned long)raw.length);
		}
		[m setValue:DEFAULT_STORE_UA forHTTPHeaderField:@"User-Agent"];
		NSDictionary *amd = fetch_amd_headers(m.URL.absoluteString);
		if (amd.count > 0) {
			for (NSString *ak in amd) {
				[m setValue:[amd[ak] description] forHTTPHeaderField:ak];
			}
			say("attached %lu StoreAMD headers on %s\n", (unsigned long)amd.count, path.UTF8String);
		}
		NSString *sig = sapd_sign_b64(m.HTTPBody);
		if (sig.length > 0) {
			[m setValue:sig forHTTPHeaderField:@"X-Apple-ActionSignature"];
			say("attached sapd ActionSignature (len=%lu) on %s\n", (unsigned long)sig.length, path.UTF8String);
		}
	}

	/* Standardize User-Agent on buy/pd/entitlements to match auth/v1/native + Configurator/2.21 X-Token UA binding */
	if (isBuy || isPdEnt) {
		[m setValue:DEFAULT_STORE_UA forHTTPHeaderField:@"User-Agent"];
		NSDictionary *sess = load_store_session();
		NSString *qguid = [sess[@"guid"] isKindOfClass:[NSString class]] && [sess[@"guid"] length] > 0
		    ? sess[@"guid"] : store_guid();
		if (isBuy && m.URL.query.length > 0 && [m.URL.query containsString:@"guid="]) {
			NSURLComponents *uc = [NSURLComponents componentsWithURL:m.URL resolvingAgainstBaseURL:NO];
			NSMutableArray *items = [NSMutableArray array];
			for (NSURLQueryItem *qi in uc.queryItems) {
				if ([qi.name isEqualToString:@"guid"]) {
					[items addObject:[NSURLQueryItem queryItemWithName:@"guid" value:qguid]];
				} else {
					[items addObject:qi];
				}
			}
			uc.queryItems = items;
			if (uc.URL) m.URL = uc.URL;
		}
		NSString *sf = [req valueForHTTPHeaderField:@"X-Apple-Store-Front"];
		if (sf.length > 0 && [sf hasSuffix:@",32"]) {
			[m setValue:[[sf substringToIndex:sf.length - 3] stringByAppendingString:@",29"]
			    forHTTPHeaderField:@"X-Apple-Store-Front"];
		}
		if (sess) {
			NSString *tok = sess[@"x_token"];
			NSString *dsid = [sess[@"dsid"] description];
			NSString *cookie = sess[@"cookie"];
			if (tok.length > 0 && [m valueForHTTPHeaderField:@"X-Token"].length == 0) {
				[m setValue:tok forHTTPHeaderField:@"X-Token"];
			}
			if (dsid.length > 0) {
				if ([m valueForHTTPHeaderField:@"X-Dsid"].length == 0)
					[m setValue:dsid forHTTPHeaderField:@"X-Dsid"];
				if ([m valueForHTTPHeaderField:@"iCloud-DSID"].length == 0)
					[m setValue:dsid forHTTPHeaderField:@"iCloud-DSID"];
			}
			if (isBuy && cookie.length > 0) {
				[m setValue:cookie forHTTPHeaderField:@"Cookie"];
			}
		}
	}

	if (isBuy && [path containsString:@"buyProduct"]) {
		NSDictionary *hdrs = m.allHTTPHeaderFields;
		NSString *ck = hdrs[@"Cookie"];
		say("buyProduct hdrs: hasXToken=%d hasDsid=%d hasSig=%d hasCookie=%d hasMzAtSsl=%d keys=%s\n",
		    hdrs[@"X-Token"] != nil,
		    (hdrs[@"X-Dsid"] != nil || hdrs[@"iCloud-DSID"] != nil),
		    hdrs[@"X-Apple-ActionSignature"] != nil,
		    ck != nil,
		    (ck && [ck containsString:@"mz_at_ssl"]),
		    [[hdrs allKeys] componentsJoinedByString:@","].UTF8String ?: "");
	}
	/* Inspect (and gunzip if needed) buyProduct body + rewrite STDQ/STDRDL -> MZFinance license + volumeStoreDownloadProduct */
	bool rewroteBody = false;
	if (isBuy && [path containsString:@"buyProduct"] && req.HTTPBody.length > 0) {
		NSData *rawBody = gunzip_data(req.HTTPBody);
		id bp = [NSPropertyListSerialization propertyListWithData:rawBody options:0 format:NULL error:nil];
		if ([bp isKindOfClass:[NSDictionary class]]) {
			NSDictionary *bd = (NSDictionary *)bp;
			NSString *pp = [bd[@"pricingParameters"] description];
			NSString *adamId = [bd[@"salableAdamId"] description];
			NSDictionary *sess = load_store_session();
			NSString *guid = [sess[@"guid"] isKindOfClass:[NSString class]] && [sess[@"guid"] length] > 0
			    ? sess[@"guid"] : store_guid();
			NSString *dlSf = [sess[@"storefront_download"] isKindOfClass:[NSString class]] && [sess[@"storefront_download"] length] > 0
			    ? sess[@"storefront_download"] : nil;
			if (!dlSf.length) {
				NSString *sf = [sess[@"storefront"] isKindOfClass:[NSString class]] ? sess[@"storefront"] : [m valueForHTTPHeaderField:@"X-Apple-Store-Front"];
				if (sf.length > 0) {
					NSRange comma = [sf rangeOfString:@","];
					dlSf = (comma.location != NSNotFound)
					    ? [[sf substringToIndex:comma.location] stringByAppendingString:@",34"]
					    : [sf stringByAppendingString:@",34"];
				} else {
					dlSf = @"143441-1,34";
				}
			}
			say("buyProduct req: pp=%s adamId=%s origGuid=%s hasKbsync=%d\n",
			    pp.UTF8String ?: "nil", adamId.UTF8String ?: "nil",
			    [bd[@"guid"] description].UTF8String ?: "nil", bd[@"kbsync"] != nil);

			if (adamId.length > 0 && ([pp isEqualToString:@"STDQ"] || [pp isEqualToString:@"STDRDL"])) {
				/* For STDQ (new free app), first acquire license via kbsync-free MZFinance.woa/wa/buyProduct */
				if ([pp isEqualToString:@"STDQ"]) {
					NSDictionary *licBody = @{
						@"appExtVrsId": @"0",
						@"hasAskedToFulfillPreorder": @"true",
						@"buyWithoutAuthorization": @"true",
						@"hasDoneAgeCheck": @"true",
						@"guid": guid,
						@"needDiv": @"0",
						@"origPage": [NSString stringWithFormat:@"Software-%@", adamId],
						@"origPageLocation": @"Buy",
						@"price": @"0",
						@"pricingParameters": @"STDQ",
						@"productType": @"C",
						@"salableAdamId": @([adamId longLongValue]),
					};
					NSData *licData = [NSPropertyListSerialization dataWithPropertyList:licBody
					    format:NSPropertyListXMLFormat_v1_0 options:0 error:nil];
					if (licData.length > 0) {
						NSString *licUrl = [NSString stringWithFormat:@"https://%@/WebObjects/MZFinance.woa/wa/buyProduct?guid=%@", host, guid];
						NSMutableURLRequest *lreq = [NSMutableURLRequest requestWithURL:[NSURL URLWithString:licUrl]];
						lreq.HTTPMethod = @"POST";
						lreq.HTTPBody = licData;
						lreq.timeoutInterval = 15.0;
						[lreq setValue:DEFAULT_STORE_UA forHTTPHeaderField:@"User-Agent"];
						[lreq setValue:@"application/x-apple-plist" forHTTPHeaderField:@"Content-Type"];
						for (NSString *hk in @[@"X-Token", @"X-Dsid", @"iCloud-DSID", @"Cookie"]) {
							NSString *hv = [m valueForHTTPHeaderField:hk];
							if (hv.length > 0) [lreq setValue:hv forHTTPHeaderField:hk];
						}
						[lreq setValue:dlSf forHTTPHeaderField:@"X-Apple-Store-Front"];
						NSDictionary *lamd = fetch_amd_headers(licUrl);
						for (NSString *ak in lamd) [lreq setValue:[lamd[ak] description] forHTTPHeaderField:ak];
						NSString *lsig = sapd_sign_b64(licData);
						if (lsig.length > 0) [lreq setValue:lsig forHTTPHeaderField:@"X-Apple-ActionSignature"];
						dispatch_semaphore_t lsem = dispatch_semaphore_create(0);
						NSURLSession *lsess = [NSURLSession sessionWithConfiguration:[NSURLSessionConfiguration ephemeralSessionConfiguration]];
						g_in_internal = true;
						NSURLSessionDataTask *ltask = [lsess dataTaskWithRequest:lreq completionHandler:^(NSData *d, NSURLResponse *r, NSError *e) {
							long sc = [r isKindOfClass:[NSHTTPURLResponse class]] ? ((NSHTTPURLResponse *)r).statusCode : 0;
							NSData *ud = d.length ? gunzip_data(d) : nil;
							id p = ud.length ? [NSPropertyListSerialization propertyListWithData:ud options:0 format:NULL error:nil] : nil;
							if ([p isKindOfClass:[NSDictionary class]]) {
								NSDictionary *pd = (NSDictionary *)p;
								say("MZFinance license resp: http=%ld status=%s failureType=%s doc=%s msg=%s\n",
								    sc,
								    [pd[@"status"] description].UTF8String ?: "nil",
								    [pd[@"failureType"] description].UTF8String ?: "nil",
								    [pd[@"jingleDocType"] description].UTF8String ?: "nil",
								    [pd[@"customerMessage"] description].UTF8String ?: "nil");
							} else {
								say("MZFinance license resp: http=%ld bytes=%lu err=%s\n",
								    sc, (unsigned long)d.length, e ? e.localizedDescription.UTF8String : "nil");
							}
							dispatch_semaphore_signal(lsem);
						}];
						g_in_internal = false;
						[ltask resume];
						dispatch_semaphore_wait(lsem, dispatch_time(DISPATCH_TIME_NOW, 16 * NSEC_PER_SEC));
						[lsess finishTasksAndInvalidate];
					}
				}

				/* Now rewrite appstored's request to volumeStoreDownloadProduct to return real songList + IPA URL */
				NSString *newUrl = [NSString stringWithFormat:@"https://%@/WebObjects/MZFinance.woa/wa/volumeStoreDownloadProduct?guid=%@",
				    host, guid];
				NSMutableDictionary *nb = [NSMutableDictionary dictionaryWithDictionary:@{
					@"salableAdamId": @([adamId longLongValue]),
					@"guid": guid,
					@"creditDisplay": @"",
					@"serialNumber": @"0",
				}];
				id ext = bd[@"appExtVrsId"];
				if (ext && [[ext description] length] > 0 && ![[ext description] isEqualToString:@"0"]) {
					nb[@"externalVersionId"] = [ext description];
				}
				NSData *nbData = [NSPropertyListSerialization dataWithPropertyList:nb
				    format:NSPropertyListXMLFormat_v1_0 options:0 error:nil];
				if (nbData.length > 0) {
					m.URL = [NSURL URLWithString:newUrl];
					m.HTTPBody = nbData;
					[m setValue:@"application/x-apple-plist" forHTTPHeaderField:@"Content-Type"];
					[m setValue:dlSf forHTTPHeaderField:@"X-Apple-Store-Front"];
					[m setValue:nil forHTTPHeaderField:@"Content-Encoding"];
					[m setValue:nil forHTTPHeaderField:@"X-Apple-ActionSignature"];
					if ([[m valueForHTTPHeaderField:@"Cookie"] containsString:@"mz_at_ssl"]) {
						[m setValue:nil forHTTPHeaderField:@"X-Token"];
					}
					[m setValue:[NSString stringWithFormat:@"%lu", (unsigned long)nbData.length]
					    forHTTPHeaderField:@"Content-Length"];
					NSDictionary *amd = fetch_amd_headers(newUrl);
					if (amd.count > 0) {
						for (NSString *ak in amd) {
							[m setValue:[amd[ak] description] forHTTPHeaderField:ak];
						}
						say("attached %lu StoreAMD headers on volumeStoreDownloadProduct\n", (unsigned long)amd.count);
					}
					rewroteBody = false; /* volumeStoreDownloadProduct uses StoreAMD, not ActionSignature */
					say("rewrote %s buyProduct -> volumeStoreDownloadProduct adamId=%s\n",
					    pp.UTF8String, adamId.UTF8String);
				}
			}
		}
	}
	/* Sign final buyProduct body with sapd if rewrote or ActionSignature missing (not needed on volumeStoreDownloadProduct) */
	if (isBuy && m.HTTPBody.length > 0 && ![m.URL.path containsString:@"volumeStoreDownloadProduct"] &&
	    (rewroteBody || [m valueForHTTPHeaderField:@"X-Apple-ActionSignature"].length == 0)) {
		NSData *toSign = gunzip_data(m.HTTPBody);
		if (toSign != m.HTTPBody) {
			m.HTTPBody = toSign;
			[m setValue:nil forHTTPHeaderField:@"Content-Encoding"];
			[m setValue:[NSString stringWithFormat:@"%lu", (unsigned long)toSign.length]
			    forHTTPHeaderField:@"Content-Length"];
		}
		NSString *sig = sapd_sign_b64(m.HTTPBody);
		if (sig.length > 0) {
			[m setValue:sig forHTTPHeaderField:@"X-Apple-ActionSignature"];
			say("attached sapd ActionSignature (len=%lu) on %s\n", (unsigned long)sig.length, m.URL.path.UTF8String);
		}
	}
	say("intercepted store req https://%s%s\n", host.UTF8String, m.URL.path.UTF8String);
	return m;
}

static id
normalize_sf(id sf)
{
	if ([sf isKindOfClass:[NSString class]]) {
		NSString *s = (NSString *)sf;
		if ([s hasSuffix:@",32"] || [s hasSuffix:@",34"]) {
			NSString *fixed = [[s substringToIndex:s.length - 3] stringByAppendingString:@",29"];
			say("normalized storefront %s -> %s\n", s.UTF8String, fixed.UTF8String);
			return fixed;
		}
	}
	return sf;
}

static void (*orig_ac_set_prop)(id, SEL, id, id);
static void
hook_ac_set_prop(id self, SEL _cmd, id val, id key)
{
	if ([key isKindOfClass:[NSString class]] &&
	    ([(NSString *)key isEqualToString:@"storefront"] || [(NSString *)key isEqualToString:@"storefrontID"])) {
		val = normalize_sf(val);
	}
	if (orig_ac_set_prop) orig_ac_set_prop(self, _cmd, val, key);
}

static void (*orig_ac_set_sf_mt)(id, SEL, id, id);
static void
hook_ac_set_sf_mt(id self, SEL _cmd, id sf, id mt)
{
	if (orig_ac_set_sf_mt) orig_ac_set_sf_mt(self, _cmd, normalize_sf(sf), mt);
}

static void (*orig_ac_set_sf)(id, SEL, id);
static void
hook_ac_set_sf(id self, SEL _cmd, id sf)
{
	if (orig_ac_set_sf) orig_ac_set_sf(self, _cmd, normalize_sf(sf));
}

static id
downgrade_acc(id acc)
{
	if ([acc isKindOfClass:[NSString class]]) {
		NSString *s = (NSString *)acc;
		if ([s isEqualToString:@"akpu"] || [s isEqualToString:@"ckpu"] || [s isEqualToString:@"dkpu"]) {
			return @"cku";
		}
	}
	return acc;
}

static id
downgrade_dict(id d)
{
	if (![d isKindOfClass:[NSDictionary class]]) return d;
	NSDictionary *orig = (NSDictionary *)d;
	if (!orig[@"pdmn"] && !orig[@"accc"]) return d;
	NSMutableDictionary *m = [orig mutableCopy];
	if (m[@"accc"]) {
		[m removeObjectForKey:@"accc"];
		m[@"pdmn"] = @"cku";
	} else if (m[@"pdmn"]) {
		m[@"pdmn"] = downgrade_acc(m[@"pdmn"]);
	}
	return m;
}

static void (*orig_acd_add)(id, SEL, id, id, id, id, id, NSError *__autoreleasing *);
static void
hook_acd_add(id self, SEL _cmd, id svc, id user, id grp, id pwd, id opts, NSError *__autoreleasing *err)
{
	if (orig_acd_add) orig_acd_add(self, _cmd, svc, user, grp, pwd, downgrade_dict(opts), err);
}

static void (*orig_acd_upd)(id, SEL, id, id, id, id, id, NSError *__autoreleasing *);
static void
hook_acd_upd(id self, SEL _cmd, id svc, id user, id grp, id vals, id opts, NSError *__autoreleasing *err)
{
	if (orig_acd_upd) orig_acd_upd(self, _cmd, svc, user, grp, downgrade_dict(vals), downgrade_dict(opts), err);
}

static void (*orig_acdm_add)(id, SEL, id, id, id, id, id, BOOL, BOOL, NSError *__autoreleasing *);
static void
hook_acdm_add(id self, SEL _cmd, id item, id svc, id user, id grp, id acc, BOOL sync, BOOL touchID, NSError *__autoreleasing *err)
{
	(void)touchID;
	if (orig_acdm_add) orig_acdm_add(self, _cmd, item, svc, user, grp, downgrade_acc(acc), sync, NO, err);
}

static void (*orig_acdm_set)(id, SEL, id, id, id, id, id, BOOL, BOOL, id, NSError *__autoreleasing *);
static void
hook_acdm_set(id self, SEL _cmd, id item, id svc, id user, id grp, id acc, BOOL sync, BOOL touchID, id opts, NSError *__autoreleasing *err)
{
	(void)touchID;
	if (orig_acdm_set) orig_acdm_set(self, _cmd, item, svc, user, grp, downgrade_acc(acc), sync, NO, downgrade_dict(opts), err);
}

static double (*orig_rev_push_pct)(id, SEL, id);
static double
hook_rev_push_pct(id self, SEL _cmd, id task)
{
	(void)self; (void)_cmd; (void)task;
	return 0.0;
}

static void (*orig_set_rev_push)(id, SEL, long long);
static void
hook_set_rev_push(id self, SEL _cmd, long long type)
{
	(void)type;
	if (orig_set_rev_push) orig_set_rev_push(self, _cmd, 0);
}

static long long (*orig_get_rev_push)(id, SEL);
static long long
hook_get_rev_push(id self, SEL _cmd)
{
	(void)self; (void)_cmd;
	return 0;
}

static id (*orig_ams_auth_perform)(id, SEL);
static id
hook_ams_auth_perform(id self, SEL _cmd)
{
	time_t now = time(NULL);
	if (g_last_auth_ok > 0 && (now - g_last_auth_ok) < 300) {
		id opts = [self respondsToSelector:sel_registerName("options")]
		    ? ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("options")) : nil;
		NSUInteger authType = (opts && [opts respondsToSelector:sel_registerName("authenticationType")])
		    ? ((NSUInteger (*)(id, SEL))objc_msgSend)(opts, sel_registerName("authenticationType")) : 99;
		if (authType == 1) { /* AMSAuthenticationTypeSilent */
			Class clsStore = objc_getClass("ACAccountStore");
			Class clsRes = objc_getClass("AMSAuthenticateResult");
			Class clsProm = objc_getClass("AMSPromise");
			if (clsStore && clsRes && clsProm &&
			    [clsStore respondsToSelector:sel_registerName("ams_sharedAccountStore")] &&
			    [clsRes instancesRespondToSelector:sel_registerName("initWithAccount:")]) {
				id store = ((id (*)(id, SEL))objc_msgSend)((id)clsStore, sel_registerName("ams_sharedAccountStore"));
				id itType = store ? ((id (*)(id, SEL, id))objc_msgSend)(store, sel_registerName("accountTypeWithAccountTypeIdentifier:"), @"com.apple.account.iTunesStore") : nil;
				NSArray *accts = itType ? ((id (*)(id, SEL, id))objc_msgSend)(store, sel_registerName("accountsWithAccountType:"), itType) : nil;
				for (id a in accts) {
					NSString *u = ((id (*)(id, SEL))objc_msgSend)(a, sel_registerName("username"));
					if (u && ![u isEqualToString:@"local"]) {
						id res = ((id (*)(id, SEL, id))objc_msgSend)(((id (*)(id, SEL))objc_msgSend)((id)clsRes, sel_registerName("alloc")),
						    sel_registerName("initWithAccount:"), a);
						if (res) {
							id prom = ((id (*)(id, SEL, id))objc_msgSend)((id)clsProm, sel_registerName("promiseWithResult:"), res);
							if (prom) {
								say("throttled duplicate silent AMSAuthenticateTask (age=%lds) -> cached account\n", (long)(now - g_last_auth_ok));
								return prom;
							}
						}
					}
				}
			}
		}
	}
	return orig_ams_auth_perform ? orig_ams_auth_perform(self, _cmd) : nil;
}

static id (*orig_ams_decode)(id, SEL, id, NSError *__autoreleasing *);
static id
hook_ams_decode(id self, SEL _cmd, id res, NSError *__autoreleasing *err)
{
	id out = orig_ams_decode ? orig_ams_decode(self, _cmd, res, err) : res;
	id resp = [res respondsToSelector:sel_registerName("response")] ? ((id (*)(id, SEL))objc_msgSend)(res, sel_registerName("response")) : nil;
	NSURL *u = [resp respondsToSelector:sel_registerName("URL")] ? ((id (*)(id, SEL))objc_msgSend)(resp, sel_registerName("URL")) : nil;
	if ([u.host isEqualToString:@"auth.itunes.apple.com"] || [u.host hasSuffix:@"buy.itunes.apple.com"]) {
		NSData *d = [res respondsToSelector:sel_registerName("data")] ? ((id (*)(id, SEL))objc_msgSend)(res, sel_registerName("data")) : nil;
		id obj = [out respondsToSelector:sel_registerName("object")] ? ((id (*)(id, SEL))objc_msgSend)(out, sel_registerName("object")) : nil;
		if ([u.path hasPrefix:@"/auth/v1/native"] && d.length > 0) {
			id pl = [obj isKindOfClass:[NSDictionary class]] ? obj :
			    [NSPropertyListSerialization propertyListWithData:gunzip_data(d) options:0 format:NULL error:nil];
			if ([pl isKindOfClass:[NSDictionary class]]) {
				NSDictionary *od = (NSDictionary *)pl;
				NSString *pt = [od[@"passwordToken"] isKindOfClass:[NSString class]] ? od[@"passwordToken"] : nil;
				NSString *dsid = [od[@"dsPersonId"] description];
				if (!dsid.length && [od[@"accountInfo"] isKindOfClass:[NSDictionary class]]) {
					dsid = [od[@"accountInfo"][@"dsPersonId"] description];
				}
				say("auth/v1/native parsed: ptLen=%lu dsid=%s\n",
				    (unsigned long)pt.length,
				    dsid.UTF8String ?: "nil");
				if (dsid.length > 0) {
					g_last_auth_ok = time(NULL);
					/* Push valid auth/v1/native response to local sapd /auth-cache-put so duplicate silent calls replay in <1ms */
					NSData *plainBody = gunzip_data(d);
					if (plainBody.length > 0 && [resp isKindOfClass:[NSHTTPURLResponse class]]) {
						NSDictionary *rh = ((NSHTTPURLResponse *)resp).allHeaderFields;
						NSMutableDictionary *keepHdrs = [NSMutableDictionary dictionary];
						for (NSString *hk in rh) {
							NSString *lk = [hk lowercaseString];
							if ([lk isEqualToString:@"set-cookie"] || [lk isEqualToString:@"x-set-apple-store-front"] ||
							    [lk isEqualToString:@"content-type"] || [lk isEqualToString:@"pod"]) {
								keepHdrs[hk] = @[[rh[hk] description]];
							}
						}
						NSDictionary *cp = @{
							@"body": [plainBody base64EncodedStringWithOptions:0],
							@"headers": keepHdrs,
						};
						NSData *cpData = [NSJSONSerialization dataWithJSONObject:cp options:0 error:nil];
						if (cpData.length > 0) {
							NSMutableURLRequest *preq = [NSMutableURLRequest requestWithURL:[NSURL URLWithString:@"http://127.0.0.1:8099/auth-cache-put"]];
							preq.HTTPMethod = @"POST";
							preq.HTTPBody = cpData;
							preq.timeoutInterval = 3.0;
							g_in_internal = true;
							[[[NSURLSession sharedSession] dataTaskWithRequest:preq completionHandler:^(NSData *rd, NSURLResponse *rr, NSError *re) {
								(void)rd; (void)rr; (void)re;
							}] resume];
							g_in_internal = false;
						}
					}
					NSMutableDictionary *live = [NSMutableDictionary dictionaryWithDictionary:@{@"dsid": dsid, @"guid": store_guid()}];
					if (pt.length > 0) live[@"x_token"] = pt;
					if ([resp isKindOfClass:[NSHTTPURLResponse class]]) {
						NSDictionary *rh = ((NSHTTPURLResponse *)resp).allHeaderFields;
						NSArray<NSHTTPCookie *> *cks = [NSHTTPCookie cookiesWithResponseHeaderFields:rh forURL:u];
						if (cks.count > 0) {
							NSMutableArray *parts = [NSMutableArray arrayWithCapacity:cks.count];
							for (NSHTTPCookie *c in cks) {
								[parts addObject:[NSString stringWithFormat:@"%@=%@", c.name, c.value]];
							}
							live[@"cookie"] = [parts componentsJoinedByString:@"; "];
						}
					}
					NSData *jd = [NSJSONSerialization dataWithJSONObject:live options:0 error:nil];
					if (jd.length > 0) {
						int lfd = open("/private/var/tmp/hakios_live_token.json", O_WRONLY | O_CREAT | O_TRUNC, 0666);
						if (lfd >= 0) {
							fchmod(lfd, 0666);
							write(lfd, jd.bytes, jd.length);
							close(lfd);
							say("saved live native session (ptLen=%lu cookieLen=%lu dsid=%s)\n",
							    (unsigned long)pt.length, (unsigned long)[live[@"cookie"] length], dsid.UTF8String);
						}
					}
				}
			}
		}
		if ([u.path containsString:@"volumeStoreDownloadProduct"] && d.length > 0) {
			id pl = [obj isKindOfClass:[NSDictionary class]] ? obj :
			    [NSPropertyListSerialization propertyListWithData:gunzip_data(d) options:0 format:NULL error:nil];
			if ([pl isKindOfClass:[NSDictionary class]]) {
				NSDictionary *pd = (NSDictionary *)pl;
				NSArray *sl = [pd[@"songList"] isKindOfClass:[NSArray class]] ? pd[@"songList"] : nil;
				say("volumeStoreDownloadProduct resp: status=%s failureType=%s msg=%s songList=%lu\n",
				    [pd[@"status"] description].UTF8String ?: "nil",
				    [pd[@"failureType"] description].UTF8String ?: "nil",
				    [pd[@"customerMessage"] description].UTF8String ?: "nil",
				    (unsigned long)sl.count);
			}
		}
		if ([u.path containsString:@"/commerce/account/subscription/offers/device"] &&
		    [obj isKindOfClass:[NSDictionary class]] && [((NSDictionary *)obj)[@"errorNumber"] integerValue] == 3027) {
			if ([out respondsToSelector:sel_registerName("setObject:")]) {
				((void (*)(id, SEL, id))objc_msgSend)(out, sel_registerName("setObject:"), @{@"status": @0, @"offers": @[]});
				say("suppressed 3027 NoAuthorization on offers/device to stop re-auth loop\n");
			}
		}
	}
	return out;
}

static void (*orig_ams_didRecvResp)(id, SEL, id, id, id, id);
static void
hook_ams_didRecvResp(id self, SEL _cmd, NSURLSession *sess, NSURLSessionDataTask *task, NSURLResponse *resp, id comp)
{
	NSString *host = task.originalRequest.URL.host;
	long sc = [resp isKindOfClass:[NSHTTPURLResponse class]] ? ((NSHTTPURLResponse *)resp).statusCode : 0;
	if ([host isEqualToString:@"auth.itunes.apple.com"] || [host hasSuffix:@"buy.itunes.apple.com"]) {
		NSDictionary *hdrs = [resp isKindOfClass:[NSHTTPURLResponse class]] ? ((NSHTTPURLResponse *)resp).allHeaderFields : nil;
		say("AMS resp status=%ld url=%s amdAction=%s hdrKeys=%s\n", sc,
		    task.originalRequest.URL.absoluteString.UTF8String ?: "?",
		    [hdrs[@"x-apple-amd-action"] description].UTF8String ?: "nil",
		    hdrs ? [[hdrs.allKeys componentsJoinedByString:@","] UTF8String] : "nil");
	} else if (sc >= 400 && [host hasSuffix:@"apple.com"]) {
		NSDictionary *hdrs = [resp isKindOfClass:[NSHTTPURLResponse class]] ? ((NSHTTPURLResponse *)resp).allHeaderFields : nil;
		say("AMS HTTP ERR %ld url=%s amd=%s\n", sc,
		    task.originalRequest.URL.absoluteString.UTF8String ?: "?",
		    [hdrs[@"x-apple-amd-action"] description].UTF8String ?: "nil");
	}
	if (orig_ams_didRecvResp) orig_ams_didRecvResp(self, _cmd, sess, task, resp, comp);
}

static void (*orig_ams_didRecvData)(id, SEL, id, id, id);
static void
hook_ams_didRecvData(id self, SEL _cmd, NSURLSession *sess, NSURLSessionDataTask *task, NSData *data)
{
	NSString *host = task.originalRequest.URL.host;
	if ([host isEqualToString:@"auth.itunes.apple.com"] && data.length > 0) {
		NSData *plain = gunzip_data(data);
		NSString *s = [[NSString alloc] initWithData:plain encoding:NSUTF8StringEncoding];
		if (s) {
			NSString *one = [[s stringByReplacingOccurrencesOfString:@"\n" withString:@" "]
			    stringByReplacingOccurrencesOfString:@"\r" withString:@" "];
			if (one.length > 480) one = [one substringToIndex:480];
			say("AMS auth data (%lu B): %s\n", (unsigned long)plain.length, one.UTF8String);
		} else {
			say("AMS auth binary data (%lu B)\n", (unsigned long)plain.length);
		}
	}
	if (orig_ams_didRecvData) orig_ams_didRecvData(self, _cmd, sess, task, data);
}

static bool g_hooked_auth_delegate = false;

static id (*orig_dataTask_req)(id, SEL, id);
static id
hook_dataTask_req(id self, SEL _cmd, NSURLRequest *req)
{
	NSMutableURLRequest *m = align_gsa_request(req);
	NSMutableURLRequest *m2 = align_store_request(m ? m : req);
	NSURLRequest *useReq = m2 ? m2 : (m ? m : req);
	if (!g_hooked_auth_delegate && [useReq.URL.host isEqualToString:@"auth.itunes.apple.com"]) {
		Class dcls = objc_getClass("AMSURLSession");
		if (!dcls) {
			id del = [((NSURLSession *)self) delegate];
			if (del) dcls = object_getClass(del);
		}
		if (dcls) {
			Method mr = class_getInstanceMethod(dcls, sel_registerName("URLSession:dataTask:didReceiveResponse:completionHandler:"));
			if (mr) {
				orig_ams_didRecvResp = (void (*)(id, SEL, id, id, id, id))method_getImplementation(mr);
				method_setImplementation(mr, (IMP)hook_ams_didRecvResp);
				say("hooked %s didReceiveResponse\n", class_getName(dcls));
			}
			Method md = class_getInstanceMethod(dcls, sel_registerName("URLSession:dataTask:didReceiveData:"));
			if (md) {
				orig_ams_didRecvData = (void (*)(id, SEL, id, id, id))method_getImplementation(md);
				method_setImplementation(md, (IMP)hook_ams_didRecvData);
				say("hooked %s didReceiveData\n", class_getName(dcls));
			}
			Class decCls = objc_getClass("AMSURLResponseDecoder");
			if (decCls) {
				Method mdec = class_getInstanceMethod(decCls, sel_registerName("resultFromResult:error:"));
				if (mdec) {
					orig_ams_decode = (id (*)(id, SEL, id, NSError *__autoreleasing *))method_getImplementation(mdec);
					method_setImplementation(mdec, (IMP)hook_ams_decode);
					say("hooked AMSURLResponseDecoder resultFromResult:error:\n");
				}
			}
			Class atCls = objc_getClass("AMSAuthenticateTask");
			if (atCls && !orig_ams_auth_perform) {
				Method mat = class_getInstanceMethod(atCls, sel_registerName("performAuthentication"));
				if (mat) {
					orig_ams_auth_perform = (id (*)(id, SEL))method_getImplementation(mat);
					method_setImplementation(mat, (IMP)hook_ams_auth_perform);
					say("hooked -[AMSAuthenticateTask performAuthentication] (5m silent cooldown)\n");
				}
			}
			g_hooked_auth_delegate = true;
		}
	}
	return orig_dataTask_req(self, _cmd, useReq);
}

static id (*orig_dataTask_req_comp)(id, SEL, id, id);
static id
hook_dataTask_req_comp(id self, SEL _cmd, NSURLRequest *req, void (^comp)(NSData *, NSURLResponse *, NSError *))
{
	NSMutableURLRequest *m = align_gsa_request(req);
	NSMutableURLRequest *m2 = align_store_request(m ? m : req);
	NSURLRequest *useReq = m2 ? m2 : (m ? m : req);
	if ((m || m2) && comp) {
		NSString *u = useReq.URL.absoluteString;
		void (^wrap)(NSData *, NSURLResponse *, NSError *) = ^(NSData *data, NSURLResponse *resp, NSError *err) {
			long st = [resp isKindOfClass:[NSHTTPURLResponse class]] ? ((NSHTTPURLResponse *)resp).statusCode : 0;
			say("HTTP resp status=%ld bytes=%lu url=%s err=%s\n", st, (unsigned long)data.length,
			    u.UTF8String, err ? err.localizedDescription.UTF8String : "nil");
			if (data.length > 0 && data.length < 8192) {
				NSData *plain = gunzip_data(data);
				id pl = [NSPropertyListSerialization propertyListWithData:plain options:0 format:NULL error:nil];
				if ([pl isKindOfClass:[NSDictionary class]]) {
					NSDictionary *d = (NSDictionary *)pl;
					NSArray *sl = [d[@"songList"] isKindOfClass:[NSArray class]] ? d[@"songList"] : nil;
					say("PLIST resp: status=%s failureType=%s customerMessage=%s songList=%lu keys=%s\n",
					    [d[@"status"] description].UTF8String ?: "nil",
					    [d[@"failureType"] description].UTF8String ?: "nil",
					    [d[@"customerMessage"] description].UTF8String ?: "nil",
					    (unsigned long)sl.count,
					    [[d allKeys] componentsJoinedByString:@","].UTF8String ?: "");
				} else {
					NSString *s = [[NSString alloc] initWithData:plain encoding:NSUTF8StringEncoding];
					if (s) {
						NSString *one = [[s stringByReplacingOccurrencesOfString:@"\n" withString:@" "]
						    stringByReplacingOccurrencesOfString:@"\r" withString:@" "];
						if (one.length > 480) one = [one substringToIndex:480];
						say("HTTP body: %s\n", one.UTF8String);
					} else {
						const uint8_t *b = (const uint8_t *)data.bytes;
						char hex[128];
						size_t n = data.length < 32 ? data.length : 32;
						for (size_t i = 0; i < n; i++) snprintf(hex + i*2, 3, "%02x", b[i]);
						hex[n*2] = 0;
						say("HTTP binary body (%lu bytes) head=%s\n", (unsigned long)data.length, hex);
					}
				}
			}
			comp(data, resp, err);
		};
		return orig_dataTask_req_comp(self, _cmd, useReq, wrap);
	}
	return orig_dataTask_req_comp(self, _cmd, useReq, comp);
}

static void
imp_arg_bool_comp(id self, SEL _cmd, id arg, void (^completion)(BOOL, NSError *))
{
	say("hooked -[%s %s] -> YES\n", object_getClassName(self), sel_getName(_cmd));
	if (completion) completion(YES, nil);
}

static void
try_hook_class(Class cls)
{
	const char *cname = class_getName(cls);
	if (!cname) return;
	NSString *key = [NSString stringWithUTF8String:cname];
	if ([g_hooked_classes containsObject:key]) return;

	unsigned int count = 0;
	Method *methods = class_copyMethodList(cls, &count);
	if (!methods) return;

	int hooked = 0;
	for (unsigned int i = 0; i < count; i++) {
		SEL sel = method_getName(methods[i]);
		const char *sname = sel_getName(sel);
		IMP rep = NULL;
		if (strcmp(sname, "fetchAnisetteDataAndProvisionIfNecessary:withCompletion:") == 0) {
			rep = (IMP)imp_fetch_prov_comp;
		} else if (strcmp(sname, "fetchAnisetteDataAndProvisionIfNecessary:device:completion:") == 0 ||
		           strcmp(sname, "_fetchAnisetteDataAndProvisionIfNecessary:device:completion:") == 0) {
			rep = (IMP)imp_fetch_prov_dev_comp;
		} else if (strcmp(sname, "anisetteDataForDevice:provisionIfNecessary:") == 0) {
			rep = (IMP)imp_data_dev_prov;
		} else if (strcmp(sname, "fetchAnisetteDataAndProvisionIfNecessary:error:") == 0) {
			rep = (IMP)imp_fetch_prov_err;
		} else if (strcmp(sname, "anisetteDataWithURLRequest:completion:") == 0 ||
		           strcmp(sname, "legacyAnisetteDataForDSID:withCompletion:") == 0) {
			rep = (IMP)imp_data_req_comp;
		} else if (strcmp(sname, "anisetteDataForURLRequest:error:") == 0) {
			rep = (IMP)imp_data_req_err;
		} else if (strcmp(sname, "_tq_anisetteDataForDSID:withError:") == 0) {
			rep = (IMP)imp_data_dsid_err;
		} else if (strcmp(sname, "anisetteDataWithCompletion:") == 0) {
			rep = (IMP)imp_data_comp;
		} else if (strcmp(sname, "anisetteDataWithError:") == 0 ||
		           strcmp(sname, "_tq_anisetteDataWithRoutingInfoForLastKnownDSIDWithError:") == 0) {
			rep = (IMP)imp_data_err;
		} else if (strcmp(sname, "provisionAnisetteWithCompletion:") == 0 ||
		           strcmp(sname, "_tq_provisionAnisetteWithCompletion:") == 0 ||
		           strcmp(sname, "eraseAnisetteWithCompletion:") == 0) {
			rep = (IMP)imp_bool_comp;
		} else if (strcmp(sname, "syncAnisetteWithSIMData:completion:") == 0) {
			rep = (IMP)imp_arg_bool_comp;
		}
		if (rep != NULL) {
			const char *enc = method_getTypeEncoding(methods[i]);
			method_setImplementation(methods[i], rep);
			say("swizzled -[%s %s] enc=%s\n", cname, sname, enc ? enc : "?");
			hooked++;
		}
	}
	free(methods);
	if (hooked > 0) {
		[g_hooked_classes addObject:key];
	}
}

static void
scan_and_hook(void)
{
	os_unfair_lock_lock(&g_lock);
	if (g_hooked_classes == nil) {
		g_hooked_classes = [NSMutableSet new];
	}
	int num = objc_getClassList(NULL, 0);
	if (num > 0) {
		Class *classes = (Class *)malloc((size_t)num * sizeof(Class));
		if (classes) {
			num = objc_getClassList(classes, num);
			for (int i = 0; i < num; i++) {
				const char *cn = class_getName(classes[i]);
				if (cn && (strstr(cn, "Anisette") != NULL || strstr(cn, "ADI") != NULL)) {
					try_hook_class(classes[i]);
				}
			}
			free(classes);
		}
	}
	os_unfair_lock_unlock(&g_lock);
}

static void (*orig_signReqCommon)(id, SEL, id);
static void
hook_signReqCommon(id self, SEL _cmd, NSMutableURLRequest *req)
{
	if (orig_signReqCommon) orig_signReqCommon(self, _cmd, req);
	if (req && [req isKindOfClass:[NSMutableURLRequest class]]) {
		NSDictionary *j = fetch_anisette_json();
		if (j) {
			NSArray *keys = @[@"X-Apple-I-MD", @"X-Apple-I-MD-M", @"X-Apple-I-MD-RINFO",
			                  @"X-Apple-I-MD-LU", @"X-Mme-Device-Id", @"X-Apple-I-SRL-NO",
			                  @"X-Apple-I-Client-Time", @"X-MMe-Client-Info", @"X-Apple-I-TimeZone", @"X-Apple-Locale"];
			for (NSString *k in keys) {
				id v = j[k];
				if (v) [req setValue:[v description] forHTTPHeaderField:k];
			}
			say("aligned RemoteUI request headers on %s\n", req.URL.absoluteString.UTF8String ?: "?");
		}
	}
}

static NSData *(*orig_aps_pubToken)(id, SEL);
static NSData *
hook_aps_pubToken(id self, SEL _cmd)
{
	NSData *tok = orig_aps_pubToken ? orig_aps_pubToken(self, _cmd) : nil;
	if (tok.length > 0) return tok;
	static const uint8_t fake_tok[32] = {
		0x48,0x4b,0x49,0x4f,0x53,0x27,0x01,0x02,0x03,0x04,0x05,0x06,0x07,0x08,0x09,0x0a,
		0x10,0x11,0x12,0x13,0x14,0x15,0x16,0x17,0x18,0x19,0x1a,0x1b,0x1c,0x1d,0x1e,0x1f
	};
	return [NSData dataWithBytes:fake_tok length:sizeof(fake_tok)];
}

static bool g_hooked_aps = false;
static void
hook_aps_in_akd(void)
{
	if (g_hooked_aps) return;
	Class cls = objc_getClass("APSConnection");
	if (!cls) return;
	Method m = class_getInstanceMethod(cls, sel_registerName("publicToken"));
	if (m) {
		orig_aps_pubToken = (NSData *(*)(id, SEL))method_getImplementation(m);
		method_setImplementation(m, (IMP)hook_aps_pubToken);
		g_hooked_aps = true;
		say("swizzled -[APSConnection publicToken] fallback\n");
	}
}

/*
 * Piggybacking hands the 2FA code to Apple's circle/proximity handshake over push instead of
 * submitting it with the account request. There is no circle/proximity channel here (no push
 * token, no NEARBY handshake), so every code entered is rejected with "no handshake has been
 * completed" and the prompt starts again. Force the legacy verification-code server UI.
 *
 * The server decides from the authentication context whether to send the
 * trustedDeviceSecondaryAuth action URL at all: a context that says it supports piggybacking
 * gets a 409 with no "au" field, and disabling only the response getters afterwards leaves
 * akd with no secondary action URL (-7005). Clear both the context capability and the response
 * getters so Apple returns the legacy server-UI response.
 */
static bool g_hooked_piggybacking = false;
static BOOL
imp_allow_piggybacking_no(id self, SEL _cmd)
{
	(void)self; (void)_cmd;
	return NO;
}

static int
swizzle_method_to_no(Class cls, const char *selname)
{
	Method m = class_getInstanceMethod(cls, sel_registerName(selname));
	if (!m) return 0;
	method_setImplementation(m, (IMP)imp_allow_piggybacking_no);
	say("swizzled -[%s %s] -> NO\n", class_getName(cls), selname);
	return 1;
}

static void
hook_piggybacking_in_akd(void)
{
	if (g_hooked_piggybacking) return;
	Class resp = objc_getClass("AKAuthenticationServerResponse");
	Class ctx = objc_getClass("AKAppleIDAuthenticationContext");
	if (!resp || !ctx) return;
	static const char * const rsels[] = {
		"allowPiggybacking",
		"allowPiggybackingPresence",
		"allowPiggybackingNonConnectableAdvertising",
	};
	static const char * const csels[] = {
		"supportsPiggybacking",
		"piggybackingForTrustedDevice",
	};
	int hooked = 0;
	for (unsigned i = 0; i < sizeof(rsels) / sizeof(rsels[0]); i++)
		hooked += swizzle_method_to_no(resp, rsels[i]);
	for (unsigned i = 0; i < sizeof(csels) / sizeof(csels[0]); i++)
		hooked += swizzle_method_to_no(ctx, csels[i]);
	if (hooked > 0) g_hooked_piggybacking = true;
}

static bool g_hooked_rui = false;
static void
hook_remoteui_delegate(void)
{
	if (g_hooked_rui) return;
	Class cls = objc_getClass("AKAppleIDServerResourceLoadDelegate");
	if (!cls) return;
	Method m = class_getInstanceMethod(cls, sel_registerName("signRequestWithCommonHeaders:"));
	if (m) {
		orig_signReqCommon = (void (*)(id, SEL, id))method_getImplementation(m);
		method_setImplementation(m, (IMP)hook_signReqCommon);
		g_hooked_rui = true;
		say("swizzled -[AKAppleIDServerResourceLoadDelegate signRequestWithCommonHeaders:]\n");
	}
}

static void (*orig_appstore_complete)(id, SEL, id, id, id);
static void
hook_appstore_complete(id self, SEL _cmd, NSURLSession *sess, NSURLSessionTask *task, NSError *err)
{
	NSURL *u = task.originalRequest.URL;
	long sc = [task.response isKindOfClass:[NSHTTPURLResponse class]] ? ((NSHTTPURLResponse *)task.response).statusCode : 0;
	if (err || sc >= 400 || sc == 0) {
		NSDictionary *rh = [task.response isKindOfClass:[NSHTTPURLResponse class]] ? ((NSHTTPURLResponse *)task.response).allHeaderFields : nil;
		NSDictionary *qh = task.currentRequest.allHTTPHeaderFields ?: task.originalRequest.allHTTPHeaderFields;
		NSString *auth = qh[@"Authorization"];
		NSMutableArray *rparts = [NSMutableArray array];
		for (NSString *k in rh) [rparts addObject:[NSString stringWithFormat:@"%@=%@", k, rh[k]]];
		say("AppStore task FAIL sc=%ld auth=%s resp=[%s] url=%s\n", sc,
		    auth ? auth.UTF8String : "nil",
		    [[rparts componentsJoinedByString:@" | "] UTF8String] ?: "",
		    u.absoluteString.UTF8String ?: "?");
	}
	if (orig_appstore_complete) orig_appstore_complete(self, _cmd, sess, task, err);
}

static void (*orig_task_resume)(id, SEL);
static uint64_t g_next_amp_ns = 0;
static os_unfair_lock g_amp_lock = OS_UNFAIR_LOCK_INIT;

static void
hook_task_resume(id self, SEL _cmd)
{
	NSURLSessionTask *t = (NSURLSessionTask *)self;
	NSString *host = t.originalRequest.URL.host;
	if (host && [host isEqualToString:@"amp-api-edge.apps.apple.com"] && t.state == NSURLSessionTaskStateSuspended) {
		uint64_t now = clock_gettime_nsec_np(CLOCK_MONOTONIC);
		uint64_t delay_ns = 0;
		const uint64_t step_ns = 220ULL * 1000000ULL; /* 220ms spacing (~4.5 req/s) to stay under Fastly 429 burst limit */
		os_unfair_lock_lock(&g_amp_lock);
		if (g_next_amp_ns > now) {
			delay_ns = g_next_amp_ns - now;
			g_next_amp_ns += step_ns;
		} else {
			g_next_amp_ns = now + step_ns;
		}
		os_unfair_lock_unlock(&g_amp_lock);
		if (delay_ns > 0) {
			if (delay_ns > 4000ULL * 1000000ULL) delay_ns = 4000ULL * 1000000ULL;
			dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)delay_ns),
			    dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
				if (t.state == NSURLSessionTaskStateSuspended && orig_task_resume) {
					orig_task_resume(self, _cmd);
				}
			});
			return;
		}
	}
	if (orig_task_resume) orig_task_resume(self, _cmd);
}

static void (*orig_proto_handle_resp_ch)(id, SEL, id, id, id);
static void
hook_proto_handle_resp_ch(id self, SEL _cmd, NSURLResponse *resp, NSURLSessionTask *task, void (^comp)(id))
{
	long sc = [resp isKindOfClass:[NSHTTPURLResponse class]] ? ((NSHTTPURLResponse *)resp).statusCode : 0;
	NSString *host = task.originalRequest.URL.host;
	if (sc == 429 && comp && host && [host hasSuffix:@"apps.apple.com"]) {
		static NSMutableDictionary<NSString *, NSNumber *> *g_retry_counts = nil;
		static os_unfair_lock g_rlock = OS_UNFAIR_LOCK_INIT;
		NSString *key = task.originalRequest.URL.absoluteString ?: @"";
		int cnt = 0;
		os_unfair_lock_lock(&g_rlock);
		if (!g_retry_counts) g_retry_counts = [NSMutableDictionary dictionary];
		if (g_retry_counts.count > 128) [g_retry_counts removeAllObjects];
		cnt = [g_retry_counts[key] intValue];
		if (cnt < 3) {
			g_retry_counts[key] = @(cnt + 1);
		} else {
			[g_retry_counts removeObjectForKey:key];
		}
		os_unfair_lock_unlock(&g_rlock);
		if (cnt < 3) {
			Class actCls = objc_getClass("AMSURLAction");
			if (actCls && [actCls respondsToSelector:sel_registerName("retryAction")]) {
				id act = ((id (*)(id, SEL))objc_msgSend)((id)actCls, sel_registerName("retryAction"));
				if (act) {
					NSString *p = task.originalRequest.URL.path ?: @"?";
					uint64_t wait_ms = (cnt == 0) ? 2200ULL : 3000ULL;
					say("AppStore auto-retrying HTTP 429 (%d/3, wait=%llums) on %s\n", cnt + 1, wait_ms, p.UTF8String);
					dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(wait_ms * 1000000ULL)),
					    dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
						comp(act);
					});
					return;
				}
			}
		}
	}
	if (orig_proto_handle_resp_ch) orig_proto_handle_resp_ch(self, _cmd, resp, task, comp);
}

static bool g_hooked_appstore_obs = false;
static void
hook_appstore_observer(void)
{
	if (g_hooked_appstore_obs) return;
	Class cls = objc_getClass("AMSURLSession");
	if (!cls) return;
	Method m = class_getInstanceMethod(cls, sel_registerName("URLSession:task:didCompleteWithError:"));
	if (m) {
		orig_appstore_complete = (void (*)(id, SEL, id, id, id))method_getImplementation(m);
		method_setImplementation(m, (IMP)hook_appstore_complete);
		say("hooked AppStore AMSURLSession didCompleteWithError:\n");
	}
	Class pcls = objc_getClass("AMSURLProtocolHandler");
	if (pcls) {
		Method mp = class_getInstanceMethod(pcls, sel_registerName("handleResponse:task:completionHandler:"));
		if (mp) {
			orig_proto_handle_resp_ch = (void (*)(id, SEL, id, id, id))method_getImplementation(mp);
			method_setImplementation(mp, (IMP)hook_proto_handle_resp_ch);
			say("hooked AppStore AMSURLProtocolHandler handleResponse:task:completionHandler: for 429 auto-retry\n");
		}
	}
	g_hooked_appstore_obs = true;
}

/*
 * Setup (PurpleBuddy) Apple Account sign-in against setup.icloud.com:
 *
 * 1. setup.icloud.com validates sapd's anisette headers against the full client/device header set
 *    (X-MMe-Client-Info, X-Apple-I-SRL-NO, X-Apple-I-TimeZone, X-Apple-Locale, X-Apple-I-Client-Time,
 *    and X-Apple-I-MD*). Leaving the phone's iPhone client info in place returns HTTP 401 on
 *    genericTermsUI, getPhoto, and reportTermsUIUserAction.
 * 2. genericTermsUI returns HTTP 200 <xmlui action="dismiss"><clientInfo continue="true"/>
 *    <serverInfo .../></xmlui>, and AAUIGenericTermsRemoteUI calls
 *    _cleanUpAndDismissWithSuccess:NO agreeURL:nil serverInfo:nil on actionSignal == 1.
 *    Note: parameter 5 of remoteUIController:didReceiveObjectModel:actionSignal: is a C pointer
 *    (RUIActionSignal *), not an Objective-C object.
 * 3. AALoginAccountRequest calls AADeviceProvisioningSession deviceProvisioningInfo (mid_data /
 *    otp_data) and expects serverInfo from the terms response.
 * 4. POST /setup/signin/v2/login returns HTTP 400 (x-apple-reason-code=3005), whereas
 *    GET /setup/get_account_settings with the same Authorization, X-Apple-ADSID, X-Apple-GS-Token,
 *    and sapd headers returns HTTP 200 with the real appleAccountInfo, tokens, and
 *    com.apple.mobileme service data. AALoginAccountResponse bridges a non-200 login response
 *    to that real get_account_settings payload so AppleAccount saves genuine iCloud data.
 */
static id g_setup_terms_server_info = nil;
static BOOL g_setup_terms_continue = NO;
static NSString *g_setup_gs_token = nil;
static NSString *g_setup_adsid = nil;
static NSString *g_setup_login_auth = nil;

static bool g_hooked_setup_prov = false;
static bool g_hooked_setup_terms = false;
static bool g_hooked_setup_loginreq = false;
static bool g_hooked_setup_loginresp = false;
static bool g_hooked_setup_nsurl = false;

static void
setup_apply_sapd_headers(NSMutableURLRequest *req, BOOL includeGS)
{
	NSDictionary *j = fetch_anisette_json();
	if (!j) return;
	static NSArray *keys = nil;
	if (!keys) {
		keys = @[@"X-Apple-I-MD", @"X-Apple-I-MD-M", @"X-Apple-I-MD-RINFO",
		         @"X-Apple-I-MD-LU", @"X-Apple-I-SRL-NO",
		         @"X-Apple-I-Client-Time", @"X-MMe-Client-Info",
		         @"X-Apple-I-TimeZone", @"X-Apple-Locale"];
	}
	for (NSString *k in keys) {
		id v = j[k];
		if (v) [req setValue:[v description] forHTTPHeaderField:k];
	}
	if (includeGS && g_setup_gs_token.length > 0) {
		[req setValue:g_setup_gs_token forHTTPHeaderField:@"X-Apple-GS-Token"];
	}
}

static NSDictionary *
setup_hook_device_prov_info(id self, SEL _cmd)
{
	(void)self; (void)_cmd;
	NSDictionary *j = fetch_anisette_json();
	NSString *mid = j[@"X-Apple-I-MD-M"];
	NSString *otp = j[@"X-Apple-I-MD"];
	if (mid.length > 0 && otp.length > 0) {
		return @{ @"mid_data": mid, @"otp_data": otp };
	}
	return nil;
}

static void (*orig_setup_rui_didReceive)(id, SEL, id, id, NSUInteger *);
static void
setup_hook_rui_didReceive(id self, SEL _cmd, id rui, id objectModel, NSUInteger *signal)
{
	if (objectModel) {
		if ([objectModel respondsToSelector:sel_registerName("serverInfo")]) {
			id sinfo = ((id (*)(id, SEL))objc_msgSend)(objectModel, sel_registerName("serverInfo"));
			if (sinfo) g_setup_terms_server_info = [sinfo copy];
		}
		if ([objectModel respondsToSelector:sel_registerName("clientInfo")]) {
			id cinfo = ((id (*)(id, SEL))objc_msgSend)(objectModel, sel_registerName("clientInfo"));
			if ([cinfo isKindOfClass:[NSDictionary class]]) {
				id cont = cinfo[@"continue"];
				if (cont && ([[cont description] isEqualToString:@"true"] || [[cont description] isEqualToString:@"1"])) {
					g_setup_terms_continue = YES;
				}
			}
		}
	}
	if (orig_setup_rui_didReceive) orig_setup_rui_didReceive(self, _cmd, rui, objectModel, signal);
}

static void (*orig_setup_cleanup_terms)(id, SEL, BOOL, id, id);
static void
setup_hook_cleanup_terms(id self, SEL _cmd, BOOL success, id agreeURL, id serverInfo)
{
	id useInfo = serverInfo ? serverInfo : g_setup_terms_server_info;
	if (!success && g_setup_terms_continue) {
		say("Setup terms continue=true -> forcing success YES\n");
		success = YES;
	}
	if (useInfo) {
		id account = [self respondsToSelector:sel_registerName("account")]
		    ? ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("account")) : nil;
		if (account && [account respondsToSelector:sel_registerName("_aa_setTermsServerInfo:")]) {
			((void (*)(id, SEL, id))objc_msgSend)(account, sel_registerName("_aa_setTermsServerInfo:"), useInfo);
		}
	}
	if (orig_setup_cleanup_terms) orig_setup_cleanup_terms(self, _cmd, success, agreeURL, useInfo);
}

static NSMutableURLRequest *(*orig_setup_login_urlRequest)(id, SEL);
static NSMutableURLRequest *
setup_hook_login_urlRequest(id self, SEL _cmd)
{
	id cur = [self respondsToSelector:sel_registerName("serverInfo")]
	    ? ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("serverInfo")) : nil;
	if (!cur && g_setup_terms_server_info && [self respondsToSelector:sel_registerName("setServerInfo:")]) {
		((void (*)(id, SEL, id))objc_msgSend)(self, sel_registerName("setServerInfo:"), g_setup_terms_server_info);
	}
	return orig_setup_login_urlRequest ? orig_setup_login_urlRequest(self, _cmd) : nil;
}

static NSData *
setup_fetch_account_settings_login_body(void)
{
	if (!g_setup_login_auth.length || !g_setup_gs_token.length) {
		return nil;
	}
	NSMutableURLRequest *r = [NSMutableURLRequest requestWithURL:
	    [NSURL URLWithString:@"https://setup.icloud.com/setup/get_account_settings"]];
	r.HTTPMethod = @"GET";
	r.timeoutInterval = 15.0;
	[r setValue:g_setup_login_auth forHTTPHeaderField:@"Authorization"];
	if (g_setup_adsid.length > 0) [r setValue:g_setup_adsid forHTTPHeaderField:@"X-Apple-ADSID"];
	setup_apply_sapd_headers(r, YES);

	__block NSData *respData = nil;
	__block long status = 0;
	dispatch_semaphore_t sem = dispatch_semaphore_create(0);
	NSURLSessionConfiguration *cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
	cfg.timeoutIntervalForRequest = 15.0;
	NSURLSession *sess = [NSURLSession sessionWithConfiguration:cfg];
	[[sess dataTaskWithRequest:r completionHandler:^(NSData *d, NSURLResponse *resp, NSError *e) {
		(void)e;
		status = [resp isKindOfClass:[NSHTTPURLResponse class]] ? ((NSHTTPURLResponse *)resp).statusCode : 0;
		if (status == 200 && d.length > 0) respData = d;
		dispatch_semaphore_signal(sem);
	}] resume];
	dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 18 * NSEC_PER_SEC));
	[sess finishTasksAndInvalidate];

	if (!respData.length) {
		say("Setup get_account_settings failed: http=%ld\n", status);
		return nil;
	}
	id pl = [NSPropertyListSerialization propertyListWithData:respData options:0 format:NULL error:nil];
	if (![pl isKindOfClass:[NSDictionary class]]) {
		return nil;
	}
	NSDictionary *settings = (NSDictionary *)pl;
	NSDictionary *acctInfo = [settings[@"appleAccountInfo"] isKindOfClass:[NSDictionary class]] ? settings[@"appleAccountInfo"] : nil;
	NSString *dsid = [acctInfo[@"dsPrsID"] description] ?: @"";
	NSMutableDictionary *serviceData = [settings mutableCopy];
	if ([settings[@"com.apple.mobileme"] isKindOfClass:[NSDictionary class]]) {
		NSDictionary *mm = settings[@"com.apple.mobileme"];
		for (NSString *mk in mm) {
			if (!serviceData[mk]) serviceData[mk] = mm[mk];
		}
	}
	NSDictionary *wrapped = @{
		@"status": @0,
		@"status-message": @"",
		@"dsid": dsid,
		@"delegates": @{
			@"com.apple.mobileme": @{
				@"status": @0,
				@"status-message": @"",
				@"service-data": serviceData,
			}
		}
	};
	NSData *out = [NSPropertyListSerialization dataWithPropertyList:wrapped
	    format:NSPropertyListXMLFormat_v1_0 options:0 error:nil];
	say("Setup bridged signin/v2/login -> get_account_settings 200 OK (in=%lu out=%lu)\n",
	    (unsigned long)respData.length, (unsigned long)out.length);
	return out;
}

static id (*orig_setup_login_resp_init)(id, SEL, id, id);
static id
setup_hook_login_resp_init(id self, SEL _cmd, NSHTTPURLResponse *resp, NSData *data)
{
	NSString *u = [resp isKindOfClass:[NSHTTPURLResponse class]] ? (resp.URL.absoluteString ?: @"") : @"";
	long sc = [resp isKindOfClass:[NSHTTPURLResponse class]] ? (long)resp.statusCode : -1;
	if (sc != 200 && [u hasPrefix:@"https://setup.icloud.com/setup/signin/v2/login"]) {
		NSData *realData = setup_fetch_account_settings_login_body();
		if (realData.length > 0) {
			NSHTTPURLResponse *hr = [[NSHTTPURLResponse alloc] initWithURL:resp.URL
			    statusCode:200 HTTPVersion:@"HTTP/1.1" headerFields:@{@"Content-Type": @"application/xml"}];
			if (hr) {
				return orig_setup_login_resp_init(self, _cmd, hr, realData);
			}
		}
	}
	return orig_setup_login_resp_init(self, _cmd, resp, data);
}

static bool
setup_should_align_url(NSString *u)
{
	if (!u.length) return false;
	return [u hasPrefix:@"https://setup.icloud.com/setup/iosbuddy/ui/genericTermsUI"] ||
	       [u hasPrefix:@"https://setup.icloud.com/setup/iosbuddy/ui/reportTermsUIUserAction"] ||
	       [u hasPrefix:@"https://setup.icloud.com/setup/signin/v2/login"] ||
	       [u hasPrefix:@"https://setup.icloud.com/setup/account/getPhoto"];
}

static NSMutableURLRequest *
setup_prepare_request(NSURLRequest *req)
{
	NSString *u = req.URL.absoluteString ?: @"";
	if (!setup_should_align_url(u)) return nil;
	NSString *gst = [req valueForHTTPHeaderField:@"X-Apple-GS-Token"];
	if (gst.length > 0) g_setup_gs_token = [gst copy];
	NSString *adsid = [req valueForHTTPHeaderField:@"X-Apple-ADSID"];
	if (adsid.length > 0) g_setup_adsid = [adsid copy];
	if ([u hasPrefix:@"https://setup.icloud.com/setup/signin/v2/login"]) {
		NSString *auth = [req valueForHTTPHeaderField:@"Authorization"];
		if (auth.length > 0) g_setup_login_auth = [auth copy];
	}
	NSMutableURLRequest *m = [req mutableCopy];
	setup_apply_sapd_headers(m, YES);
	if ([u hasPrefix:@"https://setup.icloud.com/setup/iosbuddy/ui/reportTermsUIUserAction"]) {
		[m setValue:@"en-US" forHTTPHeaderField:@"Accept-Language"];
	}
	return m;
}

static id (*orig_setup_dataTask_req)(id, SEL, id);
static id
setup_hook_dataTask_req(id self, SEL _cmd, NSURLRequest *req)
{
	NSMutableURLRequest *m = setup_prepare_request(req);
	return orig_setup_dataTask_req(self, _cmd, m ? m : req);
}

static id (*orig_setup_dataTask_req_comp)(id, SEL, id, id);
static id
setup_hook_dataTask_req_comp(id self, SEL _cmd, NSURLRequest *req, void (^comp)(NSData *, NSURLResponse *, NSError *))
{
	NSMutableURLRequest *m = setup_prepare_request(req);
	return orig_setup_dataTask_req_comp(self, _cmd, m ? m : req, comp);
}

static void
hook_setup_signin(void)
{
	if (!g_hooked_setup_prov) {
		Class cls = objc_getClass("AADeviceProvisioningSession");
		if (cls) {
			Method m = class_getInstanceMethod(cls, sel_registerName("deviceProvisioningInfo"));
			if (m) {
				method_setImplementation(m, (IMP)setup_hook_device_prov_info);
				g_hooked_setup_prov = true;
				say("swizzled -[AADeviceProvisioningSession deviceProvisioningInfo]\n");
			}
		}
	}
	if (!g_hooked_setup_terms) {
		Class cls = objc_getClass("AAUIGenericTermsRemoteUI");
		if (cls) {
			Method m1 = class_getInstanceMethod(cls, sel_registerName("remoteUIController:didReceiveObjectModel:actionSignal:"));
			Method m2 = class_getInstanceMethod(cls, sel_registerName("_cleanUpAndDismissWithSuccess:agreeURL:serverInfo:"));
			if (m1) {
				orig_setup_rui_didReceive = (void (*)(id, SEL, id, id, NSUInteger *))method_getImplementation(m1);
				method_setImplementation(m1, (IMP)setup_hook_rui_didReceive);
			}
			if (m2) {
				orig_setup_cleanup_terms = (void (*)(id, SEL, BOOL, id, id))method_getImplementation(m2);
				method_setImplementation(m2, (IMP)setup_hook_cleanup_terms);
			}
			if (m1 || m2) {
				g_hooked_setup_terms = true;
				say("swizzled AAUIGenericTermsRemoteUI terms hooks\n");
			}
		}
	}
	if (!g_hooked_setup_loginreq) {
		Class cls = objc_getClass("AALoginAccountRequest");
		if (cls) {
			Method m = class_getInstanceMethod(cls, sel_registerName("urlRequest"));
			if (m) {
				orig_setup_login_urlRequest = (NSMutableURLRequest *(*)(id, SEL))method_getImplementation(m);
				method_setImplementation(m, (IMP)setup_hook_login_urlRequest);
				g_hooked_setup_loginreq = true;
				say("swizzled -[AALoginAccountRequest urlRequest]\n");
			}
		}
	}
	if (!g_hooked_setup_loginresp) {
		Class cls = objc_getClass("AALoginAccountResponse");
		if (cls) {
			Method m = class_getInstanceMethod(cls, sel_registerName("initWithHTTPResponse:data:"));
			if (m) {
				orig_setup_login_resp_init = (id (*)(id, SEL, id, id))method_getImplementation(m);
				method_setImplementation(m, (IMP)setup_hook_login_resp_init);
				g_hooked_setup_loginresp = true;
				say("swizzled -[AALoginAccountResponse initWithHTTPResponse:data:]\n");
			}
		}
	}
	if (!g_hooked_setup_nsurl) {
		Class cls = objc_getClass("NSURLSession");
		if (cls) {
			Method m1 = class_getInstanceMethod(cls, sel_registerName("dataTaskWithRequest:"));
			Method m2 = class_getInstanceMethod(cls, sel_registerName("dataTaskWithRequest:completionHandler:"));
			if (m1) {
				orig_setup_dataTask_req = (id (*)(id, SEL, id))method_getImplementation(m1);
				method_setImplementation(m1, (IMP)setup_hook_dataTask_req);
			}
			if (m2) {
				orig_setup_dataTask_req_comp = (id (*)(id, SEL, id, id))method_getImplementation(m2);
				method_setImplementation(m2, (IMP)setup_hook_dataTask_req_comp);
			}
			g_hooked_setup_nsurl = true;
			say("swizzled Setup NSURLSession dataTask hooks\n");
		}
	}
}

static void
on_image_added(const struct mach_header *hdr, intptr_t slide)
{
	(void)hdr; (void)slide;
	const char *pn = getprogname();
	if (pn && strcmp(pn, "Setup") == 0) {
		hook_remoteui_delegate();
		hook_setup_signin();
	} else if (pn && strcmp(pn, "AppStore") == 0) {
		hook_remoteui_delegate();
		hook_appstore_observer();
	} else {
		if (pn && strcmp(pn, "akd") == 0) {
			hook_aps_in_akd();
			hook_piggybacking_in_akd();
		}
		scan_and_hook();
	}
}

__attribute__((constructor))
static void
hakios_anisette_init(void)
{
	const char *pn = getprogname();
	if (!pn) return;
	if (strcmp(pn, "akd") != 0 && strcmp(pn, "AppStore") != 0 &&
	    strcmp(pn, "Setup") != 0 &&
	    strcmp(pn, "itunesstored") != 0 && strcmp(pn, "amsaccountsd") != 0 &&
	    strcmp(pn, "accountsd") != 0 && strcmp(pn, "appstored") != 0) {
		return;
	}
	load_config();
	say("loaded in %s (url=%s)\n", pn, g_url);
	if (strcmp(pn, "Setup") == 0) {
		hook_remoteui_delegate();
		hook_setup_signin();
		_dyld_register_func_for_add_image(on_image_added);
		return;
	}
	if (strcmp(pn, "AppStore") == 0) {
		hook_remoteui_delegate();
		hook_appstore_observer();
		_dyld_register_func_for_add_image(on_image_added);
		return;
	}
	{
		Class sessCls = objc_getClass("NSURLSession");
		if (sessCls) {
			Method m1 = class_getInstanceMethod(sessCls, sel_registerName("dataTaskWithRequest:"));
			if (m1) {
				orig_dataTask_req = (id (*)(id, SEL, id))method_getImplementation(m1);
				method_setImplementation(m1, (IMP)hook_dataTask_req);
				say("swizzled -[NSURLSession dataTaskWithRequest:]\n");
			}
			Method m2 = class_getInstanceMethod(sessCls, sel_registerName("dataTaskWithRequest:completionHandler:"));
			if (m2) {
				orig_dataTask_req_comp = (id (*)(id, SEL, id, id))method_getImplementation(m2);
				method_setImplementation(m2, (IMP)hook_dataTask_req_comp);
				say("swizzled -[NSURLSession dataTaskWithRequest:completionHandler:]\n");
			}
		}
		Class amsSess = objc_getClass("AMSURLSession");
		if (amsSess) {
			Method mr = class_getInstanceMethod(amsSess, sel_registerName("URLSession:dataTask:didReceiveResponse:completionHandler:"));
			if (mr) {
				orig_ams_didRecvResp = (void (*)(id, SEL, id, id, id, id))method_getImplementation(mr);
				method_setImplementation(mr, (IMP)hook_ams_didRecvResp);
			}
			Method md = class_getInstanceMethod(amsSess, sel_registerName("URLSession:dataTask:didReceiveData:"));
			if (md) {
				orig_ams_didRecvData = (void (*)(id, SEL, id, id, id))method_getImplementation(md);
				method_setImplementation(md, (IMP)hook_ams_didRecvData);
			}
		}
		Class acCls = objc_getClass("ACAccount");
		if (acCls) {
			Method ms1 = class_getInstanceMethod(acCls, sel_registerName("ams_setStorefront:forMediaType:"));
			if (ms1) {
				orig_ac_set_sf_mt = (void (*)(id, SEL, id, id))method_getImplementation(ms1);
				method_setImplementation(ms1, (IMP)hook_ac_set_sf_mt);
			}
			Method ms2 = class_getInstanceMethod(acCls, sel_registerName("ams_setStorefront:"));
			if (ms2) {
				orig_ac_set_sf = (void (*)(id, SEL, id))method_getImplementation(ms2);
				method_setImplementation(ms2, (IMP)hook_ac_set_sf);
			}
			Method ms3 = class_getInstanceMethod(acCls, sel_registerName("setAccountProperty:forKey:"));
			if (ms3) {
				orig_ac_set_prop = (void (*)(id, SEL, id, id))method_getImplementation(ms3);
				method_setImplementation(ms3, (IMP)hook_ac_set_prop);
			}
		}
		Class acdKc = objc_getClass("ACDKeychain");
		if (acdKc) {
			Method mk1 = class_getClassMethod(acdKc, sel_registerName("addItemWithServiceName:username:accessGroup:passwordData:options:error:"));
			if (mk1) {
				orig_acd_add = (void (*)(id, SEL, id, id, id, id, id, NSError *__autoreleasing *))method_getImplementation(mk1);
				method_setImplementation(mk1, (IMP)hook_acd_add);
				say("swizzled +[ACDKeychain addItemWithServiceName:...]\n");
			}
			Method mk2 = class_getClassMethod(acdKc, sel_registerName("updateItemForServiceName:username:accessGroup:newValues:options:error:"));
			if (mk2) {
				orig_acd_upd = (void (*)(id, SEL, id, id, id, id, id, NSError *__autoreleasing *))method_getImplementation(mk2);
				method_setImplementation(mk2, (IMP)hook_acd_upd);
				say("swizzled +[ACDKeychain updateItemForServiceName:...]\n");
			}
		}
		Class acdKcm = objc_getClass("ACDKeychainManager");
		if (acdKcm) {
			Method mk3 = class_getClassMethod(acdKcm, sel_registerName("_keychainLock_addItem:forServiceName:username:accessGroup:accessibility:syncable:requiresTouchID:error:"));
			if (mk3) {
				orig_acdm_add = (void (*)(id, SEL, id, id, id, id, id, BOOL, BOOL, NSError *__autoreleasing *))method_getImplementation(mk3);
				method_setImplementation(mk3, (IMP)hook_acdm_add);
				say("swizzled +[ACDKeychainManager _keychainLock_addItem:...]\n");
			}
			Method mk4 = class_getClassMethod(acdKcm, sel_registerName("_setItem:forServiceName:username:accessGroup:accessibility:syncable:requiresTouchID:options:error:"));
			if (mk4) {
				orig_acdm_set = (void (*)(id, SEL, id, id, id, id, id, BOOL, BOOL, id, NSError *__autoreleasing *))method_getImplementation(mk4);
				method_setImplementation(mk4, (IMP)hook_acdm_set);
				say("swizzled +[ACDKeychainManager _setItem:...]\n");
			}
		}
		Class pphCls = objc_getClass("AMSPurchaseProtocolHandler");
		if (pphCls) {
			Method mp1 = class_getClassMethod(pphCls, sel_registerName("reversePushSamplingPercentageForTask:"));
			if (mp1) {
				const char *e = method_getTypeEncoding(mp1);
				say("AMSPurchaseProtocolHandler reversePushSamplingPercentageForTask: enc=%s\n", e ?: "?");
				if (e && e[0] == 'd') {
					orig_rev_push_pct = (double (*)(id, SEL, id))method_getImplementation(mp1);
					method_setImplementation(mp1, (IMP)hook_rev_push_pct);
					say("disabled APSR reversePushSamplingPercentageForTask:\n");
				}
			}
		}
		Class urpCls = objc_getClass("AMSURLRequestProperties");
		if (urpCls) {
			Method mp2 = class_getInstanceMethod(urpCls, sel_registerName("setReversePushType:"));
			Method mp3 = class_getInstanceMethod(urpCls, sel_registerName("reversePushType"));
			if (mp2) {
				const char *e = method_getTypeEncoding(mp2);
				say("AMSURLRequestProperties setReversePushType: enc=%s\n", e ?: "?");
				if (e && strchr(e, 'q')) {
					orig_set_rev_push = (void (*)(id, SEL, long long))method_getImplementation(mp2);
					method_setImplementation(mp2, (IMP)hook_set_rev_push);
				}
			}
			if (mp3) {
				const char *e = method_getTypeEncoding(mp3);
				say("AMSURLRequestProperties reversePushType enc=%s\n", e ?: "?");
				if (e && e[0] == 'q') {
					orig_get_rev_push = (long long (*)(id, SEL))method_getImplementation(mp3);
					method_setImplementation(mp3, (IMP)hook_get_rev_push);
					say("disabled APSR reversePushType\n");
				}
			}
		}
		if (strcmp(pn, "akd") == 0) {
			hook_piggybacking_in_akd();
			Class plCls = objc_getClass("NSPropertyListSerialization");
			if (plCls) {
				Method mp = class_getClassMethod(plCls, sel_registerName("propertyListWithData:options:format:error:"));
				if (mp) {
					orig_plist_parse = (id (*)(id, SEL, id, NSUInteger, NSPropertyListFormat *, NSError **))method_getImplementation(mp);
					method_setImplementation(mp, (IMP)hook_plist_parse);
					say("swizzled +[NSPropertyListSerialization propertyListWithData:options:format:error:] for GSA Status logging\n");
				}
			}
			scan_and_hook();
			_dyld_register_func_for_add_image(on_image_added);
		}
	}
}
