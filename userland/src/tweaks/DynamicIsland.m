#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#import <objc/runtime.h>

static IMP orig_visualProvider = NULL;
static IMP orig_fallbackSetup = NULL;
static IMP orig_saWindowLayout = NULL;

static Class hook_visualProvider(id self, SEL _cmd, id statusBar, BOOL forceFallback) {
	if (orig_visualProvider) {
		Class cls = ((Class(*)(id, SEL, id, BOOL))orig_visualProvider)(self, _cmd, statusBar, forceFallback);
		if (cls && cls != objc_getClass("_UIStatusBarVisualProvider_Fallback")) {
			return cls;
		}
	}
	Class split = objc_getClass("_UIStatusBarVisualProvider_Split");
	return split ? split : objc_getClass("_UIStatusBarVisualProvider_Split58");
}

static void hook_fallbackSetup(id self, SEL _cmd, id containerView) {
	// Suppress rdar:45025538 red fallback label.
	(void)self;
	(void)_cmd;
	(void)containerView;
}

static void hook_saWindowLayout(id self, SEL _cmd) {
	if (orig_saWindowLayout) {
		((void(*)(id, SEL))orig_saWindowLayout)(self, _cmd);
	}
	UIView *v = (UIView *)self;
	CGRect f = v.frame;
	if (f.origin.y < 10.0) {
		f.origin.y = 12.0;
		v.frame = f;
	}
}

static void hook_method(const char *clsName, const char *selName, IMP replacement, IMP *origOut, BOOL isClassMethod) {
	Class cls = objc_getClass(clsName);
	if (!cls) return;
	SEL sel = sel_registerName(selName);
	Method m = isClassMethod ? class_getClassMethod(cls, sel) : class_getInstanceMethod(cls, sel);
	if (!m) return;
	*origOut = method_setImplementation(m, replacement);
}

__attribute__((constructor))
static void dynamic_island_init(void) {
	@autoreleasepool {
		NSString *bid = [[NSBundle mainBundle] bundleIdentifier];
		if (![bid isEqualToString:@"com.apple.springboard"]) return;
		hook_method("_UIStatusBar_Base", "_visualProviderClassForStatusBar:forceUseFallback:",
		    (IMP)hook_visualProvider, &orig_visualProvider, YES);
		hook_method("_UIStatusBarVisualProvider_Fallback", "setupInContainerView:",
		    (IMP)hook_fallbackSetup, &orig_fallbackSetup, NO);
		hook_method("SBSystemApertureWindow", "layoutSubviews",
		    (IMP)hook_saWindowLayout, &orig_saWindowLayout, NO);
	}
}
