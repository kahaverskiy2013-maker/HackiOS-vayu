#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <net/if.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>

typedef const void *(*ds_create_t)(CFAllocatorRef, CFStringRef, void *, void *);
typedef CFPropertyListRef (*ds_copy_t)(const void *, CFStringRef);
typedef Boolean (*ds_set_t)(const void *, CFStringRef, CFPropertyListRef);
typedef Boolean (*ds_rem_t)(const void *, CFStringRef);

static NSString *
read_sysctl_str(const char *name)
{
	char buf[256];
	size_t len = sizeof(buf) - 1;
	if (sysctlbyname(name, buf, &len, NULL, 0) != 0)
		return nil;
	buf[len] = '\0';
	NSString *s = [NSString stringWithUTF8String:buf];
	return [s stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
}

static NSArray<NSString *> *
parse_dns_list(NSString *raw)
{
	NSMutableArray<NSString *> *out = [NSMutableArray array];
	if (raw.length > 0) {
		NSCharacterSet *sep = [NSCharacterSet characterSetWithCharactersInString:@" ,;\t\n"];
		for (NSString *part in [raw componentsSeparatedByCharactersInSet:sep]) {
			if (part.length > 0 && ![part isEqualToString:@"0.0.0.0"])
				[out addObject:part];
		}
	}
	if (out.count == 0) {
		[out addObject:@"1.1.1.1"];
		[out addObject:@"8.8.8.8"];
	}
	return out;
}

static void
write_resolv_conf(NSArray<NSString *> *dns)
{
	NSMutableString *txt = [NSMutableString string];
	for (NSString *ns in dns)
		[txt appendFormat:@"nameserver %@\n", ns];
	[txt writeToFile:@"/var/run/resolv.conf" atomically:YES encoding:NSUTF8StringEncoding error:nil];

	struct stat st;
	if (lstat("/etc/resolv.conf", &st) != 0) {
		symlink("/var/run/resolv.conf", "/etc/resolv.conf");
	} else if (!S_ISLNK(st.st_mode)) {
		[txt writeToFile:@"/etc/resolv.conf" atomically:YES encoding:NSUTF8StringEncoding error:nil];
	}
}

int
main(int argc, char *argv[])
{
	(void)argc;
	(void)argv;
	@autoreleasepool {
		setuid(0);
		setgid(0);

		void *sc = dlopen("/System/Library/Frameworks/SystemConfiguration.framework/SystemConfiguration", RTLD_LAZY);
		if (!sc) {
			fprintf(stderr, "vayu_cell_netd: dlopen SystemConfiguration failed\n");
			return 1;
		}
		ds_create_t ds_create = (ds_create_t)dlsym(sc, "SCDynamicStoreCreate");
		ds_copy_t ds_copy = (ds_copy_t)dlsym(sc, "SCDynamicStoreCopyValue");
		ds_set_t ds_set = (ds_set_t)dlsym(sc, "SCDynamicStoreSetValue");
		ds_rem_t ds_rem = (ds_rem_t)dlsym(sc, "SCDynamicStoreRemoveValue");
		if (!ds_create || !ds_copy || !ds_set || !ds_rem) {
			fprintf(stderr, "vayu_cell_netd: missing SCDynamicStore symbols\n");
			return 1;
		}
		const void *store = ds_create(kCFAllocatorDefault, CFSTR("vayu_cell_netd"), NULL, NULL);
		if (!store) {
			fprintf(stderr, "vayu_cell_netd: SCDynamicStoreCreate failed\n");
			return 1;
		}

		NSString *lastKey = nil;
		BOOL published = NO;

		for (;;) {
			@autoreleasepool {
				NSString *ip = read_sysctl_str("kern.vayu.cellular_ip");
				NSString *gw = read_sysctl_str("kern.vayu.cellular_gateway");
				NSString *mask = read_sysctl_str("kern.vayu.cellular_netmask");
				NSString *dnsRaw = read_sysctl_str("kern.vayu.cellular_dns");

				BOOL cellReady = (if_nametoindex("en1") != 0 &&
				    ip.length > 0 && gw.length > 0 &&
				    ![ip isEqualToString:@"0.0.0.0"] &&
				    ![gw isEqualToString:@"0.0.0.0"]);
				if (mask.length == 0 || [mask isEqualToString:@"0.0.0.0"])
					mask = @"255.255.255.255";

				NSDictionary *en0Link = CFBridgingRelease(
				    ds_copy(store, CFSTR("State:/Network/Interface/en0/Link")));
				NSDictionary *globalV4 = CFBridgingRelease(
				    ds_copy(store, CFSTR("State:/Network/Global/IPv4")));
				BOOL wifiActive = ([en0Link isKindOfClass:[NSDictionary class]] &&
				    [en0Link[@"Active"] intValue] != 0 &&
				    [globalV4 isKindOfClass:[NSDictionary class]] &&
				    [globalV4[@"PrimaryInterface"] isEqual:@"en0"]);

				if (cellReady && !wifiActive) {
					NSArray<NSString *> *dns = parse_dns_list(dnsRaw);
					NSString *curKey = [NSString stringWithFormat:@"%@|%@|%@|%@",
					    ip, gw, mask, [dns componentsJoinedByString:@","]];
					BOOL storeNeedsUpdate = (!published ||
					    ![curKey isEqualToString:lastKey] ||
					    ![globalV4 isKindOfClass:[NSDictionary class]] ||
					    ![globalV4[@"PrimaryService"] isEqual:@"VAYU-CELLULAR-EN1"]);

					if (storeNeedsUpdate) {
						NSDictionary *linkDict = @{ @"Active": @YES };
						NSDictionary *ifV4 = @{
							@"Addresses": @[ip],
							@"DestAddresses": @[gw],
							@"SubnetMasks": @[mask],
						};
						NSDictionary *svcV4 = @{
							@"Addresses": @[ip],
							@"DestAddresses": @[gw],
							@"SubnetMasks": @[mask],
							@"Router": gw,
							@"InterfaceName": @"en1",
							@"ConfigMethod": @"Automatic",
						};
						NSDictionary *dnsDict = @{ @"ServerAddresses": dns };
						NSDictionary *globV4 = @{
							@"PrimaryInterface": @"en1",
							@"PrimaryService": @"VAYU-CELLULAR-EN1",
							@"Router": gw,
						};

						ds_set(store, CFSTR("State:/Network/Interface/en1/Link"),
						    (__bridge CFDictionaryRef)linkDict);
						ds_set(store, CFSTR("State:/Network/Interface/en1/IPv4"),
						    (__bridge CFDictionaryRef)ifV4);
						ds_set(store, CFSTR("State:/Network/Service/VAYU-CELLULAR-EN1/IPv4"),
						    (__bridge CFDictionaryRef)svcV4);
						ds_set(store, CFSTR("State:/Network/Service/VAYU-CELLULAR-EN1/DNS"),
						    (__bridge CFDictionaryRef)dnsDict);
						ds_set(store, CFSTR("State:/Network/Global/IPv4"),
						    (__bridge CFDictionaryRef)globV4);
						ds_set(store, CFSTR("State:/Network/Global/DNS"),
						    (__bridge CFDictionaryRef)dnsDict);
						write_resolv_conf(dns);

						fprintf(stderr, "vayu_cell_netd: published en1 (%s gw %s mask %s dns %s) to SCDynamicStore & resolv.conf\n",
						    ip.UTF8String, gw.UTF8String, mask.UTF8String,
						    [dns componentsJoinedByString:@","].UTF8String);
						lastKey = curKey;
						published = YES;
					}
				} else if (published) {
					ds_rem(store, CFSTR("State:/Network/Service/VAYU-CELLULAR-EN1/IPv4"));
					ds_rem(store, CFSTR("State:/Network/Service/VAYU-CELLULAR-EN1/DNS"));
					if ([globalV4 isKindOfClass:[NSDictionary class]] &&
					    [globalV4[@"PrimaryService"] isEqual:@"VAYU-CELLULAR-EN1"]) {
						ds_rem(store, CFSTR("State:/Network/Global/IPv4"));
						ds_rem(store, CFSTR("State:/Network/Global/DNS"));
					}
					fprintf(stderr, "vayu_cell_netd: cleared en1 SCDynamicStore override (cellReady=%d wifiActive=%d)\n",
					    cellReady, wifiActive);
					lastKey = nil;
					published = NO;
				}
			}
			sleep(2);
		}
	}
	return 0;
}
