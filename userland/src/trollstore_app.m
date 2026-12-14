#import <UIKit/UIKit.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <mach-o/fat.h>
#include <mach-o/loader.h>
#include <objc/message.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <zlib.h>

extern char **environ;

static NSString *const kAppsDir = @"/var/jb/Applications";

static uint16_t
rd16(const uint8_t *p)
{
	return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t
rd32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint32_t
rd32_be(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static int run_cmd(const char *path, char *const argv[]);

static NSDictionary *
extract_macho_entitlements(NSString *binPath)
{
	NSData *data = [NSData dataWithContentsOfFile:binPath];
	if (!data || data.length < 32) {
		return nil;
	}
	const uint8_t *buf = (const uint8_t *)data.bytes;
	size_t len = data.length;
	size_t sliceOff = 0, sliceLen = len;
	uint32_t bemagic = rd32_be(buf);
	if (bemagic == FAT_MAGIC) {
		uint32_t nfat = rd32_be(buf + 4);
		for (uint32_t i = 0; i < nfat && 8 + (i + 1) * 20 <= len; i++) {
			const uint8_t *fa = buf + 8 + i * 20;
			uint32_t cputype = rd32_be(fa);
			uint32_t foff = rd32_be(fa + 8);
			uint32_t fsize = rd32_be(fa + 12);
			if (cputype == CPU_TYPE_ARM64 && (size_t)foff + fsize <= len) {
				sliceOff = foff;
				sliceLen = fsize;
				break;
			}
		}
	}
	if (sliceOff + 32 > len || rd32(buf + sliceOff) != MH_MAGIC_64) {
		return nil;
	}
	uint32_t ncmds = rd32(buf + sliceOff + 16);
	uint32_t sizeofcmds = rd32(buf + sliceOff + 20);
	if (32u + sizeofcmds > sliceLen) {
		return nil;
	}
	uint32_t off = 32;
	for (uint32_t i = 0; i < ncmds && off + 8 <= 32u + sizeofcmds; i++) {
		uint32_t cmd = rd32(buf + sliceOff + off);
		uint32_t cmdsize = rd32(buf + sliceOff + off + 4);
		if (cmdsize < 8 || off + cmdsize > 32u + sizeofcmds) {
			break;
		}
		if (cmd == LC_CODE_SIGNATURE && cmdsize >= 16) {
			uint32_t csOff = rd32(buf + sliceOff + off + 8);
			uint32_t csSize = rd32(buf + sliceOff + off + 12);
			if (csSize < 12 || (size_t)csOff + csSize > sliceLen) {
				break;
			}
			const uint8_t *sb = buf + sliceOff + csOff;
			if (rd32_be(sb) != 0xfade0cc0u) {
				break;
			}
			uint32_t sbLen = rd32_be(sb + 4);
			uint32_t cnt = rd32_be(sb + 8);
			if (sbLen > csSize || cnt > 64 || 12 + cnt * 8u > sbLen) {
				break;
			}
			for (uint32_t s = 0; s < cnt; s++) {
				uint32_t slot = rd32_be(sb + 12 + s * 8);
				uint32_t soff = rd32_be(sb + 12 + s * 8 + 4);
				if (slot == 5u && soff + 8 <= sbLen &&
				    rd32_be(sb + soff) == 0xfade7171u) {
					uint32_t blen = rd32_be(sb + soff + 4);
					if (blen > 8 && soff + blen <= sbLen) {
						NSData *xml = [NSData dataWithBytes:sb + soff + 8 length:blen - 8];
						id obj = [NSPropertyListSerialization propertyListWithData:xml
						                                                     options:NSPropertyListImmutable
						                                                      format:NULL
						                                                       error:nil];
						if ([obj isKindOfClass:[NSDictionary class]]) {
							return obj;
						}
					}
				}
			}
			break;
		}
		off += cmdsize;
	}
	return nil;
}

static void
add_unique_strings(NSMutableArray<NSString *> *dst, id src)
{
	if (![src isKindOfClass:[NSArray class]]) {
		return;
	}
	for (id item in (NSArray *)src) {
		if ([item isKindOfClass:[NSString class]] && ![dst containsObject:item]) {
			[dst addObject:item];
		}
	}
}

static NSString *
extract_team_id(NSDictionary *ents)
{
	NSString *tid = ents[@"com.apple.developer.team-identifier"];
	if ([tid isKindOfClass:[NSString class]] && tid.length > 0) {
		return tid;
	}
	NSString *aid = ents[@"application-identifier"];
	if ([aid isKindOfClass:[NSString class]]) {
		NSRange dot = [aid rangeOfString:@"."];
		if (dot.location != NSNotFound && dot.location > 0) {
			return [aid substringToIndex:dot.location];
		}
	}
	return @"VAYU000001";
}

static NSMutableDictionary *
build_entitlements_for_bundle(NSString *bundlePath, NSString *execPath, NSString *bundleID,
                              NSString *teamID, NSArray<NSString *> *sharedAppGroups,
                              BOOL forceNE)
{
	NSMutableDictionary *ents = [NSMutableDictionary dictionary];
	NSString *xcentPath = [bundlePath stringByAppendingPathComponent:@"archived-expanded-entitlements.xcent"];
	NSDictionary *xcent = [NSDictionary dictionaryWithContentsOfFile:xcentPath];
	if ([xcent isKindOfClass:[NSDictionary class]]) {
		[ents addEntriesFromDictionary:xcent];
	}
	NSDictionary *embedded = extract_macho_entitlements(execPath);
	if ([embedded isKindOfClass:[NSDictionary class]]) {
		[ents addEntriesFromDictionary:embedded];
	}

	NSString *useTeam = teamID.length > 0 ? teamID : extract_team_id(ents);
	NSString *appID = [NSString stringWithFormat:@"%@.%@", useTeam, bundleID];
	ents[@"application-identifier"] = appID;
	ents[@"com.apple.developer.team-identifier"] = useTeam;
	ents[@"get-task-allow"] = @YES;

	NSMutableArray<NSString *> *kcGroups = [NSMutableArray array];
	add_unique_strings(kcGroups, ents[@"keychain-access-groups"]);
	if (![kcGroups containsObject:appID]) {
		[kcGroups addObject:appID];
	}
	NSString *wildcardKC = [NSString stringWithFormat:@"%@.*", useTeam];
	if (![kcGroups containsObject:wildcardKC]) {
		[kcGroups addObject:wildcardKC];
	}
	ents[@"keychain-access-groups"] = kcGroups;

	NSMutableArray<NSString *> *appGroups = [NSMutableArray array];
	add_unique_strings(appGroups, ents[@"com.apple.security.application-groups"]);
	add_unique_strings(appGroups, sharedAppGroups);
	if (forceNE && appGroups.count == 0) {
		[appGroups addObject:[NSString stringWithFormat:@"group.%@", bundleID]];
	}
	if (appGroups.count > 0) {
		ents[@"com.apple.security.application-groups"] = appGroups;
	}

	if (forceNE || ents[@"com.apple.developer.networking.networkextension"] != nil) {
		NSMutableArray<NSString *> *ne = [NSMutableArray array];
		add_unique_strings(ne, ents[@"com.apple.developer.networking.networkextension"]);
		for (NSString *cap in @[@"packet-tunnel-provider", @"app-proxy-provider", @"content-filter-provider", @"dns-proxy"]) {
			if (![ne containsObject:cap]) {
				[ne addObject:cap];
			}
		}
		ents[@"com.apple.developer.networking.networkextension"] = ne;
	}
	return ents;
}

static void
sign_binary_with_entitlements(NSString *binPath, NSString *bundleID, NSString *teamID, NSDictionary *ents)
{
	if (!binPath.length || access(binPath.fileSystemRepresentation, F_OK) != 0) {
		return;
	}
	chmod(binPath.fileSystemRepresentation, 0755);
	if (access("/redwood/bin/vayu_sign", X_OK) != 0) {
		return;
	}
	NSString *tmpPlist = nil;
	if (ents != nil) {
		NSData *xml = [NSPropertyListSerialization dataWithPropertyList:ents
		                                                         format:NSPropertyListXMLFormat_v1_0
		                                                        options:0
		                                                          error:nil];
		if (xml) {
			tmpPlist = [NSTemporaryDirectory() stringByAppendingPathComponent:
			    [NSString stringWithFormat:@"vayu_ent_%d_%u.plist", (int)getpid(), arc4random()]];
			if (![xml writeToFile:tmpPlist atomically:NO]) {
				tmpPlist = nil;
			}
		}
	}
	NSMutableArray<NSString *> *args = [NSMutableArray arrayWithObject:@"/redwood/bin/vayu_sign"];
	if (tmpPlist) {
		[args addObject:@"-S"];
		[args addObject:tmpPlist];
	}
	if (bundleID.length > 0) {
		[args addObject:@"-i"];
		[args addObject:bundleID];
	}
	if (teamID.length > 0) {
		[args addObject:@"-t"];
		[args addObject:teamID];
	}
	[args addObject:binPath];

	char *cargv[16];
	NSUInteger n = MIN(args.count, (NSUInteger)15);
	for (NSUInteger i = 0; i < n; i++) {
		cargv[i] = (char *)args[i].UTF8String;
	}
	cargv[n] = NULL;
	run_cmd("/redwood/bin/vayu_sign", cargv);
	if (tmpPlist) {
		unlink(tmpPlist.fileSystemRepresentation);
	}
}

static void
sign_and_fix_app_bundle(NSString *appPath)
{
	NSFileManager *fm = [NSFileManager defaultManager];
	NSDictionary *appInfo = [NSDictionary dictionaryWithContentsOfFile:
	    [appPath stringByAppendingPathComponent:@"Info.plist"]];
	NSString *appBundleID = appInfo[@"CFBundleIdentifier"] ?: [appPath.lastPathComponent stringByDeletingPathExtension];
	NSString *appExecName = appInfo[@"CFBundleExecutable"];
	NSString *appExecPath = appExecName.length ? [appPath stringByAppendingPathComponent:appExecName] : nil;

	NSDictionary *appEmbedded = appExecPath ? extract_macho_entitlements(appExecPath) : nil;
	NSDictionary *appXcent = [NSDictionary dictionaryWithContentsOfFile:
	    [appPath stringByAppendingPathComponent:@"archived-expanded-entitlements.xcent"]];
	NSString *teamID = appEmbedded ? extract_team_id(appEmbedded) :
	    (appXcent ? extract_team_id(appXcent) : @"VAYU000001");

	BOOL hasNEPlugin = NO;
	NSMutableArray<NSString *> *sharedGroups = [NSMutableArray array];
	add_unique_strings(sharedGroups, appEmbedded[@"com.apple.security.application-groups"]);
	add_unique_strings(sharedGroups, appXcent[@"com.apple.security.application-groups"]);

	NSMutableArray<NSDictionary *> *appexList = [NSMutableArray array];
	for (NSString *subDirName in @[@"PlugIns", @"Extensions"]) {
		NSString *subDir = [appPath stringByAppendingPathComponent:subDirName];
		for (NSString *item in [fm contentsOfDirectoryAtPath:subDir error:nil]) {
			if (![item hasSuffix:@".appex"]) {
				continue;
			}
			NSString *appexPath = [subDir stringByAppendingPathComponent:item];
			NSDictionary *pInfo = [NSDictionary dictionaryWithContentsOfFile:
			    [appexPath stringByAppendingPathComponent:@"Info.plist"]];
			NSString *pExec = pInfo[@"CFBundleExecutable"];
			NSString *pID = pInfo[@"CFBundleIdentifier"] ?: [item stringByDeletingPathExtension];
			NSString *pExecPath = pExec.length ? [appexPath stringByAppendingPathComponent:pExec] : nil;
			NSDictionary *nsExt = [pInfo[@"NSExtension"] isKindOfClass:[NSDictionary class]] ? pInfo[@"NSExtension"] : nil;
			NSString *extPoint = [nsExt[@"NSExtensionPointIdentifier"] isKindOfClass:[NSString class]] ?
			    nsExt[@"NSExtensionPointIdentifier"] : @"";
			BOOL isNE = [extPoint hasPrefix:@"com.apple.networkextension"];
			if (isNE) {
				hasNEPlugin = YES;
			}
			if (pExecPath) {
				NSDictionary *pEmb = extract_macho_entitlements(pExecPath);
				NSDictionary *pXc = [NSDictionary dictionaryWithContentsOfFile:
				    [appexPath stringByAppendingPathComponent:@"archived-expanded-entitlements.xcent"]];
				add_unique_strings(sharedGroups, pEmb[@"com.apple.security.application-groups"]);
				add_unique_strings(sharedGroups, pXc[@"com.apple.security.application-groups"]);
				[appexList addObject:@{
					@"path": appexPath,
					@"exec": pExecPath,
					@"id": pID,
					@"ne": @(isNE),
				}];
			}
		}
	}

	if (hasNEPlugin && sharedGroups.count == 0) {
		[sharedGroups addObject:[NSString stringWithFormat:@"group.%@", appBundleID]];
	}

	/* Ensure Frameworks and embedded dylibs are executable without altering their Mach-O. */
	NSDirectoryEnumerator *en = [fm enumeratorAtPath:appPath];
	NSString *rel;
	while ((rel = [en nextObject]) != nil) {
		NSString *full = [appPath stringByAppendingPathComponent:rel];
		if ([rel hasSuffix:@".dylib"]) {
			chmod(full.fileSystemRepresentation, 0755);
		} else if ([rel hasSuffix:@".framework"]) {
			NSDictionary *fwInfo = [NSDictionary dictionaryWithContentsOfFile:
			    [full stringByAppendingPathComponent:@"Info.plist"]];
			NSString *fwExec = fwInfo[@"CFBundleExecutable"] ?: [rel.lastPathComponent stringByDeletingPathExtension];
			NSString *fwBin = [full stringByAppendingPathComponent:fwExec];
			if (access(fwBin.fileSystemRepresentation, F_OK) == 0) {
				chmod(fwBin.fileSystemRepresentation, 0755);
			}
		}
	}

	/* Sign every .appex extension with merged entitlements + 0755 executable permissions. */
	for (NSDictionary *item in appexList) {
		BOOL isNE = [item[@"ne"] boolValue];
		NSMutableDictionary *pEnts = build_entitlements_for_bundle(
		    item[@"path"], item[@"exec"], item[@"id"], teamID, sharedGroups, isNE);
		if (isNE) {
			NSMutableArray<NSString *> *kc = [NSMutableArray array];
			add_unique_strings(kc, pEnts[@"keychain-access-groups"]);
			NSString *mainKC = [NSString stringWithFormat:@"%@.%@", teamID, appBundleID];
			if (![kc containsObject:mainKC]) {
				[kc addObject:mainKC];
			}
			pEnts[@"keychain-access-groups"] = kc;
		}
		sign_binary_with_entitlements(item[@"exec"], item[@"id"], teamID, pEnts);
	}

	/* Sign main application executable last. */
	if (appExecPath) {
		NSMutableDictionary *mainEnts = build_entitlements_for_bundle(
		    appPath, appExecPath, appBundleID, teamID, sharedGroups, hasNEPlugin);
		sign_binary_with_entitlements(appExecPath, appBundleID, teamID, mainEnts);
	}
}

static int
run_cmd(const char *path, char *const argv[])
{
	pid_t pid = 0;
	int status = 0;
	int rc = posix_spawn(&pid, path, NULL, NULL, argv, environ);
	if (rc != 0) {
		return -rc;
	}
	if (waitpid(pid, &status, 0) < 0) {
		return -1;
	}
	return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static void
mkdir_p(const char *path)
{
	char buf[1024];
	size_t len = strlen(path);
	if (len == 0 || len >= sizeof(buf)) {
		return;
	}
	memcpy(buf, path, len + 1);
	for (char *p = buf + 1; *p; p++) {
		if (*p == '/') {
			*p = '\0';
			mkdir(buf, 0755);
			*p = '/';
		}
	}
	mkdir(buf, 0755);
}

static BOOL
extract_ipa(NSString *ipaPath, NSString **outAppPath, NSString **outAppName, NSString **outError)
{
	NSData *data = [NSData dataWithContentsOfFile:ipaPath];
	if (!data || data.length < 22) {
		*outError = @"Failed to read IPA file.";
		return NO;
	}
	const uint8_t *bytes = (const uint8_t *)data.bytes;
	size_t len = data.length;

	/* Locate End of Central Directory (0x06054b50) */
	size_t maxBack = len > 65557 ? 65557 : len;
	ssize_t eocdOff = -1;
	for (size_t i = 22; i <= maxBack; i++) {
		size_t pos = len - i;
		if (rd32(bytes + pos) == 0x06054b50u) {
			uint16_t commentLen = rd16(bytes + pos + 20);
			if (pos + 22 + commentLen == len) {
				eocdOff = (ssize_t)pos;
				break;
			}
		}
	}
	if (eocdOff < 0) {
		*outError = @"Invalid ZIP/IPA archive (EOCD not found).";
		return NO;
	}

	uint16_t totalEntries = rd16(bytes + eocdOff + 10);
	uint32_t cdSize = rd32(bytes + eocdOff + 12);
	uint32_t cdOffset = rd32(bytes + eocdOff + 16);
	if ((uint64_t)cdOffset + cdSize > len) {
		*outError = @"Corrupt IPA central directory.";
		return NO;
	}

	NSString *detectedBundleDir = nil;
	size_t cur = cdOffset;
	for (uint16_t idx = 0; idx < totalEntries && cur + 46 <= (size_t)cdOffset + cdSize; idx++) {
		if (rd32(bytes + cur) != 0x02014b50u) {
			break;
		}
		uint16_t method = rd16(bytes + cur + 10);
		uint32_t compSize = rd32(bytes + cur + 20);
		uint32_t uncompSize = rd32(bytes + cur + 24);
		uint16_t nameLen = rd16(bytes + cur + 28);
		uint16_t extraLen = rd16(bytes + cur + 30);
		uint16_t commentLen = rd16(bytes + cur + 32);
		uint32_t extAttr = rd32(bytes + cur + 38);
		uint32_t localOff = rd32(bytes + cur + 42);

		if (cur + 46 + nameLen > len) {
			break;
		}
		NSString *entryName = [[NSString alloc] initWithBytes:bytes + cur + 46
		                                               length:nameLen
		                                             encoding:NSUTF8StringEncoding];
		cur += 46 + nameLen + extraLen + commentLen;
		if (!entryName || [entryName containsString:@".."]) {
			continue;
		}

		/* Expect Payload/<Something>.app/... */
		if (![entryName hasPrefix:@"Payload/"]) {
			continue;
		}
		NSString *rel = [entryName substringFromIndex:8]; /* after "Payload/" */
		NSRange slash = [rel rangeOfString:@"/"];
		NSString *topDir = slash.location == NSNotFound ? rel : [rel substringToIndex:slash.location];
		if (![topDir hasSuffix:@".app"]) {
			continue;
		}
		if (!detectedBundleDir) {
			detectedBundleDir = topDir;
			NSString *targetRoot = [kAppsDir stringByAppendingPathComponent:topDir];
			[[NSFileManager defaultManager] removeItemAtPath:targetRoot error:nil];
			mkdir_p(targetRoot.fileSystemRepresentation);
			if (access(targetRoot.fileSystemRepresentation, W_OK) != 0) {
				*outError = [NSString stringWithFormat:@"Cannot write to %@ (%s)", targetRoot, strerror(errno)];
				return NO;
			}
		}
		if (![topDir isEqualToString:detectedBundleDir]) {
			continue;
		}

		NSString *destPath = [kAppsDir stringByAppendingPathComponent:rel];
		if ([entryName hasSuffix:@"/"]) {
			mkdir_p(destPath.fileSystemRepresentation);
			continue;
		}

		if ((uint64_t)localOff + 30 > len || rd32(bytes + localOff) != 0x04034b50u) {
			continue;
		}
		uint16_t lhNameLen = rd16(bytes + localOff + 26);
		uint16_t lhExtraLen = rd16(bytes + localOff + 28);
		size_t dataOff = (size_t)localOff + 30 + lhNameLen + lhExtraLen;
		if (dataOff + compSize > len) {
			*outError = @"Truncated file inside IPA.";
			return NO;
		}

		NSString *parentDir = [destPath stringByDeletingLastPathComponent];
		mkdir_p(parentDir.fileSystemRepresentation);

		const uint8_t *src = bytes + dataOff;
		NSMutableData *outBuf = nil;
		if (method == 0) {
			outBuf = [NSMutableData dataWithBytes:src length:compSize];
		} else if (method == 8) {
			outBuf = [NSMutableData dataWithLength:uncompSize > 0 ? uncompSize : 1];
			z_stream zs;
			memset(&zs, 0, sizeof(zs));
			zs.next_in = (Bytef *)src;
			zs.avail_in = compSize;
			zs.next_out = (Bytef *)outBuf.mutableBytes;
			zs.avail_out = (uInt)outBuf.length;
			if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) {
				*outError = @"zlib init failed.";
				return NO;
			}
			int zr = Z_OK;
			while (zr == Z_OK) {
				if (zs.avail_out == 0) {
					size_t oldLen = outBuf.length;
					[outBuf setLength:oldLen * 2 + 4096];
					zs.next_out = (Bytef *)outBuf.mutableBytes + oldLen;
					zs.avail_out = (uInt)(outBuf.length - oldLen);
				}
				zr = inflate(&zs, Z_NO_FLUSH);
			}
			inflateEnd(&zs);
			if (zr != Z_STREAM_END) {
				*outError = @"Decompression error in IPA.";
				return NO;
			}
			[outBuf setLength:zs.total_out];
		} else {
			continue;
		}

		if (![outBuf writeToFile:destPath atomically:NO]) {
			*outError = [NSString stringWithFormat:@"Failed writing %@ (%s)", destPath, strerror(errno)];
			return NO;
		}
		mode_t mode = (mode_t)((extAttr >> 16) & 0777);
		if (mode == 0) {
			mode = 0644;
		}
		if ([destPath hasSuffix:@".dylib"] || [destPath containsString:@".framework/"]) {
			mode |= 0755;
		}
		chmod(destPath.fileSystemRepresentation, mode);
	}

	if (!detectedBundleDir) {
		*outError = @"No .app bundle found inside Payload/.";
		return NO;
	}

	NSString *appPath = [kAppsDir stringByAppendingPathComponent:detectedBundleDir];
	NSString *plistPath = [appPath stringByAppendingPathComponent:@"Info.plist"];
	NSDictionary *info = [NSDictionary dictionaryWithContentsOfFile:plistPath];
	NSString *execName = info[@"CFBundleExecutable"];
	if (execName.length > 0) {
		NSString *execPath = [appPath stringByAppendingPathComponent:execName];
		chmod(execPath.fileSystemRepresentation, 0755);
	}

	sign_and_fix_app_bundle(appPath);

	char *uicacheArgs[] = {
		(char *)"/var/jb/usr/bin/uicache",
		(char *)"-p",
		(char *)appPath.fileSystemRepresentation,
		NULL
	};
	run_cmd("/var/jb/usr/bin/uicache", uicacheArgs);

	*outAppPath = appPath;
	*outAppName = info[@"CFBundleDisplayName"] ?: info[@"CFBundleName"] ?: [detectedBundleDir stringByDeletingPathExtension];
	return YES;
}

@interface TSFileBrowserViewController : UITableViewController
@property (nonatomic, copy) NSString *directoryPath;
@property (nonatomic, copy) void (^onPick)(NSURL *url);
@property (nonatomic, strong) NSMutableArray<NSString *> *dirs;
@property (nonatomic, strong) NSMutableArray<NSString *> *files;
@end

@implementation TSFileBrowserViewController

- (instancetype)initWithPath:(NSString *)path onPick:(void (^)(NSURL *))onPick
{
	if ((self = [super initWithStyle:UITableViewStyleInsetGrouped])) {
		_directoryPath = [path copy];
		_onPick = [onPick copy];
	}
	return self;
}

- (void)viewDidLoad
{
	[super viewDidLoad];
	self.title = [self.directoryPath lastPathComponent] ?: @"/";
	self.navigationItem.rightBarButtonItem = [[UIBarButtonItem alloc]
	    initWithBarButtonSystemItem:UIBarButtonSystemItemCancel
	                         target:self
	                         action:@selector(cancelTapped)];
	UIBarButtonItem *dlBtn = [[UIBarButtonItem alloc]
	    initWithTitle:@"Downloads"
	            style:UIBarButtonItemStylePlain
	           target:self
	           action:@selector(goDownloads)];
	UIBarButtonItem *upBtn = [[UIBarButtonItem alloc]
	    initWithTitle:@"Up"
	            style:UIBarButtonItemStylePlain
	           target:self
	           action:@selector(goUp)];
	if ([self.directoryPath isEqualToString:@"/"]) {
		self.navigationItem.leftBarButtonItems = @[dlBtn];
	} else {
		self.navigationItem.leftBarButtonItems = @[upBtn, dlBtn];
	}
	[self reloadDirectory];
}

- (void)reloadDirectory
{
	self.dirs = [NSMutableArray array];
	self.files = [NSMutableArray array];
	NSFileManager *fm = [NSFileManager defaultManager];
	NSArray<NSString *> *items = [fm contentsOfDirectoryAtPath:self.directoryPath error:nil];
	for (NSString *name in items) {
		if ([name hasPrefix:@"."]) {
			continue;
		}
		NSString *full = [self.directoryPath stringByAppendingPathComponent:name];
		BOOL isDir = NO;
		if ([fm fileExistsAtPath:full isDirectory:&isDir] && isDir) {
			[self.dirs addObject:name];
		} else {
			[self.files addObject:name];
		}
	}
	[self.dirs sortUsingSelector:@selector(localizedCaseInsensitiveCompare:)];
	[self.files sortUsingSelector:@selector(localizedCaseInsensitiveCompare:)];
	[self.tableView reloadData];
}

- (void)cancelTapped
{
	[self dismissViewControllerAnimated:YES completion:nil];
}

- (void)goUp
{
	NSString *parent = [self.directoryPath stringByDeletingLastPathComponent];
	if (parent.length == 0) {
		parent = @"/";
	}
	self.directoryPath = parent;
	self.title = [parent isEqualToString:@"/"] ? @"/" : [parent lastPathComponent];
	[self reloadDirectory];
}

- (void)goDownloads
{
	NSFileManager *fm = [NSFileManager defaultManager];
	NSString *dl = @"/var/mobile/Downloads";
	self.directoryPath = [fm fileExistsAtPath:dl] ? dl : @"/var/mobile";
	self.title = [self.directoryPath lastPathComponent];
	[self reloadDirectory];
}

- (NSInteger)numberOfSectionsInTableView:(UITableView *)tableView
{
	return 2;
}

- (NSInteger)tableView:(UITableView *)tableView numberOfRowsInSection:(NSInteger)section
{
	return section == 0 ? (NSInteger)self.dirs.count : (NSInteger)self.files.count;
}

- (NSString *)tableView:(UITableView *)tableView titleForHeaderInSection:(NSInteger)section
{
	if (section == 0) {
		return self.dirs.count ? @"Folders" : nil;
	}
	return self.files.count ? self.directoryPath : @"No files";
}

- (UITableViewCell *)tableView:(UITableView *)tableView cellForRowAtIndexPath:(NSIndexPath *)indexPath
{
	UITableViewCell *cell = [tableView dequeueReusableCellWithIdentifier:@"file"];
	if (!cell) {
		cell = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleSubtitle reuseIdentifier:@"file"];
	}
	if (indexPath.section == 0) {
		NSString *name = self.dirs[(NSUInteger)indexPath.row];
		cell.textLabel.text = name;
		cell.detailTextLabel.text = @"Folder";
		cell.imageView.image = [UIImage systemImageNamed:@"folder.fill"];
		cell.accessoryType = UITableViewCellAccessoryDisclosureIndicator;
	} else {
		NSString *name = self.files[(NSUInteger)indexPath.row];
		NSString *full = [self.directoryPath stringByAppendingPathComponent:name];
		NSDictionary *attrs = [[NSFileManager defaultManager] attributesOfItemAtPath:full error:nil];
		unsigned long long sz = [attrs fileSize];
		NSString *szStr = sz >= (1024ULL * 1024ULL)
		    ? [NSString stringWithFormat:@"%.1f MB", (double)sz / (1024.0 * 1024.0)]
		    : [NSString stringWithFormat:@"%llu KB", (sz + 1023ULL) / 1024ULL];
		cell.textLabel.text = name;
		cell.detailTextLabel.text = szStr;
		BOOL isIPA = [[name pathExtension].lowercaseString isEqualToString:@"ipa"] ||
		             [[name pathExtension].lowercaseString isEqualToString:@"tipa"];
		cell.imageView.image = [UIImage systemImageNamed:isIPA ? @"shippingbox.fill" : @"doc.fill"];
		cell.accessoryType = UITableViewCellAccessoryNone;
	}
	return cell;
}

- (void)tableView:(UITableView *)tableView didSelectRowAtIndexPath:(NSIndexPath *)indexPath
{
	[tableView deselectRowAtIndexPath:indexPath animated:YES];
	if (indexPath.section == 0) {
		NSString *name = self.dirs[(NSUInteger)indexPath.row];
		NSString *next = [self.directoryPath stringByAppendingPathComponent:name];
		TSFileBrowserViewController *sub = [[TSFileBrowserViewController alloc] initWithPath:next onPick:self.onPick];
		[self.navigationController pushViewController:sub animated:YES];
		return;
	}
	NSString *name = self.files[(NSUInteger)indexPath.row];
	NSString *full = [self.directoryPath stringByAppendingPathComponent:name];
	void (^cb)(NSURL *) = self.onPick;
	[self dismissViewControllerAnimated:YES completion:^{
		if (cb) {
			cb([NSURL fileURLWithPath:full]);
		}
	}];
}

@end

@interface TSAppEntry : NSObject
@property (nonatomic, copy) NSString *name;
@property (nonatomic, copy) NSString *bundleID;
@property (nonatomic, copy) NSString *version;
@property (nonatomic, copy) NSString *path;
@property (nonatomic, strong) UIImage *icon;
@end

@implementation TSAppEntry
@end

@interface TSAppsViewController : UITableViewController <UIDocumentPickerDelegate>
@property (nonatomic, strong) NSMutableArray<TSAppEntry *> *apps;
- (void)installIPAFromURL:(NSURL *)url;
- (void)installIPAFromRemoteURL:(NSURL *)remoteURL;
- (void)handleIncomingURL:(NSURL *)url;
@end

@implementation TSAppsViewController

- (void)viewDidLoad
{
	[super viewDidLoad];
	self.title = @"Apps";
	self.navigationController.navigationBar.prefersLargeTitles = YES;
	self.tableView.rowHeight = 68;
	self.navigationItem.rightBarButtonItem = [[UIBarButtonItem alloc]
	    initWithBarButtonSystemItem:UIBarButtonSystemItemAdd
	                         target:self
	                         action:@selector(pickIPA)];
	self.refreshControl = [[UIRefreshControl alloc] init];
	[self.refreshControl addTarget:self action:@selector(reloadApps) forControlEvents:UIControlEventValueChanged];
	[self reloadApps];
}

- (void)reloadApps
{
	self.apps = [NSMutableArray array];
	NSFileManager *fm = [NSFileManager defaultManager];
	NSArray<NSString *> *items = [fm contentsOfDirectoryAtPath:kAppsDir error:nil];
	for (NSString *item in items) {
		if (![item hasSuffix:@".app"]) {
			continue;
		}
		NSString *appPath = [kAppsDir stringByAppendingPathComponent:item];
		NSDictionary *info = [NSDictionary dictionaryWithContentsOfFile:[appPath stringByAppendingPathComponent:@"Info.plist"]];
		TSAppEntry *entry = [[TSAppEntry alloc] init];
		entry.path = appPath;
		entry.name = info[@"CFBundleDisplayName"] ?: info[@"CFBundleName"] ?: [item stringByDeletingPathExtension];
		entry.bundleID = info[@"CFBundleIdentifier"] ?: @"unknown.bundle";
		entry.version = info[@"CFBundleShortVersionString"] ?: @"1.0";
		[self.apps addObject:entry];
	}
	[self.apps sortUsingComparator:^NSComparisonResult(TSAppEntry *a, TSAppEntry *b) {
		return [a.name localizedCaseInsensitiveCompare:b.name];
	}];
	[self.tableView reloadData];
	[self.refreshControl endRefreshing];
}

- (void)pickIPA
{
	UIAlertController *sheet = [UIAlertController alertControllerWithTitle:@"Install IPA"
	                                                               message:@"Choose installation source"
	                                                        preferredStyle:UIAlertControllerStyleActionSheet];
	[sheet addAction:[UIAlertAction actionWithTitle:@"Install from URL" style:UIAlertActionStyleDefault handler:^(UIAlertAction *a) {
		[self promptForURL];
	}]];
	[sheet addAction:[UIAlertAction actionWithTitle:@"Pick IPA File" style:UIAlertActionStyleDefault handler:^(UIAlertAction *a) {
		NSFileManager *fm = [NSFileManager defaultManager];
		NSString *startDir = [fm fileExistsAtPath:@"/var/mobile/Downloads"] ? @"/var/mobile/Downloads" : @"/var/mobile";
		__weak TSAppsViewController *weakSelf = self;
		TSFileBrowserViewController *browser = [[TSFileBrowserViewController alloc] initWithPath:startDir onPick:^(NSURL *url) {
			[weakSelf installIPAFromURL:url];
		}];
		UINavigationController *nav = [[UINavigationController alloc] initWithRootViewController:browser];
		[self presentViewController:nav animated:YES completion:nil];
	}]];
	[sheet addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:nil]];
	[self presentViewController:sheet animated:YES completion:nil];
}

- (void)promptForURL
{
	UIAlertController *alert = [UIAlertController alertControllerWithTitle:@"Install from URL"
	                                                               message:@"Enter direct HTTP/HTTPS URL to .ipa"
	                                                        preferredStyle:UIAlertControllerStyleAlert];
	[alert addTextFieldWithConfigurationHandler:^(UITextField *tf) {
		tf.placeholder = @"http://172.20.10.6:8888/Telegram-9.0.24102.ipa";
		tf.keyboardType = UIKeyboardTypeURL;
		tf.autocapitalizationType = UITextAutocapitalizationTypeNone;
		tf.autocorrectionType = UITextAutocorrectionTypeNo;
	}];
	[alert addAction:[UIAlertAction actionWithTitle:@"Install" style:UIAlertActionStyleDefault handler:^(UIAlertAction *a) {
		NSString *text = [alert.textFields.firstObject.text stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
		NSURL *u = [NSURL URLWithString:text];
		if (u && ([[u.scheme lowercaseString] isEqualToString:@"http"] || [[u.scheme lowercaseString] isEqualToString:@"https"])) {
			[self installIPAFromRemoteURL:u];
		} else {
			[self showSimpleError:@"Invalid URL. Use http:// or https://"];
		}
	}]];
	[alert addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:nil]];
	[self presentViewController:alert animated:YES completion:nil];
}

- (void)showSimpleError:(NSString *)msg
{
	UIAlertController *err = [UIAlertController alertControllerWithTitle:@"Error"
	                                                             message:msg
	                                                      preferredStyle:UIAlertControllerStyleAlert];
	[err addAction:[UIAlertAction actionWithTitle:@"OK" style:UIAlertActionStyleDefault handler:nil]];
	[self presentViewController:err animated:YES completion:nil];
}

- (void)handleIncomingURL:(NSURL *)url
{
	if (!url) {
		return;
	}
	if (url.isFileURL) {
		[self installIPAFromURL:url];
		return;
	}
	NSString *scheme = url.scheme.lowercaseString;
	if ([scheme isEqualToString:@"http"] || [scheme isEqualToString:@"https"]) {
		[self installIPAFromRemoteURL:url];
		return;
	}
	if ([scheme isEqualToString:@"apple-magnifier"] || [scheme isEqualToString:@"trollstore"]) {
		NSURLComponents *comps = [NSURLComponents componentsWithURL:url resolvingAgainstBaseURL:NO];
		for (NSURLQueryItem *item in comps.queryItems) {
			if ([item.name isEqualToString:@"url"] && item.value.length > 0) {
				NSURL *remote = [NSURL URLWithString:item.value];
				if (remote) {
					[self installIPAFromRemoteURL:remote];
					return;
				}
			}
		}
		[self showSimpleError:@"Missing 'url=' parameter in TrollStore link."];
	}
}

- (void)installIPAFromRemoteURL:(NSURL *)remoteURL
{
	NSString *fname = remoteURL.lastPathComponent.length > 0 ? remoteURL.lastPathComponent : @"download.ipa";
	UIAlertController *dlAlert = [UIAlertController alertControllerWithTitle:@"Downloading..."
	                                                               message:fname
	                                                        preferredStyle:UIAlertControllerStyleAlert];
	[self presentViewController:dlAlert animated:YES completion:^{
		NSURLSession *session = [NSURLSession sharedSession];
		NSURLSessionDownloadTask *task = [session downloadTaskWithURL:remoteURL completionHandler:^(NSURL *location, NSURLResponse *response, NSError *error) {
			if (error || !location) {
				dispatch_async(dispatch_get_main_queue(), ^{
					[dlAlert dismissViewControllerAnimated:YES completion:^{
						[self showSimpleError:error.localizedDescription ?: @"Download failed."];
					}];
				});
				return;
			}
			NSString *tmpPath = [NSTemporaryDirectory() stringByAppendingPathComponent:fname];
			[[NSFileManager defaultManager] removeItemAtPath:tmpPath error:nil];
			NSError *moveErr = nil;
			BOOL moved = [[NSFileManager defaultManager] moveItemAtPath:location.path toPath:tmpPath error:&moveErr];
			dispatch_async(dispatch_get_main_queue(), ^{
				[dlAlert dismissViewControllerAnimated:YES completion:^{
					if (!moved) {
						[self showSimpleError:moveErr.localizedDescription ?: @"Failed to save downloaded IPA."];
						return;
					}
					[self installIPAFromURL:[NSURL fileURLWithPath:tmpPath]];
				}];
			});
		}];
		[task resume];
	}];
}

- (void)documentPicker:(UIDocumentPickerViewController *)controller didPickDocumentsAtURLs:(NSArray<NSURL *> *)urls
{
	if (urls.count > 0) {
		[self installIPAFromURL:urls.firstObject];
	}
}

- (void)installIPAFromURL:(NSURL *)url
{
	BOOL scoped = [url startAccessingSecurityScopedResource];
	NSString *path = url.path;

	UIAlertController *progress = [UIAlertController alertControllerWithTitle:@"Installing..."
	                                                                message:path.lastPathComponent
	                                                         preferredStyle:UIAlertControllerStyleAlert];
	[self presentViewController:progress animated:YES completion:^{
		dispatch_async(dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), ^{
			NSString *appPath = nil, *appName = nil, *err = nil;
			BOOL ok = extract_ipa(path, &appPath, &appName, &err);
			if (scoped) {
				[url stopAccessingSecurityScopedResource];
			}
			dispatch_async(dispatch_get_main_queue(), ^{
				[progress dismissViewControllerAnimated:YES completion:^{
					[self reloadApps];
					NSString *title = ok ? @"Installed" : @"Install Failed";
					NSString *msg = ok ? [NSString stringWithFormat:@"%@ has been installed to %@", appName, appPath] : err;
					UIAlertController *done = [UIAlertController alertControllerWithTitle:title
					                                                              message:msg
					                                                       preferredStyle:UIAlertControllerStyleAlert];
					[done addAction:[UIAlertAction actionWithTitle:@"OK" style:UIAlertActionStyleDefault handler:nil]];
					[self presentViewController:done animated:YES completion:nil];
				}];
			});
		});
	}];
}

- (NSInteger)tableView:(UITableView *)tableView numberOfRowsInSection:(NSInteger)section
{
	return (NSInteger)self.apps.count;
}

- (UITableViewCell *)tableView:(UITableView *)tableView cellForRowAtIndexPath:(NSIndexPath *)indexPath
{
	UITableViewCell *cell = [tableView dequeueReusableCellWithIdentifier:@"cell"];
	if (!cell) {
		cell = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleSubtitle reuseIdentifier:@"cell"];
	}
	TSAppEntry *entry = self.apps[(NSUInteger)indexPath.row];
	cell.textLabel.text = [NSString stringWithFormat:@"%@ (%@)", entry.name, entry.version];
	cell.textLabel.font = [UIFont systemFontOfSize:17 weight:UIFontWeightSemibold];
	cell.detailTextLabel.text = entry.bundleID;
	cell.detailTextLabel.textColor = [UIColor secondaryLabelColor];
	cell.accessoryType = UITableViewCellAccessoryDisclosureIndicator;
	return cell;
}

- (void)tableView:(UITableView *)tableView didSelectRowAtIndexPath:(NSIndexPath *)indexPath
{
	[tableView deselectRowAtIndexPath:indexPath animated:YES];
	TSAppEntry *entry = self.apps[(NSUInteger)indexPath.row];

	UIAlertController *sheet = [UIAlertController alertControllerWithTitle:entry.name
	                                                               message:entry.bundleID
	                                                        preferredStyle:UIAlertControllerStyleActionSheet];
	[sheet addAction:[UIAlertAction actionWithTitle:@"Open" style:UIAlertActionStyleDefault handler:^(UIAlertAction *a) {
		Class wsClass = NSClassFromString(@"LSApplicationWorkspace");
		id ws = ((id (*)(id, SEL))objc_msgSend)(wsClass, sel_registerName("defaultWorkspace"));
		((BOOL (*)(id, SEL, id))objc_msgSend)(ws, sel_registerName("openApplicationWithBundleID:"), entry.bundleID);
	}]];
	[sheet addAction:[UIAlertAction actionWithTitle:@"Re-sign & Repair App" style:UIAlertActionStyleDefault handler:^(UIAlertAction *a) {
		dispatch_async(dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), ^{
			sign_and_fix_app_bundle(entry.path);
			char *uArgs[] = {
				(char *)"/var/jb/usr/bin/uicache",
				(char *)"-p",
				(char *)entry.path.fileSystemRepresentation,
				NULL
			};
			run_cmd("/var/jb/usr/bin/uicache", uArgs);
			dispatch_async(dispatch_get_main_queue(), ^{
				UIAlertController *ok = [UIAlertController alertControllerWithTitle:@"Repaired"
				                                                          message:[NSString stringWithFormat:@"%@ re-signed and re-registered.", entry.name]
				                                                   preferredStyle:UIAlertControllerStyleAlert];
				[ok addAction:[UIAlertAction actionWithTitle:@"OK" style:UIAlertActionStyleDefault handler:nil]];
				[self presentViewController:ok animated:YES completion:nil];
			});
		});
	}]];
	[sheet addAction:[UIAlertAction actionWithTitle:@"Uninstall App" style:UIAlertActionStyleDestructive handler:^(UIAlertAction *a) {
		char *uArgs[] = {
			(char *)"/var/jb/usr/bin/uicache",
			(char *)"-u",
			(char *)entry.path.fileSystemRepresentation,
			NULL
		};
		run_cmd("/var/jb/usr/bin/uicache", uArgs);
		[[NSFileManager defaultManager] removeItemAtPath:entry.path error:nil];
		[self reloadApps];
	}]];
	[sheet addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:nil]];
	[self presentViewController:sheet animated:YES completion:nil];
}

@end

@interface TSSettingsViewController : UITableViewController
@end

@implementation TSSettingsViewController

- (void)viewDidLoad
{
	[super viewDidLoad];
	self.title = @"Settings";
	self.navigationController.navigationBar.prefersLargeTitles = YES;
}

- (NSInteger)tableView:(UITableView *)tableView numberOfRowsInSection:(NSInteger)section
{
	return 2;
}

- (NSString *)tableView:(UITableView *)tableView titleForFooterInSection:(NSInteger)section
{
	return @"TrollStore for HackiOS (iOS 16.5)\nCoreTrust & AMFI bypassed in kernel.\nTap '+' in Apps or open any .ipa from Filza/Files.";
}

- (UITableViewCell *)tableView:(UITableView *)tableView cellForRowAtIndexPath:(NSIndexPath *)indexPath
{
	UITableViewCell *cell = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleDefault reuseIdentifier:nil];
	if (indexPath.row == 0) {
		cell.textLabel.text = @"Rebuild Icon Cache (uicache -a)";
	} else {
		cell.textLabel.text = @"Repair & Re-sign All Apps (VPN/Plugins)";
	}
	cell.textLabel.textColor = [UIColor systemBlueColor];
	return cell;
}

- (void)tableView:(UITableView *)tableView didSelectRowAtIndexPath:(NSIndexPath *)indexPath
{
	[tableView deselectRowAtIndexPath:indexPath animated:YES];
	NSInteger row = indexPath.row;
	dispatch_async(dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), ^{
		if (row == 1) {
			NSFileManager *fm = [NSFileManager defaultManager];
			for (NSString *item in [fm contentsOfDirectoryAtPath:kAppsDir error:nil]) {
				if ([item hasSuffix:@".app"]) {
					sign_and_fix_app_bundle([kAppsDir stringByAppendingPathComponent:item]);
				}
			}
		}
		char *args1[] = { (char *)"/var/jb/usr/bin/uicache", (char *)"-a", NULL };
		char *args2[] = { (char *)"/var/jb/usr/bin/uicache", (char *)"-p", (char *)"/redwood/TrollStore.app", NULL };
		run_cmd("/var/jb/usr/bin/uicache", args1);
		run_cmd("/var/jb/usr/bin/uicache", args2);
		dispatch_async(dispatch_get_main_queue(), ^{
			UIAlertController *ok = [UIAlertController alertControllerWithTitle:@"Done"
			                                                          message:(row == 1 ? @"All apps re-signed and icon cache rebuilt." : @"Icon cache rebuilt.")
			                                                   preferredStyle:UIAlertControllerStyleAlert];
			[ok addAction:[UIAlertAction actionWithTitle:@"OK" style:UIAlertActionStyleDefault handler:nil]];
			[self presentViewController:ok animated:YES completion:nil];
		});
	});
}

@end

@interface AppDelegate : UIResponder <UIApplicationDelegate>
@property (nonatomic, strong) UIWindow *window;
@property (nonatomic, strong) TSAppsViewController *appsVC;
@end

@implementation AppDelegate

- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)launchOptions
{
	self.window = [[UIWindow alloc] initWithFrame:[UIScreen mainScreen].bounds];

	self.appsVC = [[TSAppsViewController alloc] initWithStyle:UITableViewStyleInsetGrouped];
	UINavigationController *appsNav = [[UINavigationController alloc] initWithRootViewController:self.appsVC];
	appsNav.tabBarItem = [[UITabBarItem alloc] initWithTitle:@"Apps"
	                                                   image:[UIImage systemImageNamed:@"square.stack.3d.up.fill"]
	                                                     tag:0];

	TSSettingsViewController *settingsVC = [[TSSettingsViewController alloc] initWithStyle:UITableViewStyleInsetGrouped];
	UINavigationController *settingsNav = [[UINavigationController alloc] initWithRootViewController:settingsVC];
	settingsNav.tabBarItem = [[UITabBarItem alloc] initWithTitle:@"Settings"
	                                                       image:[UIImage systemImageNamed:@"gearshape.fill"]
	                                                         tag:1];

	UITabBarController *tabs = [[UITabBarController alloc] init];
	tabs.viewControllers = @[appsNav, settingsNav];
	self.window.rootViewController = tabs;
	[self.window makeKeyAndVisible];
	NSURL *launchURL = launchOptions[UIApplicationLaunchOptionsURLKey];
	if (launchURL) {
		dispatch_async(dispatch_get_main_queue(), ^{
			[self.appsVC handleIncomingURL:launchURL];
		});
	}
	return YES;
}

- (BOOL)application:(UIApplication *)app openURL:(NSURL *)url options:(NSDictionary<UIApplicationOpenURLOptionsKey,id> *)options
{
	[self.appsVC handleIncomingURL:url];
	return YES;
}

@end

int
main(int argc, char *argv[])
{
	@autoreleasepool {
		if (argc > 1 && strcmp(argv[1], "--repair-all") == 0) {
			NSFileManager *fm = [NSFileManager defaultManager];
			for (NSString *item in [fm contentsOfDirectoryAtPath:kAppsDir error:nil]) {
				if ([item hasSuffix:@".app"]) {
					sign_and_fix_app_bundle([kAppsDir stringByAppendingPathComponent:item]);
				}
			}
			return 0;
		}
		return UIApplicationMain(argc, argv, nil, NSStringFromClass([AppDelegate class]));
	}
}
