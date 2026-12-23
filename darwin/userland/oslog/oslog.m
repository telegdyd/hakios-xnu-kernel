/*
 * oslog [PREDICATE]: the system's log as it is written, every process's, from logd's live stream -- what `log stream`
 * is on a Mac (LoggingSupport's OSLogEventLiveStore / OSLogEventLiveStream). The processes whose standard error goes
 * nowhere -- XPC services, application extensions -- can be heard only this way: OS_ACTIVITY_DT_MODE puts a
 * program's log on its stderr, and a service's stderr is /dev/null.
 *
 * PREDICATE is an NSPredicate over the events, as `log stream --predicate` takes it:
 *   oslog 'process == "PhotosReliveWidget"'
 *   oslog 'eventMessage CONTAINS "exception"'
 * One line per event: time, process[pid], type, subsystem:category, message.
 *
 * oslog --since SECONDS [PREDICATE]: what the log store kept of the last SECONDS, then it ends -- what `log show` is on
 * a Mac (OSLogEventStore / OSLogEventStream). The store keeps default, error and fault events only: info and debug are
 * in the live stream alone. For what happened before anyone was listening.
 *
 * oslog --boot: from the start of the run (a line of rc.jobs), for what happens once, as the system comes up, and is
 * gone by the time anyone can log in: with boot-arg oslog=NAME[,NAME...] the events of the processes whose name
 * contains one of the NAMEs go to /private/var/tmp/oslog-boot.txt; without the boot-arg it does nothing.
 */
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <sys/sysctl.h>

/* (the private framework is opened at run time: the SDK has nothing to link it with) */
@protocol OSLogEventLiveStore
+ (id)liveLocalStore;
- (void)prepareWithCompletionHandler:(void (^)(id source, NSError *error))handler;
@end
@protocol OSLogEventProxy
@property (readonly) NSString *composedMessage;
@property (readonly) NSString *process;
@property (readonly) int processIdentifier;
@property (readonly) NSString *subsystem;
@property (readonly) NSString *category;
@property (readonly) NSDate *date;
@property (readonly) unsigned char logType;
@property (readonly) unsigned long long senderImageOffset;
@property (readonly) NSString *sender;
@property (readonly) id decomposedMessage;
@end
@protocol OSLogEventDecomposedMessage
@property (readonly) unsigned long long placeholderCount;
- (id)argumentAtIndex:(unsigned long long)index;
@end
@protocol OSLogEventMessageArgument
@property (readonly) id objectRepresentation;
@end
@protocol OSLogEventStore
+ (id)localStore;
- (void)prepareWithCompletionHandler:(void (^)(id source, NSError *error))handler;
@end
@protocol OSLogEventStoredStream
- (instancetype)initWithSource:(id)source;
- (void)setEventHandler:(void (^)(id<OSLogEventProxy> event))handler;
- (void)setInvalidationHandler:(void (^)(void *stream, unsigned long reason, void *position))handler;
- (void)setFilterPredicate:(NSPredicate *)predicate;
- (void)setFlags:(unsigned long long)flags;
- (void)activateStreamFromDate:(NSDate *)date;
@end
@protocol OSLogEventLiveStream
- (instancetype)initWithLiveSource:(id)source;
- (void)setEventHandler:(void (^)(id<OSLogEventProxy> event))handler;
- (void)setInvalidationHandler:(void (^)(int reason, id info))handler;
- (void)setFilterPredicate:(NSPredicate *)predicate;
- (void)setFlags:(unsigned long long)flags;
- (void)activate;
@end

static const char *
type_name(unsigned char t)
{
	switch (t) {
	case 0x00: return "default";
	case 0x01: return "info";
	case 0x02: return "debug";
	case 0x10: return "error";
	case 0x11: return "fault";
	default: return "-";
	}
}

/* --boot: the predicate the boot-arg oslog=NAME[,NAME...] asks for, or nil (no boot-arg) */
static NSPredicate *
boot_predicate(void)
{
	char args[1024] = "";
	size_t size = sizeof(args) - 1;
	NSMutableArray *terms = [NSMutableArray array];

	if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) != 0) {
		return nil;
	}
	for (NSString *word in [@(args) componentsSeparatedByString:@" "]) {
		if ([word hasPrefix:@"oslog="]) {
			for (NSString *name in [[word substringFromIndex:6] componentsSeparatedByString:@","]) {
				if (name.length != 0) {
					[terms addObject:[NSPredicate predicateWithFormat:@"process CONTAINS %@", name]];
				}
			}
		}
	}
	return terms.count != 0 ? [NSCompoundPredicate orPredicateWithSubpredicates:terms] : nil;
}

/*
 * A line of the shared cache's has no text here (its format strings are in a file the system does not have): "<compose
 * failure [shared UUID]>". Where it was written (an offset into the shared cache) and what it was given are known all the same.
 */
static NSString *
uncomposed(id<OSLogEventProxy> e)
{
	NSMutableString *line = [NSMutableString string];

	@try {
		[line appendFormat:@" at %@+0x%llx:", e.sender.lastPathComponent, e.senderImageOffset];
		id<OSLogEventDecomposedMessage> parts = e.decomposedMessage;

		for (unsigned long long i = 0; i < parts.placeholderCount; i++) {
			[line appendFormat:@" [%@]", [(id<OSLogEventMessageArgument>)[parts argumentAtIndex:i] objectRepresentation]];
		}
	} @catch (NSException *x) {
		[line appendFormat:@" (%@)", x.reason];
	}
	return line;
}

int
main(int argc, char **argv)
{
	@autoreleasepool {
		NSPredicate *predicate = nil;
		NSDateFormatter *clock = [NSDateFormatter new];
		double since = -1;

		if (argc > 1 && strcmp(argv[1], "--boot") == 0) {
			predicate = boot_predicate();
			if (predicate == nil) {
				return 0;
			}
			if (freopen("/private/var/tmp/oslog-boot.txt", "a", stdout) == NULL) {
				return 1;
			}
		} else if (argc > 1) {
			int at = 1;
			if (strcmp(argv[1], "--since") == 0) {
				if (argc < 3 || (since = atof(argv[2])) <= 0) {
					fprintf(stderr, "oslog: --since SECONDS [PREDICATE]\n");
					return 2;
				}
				at = 3;
			}
			@try {
				predicate = at < argc ? [NSPredicate predicateWithFormat:@(argv[at])] : nil;
			} @catch (NSException *e) {
				fprintf(stderr, "oslog: not a predicate: %s\n", e.reason.UTF8String);
				return 2;
			}
		}
		if (dlopen("/System/Library/PrivateFrameworks/LoggingSupport.framework/LoggingSupport", RTLD_NOW) == NULL) {
			fprintf(stderr, "oslog: %s\n", dlerror());
			return 1;
		}
		clock.dateFormat = @"HH:mm:ss.SSS";
		setvbuf(stdout, NULL, _IOLBF, 0);
		void (^print)(id<OSLogEventProxy>) = ^(id<OSLogEventProxy> e) {
			const bool text = ![e.composedMessage hasPrefix:@"<compose failure"];

			printf("%s %s[%d] %s %s:%s %s%s\n", [clock stringFromDate:e.date].UTF8String, e.process.UTF8String ?: "?",
			    e.processIdentifier, type_name(e.logType), e.subsystem.UTF8String ?: "", e.category.UTF8String ?: "",
			    e.composedMessage.UTF8String ?: "", text ? "" : uncomposed(e).UTF8String);
		};
		if (since > 0) {
			[[(Class<OSLogEventStore>)NSClassFromString(@"OSLogEventStore") localStore]
			    prepareWithCompletionHandler:^(id source, NSError *error) {
				if (source == nil) {
					fprintf(stderr, "oslog: no log store: %s\n", error.description.UTF8String);
					exit(1);
				}
				id<OSLogEventStoredStream> stream = [[NSClassFromString(@"OSLogEventStream") alloc] initWithSource:source];

				[stream setFlags:0x3];
				if (predicate != nil) {
					[stream setFilterPredicate:predicate];
				}
				[stream setEventHandler:print];
				/* (the end of the store: out at once, as the stream's own threads still run) */
				[stream setInvalidationHandler:^(void *s, unsigned long reason, void *position) {
					fflush(stdout);
					_exit(0);
				}];
				[stream activateStreamFromDate:[NSDate dateWithTimeIntervalSinceNow:-since]];
				(void)CFBridgingRetain(stream);
			}];
			dispatch_main();
		}
		[[(Class<OSLogEventLiveStore>)NSClassFromString(@"OSLogEventLiveStore") liveLocalStore]
		    prepareWithCompletionHandler:^(id source, NSError *error) {
			if (source == nil) {
				fprintf(stderr, "oslog: no live source: %s\n", error.description.UTF8String);
				exit(1);
			}
			id<OSLogEventLiveStream> stream = [[NSClassFromString(@"OSLogEventLiveStream") alloc] initWithLiveSource:source];

			/* (info and debug too: 0x1 | 0x2, as `log stream --level debug`) */
			[stream setFlags:0x3];
			if (predicate != nil) {
				[stream setFilterPredicate:predicate];
			}
			[stream setEventHandler:print];
			[stream setInvalidationHandler:^(int reason, id info) {
				fprintf(stderr, "oslog: the stream ended (%d)\n", reason);
				exit(0);
			}];
			[stream activate];
			(void)CFBridgingRetain(stream);
		}];
		dispatch_main();
	}
}
