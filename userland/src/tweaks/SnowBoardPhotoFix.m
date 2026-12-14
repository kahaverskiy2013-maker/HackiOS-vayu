#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <stdarg.h>

static NSDictionary *(*orig_infoDictionary)(id, SEL);
static NSDictionary *(*orig_localizedInfoDictionary)(id, SEL);
static id (*orig_objectForInfoDictionaryKey)(id, SEL, NSString *);
static id (*orig_bundleWithPath)(id, SEL, NSString *);
static id (*orig_initWithPath)(id, SEL, NSString *);
static BOOL (*orig_fileExistsAtPath)(id, SEL, NSString *);
static BOOL (*orig_fileExistsAtPathIsDir)(id, SEL, NSString *, BOOL *);
static NSArray *(*orig_contentsOfDir)(id, SEL, NSString *, NSError **);
static id (*orig_initWithFormatLocaleArgs)(id, SEL, NSString *, id, va_list);

static NSString *remap_rootless_path(NSString *path) {
    if (!path) return path;
    if ([path hasPrefix:@"/Library/PreferenceBundles/SnowboardPrefs.bundle"] ||
        [path hasPrefix:@"/Library/Themes"] ||
        [path hasPrefix:@"/Library/SnowBoard"]) {
        NSString *jbPath = [@"/var/jb" stringByAppendingString:path];
        if (orig_fileExistsAtPath) {
            if (!orig_fileExistsAtPath([NSFileManager defaultManager], @selector(fileExistsAtPath:), path) &&
                orig_fileExistsAtPath([NSFileManager defaultManager], @selector(fileExistsAtPath:), jbPath)) {
                return jbPath;
            }
        }
    }
    return path;
}

static NSDictionary *patch_info_dict(NSDictionary *dict) {
    if (!dict) return nil;
    if (dict[@"NSPhotoLibraryUsageDescription"] && dict[@"NSPhotoLibraryAddUsageDescription"]) {
        return dict;
    }
    NSMutableDictionary *mut = [dict mutableCopy];
    if (!mut[@"NSPhotoLibraryUsageDescription"]) {
        mut[@"NSPhotoLibraryUsageDescription"] = @"SnowBoard custom icons";
    }
    if (!mut[@"NSPhotoLibraryAddUsageDescription"]) {
        mut[@"NSPhotoLibraryAddUsageDescription"] = @"SnowBoard custom icons";
    }
    return [mut copy];
}

static NSDictionary *hook_infoDictionary(id self, SEL _cmd) {
    NSDictionary *res = orig_infoDictionary ? orig_infoDictionary(self, _cmd) : nil;
    if (self == [NSBundle mainBundle]) {
        return patch_info_dict(res);
    }
    return res;
}

static NSDictionary *hook_localizedInfoDictionary(id self, SEL _cmd) {
    NSDictionary *res = orig_localizedInfoDictionary ? orig_localizedInfoDictionary(self, _cmd) : nil;
    if (self == [NSBundle mainBundle] && res) {
        return patch_info_dict(res);
    }
    return res;
}

static id hook_objectForInfoDictionaryKey(id self, SEL _cmd, NSString *key) {
    id res = orig_objectForInfoDictionaryKey ? orig_objectForInfoDictionaryKey(self, _cmd, key) : nil;
    if (!res && self == [NSBundle mainBundle] &&
        ([key isEqualToString:@"NSPhotoLibraryUsageDescription"] ||
         [key isEqualToString:@"NSPhotoLibraryAddUsageDescription"])) {
        return @"SnowBoard custom icons";
    }
    return res;
}

static id hook_bundleWithPath(id self, SEL _cmd, NSString *path) {
    NSString *mapped = remap_rootless_path(path);
    return orig_bundleWithPath ? orig_bundleWithPath(self, _cmd, mapped) : nil;
}

static id hook_initWithPath(id self, SEL _cmd, NSString *path) {
    NSString *mapped = remap_rootless_path(path);
    return orig_initWithPath ? orig_initWithPath(self, _cmd, mapped) : nil;
}

static BOOL hook_fileExistsAtPath(id self, SEL _cmd, NSString *path) {
    NSString *mapped = remap_rootless_path(path);
    return orig_fileExistsAtPath ? orig_fileExistsAtPath(self, _cmd, mapped) : NO;
}

static BOOL hook_fileExistsAtPathIsDir(id self, SEL _cmd, NSString *path, BOOL *isDir) {
    NSString *mapped = remap_rootless_path(path);
    return orig_fileExistsAtPathIsDir ? orig_fileExistsAtPathIsDir(self, _cmd, mapped, isDir) : NO;
}

static NSArray *hook_contentsOfDir(id self, SEL _cmd, NSString *path, NSError **error) {
    NSString *mapped = remap_rootless_path(path);
    return orig_contentsOfDir ? orig_contentsOfDir(self, _cmd, mapped, error) : nil;
}

static id hook_initWithFormatLocaleArgs(id self, SEL _cmd, NSString *format, id locale, va_list argList) {
    if (!format) {
        NSLog(@"[SnowBoardPhotoFix] PREVENTED nil format crash! stack:\n%@", [NSThread callStackSymbols]);
        format = @"";
    }
    return orig_initWithFormatLocaleArgs ? orig_initWithFormatLocaleArgs(self, _cmd, format, locale, argList) : @"";
}

__attribute__((constructor))
static void snowboard_photo_fix_init(void) {
    @autoreleasepool {
        Class bundleCls = [NSBundle class];
        Method mInfo = class_getInstanceMethod(bundleCls, @selector(infoDictionary));
        if (mInfo) orig_infoDictionary = (NSDictionary *(*)(id, SEL))method_setImplementation(mInfo, (IMP)hook_infoDictionary);

        Method mLoc = class_getInstanceMethod(bundleCls, @selector(localizedInfoDictionary));
        if (mLoc) orig_localizedInfoDictionary = (NSDictionary *(*)(id, SEL))method_setImplementation(mLoc, (IMP)hook_localizedInfoDictionary);

        Method mObj = class_getInstanceMethod(bundleCls, @selector(objectForInfoDictionaryKey:));
        if (mObj) orig_objectForInfoDictionaryKey = (id (*)(id, SEL, NSString *))method_setImplementation(mObj, (IMP)hook_objectForInfoDictionaryKey);

        Method mBwp = class_getClassMethod(bundleCls, @selector(bundleWithPath:));
        if (mBwp) orig_bundleWithPath = (id (*)(id, SEL, NSString *))method_setImplementation(mBwp, (IMP)hook_bundleWithPath);

        Method mIwp = class_getInstanceMethod(bundleCls, @selector(initWithPath:));
        if (mIwp) orig_initWithPath = (id (*)(id, SEL, NSString *))method_setImplementation(mIwp, (IMP)hook_initWithPath);

        Class fmCls = [NSFileManager class];
        Method mFe = class_getInstanceMethod(fmCls, @selector(fileExistsAtPath:));
        if (mFe) orig_fileExistsAtPath = (BOOL (*)(id, SEL, NSString *))method_setImplementation(mFe, (IMP)hook_fileExistsAtPath);

        Method mFed = class_getInstanceMethod(fmCls, @selector(fileExistsAtPath:isDirectory:));
        if (mFed) orig_fileExistsAtPathIsDir = (BOOL (*)(id, SEL, NSString *, BOOL *))method_setImplementation(mFed, (IMP)hook_fileExistsAtPathIsDir);

        Method mCod = class_getInstanceMethod(fmCls, @selector(contentsOfDirectoryAtPath:error:));
        if (mCod) orig_contentsOfDir = (NSArray *(*)(id, SEL, NSString *, NSError **))method_setImplementation(mCod, (IMP)hook_contentsOfDir);

        Class phCls = objc_getClass("NSPlaceholderString");
        if (phCls) {
            Method mFmt = class_getInstanceMethod(phCls, @selector(initWithFormat:locale:arguments:));
            if (mFmt) {
                orig_initWithFormatLocaleArgs = (id (*)(id, SEL, NSString *, id, va_list))method_setImplementation(mFmt, (IMP)hook_initWithFormatLocaleArgs);
            }
        }

        NSFileManager *fm = [NSFileManager defaultManager];
        [fm createDirectoryAtPath:@"/var/mobile/Media/Snowboard/CustomIcons"
      withIntermediateDirectories:YES
                       attributes:nil
                            error:nil];
        [fm createDirectoryAtPath:@"/var/jb/Library/Themes"
      withIntermediateDirectories:YES
                       attributes:nil
                            error:nil];

        NSLog(@"[SnowBoardPhotoFix] loaded v3 for %@ (initWithPath + nil-format guard)",
              [[NSBundle mainBundle] bundleIdentifier]);
    }
}
