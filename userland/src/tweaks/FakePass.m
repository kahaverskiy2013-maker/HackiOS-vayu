/*
 * FakePass.m: software passcode lock screen & Settings integration for HackiOS (no SEP/keybagd).
 * Uses direct Objective-C runtime method_setImplementation (same pattern as inject_sb.c).
 */
#include <CommonCrypto/CommonDigest.h>
#include <dlfcn.h>
#include <math.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void
fp_log(const char *fmt, ...)
{
	FILE *f = fopen("/dev/console", "a");
	if (!f) return;
	va_list ap;
	va_start(ap, fmt);
	vfprintf(f, fmt, ap);
	va_end(ap);
	fputc('\n', f);
	fclose(f);
}

#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>

#define PREFS_SUITE @"/var/mobile/Library/Preferences/net.cadoth.fakepass.plist"

static NSUserDefaults *prefs;
static BOOL gPasscodeSet = NO;
static BOOL isUnlocked = YES;
static BOOL creatingPasscode = NO;
static int lastLockTime = 0;

static void
hook_method(const char *cls_name, const char *sel_name, IMP repl, IMP *orig)
{
	Class cls = objc_getClass(cls_name);
	SEL sel = sel_registerName(sel_name);
	Method m;
	IMP prev;

	if (cls == Nil) {
		return;
	}
	m = class_getInstanceMethod(cls, sel);
	if (m == NULL) {
		return;
	}
	prev = method_getImplementation(m);
	if (prev == NULL) {
		return;
	}
	*orig = prev;
	method_setImplementation(m, repl);
}

static void
hook_class_method(const char *cls_name, const char *sel_name, IMP repl, IMP *orig)
{
	Class cls = objc_getClass(cls_name);
	Class meta = cls ? object_getClass(cls) : Nil;
	SEL sel = sel_registerName(sel_name);
	Method m;
	IMP prev;

	if (meta == Nil) {
		return;
	}
	m = class_getInstanceMethod(meta, sel);
	if (m == NULL) {
		return;
	}
	prev = method_getImplementation(m);
	if (prev == NULL) {
		return;
	}
	*orig = prev;
	method_setImplementation(m, repl);
}

static NSString *
generateHashFor(NSString *input, NSString *salt)
{
	if (!input || !salt) {
		return @"";
	}
	NSString *salted = [NSString stringWithFormat:@"%@%@", input, salt];
	const char *str = salted.UTF8String;
	unsigned char hash[CC_SHA512_DIGEST_LENGTH];

	CC_SHA512(str, (CC_LONG)strlen(str), hash);
	NSMutableString *hexHash = [NSMutableString stringWithCapacity:CC_SHA512_DIGEST_LENGTH * 2];
	for (int i = 0; i < CC_SHA512_DIGEST_LENGTH; i++) {
		[hexHash appendFormat:@"%02x", hash[i]];
	}
	return hexHash;
}

static NSString *
generateSalt(void)
{
	NSMutableString *salt = [NSMutableString stringWithCapacity:128];
	for (int i = 0; i < 64; i++) {
		[salt appendFormat:@"%02x", (unsigned char)arc4random_uniform(256)];
	}
	return salt;
}

static NSUserDefaults *
load_prefs(void)
{
	if (prefs == nil) {
		prefs = [[NSUserDefaults alloc] initWithSuiteName:PREFS_SUITE];
	}
	return prefs;
}

static id
pref_obj(NSString *key)
{
	NSDictionary *d = [NSDictionary dictionaryWithContentsOfFile:PREFS_SUITE];
	if (d && d[key] != nil) {
		return d[key];
	}
	return [load_prefs() objectForKey:key];
}

static BOOL
dynamic_island_enabled(void)
{
	return NO;
}

static BOOL
refresh_passcode_set(void)
{
	id h = pref_obj(@"passcodeHash");
	gPasscodeSet = [h isKindOfClass:[NSString class]] && [h length] > 0;
	return gPasscodeSet;
}

static BOOL
checkPasscode(NSString *passcode)
{
	NSString *salt = pref_obj(@"passcodeSalt");
	NSString *hash = pref_obj(@"passcodeHash");
	return [generateHashFor(passcode, salt) isEqualToString:hash];
}

static void
respring(void)
{
	dlopen("/System/Library/PrivateFrameworks/FrontBoardServices.framework/FrontBoardServices", RTLD_LAZY);
	dlopen("/System/Library/PrivateFrameworks/SpringBoardServices.framework/SpringBoardServices", RTLD_LAZY);
	Class relCls = NSClassFromString(@"SBSRelaunchAction");
	Class fbsCls = NSClassFromString(@"FBSSystemService");
	if (relCls && fbsCls) {
		id action = ((id (*)(Class, SEL, id, NSUInteger, id))objc_msgSend)(
		    relCls, sel_registerName("actionWithReason:options:targetURL:"),
		    @"RestartRenderServer", 1, nil);
		id svc = ((id (*)(Class, SEL))objc_msgSend)(fbsCls, sel_registerName("sharedService"));
		if (action && svc) {
			((void (*)(id, SEL, id, id))objc_msgSend)(
			    svc, sel_registerName("sendActions:withResult:"),
			    [NSSet setWithObject:action], nil);
		}
	}
}

static BOOL
doUnlock(NSString *passcode)
{
	if (checkPasscode(passcode)) {
		isUnlocked = YES;
		[prefs removeObjectForKey:@"blockTime"];
		[prefs setInteger:0 forKey:@"failedAttempts"];
		[prefs synchronize];
		return YES;
	}
	int failedAttempts = (int)[prefs integerForKey:@"failedAttempts"] + 1;
	[prefs setInteger:failedAttempts forKey:@"failedAttempts"];
	if (failedAttempts >= 6) {
		[prefs setInteger:(NSInteger)[NSDate date].timeIntervalSince1970 forKey:@"blockTime"];
		Class lsmCls = objc_getClass("SBLockScreenManager");
		if (lsmCls) {
			id lsm = ((id (*)(Class, SEL))objc_msgSend)(lsmCls, sel_registerName("sharedInstance"));
			SEL lockOutSel = sel_registerName("_lockOutController");
			if (lsm && [lsm respondsToSelector:lockOutSel]) {
				id lockOut = ((id (*)(id, SEL))objc_msgSend)(lsm, lockOutSel);
				if (lockOut) {
					((void (*)(id, SEL))objc_msgSend)(lockOut, sel_registerName("temporaryBlockStatusChanged"));
				}
			}
		}
	}
	[prefs synchronize];
	return NO;
}

/* ---- DevicePINController & DevicePINPane ---- */

static int (*orig_pinLength)(id, SEL);
static int
hook_pinLength(id self, SEL _cmd)
{
	if (!gPasscodeSet || creatingPasscode) {
		return orig_pinLength(self, _cmd);
	}
	NSInteger t = [load_prefs() integerForKey:@"passcodeType"];
	if (t == 0) return 4;
	if (t == 1) return 6;
	return orig_pinLength(self, _cmd);
}

static BOOL (*orig_isNumericPIN)(id, SEL);
static BOOL
hook_isNumericPIN(id self, SEL _cmd)
{
	if (!gPasscodeSet || creatingPasscode) {
		return orig_isNumericPIN(self, _cmd);
	}
	return [load_prefs() integerForKey:@"passcodeType"] < 3;
}

static BOOL (*orig_simplePIN)(id, SEL);
static BOOL
hook_simplePIN(id self, SEL _cmd)
{
	if (!gPasscodeSet || creatingPasscode) {
		return orig_simplePIN(self, _cmd);
	}
	return [load_prefs() integerForKey:@"passcodeType"] < 2;
}

static void (*orig_slideToNewPasscodeField)(id, SEL, BOOL, BOOL, BOOL, BOOL, BOOL);
static void
hook_slideToNewPasscodeField(id self, SEL _cmd, BOOL fixedLength, BOOL reqKb, BOOL numOnly, BOOL trans, BOOL showsOpts)
{
	if (gPasscodeSet) {
		creatingPasscode = YES;
	}
	orig_slideToNewPasscodeField(self, _cmd, fixedLength, reqKb, numOnly, trans, showsOpts);
}

/* ---- MCPasscodeManager & MCProfileConnection ---- */

static BOOL (*orig_mcIsPasscodeSet)(id, SEL);
static BOOL
hook_mcIsPasscodeSet(id self, SEL _cmd)
{
	return refresh_passcode_set();
}

static void
fakepass_prefs_changed(CFNotificationCenterRef center, void *observer, CFStringRef name, const void *object, CFDictionaryRef userInfo)
{
	(void)center; (void)observer; (void)name; (void)object; (void)userInfo;
	BOOL set = refresh_passcode_set();
	fp_log("FakePass: prefs_changed -> passcodeSet=%d", set ? 1 : 0);
}

static void
write_prefs_dict(void (^mutate)(NSMutableDictionary *d))
{
	NSDictionary *cur = [NSDictionary dictionaryWithContentsOfFile:PREFS_SUITE];
	NSMutableDictionary *d = cur ? [cur mutableCopy] : [NSMutableDictionary dictionary];
	mutate(d);
	[[NSFileManager defaultManager] createDirectoryAtPath:[PREFS_SUITE stringByDeletingLastPathComponent]
	                          withIntermediateDirectories:YES attributes:nil error:nil];
	[d writeToFile:PREFS_SUITE atomically:YES];
	NSUserDefaults *ud = load_prefs();
	for (NSString *k in @[@"passcodeHash", @"passcodeSalt", @"passcodeType", @"maxGracePeriod", @"failedAttempts", @"blockTime"]) {
		if (d[k]) [ud setObject:d[k] forKey:k];
		else [ud removeObjectForKey:k];
	}
	[ud synchronize];
	CFNotificationCenterPostNotification(CFNotificationCenterGetDarwinNotifyCenter(),
	    CFSTR("com.redwood.fakepass.changed"), NULL, NULL, true);
}

static BOOL (*orig_changePasscodeFrom)(id, SEL, NSString *, NSString *, id *);
static BOOL
hook_changePasscodeFrom(id self, SEL _cmd, NSString *oldPasscode, NSString *newPasscode, id *outError)
{
	(void)self; (void)_cmd; (void)outError;
	creatingPasscode = NO;

	if (oldPasscode.length > 0 && !checkPasscode(oldPasscode)) {
		return NO;
	}
	write_prefs_dict(^(NSMutableDictionary *d) {
		if (newPasscode.length > 0) {
			NSString *salt = generateSalt();
			d[@"passcodeHash"] = generateHashFor(newPasscode, salt);
			d[@"passcodeSalt"] = salt;
			NSInteger passcodeType = 3;
			if ([newPasscode rangeOfString:@"^[0-9]+$" options:NSRegularExpressionSearch].location != NSNotFound) {
				if (newPasscode.length == 4) passcodeType = 0;
				else if (newPasscode.length == 6) passcodeType = 1;
				else passcodeType = 2;
			}
			d[@"passcodeType"] = @(passcodeType);
		} else {
			[d removeObjectForKey:@"blockTime"];
			[d removeObjectForKey:@"failedAttempts"];
			[d removeObjectForKey:@"passcodeHash"];
			[d removeObjectForKey:@"passcodeSalt"];
			[d removeObjectForKey:@"passcodeType"];
		}
	});
	refresh_passcode_set();
	isUnlocked = YES;
	return YES;
}

static BOOL (*orig_unlockDeviceWithPasscode)(id, SEL, id, id *);
static BOOL
hook_unlockDeviceWithPasscode(id self, SEL _cmd, id passcode, id *error)
{
	if (!gPasscodeSet) {
		return orig_unlockDeviceWithPasscode(self, _cmd, passcode, error);
	}
	return [passcode isKindOfClass:[NSString class]] ? checkPasscode((NSString *)passcode) : NO;
}

static id (*orig_effectiveValueForSetting)(id, SEL, NSString *);
static id
hook_effectiveValueForSetting(id self, SEL _cmd, NSString *setting)
{
	if (gPasscodeSet && [setting isEqualToString:@"maxGracePeriod"] && [load_prefs() objectForKey:@"maxGracePeriod"] != nil) {
		return @([load_prefs() integerForKey:@"maxGracePeriod"]);
	}
	id r = orig_effectiveValueForSetting(self, _cmd, setting);
	return r;
}

static int (*orig_effectiveBoolValueForSetting)(id, SEL, NSString *);
static int
hook_effectiveBoolValueForSetting(id self, SEL _cmd, NSString *setting)
{
	if ([setting isEqualToString:@"allowPasscodeModification"]) {
		return 1;
	}
	int r = orig_effectiveBoolValueForSetting(self, _cmd, setting);
	return r;
}

static void (*orig_prefsDidSelectRow)(id, SEL, id, id);
static void
hook_prefsDidSelectRow(id self, SEL _cmd, id tableView, id indexPath)
{
	fp_log("FakePass: PSUIPrefsListController didSelectRow enter");
	orig_prefsDidSelectRow(self, _cmd, tableView, indexPath);
	fp_log("FakePass: PSUIPrefsListController didSelectRow exit");
}

static void (*orig_setValueForSetting)(id, SEL, id, NSString *, id);
static void
hook_setValueForSetting(id self, SEL _cmd, id value, NSString *setting, id passcode)
{
	if (gPasscodeSet && [setting isEqualToString:@"maxGracePeriod"]) {
		write_prefs_dict(^(NSMutableDictionary *d) {
			d[@"maxGracePeriod"] = @([value integerValue]);
		});
	}
	orig_setValueForSetting(self, _cmd, value, setting, passcode);
}

static BOOL
hook_mcYes(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return YES;
}

static BOOL
hook_mcNo(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return NO;
}

static BOOL
hook_mcCompliantOutError(id self, SEL _cmd, id *outError)
{
	(void)self;
	(void)_cmd;
	if (outError) *outError = nil;
	return YES;
}

static id (*orig_psuiSpecifiers)(id, SEL);
static id
hook_psuiSpecifiers(id self, SEL _cmd)
{
	fp_log("FakePass: PSUIPasscodeLockController specifiers enter");
	id r = orig_psuiSpecifiers(self, _cmd);
	fp_log("FakePass: PSUIPasscodeLockController specifiers exit (%lu)", (unsigned long)[r count]);
	return r;
}

static void (*orig_psuiViewDidLoad)(id, SEL);
static void
hook_psuiViewDidLoad(id self, SEL _cmd)
{
	fp_log("FakePass: PSUIPasscodeLockController viewDidLoad enter");
	orig_psuiViewDidLoad(self, _cmd);
	fp_log("FakePass: PSUIPasscodeLockController viewDidLoad exit");
}

/* ---- Lock / Backlight / Auth ---- */

static void (*orig_fadeOut)(id, SEL, int);
static void
hook_fadeOut(id self, SEL _cmd, int arg1)
{
	if (gPasscodeSet && isUnlocked) {
		id lsm = ((id (*)(Class, SEL))objc_msgSend)(objc_getClass("SBLockScreenManager"), sel_registerName("sharedInstance"));
		((void (*)(id, SEL))objc_msgSend)(lsm, sel_registerName("lockScreenViewControllerRequestsUnlock"));
	}
	orig_fadeOut(self, _cmd, arg1);
}

static void (*orig_performSleep)(id, SEL);
static void
hook_performSleep(id self, SEL _cmd)
{
	if (gPasscodeSet && isUnlocked) {
		id lsm = ((id (*)(Class, SEL))objc_msgSend)(objc_getClass("SBLockScreenManager"), sel_registerName("sharedInstance"));
		((void (*)(id, SEL))objc_msgSend)(lsm, sel_registerName("lockScreenViewControllerRequestsUnlock"));
	}
	orig_performSleep(self, _cmd);
}

static NSTimeInterval
current_lockout_secs(int failedAttempts)
{
	if (failedAttempts >= 10) return 3600;
	if (failedAttempts >= 8) return 900;
	if (failedAttempts >= 7) return 300;
	if (failedAttempts >= 6) return 60;
	return 0;
}

static NSString *(*orig_subtitleText)(id, SEL);
static NSString *
hook_subtitleText(id self, SEL _cmd)
{
	if (!gPasscodeSet) {
		return orig_subtitleText(self, _cmd);
	}
	int failedAttempts = (int)[load_prefs() integerForKey:@"failedAttempts"];
	NSTimeInterval lockoutTime = current_lockout_secs(failedAttempts);
	if (lockoutTime <= 0) {
		return orig_subtitleText(self, _cmd);
	}
	NSTimeInterval blockTime = [load_prefs() integerForKey:@"blockTime"];
	NSTimeInterval remainingSecs = (blockTime + lockoutTime) - [NSDate date].timeIntervalSince1970;
	if (remainingSecs < 60) remainingSecs = 60;
	NSDateComponents *dc = [NSDateComponents new];
	dc.minute = (NSInteger)ceil(remainingSecs / 60.0);
	NSString *loc = NSLocalizedStringFromTableInBundle(@"TRY_AGAIN_AFTER_TIMEOUT", @"DeviceBlock",
	    [NSBundle bundleWithIdentifier:@"com.apple.SpringBoardFoundation"], nil);
	NSString *t = [NSDateComponentsFormatter localizedStringFromDateComponents:dc unitsStyle:NSDateComponentsFormatterUnitsStyleFull];
	return loc ? [NSString stringWithFormat:loc, t] : t;
}

static BOOL (*orig_isPermanentlyBlocked)(id, SEL);
static BOOL
hook_isPermanentlyBlocked(id self, SEL _cmd)
{
	if (!gPasscodeSet) {
		return orig_isPermanentlyBlocked(self, _cmd);
	}
	return NO;
}

static BOOL (*orig_isTemporarilyBlocked)(id, SEL);
static BOOL
hook_isTemporarilyBlocked(id self, SEL _cmd)
{
	if (!gPasscodeSet) {
		return orig_isTemporarilyBlocked(self, _cmd);
	}
	int failedAttempts = (int)[load_prefs() integerForKey:@"failedAttempts"];
	NSTimeInterval lockoutTime = current_lockout_secs(failedAttempts);
	if (lockoutTime <= 0) {
		return NO;
	}
	NSTimeInterval blockTime = [load_prefs() integerForKey:@"blockTime"];
	return [NSDate date].timeIntervalSince1970 < blockTime + lockoutTime;
}

static BOOL (*orig_unlockWithPasscode)(id, SEL, NSString *, id *);
static BOOL
hook_unlockWithPasscode(id self, SEL _cmd, NSString *passcode, id *error)
{
	if (!gPasscodeSet) {
		return orig_unlockWithPasscode(self, _cmd, passcode, error);
	}
	return doUnlock(passcode);
}

static BOOL (*orig_unlockWithOptions)(id, SEL, id, id *);
static BOOL
hook_unlockWithOptions(id self, SEL _cmd, id options, id *error)
{
	if (!gPasscodeSet) {
		return orig_unlockWithOptions(self, _cmd, options, error);
	}
	NSData *data = ((NSData *(*)(id, SEL))objc_msgSend)(options, sel_registerName("passcode"));
	NSString *pass = data ? [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding] : @"";
	return doUnlock(pass);
}

static NSInteger (*orig_lockState)(id, SEL);
static NSInteger
hook_lockState(id self, SEL _cmd)
{
	if (!gPasscodeSet) {
		return orig_lockState(self, _cmd);
	}
	return isUnlocked ? 0 : 2;
}

static BOOL (*orig_isEffectivelyLocked)(id, SEL);
static BOOL
hook_isEffectivelyLocked(id self, SEL _cmd)
{
	if (!gPasscodeSet) {
		return orig_isEffectivelyLocked(self, _cmd);
	}
	return !isUnlocked;
}

static BOOL (*orig_hasPasscodeSet)(id, SEL);
static BOOL
hook_hasPasscodeSet(id self, SEL _cmd)
{
	return refresh_passcode_set();
}

static BOOL (*orig_isAuthenticated)(id, SEL);
static BOOL
hook_isAuthenticated(id self, SEL _cmd)
{
	if (!gPasscodeSet) {
		return orig_isAuthenticated(self, _cmd);
	}
	return isUnlocked;
}

static BOOL (*orig_isAuthenticatedCached)(id, SEL);
static BOOL
hook_isAuthenticatedCached(id self, SEL _cmd)
{
	if (!gPasscodeSet) {
		return orig_isAuthenticatedCached(self, _cmd);
	}
	return isUnlocked;
}

static void (*orig_lockUIFromSource)(id, SEL, int, id);
static void
hook_lockUIFromSource(id self, SEL _cmd, int source, id options)
{
	refresh_passcode_set();
	if (gPasscodeSet) {
		isUnlocked = NO;
		lastLockTime = (int)[NSDate date].timeIntervalSince1970;
	}
	fp_log("FakePass: lockUIFromSource(%d) passcodeSet=%d isUnlocked=%d", source, gPasscodeSet ? 1 : 0, isUnlocked ? 1 : 0);
	orig_lockUIFromSource(self, _cmd, source, options);
}

static void (*orig_unlockUIFromSource)(id, SEL, int, id);
static void
hook_unlockUIFromSource(id self, SEL _cmd, int source, id options)
{
	if (gPasscodeSet && !isUnlocked) {
		NSTimeInterval maxGracePeriod = [load_prefs() integerForKey:@"maxGracePeriod"];
		NSTimeInterval now = [NSDate date].timeIntervalSince1970;
		if (lastLockTime > 0 && maxGracePeriod > 0 && lastLockTime + maxGracePeriod > now) {
			isUnlocked = YES;
		}
	}
	orig_unlockUIFromSource(self, _cmd, source, options);
}

static Class
pick_split_provider(Class orig)
{
	Class fb = objc_getClass("_UIStatusBarVisualProvider_Fallback");
	Class dyn = objc_getClass("_UIStatusBarVisualProvider_DynamicSplit");
	if (dynamic_island_enabled()) {
		if (dyn) return dyn;
	}
	if (orig == Nil || orig == fb || orig == dyn) {
		const char *cands[] = {
			"_UIStatusBarVisualProvider_Split1080",
			"_UIStatusBarVisualProvider_Split1170",
			"_UIStatusBarVisualProvider_Split1125",
			"_UIStatusBarVisualProvider_Split828",
			"_UIStatusBarVisualProvider_Split",
			NULL
		};
		for (int i = 0; cands[i]; i++) {
			Class split = objc_getClass(cands[i]);
			if (split) return split;
		}
	}
	return orig;
}

static Class (*orig_vpSubclassScreenInfo_iOS)(id, SEL, id, id);
static Class
hook_vpSubclassScreenInfo_iOS(id self, SEL _cmd, id screen, id info)
{
	Class orig = orig_vpSubclassScreenInfo_iOS
	    ? orig_vpSubclassScreenInfo_iOS(self, _cmd, screen, info)
	    : Nil;
	Class picked = pick_split_provider(orig);
	static int logged = 0;
	if (!logged) {
		logged = 1;
		fp_log("FakePass: +[%s visualProviderSubclassForScreen:visualProviderInfo:] orig=%s picked=%s",
		    class_getName(self),
		    orig ? class_getName(orig) : "nil",
		    picked ? class_getName(picked) : "nil");
	}
	return picked;
}

static Class (*orig_vpSubclassScreenInfo_Phone)(id, SEL, id, id);
static Class
hook_vpSubclassScreenInfo_Phone(id self, SEL _cmd, id screen, id info)
{
	Class orig = orig_vpSubclassScreenInfo_Phone
	    ? orig_vpSubclassScreenInfo_Phone(self, _cmd, screen, info)
	    : Nil;
	Class picked = pick_split_provider(orig);
	static int logged = 0;
	if (!logged) {
		logged = 1;
		fp_log("FakePass: +[%s visualProviderSubclassForScreen:visualProviderInfo:] orig=%s picked=%s",
		    class_getName(self),
		    orig ? class_getName(orig) : "nil",
		    picked ? class_getName(picked) : "nil");
	}
	return picked;
}
static Class (*orig_sbVisualProviderClass)(id, SEL);
static Class
hook_sbVisualProviderClass(id self, SEL _cmd)
{
	Class orig = orig_sbVisualProviderClass ? orig_sbVisualProviderClass(self, _cmd) : Nil;
	Class picked = pick_split_provider(orig);
	static int logged = 0;
	if (!logged) {
		logged = 1;
		fp_log("FakePass: -[_UIStatusBar _visualProviderClass] orig=%s picked=%s",
		    orig ? class_getName(orig) : "nil",
		    picked ? class_getName(picked) : "nil");
	}
	return picked;
}

static void (*orig_setVisualProviderClass)(id, SEL, Class);
static void
hook_setVisualProviderClass(id self, SEL _cmd, Class cls)
{
	Class picked = pick_split_provider(cls);
	static int logged = 0;
	if (!logged) {
		logged = 1;
		fp_log("FakePass: _setVisualProviderClass(%s) -> %s",
		    cls ? class_getName(cls) : "nil",
		    picked ? class_getName(picked) : "nil");
	}
	if (orig_setVisualProviderClass) {
		orig_setVisualProviderClass(self, _cmd, picked);
	}
}

static void (*orig_setVisualProviderClassName)(id, SEL, NSString *);
static void
hook_setVisualProviderClassName(id self, SEL _cmd, NSString *name)
{
	Class cls = name ? NSClassFromString(name) : Nil;
	Class picked = pick_split_provider(cls);
	NSString *pickedName = picked ? NSStringFromClass(picked) : name;
	static int logged = 0;
	if (!logged) {
		logged = 1;
		fp_log("FakePass: _setVisualProviderClassName(%s) -> %s",
		    name ? name.UTF8String : "nil",
		    pickedName ? pickedName.UTF8String : "nil");
	}
	if (orig_setVisualProviderClassName) {
		orig_setVisualProviderClassName(self, _cmd, pickedName);
	}
}

static void (*orig_prepareVisualProviderIfNeeded)(id, SEL);
static void
hook_prepareVisualProviderIfNeeded(id self, SEL _cmd)
{
	SEL vpSel = sel_registerName("_visualProviderClass");
	SEL setVpSel = sel_registerName("_setVisualProviderClass:");
	Class cur = [self respondsToSelector:vpSel]
	    ? ((Class(*)(id, SEL))objc_msgSend)(self, vpSel)
	    : Nil;
	Class picked = pick_split_provider(cur);
	if (picked && picked != cur && [self respondsToSelector:setVpSel]) {
		static int logged = 0;
		if (!logged) {
			logged = 1;
			fp_log("FakePass: _prepareVisualProviderIfNeeded forcing %s (was %s)",
			    class_getName(picked), cur ? class_getName(cur) : "nil");
		}
		((void(*)(id, SEL, Class))objc_msgSend)(self, setVpSel, picked);
	}
	if (orig_prepareVisualProviderIfNeeded) {
		orig_prepareVisualProviderIfNeeded(self, _cmd);
	}
	SEL getVpSel = sel_registerName("visualProvider");
	id vp = [self respondsToSelector:getVpSel]
	    ? ((id(*)(id, SEL))objc_msgSend)(self, getVpSel)
	    : nil;
	static int vp_logged = 0;
	if (!vp_logged) {
		vp_logged = 1;
		fp_log("FakePass: after _prepareVisualProviderIfNeeded vp=%s",
		    vp ? class_getName([vp class]) : "nil");
	}
}

static Class (*orig_sbVisualProviderForStatusBar)(id, SEL, id, BOOL);
static Class
hook_sbVisualProviderForStatusBar(id self, SEL _cmd, id statusBar, BOOL forceFallback)
{
	Class orig = orig_sbVisualProviderForStatusBar
	    ? orig_sbVisualProviderForStatusBar(self, _cmd, statusBar, forceFallback)
	    : Nil;
	Class picked = pick_split_provider(orig);
	static int logged = 0;
	if (!logged) {
		logged = 1;
		fp_log("FakePass: sbVisualProviderForStatusBar(%s, fb=%d) orig=%s picked=%s",
		    class_getName([self class]), forceFallback,
		    orig ? class_getName(orig) : "nil",
		    picked ? class_getName(picked) : "nil");
	}
	return picked;
}

static Class (*orig_sbVisualProviderForScreen)(id, SEL, id);
static Class
hook_sbVisualProviderForScreen(id self, SEL _cmd, id screen)
{
	return pick_split_provider(orig_sbVisualProviderForScreen(self, _cmd, screen));
}

static Class (*orig_sbVisualProviderSubclass)(id, SEL, id, BOOL);
static Class
hook_sbVisualProviderSubclass(id self, SEL _cmd, id screen, BOOL inCall)
{
	return pick_split_provider(orig_sbVisualProviderSubclass(self, _cmd, screen, inCall));
}

static void (*orig_saWindowLayout)(id, SEL);
static void
hook_saWindowLayout(id self, SEL _cmd)
{
	orig_saWindowLayout(self, _cmd);
	if (dynamic_island_enabled()) {
		UIView *v = (UIView *)self;
		CGRect f = v.frame;
		if (f.origin.y < 10.0) {
			f.origin.y = 12.0;
			v.frame = f;
		}
	}
}

static id (*orig_fallbackSetup)(id, SEL, id);
static id
hook_fallbackSetup(id self, SEL _cmd, id containerView)
{
	/* Suppress the red rdar:45025538 fallback bar; setupInContainerView: returns NSArray* of constraints */
	static int fb_logged = 0;
	if (!fb_logged) {
		fb_logged = 1;
		fp_log("FakePass: hook_fallbackSetup CALLED (Fallback provider was used!)");
		NSLog(@"FakePass: fallback stack:\n%@", [NSThread callStackSymbols]);
	}
	(void)self;
	(void)_cmd;
	(void)containerView;
	return @[];
}

static id (*orig_passcodeLockViewForStyle)(id, SEL, int);
static id
hook_passcodeLockViewForStyle(id self, SEL _cmd, int style)
{
	if (gPasscodeSet && !creatingPasscode) {
		style = (int)[load_prefs() integerForKey:@"passcodeType"];
	}
	return orig_passcodeLockViewForStyle(self, _cmd, style);
}

__attribute__((constructor))
static void
fakepass_init(void)
{
	@autoreleasepool {
		NSString *bundleId = [NSBundle mainBundle].bundleIdentifier;
		NSString *bundlePath = [NSBundle mainBundle].bundlePath;
		if (!bundleId || ([bundleId hasPrefix:@"com.apple."] && ![bundlePath hasSuffix:@".app"])) {
			return;
		}

		load_prefs();
		[prefs registerDefaults:@{ @"lockOnRespring": @YES, @"maxGracePeriod": @0 }];
		refresh_passcode_set();

		if ([bundleId isEqualToString:@"com.apple.springboard"]) {
			BOOL di = dynamic_island_enabled();
			NSUserDefaults *vi = [[NSUserDefaults alloc] initWithSuiteName:@"com.ethxnn88.visibleislandprefs"];
			[vi setBool:di forKey:@"islandEnabled"];
			[vi setBool:di forKey:@"fixEnabled"];
			[vi setBool:NO forKey:@"hideEnabled"];
			[vi setBool:di forKey:@"notificationFix"];
			[vi setBool:NO forKey:@"posEnabled"];
			[vi setFloat:0.0f forKey:@"yPos"];
			[vi synchronize];
			CFNotificationCenterPostNotification(CFNotificationCenterGetDarwinNotifyCenter(),
			    CFSTR("com.ethxnn88.visibleislandprefs-updated"), NULL, NULL, true);
			dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(3 * NSEC_PER_SEC)),
			    dispatch_get_main_queue(), ^{
				CFNotificationCenterPostNotification(CFNotificationCenterGetDarwinNotifyCenter(),
				    CFSTR("com.ethxnn88.visibleislandprefs-updated"), NULL, NULL, true);
			});
			NSString *mgPath = @"/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/Library/Caches/com.apple.MobileGestalt.plist";
			NSMutableDictionary *mgPlist = [NSMutableDictionary dictionaryWithContentsOfFile:mgPath];
			if (mgPlist) {
				NSMutableDictionary *ce = [mgPlist[@"CacheExtra"] mutableCopy];
				NSMutableDictionary *nd = ce ? [ce[@"oPeik/9e8lQWMszEjbPzng"] mutableCopy] : nil;
				NSNumber *want = di ? @(2556) : @(2436);
				if (nd && ![nd[@"ArtworkDeviceSubType"] isEqual:want]) {
					nd[@"ArtworkDeviceSubType"] = want;
					ce[@"oPeik/9e8lQWMszEjbPzng"] = nd;
					mgPlist[@"CacheExtra"] = ce;
					[mgPlist writeToFile:mgPath atomically:YES];
				}
			}
		}

		hook_class_method("_UIStatusBarVisualProvider_iOS", "visualProviderSubclassForScreen:visualProviderInfo:",
		    (IMP)hook_vpSubclassScreenInfo_iOS, (IMP *)&orig_vpSubclassScreenInfo_iOS);
		hook_class_method("_UIStatusBarVisualProvider_Phone", "visualProviderSubclassForScreen:visualProviderInfo:",
		    (IMP)hook_vpSubclassScreenInfo_Phone, (IMP *)&orig_vpSubclassScreenInfo_Phone);
		hook_class_method("_UIStatusBar", "_visualProviderClassForScreen:",
		    (IMP)hook_sbVisualProviderForScreen, (IMP *)&orig_sbVisualProviderForScreen);
		hook_class_method("UIStatusBar_Modern", "_visualProviderClassForScreen:",
		    (IMP)hook_sbVisualProviderForScreen, (IMP *)&orig_sbVisualProviderForScreen);
		hook_class_method("_UIStatusBar", "visualProviderSubclassForScreen:isInCall:",
		    (IMP)hook_sbVisualProviderSubclass, (IMP *)&orig_sbVisualProviderSubclass);
		hook_method("_UIStatusBarVisualProvider_Fallback", "setupInContainerView:",
		    (IMP)hook_fallbackSetup, (IMP *)&orig_fallbackSetup);
		hook_method("SBSystemApertureWindow", "layoutSubviews",
		    (IMP)hook_saWindowLayout, (IMP *)&orig_saWindowLayout);

		if ([bundleId isEqualToString:@"com.apple.springboard"]) {
			fp_log("FakePass: SB statusbar hooks: vpClass=%p 1125=%p 1170=%p 828=%p split=%p",
			    orig_sbVisualProviderClass,
			    objc_getClass("_UIStatusBarVisualProvider_Split1125"),
			    objc_getClass("_UIStatusBarVisualProvider_Split1170"),
			    objc_getClass("_UIStatusBarVisualProvider_Split828"),
			    objc_getClass("_UIStatusBarVisualProvider_Split"));
		}

		CFNotificationCenterAddObserver(CFNotificationCenterGetDarwinNotifyCenter(), NULL,
		    fakepass_prefs_changed, CFSTR("com.redwood.fakepass.changed"), NULL,
		    CFNotificationSuspensionBehaviorDeliverImmediately);
		isUnlocked = !gPasscodeSet || ![prefs boolForKey:@"lockOnRespring"];
		fp_log("FakePass: loaded in %s (passcodeSet=%d)", bundleId.UTF8String, gPasscodeSet ? 1 : 0);

		dlopen("/System/Library/PrivateFrameworks/Preferences.framework/Preferences", RTLD_LAZY);
		dlopen("/System/Library/PrivateFrameworks/ManagedConfiguration.framework/ManagedConfiguration", RTLD_LAZY);

		hook_method("DevicePINController", "pinLength", (IMP)hook_pinLength, (IMP *)&orig_pinLength);
		hook_method("DevicePINController", "isNumericPIN", (IMP)hook_isNumericPIN, (IMP *)&orig_isNumericPIN);
		hook_method("DevicePINController", "simplePIN", (IMP)hook_simplePIN, (IMP *)&orig_simplePIN);
		hook_method("DevicePINPane", "slideToNewPasscodeField:requiresKeyboard:numericOnly:transition:showsOptionsButton:",
		    (IMP)hook_slideToNewPasscodeField, (IMP *)&orig_slideToNewPasscodeField);

		hook_method("MCPasscodeManager", "isPasscodeSet", (IMP)hook_mcIsPasscodeSet, (IMP *)&orig_mcIsPasscodeSet);
		hook_method("MCProfileConnection", "changePasscodeFrom:to:outError:", (IMP)hook_changePasscodeFrom, (IMP *)&orig_changePasscodeFrom);
		hook_method("MCProfileConnection", "unlockDeviceWithPasscode:outError:", (IMP)hook_unlockDeviceWithPasscode, (IMP *)&orig_unlockDeviceWithPasscode);
		hook_method("MCProfileConnection", "effectiveValueForSetting:", (IMP)hook_effectiveValueForSetting, (IMP *)&orig_effectiveValueForSetting);
		hook_method("MCProfileConnection", "effectiveBoolValueForSetting:", (IMP)hook_effectiveBoolValueForSetting, (IMP *)&orig_effectiveBoolValueForSetting);
		hook_method("MCProfileConnection", "setValue:forSetting:passcode:", (IMP)hook_setValueForSetting, (IMP *)&orig_setValueForSetting);
		{
			IMP dummy = NULL;
			hook_method("MCProfileConnection", "isPasscodeModificationAllowed", (IMP)hook_mcYes, &dummy);
			hook_method("MCProfileConnection", "isPasscodeRequiredByProfile", (IMP)hook_mcNo, &dummy);
			hook_method("MCProfileConnection", "isPasscodeCompliantWithBuiltInAndRemotelyEnforcedPolicy", (IMP)hook_mcYes, &dummy);
			hook_method("MCProfileConnection", "isPasscodeCompliantWithProfileRestrictionsOutError:", (IMP)hook_mcCompliantOutError, &dummy);
		}

		if ([bundleId isEqualToString:@"com.apple.Preferences"]) {
			void *pui = dlopen("/System/Library/PrivateFrameworks/PreferencesUI.framework/PreferencesUI", RTLD_LAZY);
			fp_log("FakePass: PreferencesUI=%p pearl=%p", pui, objc_getClass("PSUIPearlPasscodeController"));
			hook_method("PSUIPasscodeLockController", "specifiers", (IMP)hook_psuiSpecifiers, (IMP *)&orig_psuiSpecifiers);
			hook_method("PSUIPasscodeLockController", "viewDidLoad", (IMP)hook_psuiViewDidLoad, (IMP *)&orig_psuiViewDidLoad);
			hook_method("PSUIPrefsListController", "tableView:didSelectRowAtIndexPath:", (IMP)hook_prefsDidSelectRow, (IMP *)&orig_prefsDidSelectRow);
			fp_log("FakePass: didSelect=%p", orig_prefsDidSelectRow);
		}
		hook_method("SBBacklightController", "_startFadeOutAnimationFromLockSource:", (IMP)hook_fadeOut, (IMP *)&orig_fadeOut);
		hook_method("SBDoubleClickSleepWakeHardwareButtonInteraction", "_performSleep", (IMP)hook_performSleep, (IMP *)&orig_performSleep);
		hook_method("SBFDeviceBlockTimer", "subtitleText", (IMP)hook_subtitleText, (IMP *)&orig_subtitleText);
		hook_method("SBFDeviceLockOutController", "isPermanentlyBlocked", (IMP)hook_isPermanentlyBlocked, (IMP *)&orig_isPermanentlyBlocked);
		hook_method("SBFDeviceLockOutController", "isTemporarilyBlocked", (IMP)hook_isTemporarilyBlocked, (IMP *)&orig_isTemporarilyBlocked);

		hook_method("SBFMobileKeyBag", "unlockWithPasscode:error:", (IMP)hook_unlockWithPasscode, (IMP *)&orig_unlockWithPasscode);
		hook_method("SBFMobileKeyBag", "unlockWithOptions:error:", (IMP)hook_unlockWithOptions, (IMP *)&orig_unlockWithOptions);
		hook_method("SBFMobileKeyBag", "hasPasscodeSet", (IMP)hook_hasPasscodeSet, (IMP *)&orig_hasPasscodeSet);
		hook_method("SBFMobileKeyBagState", "lockState", (IMP)hook_lockState, (IMP *)&orig_lockState);
		hook_method("SBFMobileKeyBagState", "isEffectivelyLocked", (IMP)hook_isEffectivelyLocked, (IMP *)&orig_isEffectivelyLocked);
		hook_method("SBFUserAuthenticationController", "hasPasscodeSet", (IMP)hook_hasPasscodeSet, (IMP *)&orig_hasPasscodeSet);
		hook_method("SBFUserAuthenticationController", "isAuthenticated", (IMP)hook_isAuthenticated, (IMP *)&orig_isAuthenticated);
		hook_method("SBFUserAuthenticationController", "isAuthenticatedCached", (IMP)hook_isAuthenticatedCached, (IMP *)&orig_isAuthenticatedCached);
		hook_method("SBLockScreenManager", "lockUIFromSource:withOptions:", (IMP)hook_lockUIFromSource, (IMP *)&orig_lockUIFromSource);
		hook_method("SBLockScreenManager", "unlockUIFromSource:withOptions:", (IMP)hook_unlockUIFromSource, (IMP *)&orig_unlockUIFromSource);

		dlopen("/System/Library/PrivateFrameworks/SpringBoardUIServices.framework/SpringBoardUIServices", RTLD_LAZY);
		hook_class_method("SBUIPasscodeLockViewFactory", "passcodeLockViewForStyle:",
		    (IMP)hook_passcodeLockViewForStyle, (IMP *)&orig_passcodeLockViewForStyle);

		NSLog(@"FakePass: loaded in %@ (passcodeSet=%d)", bundleId, gPasscodeSet);
	}
}
