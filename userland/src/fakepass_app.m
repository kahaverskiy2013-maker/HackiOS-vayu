/*
 * fakepass_app.m: Companion app (FakePass.ipa) to configure FakePass passcode & Dynamic Island
 * without needing Settings -> Passcode.
 */
#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#include <CommonCrypto/CommonDigest.h>
#include <dlfcn.h>
#include <objc/message.h>
#include <objc/runtime.h>

#define PREFS_PATH @"/var/mobile/Library/Preferences/net.cadoth.fakepass.plist"

static NSString *
generateHashFor(NSString *input, NSString *salt)
{
	if (!input || !salt) return @"";
	NSString *salted = [NSString stringWithFormat:@"%@%@", input, salt];
	const char *str = salted.UTF8String;
	unsigned char hash[CC_SHA512_DIGEST_LENGTH];
	CC_SHA512(str, (CC_LONG)strlen(str), hash);
	NSMutableString *hex = [NSMutableString stringWithCapacity:CC_SHA512_DIGEST_LENGTH * 2];
	for (int i = 0; i < CC_SHA512_DIGEST_LENGTH; i++) {
		[hex appendFormat:@"%02x", hash[i]];
	}
	return hex;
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

static NSMutableDictionary *
readPlist(void)
{
	NSDictionary *d = [NSDictionary dictionaryWithContentsOfFile:PREFS_PATH];
	return d ? [d mutableCopy] : [NSMutableDictionary dictionary];
}

static BOOL
writePlist(NSDictionary *dict)
{
	[[NSFileManager defaultManager] createDirectoryAtPath:[PREFS_PATH stringByDeletingLastPathComponent]
	                          withIntermediateDirectories:YES
	                                           attributes:nil
	                                                error:nil];
	BOOL ok = [dict writeToFile:PREFS_PATH atomically:YES];
	NSUserDefaults *ud = [[NSUserDefaults alloc] initWithSuiteName:PREFS_PATH];
	for (NSString *k in @[@"passcodeHash", @"passcodeSalt", @"passcodeType", @"lockOnRespring", @"dynamicIsland", @"failedAttempts", @"blockTime"]) {
		if (dict[k]) [ud setObject:dict[k] forKey:k];
		else [ud removeObjectForKey:k];
	}
	[ud synchronize];
	CFNotificationCenterPostNotification(CFNotificationCenterGetDarwinNotifyCenter(),
	    CFSTR("com.redwood.fakepass.changed"), NULL, NULL, true);
	return ok;
}

static void
triggerRespring(void)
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

@interface FakePassViewController : UIViewController <UITextFieldDelegate>
@property (nonatomic, strong) UILabel *statusLabel;
@property (nonatomic, strong) UITextField *passField;
@property (nonatomic, strong) UITextField *confirmField;
@property (nonatomic, strong) UISwitch *lockOnRespringSwitch;
@end

@implementation FakePassViewController

- (void)viewDidLoad
{
	[super viewDidLoad];
	self.title = @"FakePass";
	self.view.backgroundColor = [UIColor systemGroupedBackgroundColor];

	UIScrollView *scroll = [[UIScrollView alloc] initWithFrame:self.view.bounds];
	scroll.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
	scroll.keyboardDismissMode = UIScrollViewKeyboardDismissModeOnDrag;
	[self.view addSubview:scroll];

	CGFloat w = self.view.bounds.size.width;
	CGFloat pad = 20.0;
	CGFloat y = 24.0;

	self.statusLabel = [[UILabel alloc] initWithFrame:CGRectMake(pad, y, w - 2 * pad, 36)];
	self.statusLabel.font = [UIFont boldSystemFontOfSize:20];
	self.statusLabel.textAlignment = NSTextAlignmentCenter;
	self.statusLabel.autoresizingMask = UIViewAutoresizingFlexibleWidth;
	[scroll addSubview:self.statusLabel];
	y += 52.0;

	self.passField = [[UITextField alloc] initWithFrame:CGRectMake(pad, y, w - 2 * pad, 44)];
	self.passField.placeholder = @"New Passcode (4/6 digits or text)";
	self.passField.secureTextEntry = YES;
	self.passField.borderStyle = UITextBorderStyleRoundedRect;
	self.passField.keyboardType = UIKeyboardTypeNumberPad;
	self.passField.delegate = self;
	self.passField.autoresizingMask = UIViewAutoresizingFlexibleWidth;
	[scroll addSubview:self.passField];
	y += 56.0;

	self.confirmField = [[UITextField alloc] initWithFrame:CGRectMake(pad, y, w - 2 * pad, 44)];
	self.confirmField.placeholder = @"Confirm Passcode";
	self.confirmField.secureTextEntry = YES;
	self.confirmField.borderStyle = UITextBorderStyleRoundedRect;
	self.confirmField.keyboardType = UIKeyboardTypeNumberPad;
	self.confirmField.delegate = self;
	self.confirmField.autoresizingMask = UIViewAutoresizingFlexibleWidth;
	[scroll addSubview:self.confirmField];
	y += 64.0;

	UIButton *setBtn = [UIButton buttonWithType:UIButtonTypeSystem];
	setBtn.frame = CGRectMake(pad, y, w - 2 * pad, 48);
	[setBtn setTitle:@"Save Passcode" forState:UIControlStateNormal];
	setBtn.titleLabel.font = [UIFont boldSystemFontOfSize:17];
	setBtn.backgroundColor = [UIColor systemBlueColor];
	[setBtn setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
	setBtn.layer.cornerRadius = 12;
	setBtn.autoresizingMask = UIViewAutoresizingFlexibleWidth;
	[setBtn addTarget:self action:@selector(onSetPasscode) forControlEvents:UIControlEventTouchUpInside];
	[scroll addSubview:setBtn];
	y += 60.0;

	UIButton *clearBtn = [UIButton buttonWithType:UIButtonTypeSystem];
	clearBtn.frame = CGRectMake(pad, y, w - 2 * pad, 44);
	[clearBtn setTitle:@"Remove Passcode" forState:UIControlStateNormal];
	clearBtn.titleLabel.font = [UIFont systemFontOfSize:16 weight:UIFontWeightMedium];
	clearBtn.backgroundColor = [UIColor secondarySystemGroupedBackgroundColor];
	[clearBtn setTitleColor:[UIColor systemRedColor] forState:UIControlStateNormal];
	clearBtn.layer.cornerRadius = 12;
	clearBtn.autoresizingMask = UIViewAutoresizingFlexibleWidth;
	[clearBtn addTarget:self action:@selector(onRemovePasscode) forControlEvents:UIControlEventTouchUpInside];
	[scroll addSubview:clearBtn];
	y += 64.0;

	UIView *row1 = [[UIView alloc] initWithFrame:CGRectMake(pad, y, w - 2 * pad, 50)];
	row1.backgroundColor = [UIColor secondarySystemGroupedBackgroundColor];
	row1.layer.cornerRadius = 12;
	row1.autoresizingMask = UIViewAutoresizingFlexibleWidth;
	UILabel *l1 = [[UILabel alloc] initWithFrame:CGRectMake(16, 0, w - 2 * pad - 86, 50)];
	l1.text = @"Lock on Respring";
	l1.autoresizingMask = UIViewAutoresizingFlexibleWidth;
	self.lockOnRespringSwitch = [[UISwitch alloc] initWithFrame:CGRectMake(w - 2 * pad - 66, 9, 51, 31)];
	self.lockOnRespringSwitch.autoresizingMask = UIViewAutoresizingFlexibleLeftMargin;
	[self.lockOnRespringSwitch addTarget:self action:@selector(onToggleChanged) forControlEvents:UIControlEventValueChanged];
	[row1 addSubview:l1];
	[row1 addSubview:self.lockOnRespringSwitch];
	[scroll addSubview:row1];
	y += 66.0;

	UIButton *respringBtn = [UIButton buttonWithType:UIButtonTypeSystem];
	respringBtn.frame = CGRectMake(pad, y, w - 2 * pad, 44);
	[respringBtn setTitle:@"Respring Now" forState:UIControlStateNormal];
	respringBtn.autoresizingMask = UIViewAutoresizingFlexibleWidth;
	[respringBtn addTarget:self action:@selector(onRespring) forControlEvents:UIControlEventTouchUpInside];
	[scroll addSubview:respringBtn];
	y += 60.0;

	scroll.contentSize = CGSizeMake(w, y);
	[self refreshUI];
}

- (void)refreshUI
{
	NSDictionary *d = readPlist();
	BOOL hasPass = [d[@"passcodeHash"] length] > 0;
	self.statusLabel.text = hasPass ? @"Passcode: ON" : @"Passcode: OFF";
	self.statusLabel.textColor = hasPass ? [UIColor systemGreenColor] : [UIColor secondaryLabelColor];
	self.lockOnRespringSwitch.on = d[@"lockOnRespring"] ? [d[@"lockOnRespring"] boolValue] : YES;
}

- (void)showAlert:(NSString *)title msg:(NSString *)msg
{
	UIAlertController *ac = [UIAlertController alertControllerWithTitle:title
	                                                            message:msg
	                                                     preferredStyle:UIAlertControllerStyleAlert];
	[ac addAction:[UIAlertAction actionWithTitle:@"OK" style:UIAlertActionStyleDefault handler:nil]];
	[self presentViewController:ac animated:YES completion:nil];
}

- (void)onSetPasscode
{
	[self.view endEditing:YES];
	NSString *p1 = self.passField.text ?: @"";
	NSString *p2 = self.confirmField.text ?: @"";
	if (p1.length == 0) {
		[self showAlert:@"Error" msg:@"Enter a passcode."];
		return;
	}
	if (![p1 isEqualToString:p2]) {
		[self showAlert:@"Error" msg:@"Passcodes do not match."];
		return;
	}
	NSMutableDictionary *d = readPlist();
	NSString *salt = generateSalt();
	d[@"passcodeSalt"] = salt;
	d[@"passcodeHash"] = generateHashFor(p1, salt);
	NSInteger passcodeType = 3;
	if ([p1 rangeOfString:@"^[0-9]+$" options:NSRegularExpressionSearch].location != NSNotFound) {
		if (p1.length == 4) passcodeType = 0;
		else if (p1.length == 6) passcodeType = 1;
		else passcodeType = 2;
	}
	d[@"passcodeType"] = @(passcodeType);
	d[@"lockOnRespring"] = @(self.lockOnRespringSwitch.isOn);
	[d removeObjectForKey:@"failedAttempts"];
	[d removeObjectForKey:@"blockTime"];
	if (!writePlist(d)) {
		[self showAlert:@"Error" msg:@"Could not write preferences plist."];
		return;
	}
	self.passField.text = @"";
	self.confirmField.text = @"";
	[self refreshUI];
	[self showAlert:@"Saved" msg:@"Passcode is enabled and saved."];
}

- (void)onRemovePasscode
{
	[self.view endEditing:YES];
	NSMutableDictionary *d = readPlist();
	[d removeObjectForKey:@"passcodeHash"];
	[d removeObjectForKey:@"passcodeSalt"];
	[d removeObjectForKey:@"passcodeType"];
	[d removeObjectForKey:@"failedAttempts"];
	[d removeObjectForKey:@"blockTime"];
	if (!writePlist(d)) {
		[self showAlert:@"Error" msg:@"Could not write preferences plist."];
		return;
	}
	[self refreshUI];
	[self showAlert:@"Removed" msg:@"Passcode has been disabled."];
}

- (void)onToggleChanged
{
	NSMutableDictionary *d = readPlist();
	d[@"lockOnRespring"] = @(self.lockOnRespringSwitch.isOn);
	writePlist(d);
}

- (void)onRespring
{
	triggerRespring();
}

@end

@interface FakePassAppDelegate : UIResponder <UIApplicationDelegate>
@property (nonatomic, strong) UIWindow *window;
@end

@implementation FakePassAppDelegate

- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)launchOptions
{
	(void)application;
	(void)launchOptions;
	self.window = [[UIWindow alloc] initWithFrame:[UIScreen mainScreen].bounds];
	UINavigationController *nav = [[UINavigationController alloc]
	    initWithRootViewController:[[FakePassViewController alloc] init]];
	self.window.rootViewController = nav;
	[self.window makeKeyAndVisible];
	return YES;
}

@end

int
main(int argc, char *argv[])
{
	@autoreleasepool {
		return UIApplicationMain(argc, argv, nil, NSStringFromClass([FakePassAppDelegate class]));
	}
}
