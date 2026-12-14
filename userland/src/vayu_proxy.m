#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <unistd.h>

static NSDictionary *make_proxy_dict(BOOL enable, NSString *host, int port, int socksPort) {
	if (!enable) {
		return @{
			@"HTTPEnable": @0,
			@"HTTPSEnable": @0,
			@"SOCKSEnable": @0
		};
	}
	return @{
		@"HTTPEnable": @1,
		@"HTTPProxy": host,
		@"HTTPPort": @(port),
		@"HTTPSEnable": @1,
		@"HTTPSProxy": host,
		@"HTTPSPort": @(port),
		@"SOCKSEnable": @1,
		@"SOCKSProxy": host,
		@"SOCKSPort": @(socksPort),
		@"ExceptionsList": @[@"*.local", @"169.254/16", @"127.0.0.1", @"localhost"]
	};
}

int main(int argc, char *argv[]) {
	@autoreleasepool {
		setuid(0);
		setgid(0);
		if (argc < 2) {
			fprintf(stderr, "usage: vayu_proxy on [host port socks_port] | off\n");
			return 1;
		}
		BOOL enable = strcmp(argv[1], "on") == 0;
		NSString *host = argc >= 3 ? [NSString stringWithUTF8String:argv[2]] : @"127.0.0.1";
		int port = argc >= 4 ? atoi(argv[3]) : 10809;
		int socks = argc >= 5 ? atoi(argv[4]) : 10808;

		void *sc = dlopen("/System/Library/Frameworks/SystemConfiguration.framework/SystemConfiguration", RTLD_LAZY);
		if (!sc) {
			fprintf(stderr, "dlopen SystemConfiguration failed\n");
			return 2;
		}
		typedef void *(*p_create_t)(CFAllocatorRef, CFStringRef, CFStringRef);
		typedef Boolean (*p_lock_t)(void *, Boolean);
		typedef CFPropertyListRef (*p_get_t)(void *, CFStringRef);
		typedef Boolean (*p_path_set_t)(void *, CFStringRef, CFDictionaryRef);
		typedef Boolean (*p_bool_t)(void *);
		typedef void *(*ds_create_t)(CFAllocatorRef, CFStringRef, void *, void *);
		typedef Boolean (*ds_set_t)(void *, CFStringRef, CFPropertyListRef);

		p_create_t p_create = (p_create_t)dlsym(sc, "SCPreferencesCreate");
		p_lock_t p_lock = (p_lock_t)dlsym(sc, "SCPreferencesLock");
		p_get_t p_get = (p_get_t)dlsym(sc, "SCPreferencesGetValue");
		p_path_set_t p_path_set = (p_path_set_t)dlsym(sc, "SCPreferencesPathSetValue");
		p_bool_t p_commit = (p_bool_t)dlsym(sc, "SCPreferencesCommitChanges");
		p_bool_t p_apply = (p_bool_t)dlsym(sc, "SCPreferencesApplyChanges");
		p_bool_t p_unlock = (p_bool_t)dlsym(sc, "SCPreferencesUnlock");
		ds_create_t ds_create = (ds_create_t)dlsym(sc, "SCDynamicStoreCreate");
		ds_set_t ds_set = (ds_set_t)dlsym(sc, "SCDynamicStoreSetValue");

		NSDictionary *pdict = make_proxy_dict(enable, host, port, socks);
		BOOL committed = NO, applied = NO;
		if (p_create && p_lock && p_get && p_path_set && p_commit && p_apply && p_unlock) {
			void *prefs = p_create(kCFAllocatorDefault, CFSTR("VayuProxy"), NULL);
			if (prefs && p_lock(prefs, true)) {
				NSDictionary *services = (__bridge NSDictionary *)p_get(prefs, CFSTR("NetworkServices"));
				fprintf(stderr, "vayu_proxy: %lu network services\n", (unsigned long)([services isKindOfClass:[NSDictionary class]] ? services.count : 0));
				if ([services isKindOfClass:[NSDictionary class]]) {
					for (NSString *sid in services) {
						NSString *path = [NSString stringWithFormat:@"/NetworkServices/%@/Proxies", sid];
						p_path_set(prefs, (__bridge CFStringRef)path, (__bridge CFDictionaryRef)pdict);
					}
				}
				committed = p_commit(prefs);
				applied = p_apply(prefs);
				p_unlock(prefs);
			}
			if (prefs) CFRelease(prefs);
		}
		if (ds_create && ds_set) {
			void *store = ds_create(kCFAllocatorDefault, CFSTR("VayuProxy"), NULL, NULL);
			if (store) {
				ds_set(store, CFSTR("State:/Network/Global/Proxies"), (__bridge CFDictionaryRef)pdict);
				typedef CFPropertyListRef (*ds_get_t)(void *, CFStringRef);
				ds_get_t ds_get = (ds_get_t)dlsym(sc, "SCDynamicStoreCopyValue");
				CFPropertyListRef back = ds_get ? ds_get(store, CFSTR("State:/Network/Global/Proxies")) : NULL;
				fprintf(stderr, "vayu_proxy: global proxies now %s\n", back ? [[(__bridge NSDictionary *)back description] UTF8String] : "(none)");
				if (back) CFRelease(back);
				CFRelease(store);
			}
		}
		printf("vayu_proxy %s: commit=%d apply=%d\n", enable ? "on" : "off", committed, applied);
		return 0;
	}
}
