/*
 * hsreg: register (or unregister) an application bundle with LaunchServices, live.
 *
 * Two registration paths:
 *
 *   (default)  -[LSApplicationWorkspace registerApplication:] (an NSURL). This is the live path
 *              lsregister/the modern installer use for SYSTEM-volume bundles. On iOS 27.2 it funnels
 *              to _LSRegisterURL(url,0) and is gated to the sealed system volume: a /var/jb or
 *              /var/containers bundle returns OSStatus -9499 ("not a bundle with a bundle identifier",
 *              really "wrong volume"). Good for /Applications, useless for sideloads.
 *
 *              (uicache -p uses -[LSApplicationWorkspace registerApplicationDictionary:], which on
 *              27.2 is a vestigial shim that logs and returns NO without ever contacting lsd, so the
 *              earlier "lsd rejects the dictionary" guess was wrong -- the dictionary never left the
 *              process.)
 *
 *   -c         the CONTAINERIZED path, which is what installd drives for Data-volume (user) apps:
 *              -[LSApplicationWorkspace registerContainerizedApplicationWithInstallInfo:operationUUID:
 *                requestContext:saveObserver:registrationError:]
 *              We build the same inputs installd builds (installd:
 *              -[MILaunchServicesOperationManager _onQueue_registerApplicationInfo:...]):
 *                - an ICLBundleRecord (InstalledContentLibrary) describing the bundle,
 *                - wrapped in an LSInstallInfo via -initWithICLBundleRecordsInferringPersonas:,
 *                - an operationUUID = [NSUUID new],
 *                - a requestContext = [LSOperationRequestContext new] with targetUserID = @(uid),
 *                - a saveObserver conforming to <LSOperationSaveObserver> (two methods).
 *              This is the native LaunchServices registration API, called exactly as installd calls it;
 *              it is not a reimplementation of installd and not a client-side gate bypass.
 *
 * The kernel here enforces no code signature to run and AMFI stands in to allow everything, so the only
 * thing that matters for the registering process is the entitlements read from its ad-hoc signature --
 * we sign this with uicache's own entitlement set so the LaunchServices SPI is permitted.
 */
#import <Foundation/Foundation.h>
#import <CoreFoundation/CoreFoundation.h>
#import <dlfcn.h>
#import <stdint.h>
#import <stdio.h>
#import <stdlib.h>
#import <string.h>

/*
 * Diagnostic for the default path: -[LSApplicationWorkspace registerApplication:] only returns YES/NO,
 * discarding the OSStatus _LSRegisterURL (a CoreServices local symbol) returns. To read the real code we
 * call _LSRegisterURL directly, located by its fixed offset from an exported neighbour in the same image,
 * CSIdentityAuthorityGetTypeID: in the 24B119 cache _LSRegisterURL is 0x186e1861c and
 * CSIdentityAuthorityGetTypeID 0x186e97fac, a slide-independent delta of -0x7F990.
 */
#define HS_LSREGISTERURL_DELTA (-0x7F990L)
typedef int (*LSRegisterURL_t)(CFURLRef url, int flags);

static LSRegisterURL_t
hs_find_LSRegisterURL(void)
{
	uintptr_t anchor = (uintptr_t)dlsym(RTLD_DEFAULT, "CSIdentityAuthorityGetTypeID");
	if (anchor == 0) {
		return NULL;
	}
	return (LSRegisterURL_t)(anchor + HS_LSREGISTERURL_DELTA);
}

@interface LSApplicationWorkspace : NSObject
+ (instancetype)defaultWorkspace;
- (BOOL)registerApplication:(NSURL *)url;
- (BOOL)unregisterApplication:(NSURL *)url;
- (BOOL)applicationIsInstalled:(NSString *)bid;
- (BOOL)openApplicationWithBundleID:(NSString *)bid;
- (id)registerContainerizedApplicationWithInstallInfo:(id)info
    operationUUID:(id)uuid
    requestContext:(id)ctx
    saveObserver:(id)obs
    registrationError:(NSError **)err;
- (id)registerContainerizedApplicationWithInfoDictionaries:(id)dicts
    operationUUID:(id)uuid
    requestContext:(id)ctx
    saveObserver:(id)obs
    registrationError:(NSError **)err;
- (BOOL)registerApplicationForRebuildWithInfoDictionaries:(id)dicts
    requestContext:(id)ctx
    registrationError:(NSError **)err;
- (BOOL)registerApplicationForRebuildWithInstallInfo:(id)info
    requestContext:(id)ctx
    registrationError:(NSError **)err;
- (BOOL)unregisterContainerizedApplicationWithBundleIdentifier:(id)bid
    operationUUID:(id)uuid
    unregistrationOperation:(unsigned int)op
    requestContext:(id)ctx
    saveObserver:(id)obs
    unregistrationError:(NSError **)err;
@end

@interface LSOperationRequestContext : NSObject
- (void)setTargetUserID:(NSNumber *)n;
@end

@interface LSApplicationProxy : NSObject
+ (instancetype)applicationProxyForIdentifier:(NSString *)bid;
- (NSString *)localizedName;
- (unsigned long long)applicationType;
- (NSURL *)bundleURL;
- (NSURL *)dataContainerURL;
- (NSURL *)bundleContainerURL;
- (NSString *)installType;
- (id)appState;
- (BOOL)isInstalled;
- (BOOL)isLaunchProhibited;
- (NSArray *)appTags;
@end

/* InstalledContentLibrary.framework -- the modern per-bundle record installd hands LaunchServices. */
@interface ICLBundleRecord : NSObject
@property (copy, nonatomic) NSString *bundleIdentifier;
@property (copy, nonatomic) NSString *bundleVersion;
@property (copy, nonatomic) NSString *bundleShortVersion;
@property (copy, nonatomic) NSURL *bundleURL;
@property (nonatomic) unsigned long long applicationType;
@property (nonatomic) BOOL isContainerized;
@property (copy, nonatomic) NSURL *dataContainerURL;
@property (copy, nonatomic) NSDictionary *entitlements;
@property (nonatomic) unsigned long long codeSignerType;
@property (copy, nonatomic) NSNumber *signatureVersion;
@property (nonatomic) unsigned long long profileValidationType;
@property (nonatomic) unsigned long long compatibilityState;
@property (copy, nonatomic) NSString *teamIdentifier;
@property (copy, nonatomic) NSString *signerIdentity;
+ (id)bundleRecordArrayToInfoDictionaryArray:(id)a;
+ (id)infoDictionaryArrayToBundleRecordArray:(id)a;
- (NSDictionary *)legacyRecordDictionary;
@end

@interface LSInstallInfo : NSObject
- (id)initWithICLBundleRecords:(id)records personasWithAttributes:(id)attrs;
- (id)initWithICLBundleRecordsInferringPersonas:(id)records;
- (NSDictionary *)legacyDictionaryForBundleIdentifier:(id)bid;
- (BOOL)hasInfoForBundleIdentifier:(id)bid;
- (id)appOrPlaceholderRecord;
@end

@protocol LSOperationSaveObserver <NSObject>
- (void)operationWithUUIDWasSaved:(id)uuid;
- (void)operationWithUUID:(id)uuid didFailToSaveWithError:(id)err;
@end

@interface HSSaveObserver : NSObject <LSOperationSaveObserver>
@end
@implementation HSSaveObserver
- (void)operationWithUUIDWasSaved:(id)uuid
{
	fprintf(stderr, "hsreg:   saveObserver: operation %s SAVED\n",
	    [[uuid description] UTF8String]);
}
- (void)operationWithUUID:(id)uuid didFailToSaveWithError:(id)err
{
	fprintf(stderr, "hsreg:   saveObserver: operation %s FAILED TO SAVE: %s\n",
	    [[uuid description] UTF8String], [[err description] UTF8String]);
}
@end

static void
hs_describe_err(const char *label, id result, NSError *err)
{
	fprintf(stderr, "hsreg:   %s result=%s\n", label,
	    result ? [[result description] UTF8String] : "(nil)");
	if (err != nil) {
		fprintf(stderr, "hsreg:   %s error: domain=%s code=%ld %s\n", label,
		    [[err domain] UTF8String], (long)[err code],
		    [[err localizedDescription] UTF8String]);
		NSDictionary *ui = [err userInfo];
		if (ui != nil && [ui count] > 0) {
			fprintf(stderr, "hsreg:   %s userInfo=%s\n", label,
			    [[ui description] UTF8String]);
		}
	}
}

/*
 * Containerized registration. Builds an ICLBundleRecord for the bundle at appPath and registers it
 * through the LaunchServices containerized API. Returns 0 on success.
 */
static int
hs_register_containerized(LSApplicationWorkspace *ws, NSString *appPath,
    unsigned long long appType, BOOL containerized, NSString *dataContainer,
    unsigned int uid, const char *method)
{
	NSString *plistPath = [appPath stringByAppendingPathComponent:@"Info.plist"];
	NSDictionary *info = [NSDictionary dictionaryWithContentsOfFile:plistPath];
	if (info == nil) {
		fprintf(stderr, "hsreg: cannot read %s\n", [plistPath UTF8String]);
		return 3;
	}
	NSString *bid = info[@"CFBundleIdentifier"];
	if (bid == nil) {
		fprintf(stderr, "hsreg: Info.plist has no CFBundleIdentifier\n");
		return 3;
	}

	/* ICLAppRecord : ICLPlaceholderRecord : ICLBundleRecord. appOrPlaceholderRecord (and lsd's
	 * result registrant) only accept records that isKindOfClass:ICLPlaceholderRecord, so the record
	 * must be an app record, not a plain ICLBundleRecord. */
	if (NSClassFromString(@"ICLAppRecord") == Nil) {
		if (dlopen("/System/Library/PrivateFrameworks/InstalledContentLibrary.framework/"
		    "InstalledContentLibrary", RTLD_NOW) == NULL) {
			fprintf(stderr, "hsreg: dlopen InstalledContentLibrary failed: %s\n", dlerror());
		}
	}
	Class baseCls = NSClassFromString(@"ICLBundleRecord");   /* for the +converter class methods */
	Class recCls = NSClassFromString(@"ICLAppRecord");
	if (recCls == Nil || baseCls == Nil) {
		fprintf(stderr, "hsreg: ICLAppRecord/ICLBundleRecord unavailable\n");
		return 3;
	}
	ICLBundleRecord *rec = [[recCls alloc] init];
	rec.bundleIdentifier = bid;
	rec.bundleURL = [NSURL fileURLWithPath:appPath isDirectory:YES];
	rec.bundleVersion = info[@"CFBundleVersion"] ?: @"1.0";
	rec.bundleShortVersion = info[@"CFBundleShortVersionString"] ?: rec.bundleVersion;
	rec.applicationType = appType;
	rec.isContainerized = containerized;
	if (dataContainer != nil) {
		rec.dataContainerURL = [NSURL fileURLWithPath:dataContainer isDirectory:YES];
	}
	/* ICLPlaceholderRecord fields (set via KVC to avoid declaring the whole subclass): the bundle
	 * container is the .app's parent directory; mark it installed/deletable like a user app. */
	@try {
		[rec setValue:[[NSURL fileURLWithPath:appPath isDirectory:YES] URLByDeletingLastPathComponent]
		    forKey:@"bundleContainerURL"];
		[rec setValue:@(1) forKey:@"isDeletable"];
	} @catch (NSException *e) {
		fprintf(stderr, "hsreg: KVC set warning: %s\n", [[e reason] UTF8String]);
	}

	fprintf(stderr, "hsreg: record bid=%s url=%s appType=%llu containerized=%d dataContainer=%s\n",
	    [bid UTF8String], [appPath UTF8String], appType, (int)containerized,
	    dataContainer ? [dataContainer UTF8String] : "(none)");

	/* requestContext + operationUUID + saveObserver, as installd builds them. */
	Class ctxCls = NSClassFromString(@"LSOperationRequestContext");
	LSOperationRequestContext *ctx = ctxCls ? [[ctxCls alloc] init] : nil;
	[ctx setTargetUserID:@(uid)];
	id opUUID = [NSUUID UUID];
	HSSaveObserver *obs = [[HSSaveObserver alloc] init];

	NSError *err = nil;
	id result = nil;

	if (strcmp(method, "rebuild") == 0) {
		/* DB-rebuild path: register directly from the legacy info-dictionaries, no MI result. */
		NSArray *dicts = [recCls bundleRecordArrayToInfoDictionaryArray:@[ rec ]];
		fprintf(stderr, "hsreg: infoDictionaries=%s\n", [[dicts description] UTF8String]);
		BOOL ok = [ws registerApplicationForRebuildWithInfoDictionaries:dicts
		    requestContext:ctx registrationError:&err];
		fprintf(stderr, "hsreg:   registerApplicationForRebuildWithInfoDictionaries: -> %d\n", (int)ok);
		result = ok ? @"YES" : nil;
		hs_describe_err("registerApplicationForRebuildWithInfoDictionaries:", result, err);
		return (ok && err == nil) ? 0 : 1;
	} else if (strcmp(method, "rebuild-ii") == 0) {
		Class iiCls = NSClassFromString(@"LSInstallInfo");
		LSInstallInfo *ii = [[iiCls alloc] initWithICLBundleRecordsInferringPersonas:@[ rec ]];
		BOOL ok = [ws registerApplicationForRebuildWithInstallInfo:ii
		    requestContext:ctx registrationError:&err];
		fprintf(stderr, "hsreg:   registerApplicationForRebuildWithInstallInfo: -> %d\n", (int)ok);
		result = ok ? @"YES" : nil;
		hs_describe_err("registerApplicationForRebuildWithInstallInfo:", result, err);
		return (ok && err == nil) ? 0 : 1;
	} else if (strcmp(method, "infodicts") == 0) {
		/* Convert the record to the legacy info-dictionaries form and use that variant. */
		NSArray *dicts = [recCls bundleRecordArrayToInfoDictionaryArray:@[ rec ]];
		fprintf(stderr, "hsreg: infoDictionaries=%s\n", [[dicts description] UTF8String]);
		result = [ws registerContainerizedApplicationWithInfoDictionaries:dicts
		    operationUUID:opUUID requestContext:ctx saveObserver:obs registrationError:&err];
		hs_describe_err("registerContainerizedApplicationWithInfoDictionaries:", result, err);
	} else {
		/* Default: wrap the record in an LSInstallInfo and use the InstallInfo variant. */
		Class iiCls = NSClassFromString(@"LSInstallInfo");
		if (iiCls == Nil) {
			fprintf(stderr, "hsreg: LSInstallInfo unavailable\n");
			return 3;
		}
		LSInstallInfo *ii = nil;
		/* _bundleRecords ivar is an NSDictionary keyed by bundleID; try that shape first. */
		if (strcmp(method, "array") == 0) {
			ii = [[iiCls alloc] initWithICLBundleRecordsInferringPersonas:@[ rec ]];
		} else {
			ii = [[iiCls alloc] initWithICLBundleRecordsInferringPersonas:@{ bid : rec }];
		}
		if (ii == nil) {
			fprintf(stderr, "hsreg: LSInstallInfo init returned nil\n");
			return 3;
		}
		fprintf(stderr, "hsreg: LSInstallInfo hasInfoForBundleIdentifier:%s -> %d\n",
		    [bid UTF8String], (int)[ii hasInfoForBundleIdentifier:bid]);
		fprintf(stderr, "hsreg: appOrPlaceholderRecord=%s\n",
		    [[[ii appOrPlaceholderRecord] description] UTF8String]);
		NSDictionary *legacy = [ii legacyDictionaryForBundleIdentifier:bid];
		fprintf(stderr, "hsreg: legacyDictionaryForBundleIdentifier keys=%s\n",
		    [[[legacy allKeys] description] UTF8String]);
		result = [ws registerContainerizedApplicationWithInstallInfo:ii
		    operationUUID:opUUID requestContext:ctx saveObserver:obs registrationError:&err];
		hs_describe_err("registerContainerizedApplicationWithInstallInfo:", result, err);
	}

	/* The result is an LSRecordPromise resolved asynchronously; lsd calls the saveObserver back over
	 * XPC. Spin the runloop so that completes (and the observer stays alive) before we exit. */
	fprintf(stderr, "hsreg: waiting for async save/observer...\n");
	[[NSRunLoop currentRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:4.0]];

	BOOL installed = [ws applicationIsInstalled:bid];
	fprintf(stderr, "hsreg: applicationIsInstalled:%s -> %s\n",
	    [bid UTF8String], installed ? "YES" : "NO");

	return (err == nil && installed) ? 0 : 1;
}

/*
 * The bundle container, from the container manager as installd gets it (-[MIInstaller ...
 * appBundleContainerWithIdentifier:createIfNeeded:created:error:]). containermanagerd owns everything in
 * /private/var/containers: a directory made there by hand, without its metadata and records, is gone at
 * the next boot (a sideloaded app vanished across a restart that way), while one it made is kept.
 */
@interface MCMContainer : NSObject
+ (id)containerWithIdentifier:(id)identifier createIfNecessary:(BOOL)create existed:(BOOL *)existed error:(NSError **)err;
+ (id)containerWithIdentifier:(id)identifier error:(NSError **)err;
- (NSURL *)url;
- (id)destroyContainerWithCompletion:(void (^)(id))completion;
@end

static Class
hs_mcm_class(NSString *name)
{
	if (NSClassFromString(name) == Nil) {
		dlopen("/System/Library/PrivateFrameworks/MobileContainerManager.framework/MobileContainerManager", RTLD_NOW);
	}
	return NSClassFromString(name);
}

/* -B: the bundle container's path on stdout ("CONTAINER <path> <existed>"), made if there is none */
static int
hs_bundle_container(NSString *bid)
{
	Class cls = hs_mcm_class(@"MCMAppContainer");
	BOOL existed = NO;
	NSError *err = nil;
	MCMContainer *c = [cls containerWithIdentifier:bid createIfNecessary:YES existed:&existed error:&err];

	if (c == nil || [c url] == nil) {
		fprintf(stderr, "hsreg: no bundle container for %s: %s\n", [bid UTF8String],
		    err ? [[err description] UTF8String] : "(no error)");
		return 1;
	}
	printf("CONTAINER\t%s\t%d\n", [[[c url] path] UTF8String], (int)existed);
	fflush(stdout);
	return 0;
}

/* destroy the container manager's container of one class for bid, if there is one */
static void
hs_destroy_container(NSString *clsName, NSString *bid)
{
	Class cls = hs_mcm_class(clsName);
	NSError *err = nil;
	MCMContainer *c = [cls containerWithIdentifier:bid error:&err];
	__block int done = 0;

	if (c == nil) {
		fprintf(stderr, "hsreg: %s %s: none\n", [clsName UTF8String], [bid UTF8String]);
		return;
	}
	NSString *path = [[c url] path];
	[c destroyContainerWithCompletion:^(id e) {
		done = 1;
		if (e != nil) {
			fprintf(stderr, "hsreg: %s destroy: %s\n", [clsName UTF8String], [[e description] UTF8String]);
		}
	}];
	for (int i = 0; i < 50 && !done; i++) {
		[[NSRunLoop currentRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.1]];
	}
	fprintf(stderr, "hsreg: %s %s destroyed (%s): %s\n", [clsName UTF8String], [bid UTF8String],
	    [path UTF8String], [[NSFileManager defaultManager] fileExistsAtPath:path] ? "STILL THERE" : "gone");
}

/*
 * Containerized unregister, as installd's -[MILaunchServicesOperationManager
 * _onQueue_unregisterAppForBundleID:domain:operationType:...] calls it (operation 0: an uninstall),
 * then the app's bundle and data containers go, as an uninstall on iOS takes them.
 */
static int
hs_unregister_containerized(LSApplicationWorkspace *ws, NSString *bid, unsigned int uid)
{
	Class ctxCls = NSClassFromString(@"LSOperationRequestContext");
	LSOperationRequestContext *ctx = ctxCls ? [[ctxCls alloc] init] : nil;
	[ctx setTargetUserID:@(uid)];
	HSSaveObserver *obs = [[HSSaveObserver alloc] init];
	NSError *err = nil;
	BOOL ok = [ws unregisterContainerizedApplicationWithBundleIdentifier:bid operationUUID:[NSUUID UUID]
	    unregistrationOperation:0 requestContext:ctx saveObserver:obs unregistrationError:&err];
	hs_describe_err("unregisterContainerizedApplicationWithBundleIdentifier:", ok ? @"YES" : nil, err);
	[[NSRunLoop currentRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:3.0]];
	BOOL installed = [ws applicationIsInstalled:bid];
	fprintf(stderr, "hsreg: applicationIsInstalled:%s -> %s\n", [bid UTF8String], installed ? "YES" : "NO");
	if (!installed) {
		hs_destroy_container(@"MCMAppContainer", bid);
		hs_destroy_container(@"MCMAppDataContainer", bid);
	}
	return installed ? 1 : 0;
}

/*
 * The user applications' home, as installd keeps it: ROOT/<UUID>/<Name>.app, one bundle container each,
 * on the data volume (/private/var/containers/Bundle/Application). -L lists every bundle there with
 * whether LaunchServices has it; -A also registers each one it does not have -- what a rebuilt database
 * (a new system, a reset LaunchServices store) leaves out, since no installd here remembers them.
 * List lines on stdout, tab separated: APP <installed 0|1> <bundle id> <version> <name> <path>.
 */
static int
hs_scan(LSApplicationWorkspace *ws, NSString *root, int repair, unsigned int uid)
{
	NSFileManager *fm = [NSFileManager defaultManager];
	NSArray *containers = [fm contentsOfDirectoryAtPath:root error:NULL];
	int rc = 0, found = 0, fixed = 0;

	for (NSString *c in [containers sortedArrayUsingSelector:@selector(compare:)]) {
		NSString *cdir = [root stringByAppendingPathComponent:c];
		for (NSString *e in [fm contentsOfDirectoryAtPath:cdir error:NULL]) {
			if (![[e pathExtension] isEqualToString:@"app"]) {
				continue;
			}
			NSString *app = [cdir stringByAppendingPathComponent:e];
			NSDictionary *info = [NSDictionary dictionaryWithContentsOfFile:
			    [app stringByAppendingPathComponent:@"Info.plist"]];
			NSString *bid = info[@"CFBundleIdentifier"];
			if (bid == nil) {
				continue;
			}
			NSString *name = info[@"CFBundleDisplayName"] ?: info[@"CFBundleName"] ?:
			    [e stringByDeletingPathExtension];
			NSString *ver = info[@"CFBundleShortVersionString"] ?: info[@"CFBundleVersion"] ?: @"";
			BOOL installed = [ws applicationIsInstalled:bid];
			found++;
			if (!installed && repair) {
				fprintf(stderr, "hsreg: %s not registered: registering %s\n", [bid UTF8String], [app UTF8String]);
				if (hs_register_containerized(ws, app, 0, YES, nil, uid, "array") == 0) {
					installed = YES;
					fixed++;
				} else {
					rc = 1;
				}
			}
			printf("APP\t%d\t%s\t%s\t%s\t%s\n", (int)installed, [bid UTF8String], [ver UTF8String],
			    [name UTF8String], [app UTF8String]);
		}
	}
	fflush(stdout);
	fprintf(stderr, "hsreg: %d applications in %s%s", found, [root UTF8String], repair ? "" : "\n");
	if (repair) {
		fprintf(stderr, ", %d registered now\n", fixed);
	}
	return rc;
}

int
main(int argc, char **argv)
{
	@autoreleasepool {
		/* -L [root] / -A [root]: list / repair the user applications (see hs_scan) */
		if (argc >= 2 && (strcmp(argv[1], "-L") == 0 || strcmp(argv[1], "-A") == 0)) {
			NSString *root = argc >= 3 ? [NSString stringWithUTF8String:argv[2]] :
			    @"/private/var/containers/Bundle/Application";
			return hs_scan([NSClassFromString(@"LSApplicationWorkspace") defaultWorkspace], root,
			    strcmp(argv[1], "-A") == 0, 501);
		}

		/* -B <bundleid>: the app's bundle container, from the container manager */
		if (argc >= 3 && strcmp(argv[1], "-B") == 0) {
			return hs_bundle_container([NSString stringWithUTF8String:argv[2]]);
		}

		/* -X <bundleid>: uninstall a containerized (user) application */
		if (argc >= 3 && strcmp(argv[1], "-X") == 0) {
			return hs_unregister_containerized([NSClassFromString(@"LSApplicationWorkspace") defaultWorkspace],
			    [NSString stringWithUTF8String:argv[2]], 501);
		}

		/* -Q <bundleid>: dump the LSApplicationProxy state for an app (why FrontBoard may refuse it). */
		if (argc >= 3 && strcmp(argv[1], "-Q") == 0) {
			NSString *bid = [NSString stringWithUTF8String:argv[2]];
			Class pxCls = NSClassFromString(@"LSApplicationProxy");
			LSApplicationProxy *p = [pxCls applicationProxyForIdentifier:bid];
			if (p == nil) {
				fprintf(stderr, "hsreg: no proxy for %s\n", argv[2]);
				return 1;
			}
			fprintf(stderr, "hsreg: proxy %s:\n  localizedName=%s\n  applicationType=%llu\n"
			    "  installType=%s\n  isInstalled=%d  isLaunchProhibited=%d\n"
			    "  bundleURL=%s\n  bundleContainerURL=%s\n  dataContainerURL=%s\n  appState=%s\n  appTags=%s\n",
			    argv[2], [[p localizedName] UTF8String], [p applicationType],
			    [[p installType] UTF8String], (int)[p isInstalled], (int)[p isLaunchProhibited],
			    [[[p bundleURL] path] UTF8String], [[[p bundleContainerURL] path] UTF8String],
			    [[[p dataContainerURL] path] UTF8String], [[[p appState] description] UTF8String],
			    [[[p appTags] description] UTF8String]);
			return 0;
		}

		/* -O <bundleid>: ask LaunchServices to launch the app, print the result. */
		if (argc >= 3 && strcmp(argv[1], "-O") == 0) {
			NSString *bid = [NSString stringWithUTF8String:argv[2]];
			LSApplicationWorkspace *ws = [NSClassFromString(@"LSApplicationWorkspace") defaultWorkspace];
			BOOL ok = [ws openApplicationWithBundleID:bid];
			fprintf(stderr, "hsreg: openApplicationWithBundleID:%s -> %s\n", argv[2], ok ? "YES" : "NO");
			return ok ? 0 : 1;
		}

		int unregister = 0, containerized_mode = 0, argi = 1;
		unsigned long long appType = 0;
		BOOL isContainerized = YES;
		unsigned int uid = 501;
		const char *method = "array"; /* array | dict | infodicts | rebuild | rebuild-ii */
		NSString *dataContainer = nil;

		while (argi < argc && argv[argi][0] == '-') {
			if (strcmp(argv[argi], "-u") == 0) {
				unregister = 1;
			} else if (strcmp(argv[argi], "-c") == 0) {
				containerized_mode = 1;
			} else if (strcmp(argv[argi], "-t") == 0 && argi + 1 < argc) {
				appType = strtoull(argv[++argi], NULL, 0);
			} else if (strcmp(argv[argi], "-U") == 0 && argi + 1 < argc) {
				uid = (unsigned int)strtoul(argv[++argi], NULL, 0);
			} else if (strcmp(argv[argi], "-n") == 0) {
				isContainerized = NO;
			} else if (strcmp(argv[argi], "-m") == 0 && argi + 1 < argc) {
				method = argv[++argi];
			} else if (strcmp(argv[argi], "-D") == 0 && argi + 1 < argc) {
				dataContainer = [NSString stringWithUTF8String:argv[++argi]];
			} else {
				fprintf(stderr, "hsreg: unknown option %s\n", argv[argi]);
				return 2;
			}
			argi++;
		}

		if (argi >= argc) {
			fprintf(stderr,
			    "usage: hsreg [-u] /Applications/App.app [more.app ...]\n"
			    "       hsreg -c [-t appType] [-U uid] [-n] [-m dict|array|infodicts] [-D dataContainerPath] /path/App.app\n"
			    "  default: register (or -u unregister) via -[LSApplicationWorkspace registerApplication:]\n"
			    "  -c: containerized register via registerContainerizedApplicationWithInstallInfo:\n"
			    "      -t appType (default 0)  -U uid (default 501)  -n not-containerized  -D dataContainerURL\n"
			    "       hsreg -L|-A [root]   list | register-missing user apps in root/<UUID>/*.app\n"
			    "                            (default /private/var/containers/Bundle/Application)\n"
			    "       hsreg -B bundleid    the app's bundle container (made by the container manager)\n"
			    "       hsreg -X bundleid    uninstall a user app: unregister, remove its bundle + data containers\n"
			    "       hsreg -Q bundleid    show LaunchServices' record   hsreg -O bundleid  open it\n");
			return 2;
		}

		Class cls = NSClassFromString(@"LSApplicationWorkspace");
		if (cls == Nil) {
			fprintf(stderr, "hsreg: LSApplicationWorkspace unavailable\n");
			return 3;
		}
		LSApplicationWorkspace *ws = [cls defaultWorkspace];
		if (ws == nil) {
			fprintf(stderr, "hsreg: no defaultWorkspace\n");
			return 3;
		}

		if (containerized_mode) {
			int rc = 0;
			for (int i = argi; i < argc; i++) {
				NSString *path = [[NSString stringWithUTF8String:argv[i]]
				    stringByStandardizingPath];
				int r = hs_register_containerized(ws, path, appType,
				    isContainerized, dataContainer, uid, method);
				if (r != 0) {
					rc = r;
				}
			}
			return rc;
		}

		int rc = 0;
		for (int i = argi; i < argc; i++) {
			NSString *path = [[NSString stringWithUTF8String:argv[i]] stringByStandardizingPath];
			NSURL *url = [NSURL fileURLWithPath:path isDirectory:YES];
			BOOL ok;

			if (unregister) {
				ok = [ws unregisterApplication:url];
			} else {
				ok = [ws registerApplication:url];
			}
			fprintf(stderr, "hsreg: %s %s -> %s\n",
			    unregister ? "unregisterApplication:" : "registerApplication:",
			    argv[i], ok ? "YES" : "NO");
			if (!ok) {
				rc = 1;
				if (!unregister) {
					LSRegisterURL_t reg = hs_find_LSRegisterURL();
					if (reg != NULL) {
						int st0 = reg((CFURLRef)url, 0);
						int st1 = reg((CFURLRef)url, 1);
						fprintf(stderr, "hsreg:   _LSRegisterURL(%s,0) OSStatus=%d\n", argv[i], st0);
						fprintf(stderr, "hsreg:   _LSRegisterURL(%s,1) OSStatus=%d\n", argv[i], st1);
					} else {
						fprintf(stderr, "hsreg:   (could not locate _LSRegisterURL)\n");
					}
				}
			}
		}
		return rc;
	}
}
