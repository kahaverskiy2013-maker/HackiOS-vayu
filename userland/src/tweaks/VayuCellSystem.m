/*
 * VayuCellSystem.m: Native iOS 16.5 system integration for HackiOS cellular (vayu).
 *
 * 1. Native Apple Status Bar (_UIStatusBar):
 *    Hooks -[_UIStatusBar updateWithData:] to populate cellularEntry directly from
 *    /dev/vayu-cell (real Apple signal bars + carrier "t2" + "LTE" icon, zero overlays).
 * 2. Native Apple Phone.app (com.apple.mobilephone):
 *    Hooks DialerController callButtonPressed: and TUCallCenter dialWithRequest:completion:
 *    to dial/end real calls via /dev/vayu-voice.
 */
#import <UIKit/UIKit.h>
#import <Foundation/Foundation.h>
#import <CallKit/CallKit.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

static void vcs_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void vcs_log(const char *fmt, ...) {
	FILE *f = fopen("/dev/console", "a");
	if (!f) return;
	va_list ap;
	va_start(ap, fmt);
	vfprintf(f, fmt, ap);
	va_end(ap);
	fputc('\n', f);
	fclose(f);
}

/* ---- /dev/vayu-cell ABI ---- */
#define VAYU_CELL_MAGIC   0x43454c4cu
#define VAYU_CELL_VERSION 1

struct vayu_cell_record {
	uint32_t magic, version, size, seq;
	uint64_t updated_ms;
	uint32_t iccid_length, imsi_length;
	int32_t  signal_dbm, rsrq_db, snr_tenth_db;
	uint32_t lac, cid;
	uint16_t mcc, mnc;
	uint8_t  sim_state, card_state, app_state, pin_state, pin_retries;
	uint8_t  reg_state, radio, roam;
	uint32_t flags;
	char     operator_name[64];
	char     iccid_tail[8];
	char     imsi_tail[8];
	uint32_t reserved;
};

/* ---- /dev/vayu-voice ABI ---- */
#define VAYU_VOICE_NUMBER_MAX       32
#define VAYU_VOICE_CALL_VOICE       0x00
#define VAYU_VOICE_CALL_EMERGENCY   0x09

struct vayu_voice_status {
	uint32_t version, service_up, call_count;
	uint8_t  call_id, call_state, call_type, direction;
	uint16_t last_qmi_result, last_qmi_error;
	char     number[VAYU_VOICE_NUMBER_MAX];
};
struct vayu_voice_dial {
	char     number[VAYU_VOICE_NUMBER_MAX];
	uint8_t  call_type;
	uint8_t  call_id;
	uint16_t qmi_error;
};
struct vayu_voice_call_op {
	uint8_t  call_id;
	uint8_t  reserved;
	uint16_t qmi_error;
};

#define VAYU_VOICE_IOC_STATUS   _IOR('V', 1, struct vayu_voice_status)
#define VAYU_VOICE_IOC_DIAL     _IOWR('V', 2, struct vayu_voice_dial)
#define VAYU_VOICE_IOC_END      _IOWR('V', 3, struct vayu_voice_call_op)
#define VAYU_VOICE_IOC_ANSWER   _IOWR('V', 4, struct vayu_voice_call_op)
#define VAYU_VOICE_IOC_REFRESH     _IO('V', 5)
#define VAYU_VOICE_IOC_SET_PROFILE _IOW('V', 6, uint32_t)
#define VAYU_VOICE_IOC_SET_VOLUME  _IOW('V', 7, uint32_t)

/* ---- Cached cellular state (polled on background queue) ---- */
static struct vayu_cell_record g_cell;
static BOOL g_cell_valid = NO;
static __weak id g_lastStatusBar = nil;
static uint8_t g_activeCallId = 1;
static BOOL g_airplaneMode = NO;

static BOOL read_airplane_mode(void) {
	CFPreferencesAppSynchronize(CFSTR("com.redwood.airplane"));
	Boolean valid = false;
	Boolean val = CFPreferencesGetAppBooleanValue(CFSTR("AirplaneMode"), CFSTR("com.redwood.airplane"), &valid);
	if (valid) return val ? YES : NO;
	return NO;
}

static void write_airplane_mode(BOOL on) {
	CFPreferencesSetAppValue(CFSTR("AirplaneMode"), on ? kCFBooleanTrue : kCFBooleanFalse, CFSTR("com.redwood.airplane"));
	CFPreferencesAppSynchronize(CFSTR("com.redwood.airplane"));
	dlopen("/System/Library/PrivateFrameworks/AppSupport.framework/AppSupport", RTLD_LAZY);
	Class rpCls = objc_getClass("RadiosPreferences");
	if (rpCls) {
		@try {
			id rp = [[rpCls alloc] init];
			if ([rp respondsToSelector:@selector(setAirplaneMode:)]) {
				((void (*)(id, SEL, BOOL))objc_msgSend)(rp, @selector(setAirplaneMode:), on);
			}
			if ([rp respondsToSelector:@selector(synchronize)]) {
				[rp performSelector:@selector(synchronize)];
			}
		} @catch (NSException *ex) {}
	}
	CFNotificationCenterPostNotification(CFNotificationCenterGetDarwinNotifyCenter(),
	    CFSTR("com.redwood.airplaneModeChanged"), NULL, NULL, true);
}

static void poll_cell_record(void) {
	struct vayu_cell_record tmp;
	memset(&tmp, 0, sizeof(tmp));
	int fd = open("/dev/vayu-cell", O_RDONLY);
	if (fd >= 0) {
		if (read(fd, &tmp, sizeof(tmp)) == (ssize_t)sizeof(tmp) &&
		    tmp.magic == VAYU_CELL_MAGIC && tmp.version == VAYU_CELL_VERSION) {
			g_cell = tmp;
			g_cell_valid = YES;
		}
		close(fd);
	}
}

static NSInteger signal_bars_from_dbm(int32_t dbm) {
	if (dbm <= -200) return 0;
	if (dbm > -85) return 4;
	if (dbm > -98) return 3;
	if (dbm > -110) return 2;
	return 1;
}

static NSInteger statusbar_type_from_radio(uint8_t radio) {
	switch (radio) {
	case 8:    return 5;  /* LTE (iOS 16: 5=LTE, 6/7=5G) */
	case 0x0c: return 7;  /* 5G */
	case 5:    return 3;  /* 3G / UMTS */
	case 4:    return 2;  /* EDGE / GSM */
	default:   return 0;
	}
}

/* =========================================================================
 * 1. Native Apple Status Bar (_UIStatusBar) Hook
 * ========================================================================= */
static void (*orig_sbUpdateWithData)(id, SEL, id) = NULL;

static void patch_statusbar_data(id data) {
	if (!data) return;

	@try {
		Class boolEntryCls = objc_getClass("_UIStatusBarDataBoolEntry");
		if (boolEntryCls && [data respondsToSelector:@selector(airplaneModeEntry)]) {
			id airEntry = [data valueForKey:@"airplaneModeEntry"];
			airEntry = airEntry ? [airEntry copy] : [[boolEntryCls alloc] init];
			if (airEntry) {
				[airEntry setValue:@(g_airplaneMode) forKey:@"enabled"];
				[airEntry setValue:@(g_airplaneMode) forKey:@"boolValue"];
				[data setValue:airEntry forKey:@"airplaneModeEntry"];
			}
		}
	} @catch (NSException *ex) {}

	if (g_airplaneMode) {
		@try {
			Class entryCls = objc_getClass("_UIStatusBarDataCellularEntry");
			id entry = [data respondsToSelector:@selector(cellularEntry)] ? [data valueForKey:@"cellularEntry"] : nil;
			entry = entry ? [entry copy] : (entryCls ? [[entryCls alloc] init] : nil);
			if (entry) {
				[entry setValue:@NO forKey:@"enabled"];
				[data setValue:entry forKey:@"cellularEntry"];
			}
		} @catch (NSException *ex) {}
		return;
	}

	if (!g_cell_valid) return;
	Class entryCls = objc_getClass("_UIStatusBarDataCellularEntry");
	if (!entryCls) return;

	id entry = nil;
	if ([data respondsToSelector:@selector(cellularEntry)]) {
		entry = [data valueForKey:@"cellularEntry"];
	}
	if (!entry) {
		entry = [[entryCls alloc] init];
	} else {
		entry = [entry copy];
	}
	if (!entry) return;

	@try {
		[entry setValue:@YES forKey:@"enabled"];
		if (g_cell.reg_state == 1) {
			NSInteger bars = signal_bars_from_dbm(g_cell.signal_dbm);
			NSInteger rtype = statusbar_type_from_radio(g_cell.radio);
			NSString *op = g_cell.operator_name[0]
			    ? [NSString stringWithUTF8String:g_cell.operator_name]
			    : @"LTE";
			[entry setValue:@(5) forKey:@"status"];        /* Active */
			[entry setValue:@(rtype) forKey:@"type"];      /* LTE=7 */
			[entry setValue:@(bars) forKey:@"displayValue"];
			[entry setValue:@(bars) forKey:@"rawValue"];
			[entry setValue:op forKey:@"string"];
		} else if (g_cell.sim_state == 4 && g_cell.reg_state == 2) {
			[entry setValue:@(3) forKey:@"status"];        /* Searching */
			[entry setValue:@(0) forKey:@"displayValue"];
			[entry setValue:@"Поиск..." forKey:@"string"];
		} else if (g_cell.sim_state == 1) {
			[entry setValue:@(1) forKey:@"status"];        /* No SIM */
			[entry setValue:@(0) forKey:@"displayValue"];
			[entry setValue:@"Нет SIM" forKey:@"string"];
		} else {
			[entry setValue:@(2) forKey:@"status"];        /* No Service */
			[entry setValue:@(0) forKey:@"displayValue"];
			[entry setValue:@"Нет сети" forKey:@"string"];
		}
		[data setValue:entry forKey:@"cellularEntry"];
	} @catch (NSException *ex) {
		/* Ignore any KVC mismatch on private fields */
	}
}

static void hook_sbUpdateWithData(id self, SEL _cmd, id data) {
	g_lastStatusBar = self;
	if (data && (g_cell_valid || g_airplaneMode)) {
		id copy = [data copy];
		if (copy) {
			patch_statusbar_data(copy);
			orig_sbUpdateWithData(self, _cmd, copy);
			return;
		}
	}
	orig_sbUpdateWithData(self, _cmd, data);
}

static void on_airplane_changed(CFNotificationCenterRef center, void *observer,
    CFStringRef name, const void *object, CFDictionaryRef userInfo) {
	(void)center; (void)observer; (void)name; (void)object; (void)userInfo;
	g_airplaneMode = read_airplane_mode();
	dispatch_async(dispatch_get_main_queue(), ^{
		id sb = g_lastStatusBar;
		if (sb && [sb respondsToSelector:@selector(currentData)]) {
			id cur = [sb valueForKey:@"currentData"];
			if (cur) {
				id copy = [cur copy];
				if (copy) {
					patch_statusbar_data(copy);
					if (orig_sbUpdateWithData) orig_sbUpdateWithData(sb, @selector(updateWithData:), copy);
				}
			}
		}
	});
}

static NSString *(*orig_stringForCellularType)(id, SEL, NSInteger) = NULL;

static NSString *hook_stringForCellularType(id self, SEL _cmd, NSInteger ctype) {
	if (g_cell_valid && g_cell.reg_state == 1) {
		switch (g_cell.radio) {
		case 8:    return @"LTE";
		case 0x0c: return @"5G";
		case 5:    return @"3G";
		case 4:    return @"E";
		default:   break;
		}
	}
	return orig_stringForCellularType ? orig_stringForCellularType(self, _cmd, ctype) : @"LTE";
}

static void install_statusbar_hooks(void) {
	g_airplaneMode = read_airplane_mode();
	CFNotificationCenterAddObserver(CFNotificationCenterGetDarwinNotifyCenter(), NULL,
	    on_airplane_changed, CFSTR("com.redwood.airplaneModeChanged"), NULL,
	    CFNotificationSuspensionBehaviorDeliverImmediately);
	Class cellItemCls = objc_getClass("_UIStatusBarCellularItem");
	if (cellItemCls) {
		Method ms = class_getInstanceMethod(cellItemCls, NSSelectorFromString(@"_stringForCellularType:"));
		if (ms) {
			orig_stringForCellularType = (NSString *(*)(id, SEL, NSInteger))method_getImplementation(ms);
			method_setImplementation(ms, (IMP)hook_stringForCellularType);
		}
	}
	Class cellCondCls = objc_getClass("_UIStatusBarCellularCondensedItem");
	if (cellCondCls) {
		Method mc = class_getInstanceMethod(cellCondCls, NSSelectorFromString(@"_stringForCellularType:"));
		if (mc && method_getImplementation(mc) != (IMP)hook_stringForCellularType) {
			if (!orig_stringForCellularType) {
				orig_stringForCellularType = (NSString *(*)(id, SEL, NSInteger))method_getImplementation(mc);
			}
			method_setImplementation(mc, (IMP)hook_stringForCellularType);
		}
	}
	Class sbCls = objc_getClass("_UIStatusBar");
	if (!sbCls) return;
	Method m = class_getInstanceMethod(sbCls, @selector(updateWithData:));
	if (m) {
		orig_sbUpdateWithData = (void (*)(id, SEL, id))method_getImplementation(m);
		method_setImplementation(m, (IMP)hook_sbUpdateWithData);
	}
	/* Poll /dev/vayu-cell in background and trigger native status bar redraw */
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(3 * NSEC_PER_SEC)),
	    dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
		poll_cell_record();
		dispatch_async(dispatch_get_main_queue(), ^{
			[NSTimer scheduledTimerWithTimeInterval:5.0 repeats:YES block:^(NSTimer *t) {
				dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
					poll_cell_record();
					dispatch_async(dispatch_get_main_queue(), ^{
						id sb = g_lastStatusBar;
						if (sb && [sb respondsToSelector:@selector(currentData)]) {
							id cur = [sb valueForKey:@"currentData"];
							if (cur) {
								id copy = [cur copy];
								if (copy) {
									patch_statusbar_data(copy);
									if (orig_sbUpdateWithData) orig_sbUpdateWithData(sb, @selector(updateWithData:), copy);
								}
							}
						}
					});
				});
			}];
		});
	});
}

/* =========================================================================
 * 2. Native Apple Phone.app (DialerController & TUCallCenter) Hook
 * ========================================================================= */
static NSString *sanitize_phone_number(NSString *raw) {
	if (!raw) return @"";
	NSMutableString *out = [NSMutableString string];
	for (NSUInteger i = 0; i < raw.length && out.length < VAYU_VOICE_NUMBER_MAX - 1; i++) {
		unichar ch = [raw characterAtIndex:i];
		if ((ch >= '0' && ch <= '9') || ch == '+' || ch == '*' || ch == '#') {
			[out appendFormat:@"%C", ch];
		}
	}
	return out;
}

static UIViewController *top_view_controller(void) {
	UIWindow *keyWin = nil;
	for (UIScene *s in [UIApplication sharedApplication].connectedScenes) {
		if ([s isKindOfClass:[UIWindowScene class]]) {
			for (UIWindow *w in ((UIWindowScene *)s).windows) {
				if (w.isKeyWindow) { keyWin = w; break; }
			}
		}
		if (keyWin) break;
	}
	UIViewController *vc = keyWin.rootViewController;
	while (vc.presentedViewController) vc = vc.presentedViewController;
	return vc;
}

@interface VayuInCallViewController : UIViewController
@property (nonatomic, copy) NSString *phoneNumber;
@property (nonatomic, assign) BOOL isIncoming;
@property (nonatomic, assign) uint8_t callId;
@property (nonatomic, strong) UILabel *statusLabel;
@property (nonatomic, strong) NSTimer *timer;
@property (nonatomic, assign) int elapsedSeconds;
@property (nonatomic, assign) int zeroCountTicks;
@property (nonatomic, assign) BOOL sawActiveCall;
@property (nonatomic, assign) BOOL callConnected;
@property (nonatomic, assign) BOOL historyRecorded;
@property (nonatomic, assign) BOOL muted;
@property (nonatomic, assign) BOOL speaker;
@property (nonatomic, strong) id ringPlayer;
@property (nonatomic, assign) int ringToneMode;
@property (nonatomic, strong) UIButton *answerBtn;
@property (nonatomic, strong) UIButton *endBtn;
@property (nonatomic, strong) NSMutableArray<UIView *> *gridViews;
@property (nonatomic, copy) void (^onDismiss)(void);
@end

static NSString *vayu_history_plist_path(void) {
	NSString *home = NSHomeDirectory();
	if (home.length > 0) {
		return [home stringByAppendingPathComponent:@"Documents/vayu_callhistory.plist"];
	}
	return @"/var/mobile/Library/Preferences/com.vayu.callhistory.plist";
}

static NSMutableArray<NSDictionary *> *vayu_load_history_dicts(void) {
	NSArray *arr = [NSArray arrayWithContentsOfFile:vayu_history_plist_path()];
	if (![arr isKindOfClass:[NSArray class]]) {
		arr = [NSArray arrayWithContentsOfFile:@"/var/mobile/Library/Preferences/com.vayu.callhistory.plist"];
	}
	if (![arr isKindOfClass:[NSArray class]]) return [NSMutableArray array];
	NSMutableArray *out = [NSMutableArray arrayWithCapacity:arr.count];
	for (id obj in arr) {
		if ([obj isKindOfClass:[NSDictionary class]]) [out addObject:obj];
	}
	return out;
}

static void vayu_save_history_dicts(NSArray<NSDictionary *> *arr) {
	NSString *path = vayu_history_plist_path();
	NSString *dir = [path stringByDeletingLastPathComponent];
	[[NSFileManager defaultManager] createDirectoryAtPath:dir
	    withIntermediateDirectories:YES attributes:nil error:nil];
	BOOL ok = [arr writeToFile:path atomically:YES];
	vcs_log("VayuCellSystem: save history count=%lu path=%s ok=%d",
	    (unsigned long)arr.count, path.UTF8String, (int)ok);
}

static id vayu_make_ch_recent_call(NSDictionary *d) {
	dlopen("/System/Library/PrivateFrameworks/CallHistory.framework/CallHistory", RTLD_LAZY);
	Class callCls = objc_getClass("CHRecentCall");
	if (!callCls) return nil;
	id call = [[callCls alloc] init];
	if (!call) return nil;
	NSString *num = d[@"callerId"] ?: @"";
	double ts = [d[@"date"] doubleValue];
	double dur = [d[@"duration"] doubleValue];
	NSInteger ctype = d[@"callType"] ? [d[@"callType"] integerValue] : 1;
	NSInteger cstat = d[@"callStatus"] ? [d[@"callStatus"] integerValue] : 2;
	BOOL answered = (cstat == 1 || cstat == 2 || dur > 0);
	@try {
		[call setValue:num forKey:@"callerId"];
		[call setValue:num forKey:@"callerIdFormatted"];
		[call setValue:[NSDate dateWithTimeIntervalSince1970:ts] forKey:@"date"];
		[call setValue:@(dur) forKey:@"duration"];
		[call setValue:@(ctype) forKey:@"callType"];
		[call setValue:@(1) forKey:@"callCategory"];
		[call setValue:@(cstat) forKey:@"callStatus"];
		[call setValue:@(answered) forKey:@"answered"];
		[call setValue:@YES forKey:@"read"];
		[call setValue:@(1) forKey:@"mediaType"];
		[call setValue:@(0) forKey:@"ttyType"];
		[call setValue:@"com.apple.Telephony" forKey:@"serviceProvider"];
		[call setValue:(d[@"uniqueId"] ?: [[NSUUID UUID] UUIDString]) forKey:@"uniqueId"];
		[call setValue:@(2) forKey:@"handleType"];
		Class handleCls = objc_getClass("CHHandle");
		if (handleCls && [handleCls instancesRespondToSelector:NSSelectorFromString(@"initWithType:value:")]) {
			id h = ((id (*)(id, SEL, NSInteger, id))objc_msgSend)(
			    [handleCls alloc], NSSelectorFromString(@"initWithType:value:"), 2, num);
			if (h) {
				[call setValue:[NSSet setWithObject:h] forKey:@"remoteParticipantHandles"];
			}
		}
	} @catch (NSException *ex) {
		NSLog(@"VayuCellSystem: CHRecentCall build error: %@", ex);
	}
	return call;
}

static NSArray *vayu_build_recent_calls(NSPredicate *predicate) {
	NSArray<NSDictionary *> *dicts = vayu_load_history_dicts();
	NSMutableArray *res = [NSMutableArray arrayWithCapacity:dicts.count];
	for (NSDictionary *d in dicts) {
		id c = vayu_make_ch_recent_call(d);
		if (c) [res addObject:c];
	}
	if (predicate) {
		@try {
			return [res filteredArrayUsingPredicate:predicate];
		} @catch (NSException *ex) {
			return res;
		}
	}
	return res;
}

static void vayu_record_call_history_ex(NSString *number, NSTimeInterval duration, BOOL connected, BOOL isIncoming) {
	if (number.length == 0) return;
	NSString *uid = [[NSUUID UUID] UUIDString];
	NSInteger cstat = isIncoming ? (connected ? 1 : 8) : (connected ? 2 : 8);
	NSDictionary *entry = @{
		@"callerId": number,
		@"date": @([[NSDate date] timeIntervalSince1970]),
		@"duration": @(duration),
		@"callType": @(1),
		@"callStatus": @(cstat),
		@"mediaType": @(1),
		@"ttyType": @(0),
		@"uniqueId": uid,
		@"handleType": @(2),
	};
	NSMutableArray *dicts = vayu_load_history_dicts();
	[dicts insertObject:entry atIndex:0];
	if (dicts.count > 200) {
		[dicts removeObjectsInRange:NSMakeRange(200, dicts.count - 200)];
	}
	vayu_save_history_dicts(dicts);
	dispatch_async(dispatch_get_main_queue(), ^{
		[[NSNotificationCenter defaultCenter] postNotificationName:@"CallHistoryDatabaseChangedNotification" object:nil];
	});
	@try {
		dlopen("/System/Library/PrivateFrameworks/CallHistory.framework/CallHistory", RTLD_LAZY);
		Class mgrCls = objc_getClass("CHManager");
		if (!mgrCls) return;
		id mgr = [[mgrCls alloc] init];
		id call = vayu_make_ch_recent_call(entry);
		if (mgr && call && [mgr respondsToSelector:@selector(addToCallHistory:)]) {
			[mgr performSelector:@selector(addToCallHistory:) withObject:call];
		}
	} @catch (NSException *ex) {}
}

static id (*orig_chRecentCalls)(id, SEL) = NULL;
static id (*orig_chRecentCallsPred)(id, SEL, id) = NULL;
static id (*orig_chCallsLimit)(id, SEL, id, NSUInteger, NSUInteger, NSUInteger) = NULL;
static NSUInteger (*orig_chCallCount)(id, SEL) = NULL;
static NSUInteger (*orig_chCallCountPred)(id, SEL, id) = NULL;
static void (*orig_chDeleteCall)(id, SEL, id) = NULL;
static void (*orig_chDeleteAll)(id, SEL) = NULL;

static id hook_chRecentCalls(id self, SEL _cmd) {
	NSArray *local = vayu_build_recent_calls(nil);
	if (local.count > 0) return local;
	return orig_chRecentCalls ? orig_chRecentCalls(self, _cmd) : @[];
}

static id hook_chRecentCallsPred(id self, SEL _cmd, NSPredicate *pred) {
	NSArray *local = vayu_build_recent_calls(pred);
	if (local.count > 0 || vayu_load_history_dicts().count > 0) return local;
	return orig_chRecentCallsPred ? orig_chRecentCallsPred(self, _cmd, pred) : @[];
}

static id hook_chCallsLimit(id self, SEL _cmd, NSPredicate *pred, NSUInteger limit, NSUInteger offset, NSUInteger batchSize) {
	(void)batchSize;
	if (vayu_load_history_dicts().count > 0) {
		NSArray *all = vayu_build_recent_calls(pred);
		if (offset >= all.count) return @[];
		NSUInteger len = all.count - offset;
		if (limit > 0 && len > limit) len = limit;
		return [all subarrayWithRange:NSMakeRange(offset, len)];
	}
	return orig_chCallsLimit ? orig_chCallsLimit(self, _cmd, pred, limit, offset, batchSize) : @[];
}

static NSUInteger hook_chCallCount(id self, SEL _cmd) {
	NSArray *d = vayu_load_history_dicts();
	if (d.count > 0) return d.count;
	return orig_chCallCount ? orig_chCallCount(self, _cmd) : 0;
}

static NSUInteger hook_chCallCountPred(id self, SEL _cmd, NSPredicate *pred) {
	if (vayu_load_history_dicts().count > 0) {
		return vayu_build_recent_calls(pred).count;
	}
	return orig_chCallCountPred ? orig_chCallCountPred(self, _cmd, pred) : 0;
}

static void hook_chDeleteCall(id self, SEL _cmd, id call) {
	@try {
		NSString *uid = [call valueForKey:@"uniqueId"];
		if (uid.length > 0) {
			NSMutableArray *d = vayu_load_history_dicts();
			NSIndexSet *idx = [d indexesOfObjectsPassingTest:^BOOL(NSDictionary *obj, NSUInteger i, BOOL *stop) {
				(void)i; (void)stop;
				return [obj[@"uniqueId"] isEqualToString:uid];
			}];
			if (idx.count > 0) {
				[d removeObjectsAtIndexes:idx];
				vayu_save_history_dicts(d);
				[[NSNotificationCenter defaultCenter] postNotificationName:@"CallHistoryDatabaseChangedNotification" object:nil];
			}
		}
	} @catch (NSException *ex) {}
	if (orig_chDeleteCall) orig_chDeleteCall(self, _cmd, call);
}

static void hook_chDeleteAll(id self, SEL _cmd) {
	vayu_save_history_dicts(@[]);
	[[NSNotificationCenter defaultCenter] postNotificationName:@"CallHistoryDatabaseChangedNotification" object:nil];
	if (orig_chDeleteAll) orig_chDeleteAll(self, _cmd);
}

static id (*orig_chCoalescedCalls)(id, SEL, id, NSUInteger, NSUInteger, NSUInteger) = NULL;
static id hook_chCoalescedCalls(id self, SEL _cmd, NSPredicate *pred, NSUInteger limit, NSUInteger offset, NSUInteger batchSize) {
	vcs_log("VayuCellSystem: CHManager coalescedCallsWithPredicate:%s", pred ? pred.predicateFormat.UTF8String : "nil");
	if (vayu_load_history_dicts().count > 0) {
		return hook_chCallsLimit(self, _cmd, pred, limit, offset, batchSize);
	}
	return orig_chCoalescedCalls ? orig_chCoalescedCalls(self, _cmd, pred, limit, offset, batchSize) : @[];
}

static id (*orig_chFetchSync)(id, SEL, BOOL) = NULL;
static id hook_chFetchSync(id self, SEL _cmd, BOOL coalescing) {
	vcs_log("VayuCellSystem: CHManager fetchRecentCallsSyncWithCoalescing:%d", (int)coalescing);
	NSArray *local = vayu_build_recent_calls(nil);
	if (local.count > 0) return local;
	return orig_chFetchSync ? orig_chFetchSync(self, _cmd, coalescing) : @[];
}

static void install_callhistory_hooks(void) {
	dlopen("/System/Library/PrivateFrameworks/CallHistory.framework/CallHistory", RTLD_LAZY);
	Class mgrCls = objc_getClass("CHManager");
	vcs_log("VayuCellSystem: install_callhistory_hooks CHManager=%p", mgrCls);
	if (!mgrCls) return;
	Method m;
	if ((m = class_getInstanceMethod(mgrCls, NSSelectorFromString(@"recentCalls")))) {
		orig_chRecentCalls = (id (*)(id, SEL))method_getImplementation(m);
		method_setImplementation(m, (IMP)hook_chRecentCalls);
	}
	if ((m = class_getInstanceMethod(mgrCls, NSSelectorFromString(@"recentCallsWithPredicate:")))) {
		orig_chRecentCallsPred = (id (*)(id, SEL, id))method_getImplementation(m);
		method_setImplementation(m, (IMP)hook_chRecentCallsPred);
	}
	if ((m = class_getInstanceMethod(mgrCls, NSSelectorFromString(@"callsWithPredicate:limit:offset:batchSize:")))) {
		orig_chCallsLimit = (id (*)(id, SEL, id, NSUInteger, NSUInteger, NSUInteger))method_getImplementation(m);
		method_setImplementation(m, (IMP)hook_chCallsLimit);
	}
	if ((m = class_getInstanceMethod(mgrCls, NSSelectorFromString(@"coalescedCallsWithPredicate:limit:offset:batchSize:")))) {
		orig_chCoalescedCalls = (id (*)(id, SEL, id, NSUInteger, NSUInteger, NSUInteger))method_getImplementation(m);
		method_setImplementation(m, (IMP)hook_chCoalescedCalls);
	}
	if ((m = class_getInstanceMethod(mgrCls, NSSelectorFromString(@"fetchRecentCallsSyncWithCoalescing:")))) {
		orig_chFetchSync = (id (*)(id, SEL, BOOL))method_getImplementation(m);
		method_setImplementation(m, (IMP)hook_chFetchSync);
	}
	if ((m = class_getInstanceMethod(mgrCls, NSSelectorFromString(@"callCount")))) {
		orig_chCallCount = (NSUInteger (*)(id, SEL))method_getImplementation(m);
		method_setImplementation(m, (IMP)hook_chCallCount);
	}
	if ((m = class_getInstanceMethod(mgrCls, NSSelectorFromString(@"callCountWithPredicate:")))) {
		orig_chCallCountPred = (NSUInteger (*)(id, SEL, id))method_getImplementation(m);
		method_setImplementation(m, (IMP)hook_chCallCountPred);
	}
	if ((m = class_getInstanceMethod(mgrCls, NSSelectorFromString(@"deleteCall:")))) {
		orig_chDeleteCall = (void (*)(id, SEL, id))method_getImplementation(m);
		method_setImplementation(m, (IMP)hook_chDeleteCall);
	}
	if ((m = class_getInstanceMethod(mgrCls, NSSelectorFromString(@"deleteAllCalls")))) {
		orig_chDeleteAll = (void (*)(id, SEL))method_getImplementation(m);
		method_setImplementation(m, (IMP)hook_chDeleteAll);
	}
}

@implementation VayuInCallViewController

- (UIStatusBarStyle)preferredStatusBarStyle {
	return UIStatusBarStyleLightContent;
}

- (void)viewDidLoad {
	[super viewDidLoad];
	self.view.backgroundColor = [UIColor colorWithWhite:0.08 alpha:1.0];

	UIVisualEffectView *blur = [[UIVisualEffectView alloc] initWithEffect:
	    [UIBlurEffect effectWithStyle:UIBlurEffectStyleSystemUltraThinMaterialDark]];
	blur.frame = self.view.bounds;
	blur.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
	[self.view addSubview:blur];

	CGFloat w = self.view.bounds.size.width;
	CGFloat h = self.view.bounds.size.height;

	UILabel *numLbl = [[UILabel alloc] initWithFrame:CGRectMake(24, 96, w - 48, 46)];
	numLbl.text = self.phoneNumber ?: @"";
	numLbl.textColor = [UIColor whiteColor];
	numLbl.font = [UIFont systemFontOfSize:36 weight:UIFontWeightRegular];
	numLbl.textAlignment = NSTextAlignmentCenter;
	numLbl.adjustsFontSizeToFitWidth = YES;
	[self.view addSubview:numLbl];

	self.statusLabel = [[UILabel alloc] initWithFrame:CGRectMake(24, 148, w - 48, 26)];
	self.statusLabel.text = self.isIncoming ? @"Входящий вызов..." : @"Вызов...";
	self.statusLabel.textColor = [UIColor colorWithWhite:0.78 alpha:1.0];
	self.statusLabel.font = [UIFont systemFontOfSize:17 weight:UIFontWeightRegular];
	self.statusLabel.textAlignment = NSTextAlignmentCenter;
	[self.view addSubview:self.statusLabel];

	UIButton *profBtn = [UIButton buttonWithType:UIButtonTypeSystem];
	profBtn.frame = CGRectMake((w - 230) / 2.0, 186, 230, 30);
	profBtn.layer.cornerRadius = 15;
	profBtn.backgroundColor = [UIColor colorWithWhite:1.0 alpha:0.14];
	profBtn.tintColor = [UIColor whiteColor];
	profBtn.titleLabel.font = [UIFont systemFontOfSize:12 weight:UIFontWeightMedium];
	[profBtn setTitle:@"Аудио: 0 (V2-min ECNS)" forState:UIControlStateNormal];
	[profBtn addTarget:self action:@selector(cycleAudioProfile:) forControlEvents:UIControlEventTouchUpInside];
	[self.view addSubview:profBtn];

	self.gridViews = [NSMutableArray array];
	NSArray *titles = @[@"Выкл. звук", @"Клавиши", @"Динамик", @"Добавить", @"FaceTime", @"Контакты"];
	NSArray *icons = @[@"mic.slash.fill", @"circle.grid.3x3.fill", @"speaker.wave.3.fill",
	                   @"plus", @"video.fill", @"person.crop.circle"];
	CGFloat btnSize = 72;
	CGFloat colGap = 28;
	CGFloat rowGap = 34;
	CGFloat gridW = btnSize * 3 + colGap * 2;
	CGFloat startX = (w - gridW) / 2.0;
	CGFloat startY = h * 0.44;

	for (NSUInteger i = 0; i < 6; i++) {
		NSUInteger r = i / 3, c = i % 3;
		CGFloat x = startX + c * (btnSize + colGap);
		CGFloat y = startY + r * (btnSize + rowGap);
		UIButton *b = [UIButton buttonWithType:UIButtonTypeSystem];
		b.frame = CGRectMake(x, y, btnSize, btnSize);
		b.layer.cornerRadius = btnSize / 2.0;
		b.backgroundColor = [UIColor colorWithWhite:1.0 alpha:0.14];
		b.tintColor = [UIColor whiteColor];
		b.tag = (NSInteger)i;
		UIImage *img = [UIImage systemImageNamed:icons[i]
		    withConfiguration:[UIImageSymbolConfiguration configurationWithPointSize:24 weight:UIImageSymbolWeightRegular]];
		[b setImage:img forState:UIControlStateNormal];
		if (i == 0 || i == 2) {
			[b addTarget:self action:@selector(toggleGridButton:) forControlEvents:UIControlEventTouchUpInside];
		} else {
			b.alpha = 0.45;
		}
		if (self.isIncoming) b.hidden = YES;
		[self.view addSubview:b];
		[self.gridViews addObject:b];

		UILabel *cap = [[UILabel alloc] initWithFrame:CGRectMake(x - 10, y + btnSize + 6, btnSize + 20, 18)];
		cap.text = titles[i];
		cap.textColor = [UIColor colorWithWhite:0.9 alpha:1.0];
		cap.font = [UIFont systemFontOfSize:12 weight:UIFontWeightRegular];
		cap.textAlignment = NSTextAlignmentCenter;
		if (self.isIncoming) cap.hidden = YES;
		[self.view addSubview:cap];
		[self.gridViews addObject:cap];
	}

	CGFloat endY = h - 124;
	UIButton *endBtn = [UIButton buttonWithType:UIButtonTypeSystem];
	endBtn.frame = self.isIncoming
	    ? CGRectMake(w * 0.25 - 37, endY, 74, 74)
	    : CGRectMake((w - 74) / 2.0, endY, 74, 74);
	endBtn.layer.cornerRadius = 37;
	endBtn.backgroundColor = [UIColor systemRedColor];
	endBtn.tintColor = [UIColor whiteColor];
	UIImage *endImg = [UIImage systemImageNamed:@"phone.down.fill"
	    withConfiguration:[UIImageSymbolConfiguration configurationWithPointSize:28 weight:UIImageSymbolWeightMedium]];
	[endBtn setImage:endImg forState:UIControlStateNormal];
	[endBtn addTarget:self action:@selector(endCallTapped) forControlEvents:UIControlEventTouchUpInside];
	[self.view addSubview:endBtn];
	self.endBtn = endBtn;

	if (self.isIncoming) {
		UIButton *ansBtn = [UIButton buttonWithType:UIButtonTypeSystem];
		ansBtn.frame = CGRectMake(w * 0.75 - 37, endY, 74, 74);
		ansBtn.layer.cornerRadius = 37;
		ansBtn.backgroundColor = [UIColor systemGreenColor];
		ansBtn.tintColor = [UIColor whiteColor];
		UIImage *ansImg = [UIImage systemImageNamed:@"phone.fill"
		    withConfiguration:[UIImageSymbolConfiguration configurationWithPointSize:28 weight:UIImageSymbolWeightMedium]];
		[ansBtn setImage:ansImg forState:UIControlStateNormal];
		[ansBtn addTarget:self action:@selector(answerCallTapped) forControlEvents:UIControlEventTouchUpInside];
		[self.view addSubview:ansBtn];
		self.answerBtn = ansBtn;
		[self setToneMode:2];
	}

	self.timer = [NSTimer scheduledTimerWithTimeInterval:1.0 target:self selector:@selector(tick)
	    userInfo:nil repeats:YES];
}

- (void)cycleAudioProfile:(UIButton *)sender {
	static uint32_t curProf = 0;
	static NSString *const names[6] = {
		@"0 (V2-min ECNS)",
		@"1 (V2-min RX)",
		@"2 (V2+MFC ECNS)",
		@"3 (V3 RX_DEF)",
		@"4 (V3 TOPO_NONE)",
		@"5 (V2-min NONE)"
	};
	curProf = (curProf + 1) % 6;
	[sender setTitle:[NSString stringWithFormat:@"Аудио: %@", names[curProf]] forState:UIControlStateNormal];
	int fd = open("/dev/vayu-voice", O_RDWR);
	if (fd >= 0) {
		uint32_t p = curProf;
		(void)ioctl(fd, VAYU_VOICE_IOC_SET_PROFILE, &p);
		close(fd);
	}
}

- (void)toggleGridButton:(UIButton *)sender {
	BOOL active = NO;
	if (sender.tag == 0) {
		self.muted = !self.muted;
		active = self.muted;
	} else if (sender.tag == 2) {
		self.speaker = !self.speaker;
		active = self.speaker;
	}
	sender.backgroundColor = active ? [UIColor whiteColor] : [UIColor colorWithWhite:1.0 alpha:0.14];
	sender.tintColor = active ? [UIColor blackColor] : [UIColor whiteColor];
}

- (void)setToneMode:(int)mode {
	if (mode == 0) {
		if (self.ringPlayer) {
			@try { [self.ringPlayer performSelector:@selector(stop)]; } @catch (NSException *ex) {}
			self.ringPlayer = nil;
		}
		self.ringToneMode = 0;
		return;
	}
	if (self.ringPlayer && self.ringToneMode == mode) return;
	[self setToneMode:0];
	@try {
		dlopen("/System/Library/Frameworks/AVFoundation.framework/AVFoundation", RTLD_LAZY);
		Class sessCls = objc_getClass("AVAudioSession");
		if (sessCls) {
			id sess = [sessCls performSelector:@selector(sharedInstance)];
			if ([sess respondsToSelector:@selector(setCategory:error:)]) {
				((BOOL (*)(id, SEL, id, NSError **))objc_msgSend)(sess, @selector(setCategory:error:), @"AVAudioSessionCategoryPlayback", nil);
			}
			if ([sess respondsToSelector:@selector(setActive:error:)]) {
				((BOOL (*)(id, SEL, BOOL, NSError **))objc_msgSend)(sess, @selector(setActive:error:), YES, nil);
			}
		}
		Class playerCls = objc_getClass("AVAudioPlayer");
		if (!playerCls) return;
		const uint32_t sr = 16000;
		const uint32_t totalSamples = (mode == 2) ? (sr * 3) : (sr * 4);
		const uint32_t dataBytes = totalSamples * 2;
		NSMutableData *wav = [NSMutableData dataWithLength:44 + dataBytes];
		uint8_t *b = (uint8_t *)wav.mutableBytes;
		memcpy(b, "RIFF", 4);
		uint32_t riffSz = 36 + dataBytes; memcpy(b + 4, &riffSz, 4);
		memcpy(b + 8, "WAVEfmt ", 8);
		uint32_t fmtSz = 16; memcpy(b + 16, &fmtSz, 4);
		uint16_t pcm = 1, ch = 1, bps = 16, align = 2;
		uint32_t br = sr * 2;
		memcpy(b + 20, &pcm, 2); memcpy(b + 22, &ch, 2);
		memcpy(b + 24, &sr, 4); memcpy(b + 28, &br, 4);
		memcpy(b + 32, &align, 2); memcpy(b + 34, &bps, 2);
		memcpy(b + 36, "data", 4); memcpy(b + 40, &dataBytes, 4);
		int16_t *samples = (int16_t *)(b + 44);
		if (mode == 2) {
			/* Incoming ringtone: 1.2s dual-tone chime (880 Hz + 1100 Hz) + 1.8s silence */
			uint32_t ringLen = (sr * 12) / 10;
			for (uint32_t i = 0; i < ringLen; i++) {
				double t = (double)i / (double)sr;
				double env = 1.0;
				if (i < 160) env = (double)i / 160.0;
				else if (i > ringLen - 160) env = (double)(ringLen - i) / 160.0;
				double mod = 0.5 + 0.5 * sin(2.0 * M_PI * 15.0 * t);
				samples[i] = (int16_t)(env * mod * 6000.0 * (0.5 * sin(2.0 * M_PI * 880.0 * t) + 0.5 * sin(2.0 * M_PI * 1100.0 * t)));
			}
		} else {
			/* Outgoing ringback: 1s 425 Hz tone + 3s silence */
			for (uint32_t i = 0; i < sr; i++) {
				double t = (double)i / (double)sr;
				double env = 1.0;
				if (i < 160) env = (double)i / 160.0;
				else if (i > sr - 160) env = (double)(sr - i) / 160.0;
				samples[i] = (int16_t)(env * 5000.0 * sin(2.0 * M_PI * 425.0 * t));
			}
		}
		id player = ((id (*)(id, SEL, id, NSError **))objc_msgSend)(
		    [playerCls alloc], NSSelectorFromString(@"initWithData:error:"), wav, nil);
		if (player) {
			[player setValue:@(-1) forKey:@"numberOfLoops"];
			[player performSelector:@selector(prepareToPlay)];
			[player performSelector:@selector(play)];
			self.ringPlayer = player;
			self.ringToneMode = mode;
		}
	} @catch (NSException *ex) {
		vcs_log("VayuCellSystem: ringtone error: %s", ex.reason.UTF8String);
	}
}

- (void)switchToActiveCallUI {
	if (self.answerBtn && !self.answerBtn.hidden) {
		self.answerBtn.hidden = YES;
		CGFloat w = self.view.bounds.size.width;
		CGFloat endY = self.view.bounds.size.height - 124;
		[UIView animateWithDuration:0.2 animations:^{
			self.endBtn.frame = CGRectMake((w - 74) / 2.0, endY, 74, 74);
		}];
	}
	for (UIView *v in self.gridViews) {
		v.hidden = NO;
	}
}

- (void)answerCallTapped {
	[self setToneMode:0];
	uint8_t cid = self.callId ? self.callId : (g_activeCallId ? g_activeCallId : 1);
	int afd = open("/dev/vayu-voice", O_RDWR);
	if (afd >= 0) {
		struct vayu_voice_call_op op = { .call_id = cid };
		int r = ioctl(afd, VAYU_VOICE_IOC_ANSWER, &op);
		vcs_log("VayuCellSystem: ANSWER call_id=%u ret=%d qmi_err=%u", cid, r, op.qmi_error);
		close(afd);
	}
	self.sawActiveCall = YES;
	self.callConnected = YES;
	[self switchToActiveCallUI];
}

- (void)dismissInCall {
	[self setToneMode:0];
	[self.timer invalidate];
	self.timer = nil;
	if (self.presentingViewController) {
		[self dismissViewControllerAnimated:YES completion:^{
			if (self.onDismiss) self.onDismiss();
		}];
	} else {
		if (self.onDismiss) self.onDismiss();
	}
}

- (void)tick {
	int sfd = open("/dev/vayu-voice", O_RDONLY);
	if (sfd >= 0) {
		struct vayu_voice_status st;
		memset(&st, 0, sizeof(st));
		int r = ioctl(sfd, VAYU_VOICE_IOC_STATUS, &st);
		close(sfd);
		if (r == 0) {
			if (st.call_count > 0) {
				if (st.call_id) self.callId = st.call_id;
				self.sawActiveCall = YES;
				self.zeroCountTicks = 0;
				if (st.call_state == 3) {
					[self setToneMode:0];
					self.callConnected = YES;
					[self switchToActiveCallUI];
				} else if (!self.callConnected) {
					if (st.call_state == 2) {
						self.statusLabel.text = @"Входящий вызов...";
						[self setToneMode:2];
					} else if (st.call_state == 5) {
						self.statusLabel.text = @"Гудки...";
						[self setToneMode:1];
					} else if (st.call_state == 8 || st.call_state == 9) {
						[self setToneMode:0];
						self.statusLabel.text = @"Завершение...";
					} else if (st.call_state == 1 || st.call_state == 4) {
						[self setToneMode:0];
						self.statusLabel.text = @"Набор номера...";
					}
				}
			} else {
				[self setToneMode:0];
				self.zeroCountTicks++;
				if (self.sawActiveCall || self.zeroCountTicks >= 6) {
					[self.timer invalidate];
					self.timer = nil;
					if (!self.historyRecorded) {
						self.historyRecorded = YES;
						vayu_record_call_history_ex(self.phoneNumber, self.elapsedSeconds, self.callConnected, self.isIncoming);
					}
					self.statusLabel.text = self.callConnected ? @"Вызов завершён" : @"Вызов сброшен";
					dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(1500 * NSEC_PER_MSEC)),
					    dispatch_get_main_queue(), ^{
						[self dismissInCall];
					});
					return;
				}
			}
		}
	}
	if (self.callConnected) {
		self.elapsedSeconds++;
		self.statusLabel.text = [NSString stringWithFormat:@"%02d:%02d",
		    self.elapsedSeconds / 60, self.elapsedSeconds % 60];
	}
}

- (void)endCallTapped {
	[self setToneMode:0];
	[self.timer invalidate];
	self.timer = nil;
	if (!self.historyRecorded) {
		self.historyRecorded = YES;
		vayu_record_call_history_ex(self.phoneNumber, self.elapsedSeconds, self.callConnected, self.isIncoming);
	}
	int efd = open("/dev/vayu-voice", O_RDWR);
	if (efd >= 0) {
		struct vayu_voice_call_op op = { .call_id = self.callId ? self.callId : g_activeCallId };
		(void)ioctl(efd, VAYU_VOICE_IOC_END, &op);
		close(efd);
	}
	[self dismissInCall];
}

@end

@interface VayuCallBridge : NSObject <CXProviderDelegate>
@property (nonatomic, strong) CXProvider *provider;
@property (nonatomic, strong) CXCallController *callController;
@property (nonatomic, strong) NSUUID *activeUUID;
@property (nonatomic, assign) BOOL reportedConnected;
@property (nonatomic, strong) dispatch_source_t pollTimer;
@end

static VayuCallBridge *g_callBridge = nil;

@implementation VayuCallBridge

- (instancetype)init {
	self = [super init];
	if (self) {
		CXProviderConfiguration *cfg = [[CXProviderConfiguration alloc] init];
		cfg.supportsVideo = NO;
		cfg.maximumCallGroups = 1;
		cfg.maximumCallsPerCallGroup = 1;
		cfg.supportedHandleTypes = [NSSet setWithObject:@(CXHandleTypePhoneNumber)];
		_provider = [[CXProvider alloc] initWithConfiguration:cfg];
		[_provider setDelegate:self queue:dispatch_get_main_queue()];
		_callController = [[CXCallController alloc] init];
	}
	return self;
}

- (void)stopPolling {
	if (self.pollTimer) {
		dispatch_source_cancel(self.pollTimer);
		self.pollTimer = nil;
	}
}

- (void)startPollingForUUID:(NSUUID *)uuid {
	[self stopPolling];
	self.reportedConnected = NO;
	dispatch_source_t timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0,
	    dispatch_get_global_queue(QOS_CLASS_UTILITY, 0));
	dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC / 2),
	    NSEC_PER_SEC, NSEC_PER_SEC / 4);
	__weak typeof(self) weakSelf = self;
	dispatch_source_set_event_handler(timer, ^{
		__strong typeof(weakSelf) strongSelf = weakSelf;
		if (!strongSelf || !strongSelf.activeUUID || ![strongSelf.activeUUID isEqual:uuid]) return;
		int sfd = open("/dev/vayu-voice", O_RDONLY);
		if (sfd < 0) return;
		struct vayu_voice_status st;
		memset(&st, 0, sizeof(st));
		int r = ioctl(sfd, VAYU_VOICE_IOC_STATUS, &st);
		close(sfd);
		if (r < 0) return;
		dispatch_async(dispatch_get_main_queue(), ^{
			if (!strongSelf.activeUUID || ![strongSelf.activeUUID isEqual:uuid]) return;
			if (st.call_count == 0) {
				[strongSelf.provider reportCallWithUUID:uuid endedAtDate:[NSDate date]
				    reason:CXCallEndedReasonRemoteEnded];
				strongSelf.activeUUID = nil;
				[strongSelf stopPolling];
			} else if (!strongSelf.reportedConnected && st.call_state == 3) {
				/* 3 = CALL_STATE_CONVERSATION */
				strongSelf.reportedConnected = YES;
				[strongSelf.provider reportOutgoingCallWithUUID:uuid connectedAtDate:[NSDate date]];
			}
		});
	});
	self.pollTimer = timer;
	dispatch_resume(timer);
}

- (void)providerDidReset:(CXProvider *)provider {
	(void)provider;
	[self stopPolling];
	self.activeUUID = nil;
}

- (void)provider:(CXProvider *)provider performStartCallAction:(CXStartCallAction *)action {
	(void)provider;
	[action fulfill];
	[self.provider reportOutgoingCallWithUUID:action.callUUID startedConnectingAtDate:[NSDate date]];
	[self startPollingForUUID:action.callUUID];
}

- (void)provider:(CXProvider *)provider performEndCallAction:(CXEndCallAction *)action {
	(void)provider;
	[self stopPolling];
	int efd = open("/dev/vayu-voice", O_RDWR);
	if (efd >= 0) {
		struct vayu_voice_call_op op = { .call_id = g_activeCallId };
		(void)ioctl(efd, VAYU_VOICE_IOC_END, &op);
		close(efd);
	}
	self.activeUUID = nil;
	[action fulfill];
}

- (void)provider:(CXProvider *)provider performSetMutedCallAction:(CXSetMutedCallAction *)action {
	(void)provider;
	[action fulfill];
}

- (void)provider:(CXProvider *)provider performSetHeldCallAction:(CXSetHeldCallAction *)action {
	(void)provider;
	[action fulfill];
}

- (void)provider:(CXProvider *)provider performPlayDTMFCallAction:(CXPlayDTMFCallAction *)action {
	(void)provider;
	[action fulfill];
}

@end

static void ensure_call_bridge(void) {
	if (!g_callBridge) {
		g_callBridge = [[VayuCallBridge alloc] init];
	}
}

static void vayu_perform_dial(NSString *rawNumber) {
	NSString *num = sanitize_phone_number(rawNumber);
	vcs_log("VayuCellSystem: vayu_perform_dial raw=%s sanitized=%s",
	    rawNumber ? rawNumber.UTF8String : "nil", num.UTF8String);
	if (num.length == 0) return;

	BOOL isEmerg = [num isEqualToString:@"112"] || [num isEqualToString:@"911"];
	int fd = open("/dev/vayu-voice", O_RDWR);
	if (fd < 0) {
		UIViewController *vc = top_view_controller();
		UIAlertController *ac = [UIAlertController alertControllerWithTitle:@"Сотовая связь"
		    message:@"Модем /dev/vayu-voice недоступен." preferredStyle:UIAlertControllerStyleAlert];
		[ac addAction:[UIAlertAction actionWithTitle:@"OK" style:UIAlertActionStyleDefault handler:nil]];
		[vc presentViewController:ac animated:YES completion:nil];
		return;
	}

	struct vayu_voice_dial req;
	memset(&req, 0, sizeof(req));
	strncpy(req.number, num.UTF8String, sizeof(req.number) - 1);
	req.call_type = isEmerg ? VAYU_VOICE_CALL_EMERGENCY : VAYU_VOICE_CALL_VOICE;
	int r = ioctl(fd, VAYU_VOICE_IOC_DIAL, &req);
	int err_saved = errno;
	close(fd);
	vcs_log("VayuCellSystem: VAYU_VOICE_IOC_DIAL r=%d errno=%d qmi_err=%u call_id=%u",
	    r, err_saved, req.qmi_error, req.call_id);

	if (r < 0) {
		UIViewController *vc = top_view_controller();
		NSString *msg = [NSString stringWithFormat:@"Не удалось позвонить на %@ (QMI err %u, errno %d)",
		    num, req.qmi_error, err_saved];
		UIAlertController *ac = [UIAlertController alertControllerWithTitle:@"Сбой вызова"
		    message:msg preferredStyle:UIAlertControllerStyleAlert];
		[ac addAction:[UIAlertAction actionWithTitle:@"OK" style:UIAlertActionStyleDefault handler:nil]];
		[vc presentViewController:ac animated:YES completion:nil];
		return;
	}

	g_activeCallId = req.call_id ? req.call_id : 1;
	dispatch_async(dispatch_get_main_queue(), ^{
		UIViewController *vc = top_view_controller();
		if (vc) {
			VayuInCallViewController *ic = [[VayuInCallViewController alloc] init];
			ic.phoneNumber = num;
			ic.callId = g_activeCallId;
			ic.isIncoming = NO;
			ic.modalPresentationStyle = UIModalPresentationFullScreen;
			[vc presentViewController:ic animated:YES completion:nil];
		} else {
			vcs_log("VayuCellSystem: top_view_controller is nil!");
		}
	});
}

static void (*orig_callButtonPressed)(id, SEL, id) = NULL;

static void hook_callButtonPressed(id self, SEL _cmd, id sender) {
	NSString *num = nil;
	@try {
		id dv = [self valueForKey:@"dialerView"];
		id lcd = [dv valueForKey:@"lcdView"];
		if ([lcd respondsToSelector:@selector(text)]) {
			num = [lcd performSelector:@selector(text)];
		}
	} @catch (NSException *ex) {}
	vcs_log("VayuCellSystem: hook_callButtonPressed num=%s", num ? num.UTF8String : "nil");

	if (num.length > 0) {
		vayu_perform_dial(num);
		return;
	}
	if (orig_callButtonPressed) orig_callButtonPressed(self, _cmd, sender);
}

static void (*orig_tuDialWithRequest)(id, SEL, id, id) = NULL;
static id (*orig_tuDialWithRequestOnly)(id, SEL, id) = NULL;

static NSString *extract_tu_dial_number(id request) {
	NSString *num = nil;
	@try {
		id handle = [request valueForKey:@"handle"];
		num = [handle valueForKey:@"value"];
	} @catch (NSException *ex) {}
	return num;
}

static void hook_tuDialWithRequest(id self, SEL _cmd, id request, id completion) {
	NSString *num = extract_tu_dial_number(request);
	vcs_log("VayuCellSystem: hook_tuDialWithRequest:completion: num=%s", num ? num.UTF8String : "nil");
	if (num.length > 0) {
		dispatch_async(dispatch_get_main_queue(), ^{
			vayu_perform_dial(num);
		});
		return;
	}
	if (orig_tuDialWithRequest) orig_tuDialWithRequest(self, _cmd, request, completion);
}

static id hook_tuDialWithRequestOnly(id self, SEL _cmd, id request) {
	NSString *num = extract_tu_dial_number(request);
	vcs_log("VayuCellSystem: hook_tuDialWithRequestOnly num=%s", num ? num.UTF8String : "nil");
	if (num.length > 0) {
		dispatch_async(dispatch_get_main_queue(), ^{
			vayu_perform_dial(num);
		});
		return nil;
	}
	return orig_tuDialWithRequestOnly ? orig_tuDialWithRequestOnly(self, _cmd, request) : nil;
}

static void install_phone_hooks(void) {
	Class dc = objc_getClass("DialerController");
	if (dc) {
		Method m = class_getInstanceMethod(dc, @selector(callButtonPressed:));
		if (!m) m = class_getInstanceMethod(dc, @selector(_callButtonPressed:));
		if (m) {
			orig_callButtonPressed = (void (*)(id, SEL, id))method_getImplementation(m);
			method_setImplementation(m, (IMP)hook_callButtonPressed);
		}
	}
	Class tu = objc_getClass("TUCallCenter");
	if (tu) {
		SEL s = NSSelectorFromString(@"dialWithRequest:completion:");
		Method m = class_getInstanceMethod(tu, s);
		if (m) {
			orig_tuDialWithRequest = (void (*)(id, SEL, id, id))method_getImplementation(m);
			method_setImplementation(m, (IMP)hook_tuDialWithRequest);
		}
		SEL s1 = NSSelectorFromString(@"dialWithRequest:");
		Method m1 = class_getInstanceMethod(tu, s1);
		if (m1) {
			orig_tuDialWithRequestOnly = (id (*)(id, SEL, id))method_getImplementation(m1);
			method_setImplementation(m1, (IMP)hook_tuDialWithRequestOnly);
		}
	}
}

/* =========================================================================
 * 3. Settings (Preferences) Airplane Mode Hook
 * ========================================================================= */
static id (*orig_prefsSpecifiers)(id, SEL) = NULL;
static id (*orig_getAirplaneMode)(id, SEL, id) = NULL;
static void (*orig_setAirplaneMode)(id, SEL, id, id) = NULL;

static id vayu_getAirplaneMode(id self, SEL _cmd, id specifier) {
	(void)self; (void)_cmd; (void)specifier;
	return @(read_airplane_mode());
}

static void vayu_setAirplaneMode(id self, SEL _cmd, id value, id specifier) {
	(void)self; (void)_cmd; (void)specifier;
	BOOL on = [value respondsToSelector:@selector(boolValue)] ? [value boolValue] : NO;
	write_airplane_mode(on);
}

static id hook_prefsSpecifiers(id self, SEL _cmd) {
	id res = orig_prefsSpecifiers ? orig_prefsSpecifiers(self, _cmd) : nil;
	if (![res isKindOfClass:[NSArray class]]) return res;

	NSMutableArray *specs = [res isKindOfClass:[NSMutableArray class]]
	    ? (NSMutableArray *)res
	    : [res mutableCopy];
	BOOL hasAirplane = NO;
	NSUInteger insertIdx = NSNotFound;
	for (NSUInteger i = 0; i < specs.count; i++) {
		id sp = specs[i];
		NSString *ident = [sp respondsToSelector:@selector(identifier)] ? [sp performSelector:@selector(identifier)] : nil;
		if ([ident isEqualToString:@"AIRPLANE_MODE"]) {
			hasAirplane = YES;
			break;
		}
		if (insertIdx == NSNotFound && ([ident isEqualToString:@"WIFI"] || [ident isEqualToString:@"Bluetooth"])) {
			insertIdx = i;
		}
	}
	if (!hasAirplane) {
		Class psSpecCls = objc_getClass("PSSpecifier");
		if (psSpecCls) {
			NSBundle *puiBundle = [NSBundle bundleWithPath:@"/System/Library/PrivateFrameworks/PreferencesUI.framework"];
			NSString *title = puiBundle
			    ? [puiBundle localizedStringForKey:@"AIRPLANE_MODE" value:@"Авиарежим" table:@"Settings"]
			    : @"Авиарежим";
			if (!title || [title isEqualToString:@"AIRPLANE_MODE"]) title = @"Авиарежим";

			SEL psSel = NSSelectorFromString(@"preferenceSpecifierNamed:target:set:get:detail:cell:edit:");
			if ([psSpecCls respondsToSelector:psSel]) {
				id spec = ((id (*)(id, SEL, id, id, SEL, SEL, Class, NSInteger, Class))objc_msgSend)(
				    psSpecCls, psSel, title, self,
				    @selector(setAirplaneMode:specifier:),
				    @selector(getAirplaneMode:),
				    Nil, (NSInteger)6 /* PSSwitchCell */, Nil);
				if (spec) {
					if ([spec respondsToSelector:@selector(setIdentifier:)]) {
						[spec performSelector:@selector(setIdentifier:) withObject:@"AIRPLANE_MODE"];
					}
					if ([spec respondsToSelector:@selector(setProperty:forKey:)]) {
						((void (*)(id, SEL, id, id))objc_msgSend)(spec, @selector(setProperty:forKey:), @"AirplaneMode", @"iconCache");
						((void (*)(id, SEL, id, id))objc_msgSend)(spec, @selector(setProperty:forKey:), @YES, @"enabled");
					}
					if (insertIdx == NSNotFound || insertIdx > specs.count) insertIdx = 0;
					[specs insertObject:spec atIndex:insertIdx];
				}
			}
		}
	}
	return specs;
}

static void install_preferences_airplane_hooks(void) {
	dlopen("/System/Library/PrivateFrameworks/Preferences.framework/Preferences", RTLD_LAZY);
	dlopen("/System/Library/PrivateFrameworks/PreferencesUI.framework/PreferencesUI", RTLD_LAZY);
	Class puiCls = objc_getClass("PSUIPrefsListController");
	if (!puiCls) return;

	Method mSpec = class_getInstanceMethod(puiCls, @selector(specifiers));
	if (mSpec) {
		orig_prefsSpecifiers = (id (*)(id, SEL))method_getImplementation(mSpec);
		method_setImplementation(mSpec, (IMP)hook_prefsSpecifiers);
	}
	Method mGet = class_getInstanceMethod(puiCls, NSSelectorFromString(@"getAirplaneMode:"));
	if (mGet) {
		orig_getAirplaneMode = (id (*)(id, SEL, id))method_getImplementation(mGet);
		method_setImplementation(mGet, (IMP)vayu_getAirplaneMode);
	} else {
		class_addMethod(puiCls, NSSelectorFromString(@"getAirplaneMode:"), (IMP)vayu_getAirplaneMode, "@@:@");
	}
	Method mSet = class_getInstanceMethod(puiCls, NSSelectorFromString(@"setAirplaneMode:specifier:"));
	if (mSet) {
		orig_setAirplaneMode = (void (*)(id, SEL, id, id))method_getImplementation(mSet);
		method_setImplementation(mSet, (IMP)vayu_setAirplaneMode);
	} else {
		class_addMethod(puiCls, NSSelectorFromString(@"setAirplaneMode:specifier:"), (IMP)vayu_setAirplaneMode, "v@:@@");
	}
}

static UIWindow *g_incomingWindow = nil;
static uint8_t g_dismissedIncomingCallId = 0;

static void present_incoming_call_ui(uint8_t callId, NSString *number) {
	if (g_incomingWindow) return;
	vcs_log("VayuCellSystem: presenting incoming UI call_id=%u num=%s",
	    callId, number ? number.UTF8String : "nil");
	UIWindowScene *activeScene = nil;
	for (UIScene *scene in [UIApplication sharedApplication].connectedScenes) {
		if ([scene isKindOfClass:[UIWindowScene class]] &&
		    scene.activationState == UISceneActivationStateForegroundActive) {
			activeScene = (UIWindowScene *)scene;
			break;
		}
	}
	if (!activeScene) {
		for (UIScene *scene in [UIApplication sharedApplication].connectedScenes) {
			if ([scene isKindOfClass:[UIWindowScene class]]) {
				activeScene = (UIWindowScene *)scene;
				break;
			}
		}
	}
	UIWindow *win = activeScene
	    ? [[UIWindow alloc] initWithWindowScene:activeScene]
	    : [[UIWindow alloc] initWithFrame:[UIScreen mainScreen].bounds];
	win.windowLevel = UIWindowLevelAlert + 10;

	VayuInCallViewController *ic = [[VayuInCallViewController alloc] init];
	ic.isIncoming = YES;
	ic.callId = callId ? callId : 1;
	ic.phoneNumber = (number.length > 0) ? number : @"Неизвестный номер";
	ic.onDismiss = ^{
		g_dismissedIncomingCallId = callId;
		g_incomingWindow.hidden = YES;
		g_incomingWindow = nil;
	};
	win.rootViewController = ic;
	[win makeKeyAndVisible];
	g_incomingWindow = win;
}

static void start_incoming_call_monitor(void) {
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(4 * NSEC_PER_SEC)),
	    dispatch_get_main_queue(), ^{
		[NSTimer scheduledTimerWithTimeInterval:1.0 repeats:YES block:^(NSTimer *t) {
			(void)t;
			if (g_airplaneMode || g_incomingWindow) return;
			dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
				int fd = open("/dev/vayu-voice", O_RDONLY);
				if (fd < 0) return;
				struct vayu_voice_status st;
				memset(&st, 0, sizeof(st));
				int r = ioctl(fd, VAYU_VOICE_IOC_STATUS, &st);
				close(fd);
				if (r != 0) return;
				dispatch_async(dispatch_get_main_queue(), ^{
					if (st.call_count == 0) {
						g_dismissedIncomingCallId = 0;
						return;
					}
					if (st.call_state == 2 /* INCOMING */ &&
					    st.call_id != g_dismissedIncomingCallId && !g_incomingWindow) {
						NSString *num = st.number[0]
						    ? [NSString stringWithUTF8String:st.number]
						    : @"Неизвестный номер";
						present_incoming_call_ui(st.call_id, num);
					}
				});
			});
		}];
	});
}

__attribute__((constructor))
static void vayu_cell_system_init(void) {
	NSString *bid = [NSBundle mainBundle].bundleIdentifier;
	if (!bid) return;
	vcs_log("VayuCellSystem: init in %s home=%s", bid.UTF8String, NSHomeDirectory().UTF8String);
	if ([bid isEqualToString:@"com.apple.springboard"]) {
		install_statusbar_hooks();
		install_callhistory_hooks();
		start_incoming_call_monitor();
	} else if ([bid isEqualToString:@"com.apple.mobilephone"]) {
		install_callhistory_hooks();
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(1 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
			install_phone_hooks();
		});
	} else if ([bid isEqualToString:@"com.apple.Preferences"]) {
		install_preferences_airplane_hooks();
	}
}
