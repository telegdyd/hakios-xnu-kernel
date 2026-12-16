#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

static id msg0(id obj, const char *s) {
	return ((id (*)(id, SEL))objc_msgSend)(obj, sel_registerName(s));
}
static id msg1(id obj, const char *s, id a) {
	return ((id (*)(id, SEL, id))objc_msgSend)(obj, sel_registerName(s), a);
}
static id msg2(id obj, const char *s, id a, id b) {
	return ((id (*)(id, SEL, id, id))objc_msgSend)(obj, sel_registerName(s), a, b);
}
static void msg1v(id obj, const char *s, id a) {
	((void (*)(id, SEL, id))objc_msgSend)(obj, sel_registerName(s), a);
}
static void msg2v(id obj, const char *s, id a, id b) {
	((void (*)(id, SEL, id, id))objc_msgSend)(obj, sel_registerName(s), a, b);
}
static void msg1b(id obj, const char *s, BOOL b) {
	((void (*)(id, SEL, BOOL))objc_msgSend)(obj, sel_registerName(s), b);
}
static BOOL msg0b(id obj, const char *s) {
	return ((BOOL (*)(id, SEL))objc_msgSend)(obj, sel_registerName(s));
}

static void inspect_store(id store) {
	NSArray *types = @[@"com.apple.account.iTunesStore", @"com.apple.account.idms", @"com.apple.account.AppleIDAuthentication"];
	for (NSString *tid in types) {
		id at = msg1(store, "accountTypeWithAccountTypeIdentifier:", tid);
		NSArray *accts = at ? msg1(store, "accountsWithAccountType:", at) : nil;
		printf("=== %s (count=%lu) ===\n", tid.UTF8String, (unsigned long)accts.count);
		for (id a in accts) {
			NSString *u = msg0(a, "username");
			NSString *ident = msg0(a, "identifier");
			BOOL act = msg0b(a, "isActive");
			BOOL auth = msg0b(a, "isAuthenticated");
			NSDictionary *props = msg0(a, "accountProperties");
			id cred = msg0(a, "credential");
			NSString *pw = cred ? msg0(cred, "password") : nil;
			NSString *tok = cred ? msg0(cred, "token") : nil;
			printf("  id=%s user=%s active=%d auth=%d pw_len=%lu tok_len=%lu keys=%s\n",
			       ident ? ident.UTF8String : "nil",
			       u ? u.UTF8String : "nil",
			       (int)act, (int)auth,
			       (unsigned long)pw.length,
			       (unsigned long)tok.length,
			       props ? [props.allKeys componentsJoinedByString:@","].UTF8String : "nil");
		}
	}
}

int main(int argc, char **argv) {
	@autoreleasepool {
		dlopen("/System/Library/Frameworks/Accounts.framework/Accounts", RTLD_NOW);
		dlopen("/System/Library/PrivateFrameworks/AppleMediaServices.framework/AppleMediaServices", RTLD_NOW);

		Class clsStore = objc_getClass("ACAccountStore");
		Class clsAcct = objc_getClass("ACAccount");
		Class clsCred = objc_getClass("ACAccountCredential");
		if (!clsStore || !clsAcct || !clsCred) {
			fprintf(stderr, "Missing Accounts classes\n");
			return 1;
		}
		id store = nil;
		if ([clsStore respondsToSelector:sel_registerName("ams_sharedAccountStore")]) {
			store = msg0((id)clsStore, "ams_sharedAccountStore");
			printf("Using +[ACAccountStore ams_sharedAccountStore]\n");
		} else {
			store = msg0(msg0((id)clsStore, "alloc"), "init");
			printf("Using [[ACAccountStore alloc] init]\n");
		}

		if (argc >= 3 && strcmp(argv[1], "--sign") == 0) {
			NSData *inData = [NSData dataWithContentsOfFile:[NSString stringWithUTF8String:argv[2]]];
			if (!inData) {
				fprintf(stderr, "Cannot read %s\n", argv[2]);
				return 1;
			}
			NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:[NSURL URLWithString:@"http://127.0.0.1:8099/sign"]];
			req.HTTPMethod = @"POST";
			req.HTTPBody = inData;
			req.timeoutInterval = 15.0;
			dispatch_semaphore_t sem = dispatch_semaphore_create(0);
			__block NSData *sig = nil;
			__block long status = 0;
			NSURLSession *sess = [NSURLSession sessionWithConfiguration:[NSURLSessionConfiguration ephemeralSessionConfiguration]];
			[[sess dataTaskWithRequest:req completionHandler:^(NSData *d, NSURLResponse *r, NSError *e) {
				if ([r isKindOfClass:[NSHTTPURLResponse class]]) status = ((NSHTTPURLResponse *)r).statusCode;
				if (status == 200 && d.length > 0) sig = d;
				dispatch_semaphore_signal(sem);
			}] resume];
			dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 16 * NSEC_PER_SEC));
			[sess finishTasksAndInvalidate];
			if (!sig) {
				fprintf(stderr, "sapd /sign failed status=%ld\n", status);
				return 2;
			}
			printf("%s\n", [sig base64EncodedStringWithOptions:0].UTF8String);
			return 0;
		}

		if (argc < 2 || strcmp(argv[1], "--inspect") == 0) {
			inspect_store(store);
			return 0;
		}

		if (strcmp(argv[1], "--clear") == 0) {
			NSArray *types = @[@"com.apple.account.iTunesStore", @"com.apple.account.idms", @"com.apple.account.AppleIDAuthentication"];
			for (NSString *tid in types) {
				id at = msg1(store, "accountTypeWithAccountTypeIdentifier:", tid);
				NSArray *accts = at ? msg1(store, "accountsWithAccountType:", at) : nil;
				for (id a in accts) {
					NSString *u = msg0(a, "username");
					dispatch_semaphore_t sem = dispatch_semaphore_create(0);
					__block BOOL ok = NO;
					__block NSError *rerr = nil;
					void (^cb)(BOOL, NSError *) = ^(BOOL s, NSError *e) {
						ok = s;
						rerr = e;
						dispatch_semaphore_signal(sem);
					};
					((void (*)(id, SEL, id, id))objc_msgSend)(store, sel_registerName("removeAccount:withCompletionHandler:"), a, cb);
					dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 15 * NSEC_PER_SEC));
					printf("remove %s (%s) ok=%d err=%s\n", tid.UTF8String, u ? u.UTF8String : "nil",
					       (int)ok, rerr ? rerr.localizedDescription.UTF8String : "none");
				}
			}
			inspect_store(store);
			return 0;
		}

		if (strcmp(argv[1], "--seed") == 0 && argc >= 3) {
			NSData *data = [NSData dataWithContentsOfFile:[NSString stringWithUTF8String:argv[2]]];
			if (!data) {
				fprintf(stderr, "Cannot read %s\n", argv[2]);
				return 1;
			}
			NSError *jerr = nil;
			NSDictionary *j = [NSJSONSerialization JSONObjectWithData:data options:0 error:&jerr];
			if (![j isKindOfClass:[NSDictionary class]]) {
				fprintf(stderr, "Bad JSON: %s\n", jerr ? jerr.localizedDescription.UTF8String : "?");
				return 1;
			}

			NSString *email = j[@"email"];
			NSString *xToken = j[@"x_token"];
			NSNumber *dsid = @([j[@"dsid"] longLongValue]);
			NSString *storefront = j[@"storefront"] ?: @"143469-2,29";
			NSString *firstName = j[@"first_name"];
			NSString *lastName = j[@"last_name"];
			NSString *altDSID = j[@"alt_dsid"];

			/* Pull altDSID from existing idms account if not supplied */
			if (!altDSID.length) {
				id idmsType = msg1(store, "accountTypeWithAccountTypeIdentifier:", @"com.apple.account.idms");
				NSArray *idmsAccts = idmsType ? msg1(store, "accountsWithAccountType:", idmsType) : nil;
				for (id a in idmsAccts) {
					NSString *u = msg0(a, "username");
					if (u && [u caseInsensitiveCompare:email] == NSOrderedSame) {
						NSDictionary *p = msg0(a, "accountProperties");
						if (p[@"altDSID"]) altDSID = [p[@"altDSID"] description];
						if (!firstName.length && p[@"firstName"]) firstName = [p[@"firstName"] description];
						if (!lastName.length && p[@"lastName"]) lastName = [p[@"lastName"] description];
					}
				}
			}

			id itunesType = msg1(store, "accountTypeWithAccountTypeIdentifier:", @"com.apple.account.iTunesStore");
			if (!itunesType) {
				fprintf(stderr, "com.apple.account.iTunesStore accountType not found\n");
				return 1;
			}

			/* Reuse existing non-local iTunesStore account for this email if present */
			id acct = nil;
			NSArray *existing = msg1(store, "accountsWithAccountType:", itunesType);
			for (id a in existing) {
				NSString *u = msg0(a, "username");
				if (u && [u caseInsensitiveCompare:email] == NSOrderedSame) {
					acct = a;
					printf("Updating existing iTunesStore account %s\n", [msg0(a, "identifier") UTF8String]);
					break;
				}
			}
			if (!acct) {
				acct = msg1(msg0((id)clsAcct, "alloc"), "initWithAccountType:", itunesType);
				printf("Creating new iTunesStore account for %s\n", email.UTF8String);
			}

			msg1v(acct, "setUsername:", email);
			msg1v(acct, "setAccountDescription:", email);
			msg1b(acct, "setActive:", YES);
			msg1b(acct, "setAuthenticated:", YES);

			/* Set password token in ACAccountCredential */
			id cred = msg1(msg0((id)clsCred, "alloc"), "initWithPassword:", xToken);
			if ([cred respondsToSelector:sel_registerName("setToken:")]) {
				msg1v(cred, "setToken:", xToken);
			}
			msg1v(acct, "setCredential:", cred);

			/* Set AMS / iTunesStore properties */
			msg2v(acct, "setAccountProperty:forKey:", dsid, @"dsid");
			msg2v(acct, "setAccountProperty:forKey:", @NO, @"isLocalAccount");
			if (altDSID.length) {
				msg2v(acct, "setAccountProperty:forKey:", altDSID, @"altDSID");
			}
			if (firstName.length) {
				msg2v(acct, "setAccountProperty:forKey:", firstName, @"firstName");
			}
			if (lastName.length) {
				msg2v(acct, "setAccountProperty:forKey:", lastName, @"lastName");
			}
			if ([acct respondsToSelector:sel_registerName("ams_setDSID:")]) {
				msg1v(acct, "ams_setDSID:", dsid);
			}
			if ([acct respondsToSelector:sel_registerName("ams_setStorefront:")]) {
				msg1v(acct, "ams_setStorefront:", storefront);
			} else {
				msg2v(acct, "setAccountProperty:forKey:", storefront, @"storefront");
			}
			if (altDSID.length && [acct respondsToSelector:sel_registerName("ams_setAltDSID:")]) {
				msg1v(acct, "ams_setAltDSID:", altDSID);
			}
			if ([acct respondsToSelector:sel_registerName("ams_setActive:forMediaType:")]) {
				((void (*)(id, SEL, BOOL, id))objc_msgSend)(acct, sel_registerName("ams_setActive:forMediaType:"), YES, @"com.apple.AppleMediaServices.accountmediatype.production");
			}

			/* Save via ACAccountStore */
			dispatch_semaphore_t sem = dispatch_semaphore_create(0);
			__block BOOL ok = NO;
			__block NSError *saveErr = nil;
			void (^cb)(BOOL, NSError *) = ^(BOOL success, NSError *error) {
				ok = success;
				saveErr = error;
				dispatch_semaphore_signal(sem);
			};
			((void (*)(id, SEL, id, id))objc_msgSend)(store, sel_registerName("saveAccount:withCompletionHandler:"), acct, cb);
			dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 15 * NSEC_PER_SEC));

			printf("saveAccount ok=%d err=%s\n", (int)ok, saveErr ? saveErr.description.UTF8String : "none");
			if (ok) {
				inspect_store(store);
				return 0;
			}
			return 2;
		}
	}
	return 0;
}
