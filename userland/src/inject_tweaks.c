/*
 * libredwood-tweaks.dylib: the tweak loader of this port.
 *
 * A tweak is a dylib that a package manager put in /var/jb/usr/lib/TweakInject, beside a property
 * list of the same name whose Filter says which programs it belongs in. Something has to be inside
 * every program to read that directory and open the tweaks that name it; on a jailbroken phone the
 * jailbreak's own hook does it, and ElleKit ships one (ellekit/libinjector.dylib). That one opens
 * here but loads nothing and says nothing about why, so this is ours, which says what it does.
 *
 * ElleKit is still what does the work a tweak asks for: the tweaks link against
 * /var/jb/usr/lib/libsubstrate.dylib (libhooker, CydiaSubstrate), which is ElleKit's libellekit,
 * and that is the engine that replaces functions and methods. Only the finding and opening is ours.
 *
 * It goes into a program either as the one library the kernel inserts (etc/inject.conf, see
 * src/init.c) or because a library of ours that is already there opens it (src/inject_sb.c does,
 * for SpringBoard). Loading it twice is harmless: the second time does nothing.
 *
 * A Filter says any of:
 *   Bundles       the identifier of the program's main bundle (com.apple.springboard)
 *   Executables   the file name of the program (SpringBoard)
 *   Classes       an Objective-C class the program has
 * and takes the tweak if any of them matches, unless Mode is "Any", where all must. A list with no
 * Filter at all belongs in every program, as it does on a phone.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <dirent.h>
#include <dlfcn.h>
#include <execinfo.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>

/*
 * Both places a package may put a tweak: the one ElleKit uses now, and the one Cydia Substrate used,
 * which is a symbolic link to it on a phone -- but a package unpacked on this machine can leave it a
 * real directory, and some packages still write there. Looking in both costs nothing.
 */
static const char *const tweak_dirs[] = {
	"/redwood/TweakInject",
	"/var/jb/usr/lib/TweakInject",
	"/var/jb/Library/MobileSubstrate/DynamicLibraries",
};

static void
say(const char *format, ...)
{
	char line[512];
	va_list args;
	int n, fd;

	va_start(args, format);
	n = vsnprintf(line, sizeof(line), format, args);
	va_end(args);
	if (n <= 0) {
		return;
	}
	fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	if (fd >= 0) {
		(void)write(fd, line, (size_t)(n < (int)sizeof(line) ? n : (int)sizeof(line) - 1));
		close(fd);
	}
}

/* The name this program was started as, and its bundle identifier when it has one yet. */
static const char *
executable_name(void)
{
	static char path[1024];
	uint32_t size = sizeof(path);
	char *slash;

	if (_NSGetExecutablePath(path, &size) != 0) {
		return NULL;
	}
	slash = strrchr(path, '/');
	return slash != NULL ? slash + 1 : path;
}

static bool
bundle_identifier(char *out, size_t size)
{
	CFBundleRef bundle = CFBundleGetMainBundle();
	CFStringRef identifier;

	if (bundle == NULL) {
		return false;
	}
	identifier = CFBundleGetIdentifier(bundle);
	return identifier != NULL && CFStringGetCString(identifier, out, (CFIndex)size, kCFStringEncodingUTF8);
}

/* Does this array of strings hold `want`? */
static bool
array_has(CFArrayRef array, const char *want)
{
	CFIndex count = array != NULL ? CFArrayGetCount(array) : 0;

	for (CFIndex i = 0; i < count; i++) {
		CFStringRef string = CFArrayGetValueAtIndex(array, i);
		char text[256];

		if (CFGetTypeID(string) == CFStringGetTypeID() &&
		    CFStringGetCString(string, text, sizeof(text), kCFStringEncodingUTF8) && strcmp(text, want) == 0) {
			return true;
		}
	}
	return false;
}

static bool
array_has_class(CFArrayRef array)
{
	CFIndex count = array != NULL ? CFArrayGetCount(array) : 0;

	for (CFIndex i = 0; i < count; i++) {
		CFStringRef string = CFArrayGetValueAtIndex(array, i);
		char text[256];

		if (CFGetTypeID(string) == CFStringGetTypeID() &&
		    CFStringGetCString(string, text, sizeof(text), kCFStringEncodingUTF8) && objc_getClass(text) != NULL) {
			return true;
		}
	}
	return false;
}

static CFArrayRef
filter_array(CFDictionaryRef filter, const char *key)
{
	CFStringRef name = CFStringCreateWithCString(NULL, key, kCFStringEncodingUTF8);
	CFArrayRef array = NULL;

	if (name != NULL) {
		CFTypeRef value = CFDictionaryGetValue(filter, name);

		if (value != NULL && CFGetTypeID(value) == CFArrayGetTypeID()) {
			array = value;
		}
		CFRelease(name);
	}
	return array;
}

/* Whether the list at `path` names this program. */
static bool
wanted_here(const char *path, const char *name, const char *identifier)
{
	CFDictionaryRef plist, filter;
	CFArrayRef bundles, executables, classes;
	CFStringRef mode_key, filter_key;
	CFDataRef data;
	CFTypeRef mode;
	bool all, hits[3], wanted;
	int fd, used = 0;
	uint8_t buffer[65536];
	ssize_t n;

	fd = open(path, O_RDONLY);
	n = fd >= 0 ? read(fd, buffer, sizeof(buffer)) : -1;
	if (fd >= 0) {
		close(fd);
	}
	if (n <= 0) {
		return false;
	}
	data = CFDataCreate(NULL, buffer, (CFIndex)n);
	if (data == NULL) {
		return false;
	}
	plist = (CFDictionaryRef)CFPropertyListCreateWithData(NULL, data, kCFPropertyListImmutable, NULL, NULL);
	CFRelease(data);
	if (plist == NULL || CFGetTypeID(plist) != CFDictionaryGetTypeID()) {
		if (plist != NULL) {
			CFRelease(plist);
		}
		say("redwood: tweaks: %s is not a property list\n", path);
		return false;
	}
	filter_key = CFSTR("Filter");
	filter = CFDictionaryGetValue(plist, filter_key);
	if (filter == NULL || CFGetTypeID(filter) != CFDictionaryGetTypeID()) {
		CFRelease(plist);                       /* no Filter: it belongs everywhere */
		return true;
	}
	bundles = filter_array(filter, "Bundles");
	executables = filter_array(filter, "Executables");
	classes = filter_array(filter, "Classes");
	hits[0] = bundles != NULL && identifier != NULL && array_has(bundles, identifier);
	hits[1] = executables != NULL && name != NULL && array_has(executables, name);
	hits[2] = classes != NULL && array_has_class(classes);
	/* Mode "Any" means every kind that is given has to match; by default one is enough. */
	mode_key = CFSTR("Mode");
	mode = CFDictionaryGetValue(filter, mode_key);
	all = mode != NULL && CFGetTypeID(mode) == CFStringGetTypeID() &&
	    CFStringCompare(mode, CFSTR("Any"), 0) == kCFCompareEqualTo;
	used = (bundles != NULL) + (executables != NULL) + (classes != NULL);
	if (used == 0) {
		wanted = true;
	} else if (all) {
		wanted = (bundles == NULL || hits[0]) && (executables == NULL || hits[1]) && (classes == NULL || hits[2]);
	} else {
		wanted = hits[0] || hits[1] || hits[2];
	}
	CFRelease(plist);
	return wanted;
}

static void
load_the_tweaks(void)
{
	char identifier[256];
	const char *name = executable_name();
	const char *who = bundle_identifier(identifier, sizeof(identifier)) ? identifier : NULL;
	int opened = 0, tried = 0;

	for (unsigned d = 0; d < sizeof(tweak_dirs) / sizeof(tweak_dirs[0]); d++) {
		const char *where = tweak_dirs[d];
		struct dirent *entry;
		struct stat st;
		DIR *dir;

		/* the second is usually a link to the first: then it is the same directory, done already */
		if (d > 0 && lstat(where, &st) == 0 && S_ISLNK(st.st_mode)) {
			continue;
		}
		dir = opendir(where);
		if (dir == NULL) {
			continue;                       /* no prefix, or no tweaks in it */
		}
		while ((entry = readdir(dir)) != NULL) {
			char plist[1024], dylib[1024];
			size_t length = strlen(entry->d_name);

			if (length < 7 || strcmp(entry->d_name + length - 6, ".plist") != 0) {
				continue;
			}
			snprintf(plist, sizeof(plist), "%s/%s", where, entry->d_name);
			snprintf(dylib, sizeof(dylib), "%s/%.*s.dylib", where, (int)(length - 6), entry->d_name);
			if (!wanted_here(plist, name, who)) {
				continue;
			}
			tried++;
			if (dlopen(dylib, RTLD_NOW | RTLD_GLOBAL) != NULL) {
				opened++;
				say("redwood: tweaks: %s\n", dylib);
			} else {
				say("redwood: tweaks: %s: %s\n", dylib, dlerror());
			}
		}
		closedir(dir);
	}
	if (tried > 0) {
		say("redwood: tweaks: %s (%s): %d of %d opened\n", name != NULL ? name : "?",
		    who != NULL ? who : "no bundle", opened, tried);
	}
}

static IMP orig_send_actions;

static pid_t
find_proc(const char *target)
{
	int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_ALL, 0 };
	size_t size = 0;

	if (sysctl(mib, 4, NULL, &size, NULL, 0) != 0 || size == 0) {
		return -1;
	}
	struct kinfo_proc *procs = malloc(size);
	if (procs == NULL) {
		return -1;
	}
	pid_t found = -1;
	if (sysctl(mib, 4, procs, &size, NULL, 0) == 0) {
		size_t count = size / sizeof(struct kinfo_proc);
		for (size_t i = 0; i < count; i++) {
			if (strcmp(procs[i].kp_proc.p_comm, target) == 0) {
				found = procs[i].kp_proc.p_pid;
				break;
			}
		}
	}
	free(procs);
	return found;
}

static void
preferences_send_actions(id self, SEL _cmd, id actions, id result)
{
	bool relaunch = false;
	Class relaunch_cls = objc_getClass("SBSRelaunchAction");

	if (actions != nil && relaunch_cls != Nil) {
		id arr = ((id (*)(id, SEL))objc_msgSend)(actions, sel_registerName("allObjects"));
		unsigned long n = arr ? ((unsigned long (*)(id, SEL))objc_msgSend)(arr, sel_registerName("count")) : 0;

		for (unsigned long i = 0; i < n; i++) {
			id a = ((id (*)(id, SEL, unsigned long))objc_msgSend)(arr, sel_registerName("objectAtIndex:"), i);
			if (((BOOL (*)(id, SEL, Class))objc_msgSend)(a, sel_registerName("isKindOfClass:"), relaunch_cls)) {
				relaunch = true;
			}
		}
	}
	if (relaunch) {
		say("redwood: Preferences: SBSRelaunchAction requested (sb pid=%d)\n", (int)find_proc("SpringBoard"));
	}
	if (orig_send_actions != NULL) {
		((void (*)(id, SEL, id, id))orig_send_actions)(self, _cmd, actions, result);
	}
	if (relaunch) {
		pid_t sb_before = find_proc("SpringBoard");

		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 1500000000LL), dispatch_get_global_queue(0, 0), ^{
			pid_t sb_now = find_proc("SpringBoard");
			if (sb_before > 0 && sb_now == sb_before) {
				say("redwood: Preferences: SpringBoard (%d) did not relaunch on its own; restarting it\n", (int)sb_now);
				kill(sb_now, SIGTERM);
				usleep(200000);
				_exit(0);
			}
		});
	}
}

static void
preferences_uncaught_exception(id exc)
{
	if (exc != nil) {
		id name = ((id (*)(id, SEL))objc_msgSend)(exc, sel_registerName("name"));
		id reason = ((id (*)(id, SEL))objc_msgSend)(exc, sel_registerName("reason"));
		id stack = ((id (*)(id, SEL))objc_msgSend)(exc, sel_registerName("callStackSymbols"));
		const char *n = name ? ((const char *(*)(id, SEL))objc_msgSend)(name, sel_registerName("UTF8String")) : "?";
		const char *r = reason ? ((const char *(*)(id, SEL))objc_msgSend)(reason, sel_registerName("UTF8String")) : "?";
		const char *s = stack ? ((const char *(*)(id, SEL))objc_msgSend)(((id (*)(id, SEL))objc_msgSend)(stack, sel_registerName("description")), sel_registerName("UTF8String")) : "";

		say("redwood: Preferences EXCEPTION %s: %s\n%s\n", n ? n : "?", r ? r : "?", s ? s : "");
	}
}

static void
preferences_sigabrt(int sig)
{
	void *frames[32];
	int n = backtrace(frames, 32);
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY);

	say("redwood: Preferences signal %d (%d frames):\n", sig, n);
	if (fd >= 0) {
		backtrace_symbols_fd(frames, n, fd);
		close(fd);
	}
	signal(sig, SIG_DFL);
	raise(sig);
}

static id
ret_empty_array(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	Class arr = objc_getClass("NSArray");
	return arr ? ((id (*)(id, SEL))objc_msgSend)(arr, sel_registerName("array")) : nil;
}

static unsigned long
ret_zero_ulong(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return 0;
}

static BOOL
ret_no(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return NO;
}

static BOOL
ret_yes(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return YES;
}

static id
ret_nil(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return nil;
}

static void
ret_void(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
}

static void
hook_inst(const char *cls_name, const char *sel_name, IMP imp)
{
	Class c = objc_getClass(cls_name);
	Method m = c ? class_getInstanceMethod(c, sel_registerName(sel_name)) : NULL;
	if (m != NULL) {
		method_setImplementation(m, imp);
	}
}

static void
hook_cls(const char *cls_name, const char *sel_name, IMP imp)
{
	Class c = objc_getClass(cls_name);
	Method m = c ? class_getClassMethod(c, sel_registerName(sel_name)) : NULL;
	if (m != NULL) {
		method_setImplementation(m, imp);
	}
}

static void
install_preferences_hooks(void)
{
	const char *name = executable_name();

	if (name == NULL || strcmp(name, "Preferences") != 0) {
		return;
	}
	dlopen("/System/Library/Frameworks/Foundation.framework/Foundation", RTLD_LAZY);
	void (*set_exc)(void (*)(id)) = (void (*)(void (*)(id)))dlsym(RTLD_DEFAULT, "NSSetUncaughtExceptionHandler");
	if (set_exc != NULL) {
		set_exc(preferences_uncaught_exception);
	}
	signal(SIGABRT, preferences_sigabrt);
	dlopen("/System/Library/PrivateFrameworks/FrontBoardServices.framework/FrontBoardServices", RTLD_LAZY);
	Class cls = objc_getClass("FBSSystemService");
	Method m = cls ? class_getInstanceMethod(cls, sel_registerName("sendActions:withResult:")) : NULL;
	if (m != NULL) {
		orig_send_actions = method_setImplementation(m, (IMP)preferences_send_actions);
		say("redwood: Preferences: hooked -[FBSSystemService sendActions:withResult:]\n");
	}
	/*
	 * Settings -> General -> About queries MediaPlayer / MusicLibrary for song/video counts.
	 * Without com.apple.medialibraryd, MusicLibrary falls back to opening
	 * /private/var/mobile/Media/iTunes_Control/iTunes/MediaLibrary.sqlitedb directly and throws
	 * NSGenericException (errno=2) on a libdispatch worker thread -> SIGABRT.
	 */
	if (access("/private/var/mobile/Media/iTunes_Control/iTunes/MediaLibrary.sqlitedb", F_OK) != 0) {
		dlopen("/System/Library/Frameworks/MediaPlayer.framework/MediaPlayer", RTLD_LAZY);
		dlopen("/System/Library/PrivateFrameworks/MusicLibrary.framework/MusicLibrary", RTLD_LAZY);
		hook_cls("MPMediaLibrary", "defaultMediaLibrary", (IMP)ret_nil);
		hook_cls("ML3MusicLibrary", "sharedLibrary", (IMP)ret_nil);
		hook_cls("ML3MusicLibrary", "allLibraries", (IMP)ret_empty_array);
		hook_inst("ML3MusicLibrary", "initWithPath:", (IMP)ret_nil);
		hook_inst("MPMediaLibraryDataProviderML3", "initWithLibrary:", (IMP)ret_nil);
		hook_inst("MPMediaQuery", "items", (IMP)ret_empty_array);
		hook_inst("MPMediaQuery", "_items", (IMP)ret_empty_array);
		hook_inst("MPMediaQuery", "collections", (IMP)ret_empty_array);
		hook_inst("MPMediaQuery", "_countOfItems", (IMP)ret_zero_ulong);
		hook_inst("MPMediaQuery", "_countOfCollections", (IMP)ret_zero_ulong);
		hook_inst("MPMediaQuery", "_hasItems", (IMP)ret_no);
		hook_inst("MPMediaQuery", "_hasCollections", (IMP)ret_no);
		hook_inst("MPMediaLibrary", "_reloadLibraryForContentsChangeWithNotificationInfo:", (IMP)ret_void);
		hook_inst("MPMediaLibrary", "countOfItemsForQuery:", (IMP)ret_zero_ulong);
		hook_inst("MPMediaLibrary", "hasItemsForQuery:", (IMP)ret_no);
		hook_inst("MPMediaLibraryDataProviderML3", "performReadOnlyDatabaseTransactionWithBlock:", (IMP)ret_yes);
		hook_inst("MPMediaLibraryDataProviderML3", "countOfEntitiesForQueryCriteria:", (IMP)ret_zero_ulong);
		hook_inst("MPMediaLibraryDataProviderML3", "hasEntitiesForQueryCriteria:", (IMP)ret_no);
		hook_inst("ML3MusicLibrary", "performReadOnlyDatabaseTransactionWithBlock:", (IMP)ret_yes);
		hook_inst("ML3MusicLibrary", "performDatabaseTransactionWithBlock:", (IMP)ret_yes);
		hook_inst("ML3MusicLibrary", "databaseConnectionAllowingWrites:", (IMP)ret_nil);
		hook_inst("ML3MusicLibrary", "connectionForWriting:", (IMP)ret_nil);
		hook_inst("ML3MusicLibrary", "executeQuery:", (IMP)ret_nil);
		say("redwood: Preferences: guarded MediaPlayer/MusicLibrary against missing MediaLibrary.sqlitedb\n");
	}
}

__attribute__((constructor))
static void
redwood_tweaks_init(void)
{
	static bool done;

	if (done) {
		return;
	}
	done = true;
	load_the_tweaks();
	install_preferences_hooks();
}
