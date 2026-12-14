#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#import <objc/message.h>

/*
 * Z26AnimPhysics (v4): silky-smooth synchronized zoom-down/up & tracking physics.
 */

static void (*orig_setDefaultValues)(id, SEL);

static void set_double_prop(id obj, const char *setterName, double val) {
    SEL sel = sel_registerName(setterName);
    if ([obj respondsToSelector:sel]) {
        ((void (*)(id, SEL, double))objc_msgSend)(obj, sel, val);
    }
}

static void apply_smooth_spring(id behavior, double response, double dampingRatio) {
    if (!behavior) return;
    set_double_prop(behavior, "setResponse:", response);
    set_double_prop(behavior, "setDampingRatio:", dampingRatio);
    set_double_prop(behavior, "setTrackingResponse:", 0.08);
    set_double_prop(behavior, "setTrackingDampingRatio:", 0.95);
    set_double_prop(behavior, "setRetargetImpulse:", 0.0);
}

static void hook_setDefaultValues(id self, SEL _cmd) {
    if (orig_setDefaultValues) orig_setDefaultValues(self, _cmd);
    set_double_prop(self, "setIconsFlyInInteractiveResponseMin:", 0.35);
    set_double_prop(self, "setIconsFlyInInteractiveResponseMax:", 0.41);
    set_double_prop(self, "setIconsFlyInInteractiveDampingRatioMin:", 0.94);
    set_double_prop(self, "setIconsFlyInInteractiveDampingRatioMax:", 0.96);
}

#define MAX_HOOKED_GETTERS 32
static SEL g_getterSels[MAX_HOOKED_GETTERS];
static IMP g_origGetters[MAX_HOOKED_GETTERS];
static int g_numGetters = 0;

static id hook_zoomGetter(id self, SEL _cmd) {
    id (*orig)(id, SEL) = NULL;
    for (int i = 0; i < g_numGetters; i++) {
        if (sel_isEqual(g_getterSels[i], _cmd)) {
            orig = (id (*)(id, SEL))g_origGetters[i];
            break;
        }
    }
    id res = orig ? orig(self, _cmd) : nil;
    apply_smooth_spring(res, 0.37, 0.96);
    return res;
}

static void swizzle_getter(Class cls, const char *name) {
    if (g_numGetters >= MAX_HOOKED_GETTERS) return;
    SEL sel = sel_registerName(name);
    Method m = class_getInstanceMethod(cls, sel);
    if (!m) return;
    g_getterSels[g_numGetters] = sel;
    g_origGetters[g_numGetters] = method_setImplementation(m, (IMP)hook_zoomGetter);
    g_numGetters++;
}

__attribute__((constructor))
static void z26_anim_physics_init(void) {
    @autoreleasepool {
        Class animCls = objc_getClass("SBFluidSwitcherAnimationSettings");
        if (animCls) {
            Method mDef = class_getInstanceMethod(animCls, sel_registerName("setDefaultValues"));
            if (mDef) orig_setDefaultValues = (void (*)(id, SEL))method_setImplementation(mDef, (IMP)hook_setDefaultValues);

            static const char *const getters[] = {
                "homeGestureTopRowZoomDownLayoutSettings",
                "homeGestureTopRowZoomDownPositionSettings",
                "homeGestureTopRowZoomDownScaleSettings",
                "homeGestureBottomRowZoomDownLayoutSettings",
                "homeGestureBottomRowZoomDownPositionSettings",
                "homeGestureBottomRowZoomDownScaleSettings",
                "homeGestureSmallWidgetZoomDownLayoutSettings",
                "homeGestureSmallWidgetZoomDownPositionSettings",
                "homeGestureSmallWidgetZoomDownScaleSettings",
                "homeGestureMediumWidgetZoomDownLayoutSettings",
                "homeGestureMediumWidgetZoomDownPositionSettings",
                "homeGestureMediumWidgetZoomDownScaleSettings",
                "homeGestureLargeWidgetZoomDownLayoutSettings",
                "homeGestureLargeWidgetZoomDownPositionSettings",
                "homeGestureLargeWidgetZoomDownScaleSettings",
                "switcherToHomeSettings",
                "iconZoomDownSettings",
                "zoomDownSettings",
                "centerZoomSettings",
                "zoomUpSettings",
                "homeGestureCenterRowZoomUpSettings",
                "homeGestureEdgeRowZoomUpSettings",
                "dosidoSettings",
                "crossblurDosidoSettings",
            };
            for (size_t i = 0; i < sizeof(getters) / sizeof(getters[0]); i++) {
                swizzle_getter(animCls, getters[i]);
            }
        }
        NSLog(@"[Z26AnimPhysics] loaded v5 crisp-smooth (animCls=%s, getters=%d)",
              animCls ? class_getName(animCls) : "none",
              g_numGetters);
    }
}
