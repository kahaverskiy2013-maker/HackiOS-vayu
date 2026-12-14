/*
 * libredwood-app.dylib: code of ours inside an application, to find out why it dies (see inject.c
 * for how it gets there; build.sh's INJECT names the programs).
 *
 * An application that is launched and gone again in a third of a second leaves nothing behind here:
 * there is no crash reporter in this system, and what it writes on its standard error goes nowhere.
 * This gives it a standard error -- the console -- so that the Swift runtime's last words are read,
 * and says the frames of the stack when a signal kills it, under the dyld shared cache's slide,
 * which `ipsw dyld a2s <cache> <address>` turns back into names.
 */
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <spawn.h>
#include <sys/stat.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <execinfo.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <mach-o/dyld.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

extern const void *_dyld_get_shared_cache_range(size_t *length);
extern void *objc_setExceptionPreprocessor(void *fn);

#define CACHE_BASE 0x180000000UL

static uintptr_t slide;
static int console = -1;
static const char *who = "?";

static void
say(const char *text, size_t length)
{
	if (console < 0) {
		console = open("/dev/console", O_WRONLY);
	}
	(void)write(console >= 0 ? console : 2, text, length);
}

static void
killed(int number, siginfo_t *info, void *context)
{
	void *frames[32];
	char line[1600];
	int n = backtrace(frames, 32), k;

	(void)context;
	k = snprintf(line, sizeof(line), "redwood: %s: SIGNAL %d at %p (the cache's slide %#lx), the stack:", who, number,
	    info != NULL ? info->si_addr : NULL, (unsigned long)slide);
	for (int i = 0; i < n && k < (int)sizeof(line) - 96; i++) {
		Dl_info dli;
		if (dladdr(frames[i], &dli) != 0 && dli.dli_fname != NULL) {
			const char *base = strrchr(dli.dli_fname, '/');
			base = base ? base + 1 : dli.dli_fname;
			k += snprintf(line + k, sizeof(line) - (size_t)k, " %s+%#lx",
			    base, (unsigned long)((uintptr_t)frames[i] - (uintptr_t)dli.dli_fbase));
		} else {
			k += snprintf(line + k, sizeof(line) - (size_t)k, " %#lx",
			    (unsigned long)((uintptr_t)frames[i] - slide));
		}
	}
	line[k++] = '\n';
	say(line, (size_t)k);
	signal(number, SIG_DFL);
	raise(number);
}

/*
 * Two things an application does on its way to a download, said out loud. Sileo queues a package and
 * nothing happens: no connection is made and no error is shown, so the question is how far it gets --
 * does it ask UIKit for a background task (a round trip to another daemon, which can wait for ever if
 * that daemon does not answer), and does it ever start a URL session task, for what address.
 */
static unsigned long (*begin_task)(id, SEL, id);
static void (*resume_task)(id, SEL);

static unsigned long
watched_begin_task(id self, SEL cmd, id handler)
{
	unsigned long task;
	char line[160];
	int n;

	n = snprintf(line, sizeof(line), "redwood: %s: asking UIKit for a background task\n", who);
	say(line, (size_t)(n > 0 ? n : 0));
	task = begin_task(self, cmd, handler);
	n = snprintf(line, sizeof(line), "redwood: %s: the background task is %lu\n", who, task);
	say(line, (size_t)(n > 0 ? n : 0));
	return task;
}

static void
watched_resume_task(id self, SEL cmd)
{
	const char *(*string)(id, SEL) = (const char *(*)(id, SEL))objc_msgSend;
	id (*get)(id, SEL) = (id (*)(id, SEL))objc_msgSend;
	const char *url = "?";
	char line[700];
	id request, address, text;
	int n;

	request = get(self, sel_registerName("originalRequest"));
	address = request != NULL ? get(request, sel_registerName("URL")) : NULL;
	text = address != NULL ? get(address, sel_registerName("absoluteString")) : NULL;
	if (text != NULL) {
		url = string(text, sel_registerName("UTF8String"));
	}
	n = snprintf(line, sizeof(line), "redwood: %s: starting a session task for %s\n", who,
	    url != NULL ? url : "?");
	say(line, (size_t)(n > 0 ? n : 0));
	resume_task(self, cmd);
}

/*
 * One setting of Sileo's, set for it at every start: "Show Packages From Canister" (ShowProvisional,
 * on by default). Canister is the search service Sileo asks about packages, and where its servers
 * cannot be reached the asking never stops -- 3810 session tasks in two minutes in one run here,
 * and the download of a package never gets its turn among them. With the setting off Sileo keeps to
 * the repositories themselves, which work. The prefix lives in memory and is new at every boot, so
 * there is nowhere to keep this but here. It is done on the main queue, not here in the library's
 * own initializer: at that point Foundation is loaded but has not run its own initializers yet, and
 * asking it for the defaults then kills the application before it says a word.
 */
static void
keep_to_the_repositories(void)
{
	id (*get)(id, SEL) = (id (*)(id, SEL))objc_msgSend;
	id (*from_text)(id, SEL, const char *) = (id (*)(id, SEL, const char *))objc_msgSend;
	void (*set_bool)(id, SEL, signed char, id) = (void (*)(id, SEL, signed char, id))objc_msgSend;
	id defaults = (id)objc_getClass("NSUserDefaults");
	id key = from_text((id)objc_getClass("NSString"), sel_registerName("stringWithUTF8String:"), "ShowProvisional");

	if (defaults == NULL || key == NULL) {
		return;
	}
	defaults = get(defaults, sel_registerName("standardUserDefaults"));
	if (defaults != NULL) {
		set_bool(defaults, sel_registerName("setBool:forKey:"), 0, key);
		say("redwood: Sileo: its Canister search is turned off (it is not reachable here)\n", 73);
	}
}

/*
 * apt-get install, not its simulation (-s...): the one that ends in "Unable to fetch some archives"
 * when Sileo runs it and installs the package when a terminal runs the same command.
 */
static int
apt_install(char *const argv[])
{
	int install = 0;

	if (argv == NULL || argv[0] == NULL || strcmp(argv[0], "apt-get") != 0) {
		return 0;
	}
	for (int i = 1; argv[i] != NULL; i++) {
		if (argv[i][0] == '-' && argv[i][1] == 's') {
			return 0;
		}
		install |= strcmp(argv[i], "install") == 0;
	}
	return install;
}

/*
 * What apt says goes to Sileo, which shows a line of it at most. Run the same apt-get, with the same
 * descriptors, credential and environment, under a shell that first says on the console who it runs
 * as, what lies in apt's archives and what Sileo's index says of the package, and afterwards how apt
 * ended and what the archives hold then. This is how "Unable to fetch some archives" was found: the
 * archives were empty, Sileo's /bin/mv having never run.
 */
static int
spawn_apt_said(pid_t *pid, const posix_spawn_file_actions_t *actions, const posix_spawnattr_t *attr,
    char *const argv[], char *const envp[])
{
	static char script[] =
	    "exec 7>/dev/console; J=/var/jb\n"
	    "echo \"redwood: apt-get runs as $($J/usr/bin/id), in $(pwd)\" >&7\n"
	    "$J/bin/ls -ln $J/var/cache/apt/archives $J/var/lib/apt/sileolists >&7 2>&1\n"
	    "for a in \"$@\"; do case $a in -*|install) ;; *) p=${a%%=*}\n"
	    "  echo \"redwood: $p in sileolists:\" >&7\n"
	    "  $J/usr/bin/grep -h -A30 \"^Package: $p\\$\" $J/var/lib/apt/sileolists/*Packages 2>&1 | $J/usr/bin/head -40 >&7 ;; esac; done\n"
	    "$J/usr/bin/apt-get \"$@\"\n"
	    "s=$?; echo \"redwood: apt-get exits $s; its archives after:\" >&7\n"
	    "$J/bin/ls -ln $J/var/cache/apt/archives >&7 2>&1; exit $s\n";
	char *wrapped[96];
	int k = 0;

	for (int i = 0; envp != NULL && envp[i] != NULL; i++) {
		char line[600];
		int n = snprintf(line, sizeof(line), "redwood: %s: apt-get's environment: %s\n", who, envp[i]);

		say(line, (size_t)(n < (int)sizeof(line) ? n : (int)sizeof(line) - 1));
	}
	wrapped[k++] = "sh";
	wrapped[k++] = "-c";
	wrapped[k++] = script;
	wrapped[k++] = "apt-get";
	for (int i = 1; argv[i] != NULL && k < 95; i++) {
		wrapped[k++] = argv[i];
	}
	wrapped[k] = NULL;
	return posix_spawn(pid, "/var/jb/bin/sh", actions, attr, wrapped, envp);
}

/*
 * Every program the application starts, with its arguments. Sileo does everything to the system by
 * spawning its set-user-ID helper, which execs apt or dpkg; the arguments are the whole question
 * when apt's answer to Sileo differs from apt's answer on the command line.
 */
static int
watched_spawn(pid_t *pid, const char *path, const posix_spawn_file_actions_t *actions,
    const posix_spawnattr_t *attr, char *const argv[], char *const envp[])
{
	char line[1200];
	int n = snprintf(line, sizeof(line), "redwood: %s: (uid %d) spawns %s", who, (int)getuid(),
	    path != NULL ? path : "?");

	for (int i = 0; argv != NULL && argv[i] != NULL && n < (int)sizeof(line) - 40; i++) {
		n += snprintf(line + n, sizeof(line) - (size_t)n, " %s", argv[i]);
	}
	/*
	 * The size of what it is about to move, while the file is still there: apt refuses the
	 * package Sileo puts in its archives ("Unable to fetch some archives") and takes the very
	 * same package when apt itself fetched it, so the first thing to know is whether the file
	 * is whole.
	 */
	if (argv != NULL && argv[0] != NULL && strcmp(argv[0], "mv") == 0 && argv[1] != NULL) {
		struct stat st;

		if (stat(argv[1], &st) == 0) {
			n += snprintf(line + n, sizeof(line) - (size_t)n, " [%lld bytes]", (long long)st.st_size);
		} else {
			n += snprintf(line + n, sizeof(line) - (size_t)n, " [no such file]");
		}
	}
	n += snprintf(line + n, sizeof(line) - (size_t)n, "\n");
	say(line, (size_t)n);
	if (apt_install(argv)) {
		return spawn_apt_said(pid, actions, attr, argv, envp);
	}
	n = posix_spawn(pid, path, actions, attr, argv, envp);
	if (n != 0) {
		char said[300];
		int k = snprintf(said, sizeof(said), "redwood: %s: ... and that spawn failed: %s\n", who, strerror(n));

		say(said, (size_t)(k < (int)sizeof(said) ? k : (int)sizeof(said) - 1));
	}
	return n;
}

/*
 * A file the application moves or copies itself (NSFileManager, under Swift's FileManager), when it
 * fails: from where, to where, and what the error says. Sileo moves each download into place this
 * way, and says only "The operation couldn't be completed. No such file or directory".
 */
static const char *
text_of(id object)
{
	id (*get)(id, SEL) = (id (*)(id, SEL))objc_msgSend;
	const char *(*utf8)(id, SEL) = (const char *(*)(id, SEL))objc_msgSend;
	id text;

	if (object == NULL) {
		return "(nil)";
	}
	text = (class_respondsToSelector(object_getClass(object), sel_registerName("path")) ?
	    get(object, sel_registerName("path")) : get(object, sel_registerName("description")));
	return text != NULL ? utf8(text, sel_registerName("UTF8String")) : "?";
}

static signed char (*move_url)(id, SEL, id, id, id *), (*copy_url)(id, SEL, id, id, id *);
static signed char (*move_path)(id, SEL, id, id, id *), (*copy_path)(id, SEL, id, id, id *);

static signed char
file_said(const char *what, signed char ok, id from, id to, id error)
{
	if (!ok) {
		char line[1400];
		int n = snprintf(line, sizeof(line), "redwood: %s: %s %s -> %s failed: %s\n", who, what, text_of(from),
		    text_of(to), error != NULL ? text_of(error) : "(no error given)");

		say(line, (size_t)(n < (int)sizeof(line) ? n : (int)sizeof(line) - 1));
	}
	return ok;
}

static signed char
watched_move_url(id self, SEL cmd, id from, id to, id *error)
{
	id mine = NULL;
	signed char ok = move_url(self, cmd, from, to, error != NULL ? error : &mine);

	return file_said("moveItemAtURL", ok, from, to, error != NULL ? *error : mine);
}

static signed char
watched_copy_url(id self, SEL cmd, id from, id to, id *error)
{
	id mine = NULL;
	signed char ok = copy_url(self, cmd, from, to, error != NULL ? error : &mine);

	return file_said("copyItemAtURL", ok, from, to, error != NULL ? *error : mine);
}

static signed char
watched_move_path(id self, SEL cmd, id from, id to, id *error)
{
	id mine = NULL;
	signed char ok = move_path(self, cmd, from, to, error != NULL ? error : &mine);

	return file_said("moveItemAtPath", ok, from, to, error != NULL ? *error : mine);
}

static signed char
watched_copy_path(id self, SEL cmd, id from, id to, id *error)
{
	id mine = NULL;
	signed char ok = copy_path(self, cmd, from, to, error != NULL ? error : &mine);

	return file_said("copyItemAtPath", ok, from, to, error != NULL ? *error : mine);
}

__attribute__((used)) static struct {
	const void *ours, *theirs;
} spawn_interpose __attribute__((section("__DATA,__interpose"))) = {
	(const void *)watched_spawn, (const void *)posix_spawn
};

static id (*orig_group_url)(id, SEL, id);

static id
watched_group_url(id self, SEL cmd, id group_id)
{
	id url = orig_group_url(self, cmd, group_id);
	if (url != NULL || group_id == NULL) {
		return url;
	}
	const char *gid = ((const char *(*)(id, SEL))objc_msgSend)(group_id, sel_registerName("UTF8String"));
	if (gid != NULL) {
		char path[256];
		snprintf(path, sizeof(path), "/var/mobile/Library/GroupContainers/%s", gid);
		mkdir("/var/mobile/Library/GroupContainers", 0777);
		chmod("/var/mobile/Library/GroupContainers", 0777);
		mkdir(path, 0777);
		chmod(path, 0777);
		id ns_path = ((id (*)(id, SEL, const char *))objc_msgSend)(
		    (id)objc_getClass("NSString"), sel_registerName("stringWithUTF8String:"), path);
		if (ns_path != NULL) {
			url = ((id (*)(id, SEL, id, BOOL))objc_msgSend)(
			    (id)objc_getClass("NSURL"), sel_registerName("fileURLWithPath:isDirectory:"),
			    ns_path, YES);
			char line[320];
			int n = snprintf(line, sizeof(line), "redwood: %s: fallback group container %s\n", who, path);
			say(line, (size_t)(n > 0 ? n : 0));
			return url;
		}
	}
	return NULL;
}

static id (*prev_exc_preproc)(id);

static id
watched_exception_preproc(id ex)
{
	if (ex != NULL) {
		id name_obj = ((id (*)(id, SEL))objc_msgSend)(ex, sel_registerName("name"));
		id reason_obj = ((id (*)(id, SEL))objc_msgSend)(ex, sel_registerName("reason"));
		const char *ename = name_obj ? ((const char *(*)(id, SEL))objc_msgSend)(name_obj, sel_registerName("UTF8String")) : "?";
		const char *ereason = reason_obj ? ((const char *(*)(id, SEL))objc_msgSend)(reason_obj, sel_registerName("UTF8String")) : "?";
		char line[512];
		int n = snprintf(line, sizeof(line), "redwood: %s: objc_exception: %s: %s\n",
		    who ? who : "?", ename ? ename : "?", ereason ? ereason : "?");
		say(line, (size_t)(n > 0 ? (n < (int)sizeof(line) ? n : (int)sizeof(line) - 1) : 0));
	}
	return prev_exc_preproc ? prev_exc_preproc(ex) : ex;
}

static id
fallback_icloud_id(void)
{
	id bundle = ((id (*)(id, SEL))objc_msgSend)((id)objc_getClass("NSBundle"), sel_registerName("mainBundle"));
	id bid = bundle ? ((id (*)(id, SEL))objc_msgSend)(bundle, sel_registerName("bundleIdentifier")) : NULL;
	const char *s = bid ? ((const char *(*)(id, SEL))objc_msgSend)(bid, sel_registerName("UTF8String")) : "app";
	char buf[256];
	snprintf(buf, sizeof(buf), "iCloud.%s", s ? s : "app");
	return ((id (*)(id, SEL, const char *))objc_msgSend)(
	    (id)objc_getClass("NSString"), sel_registerName("stringWithUTF8String:"), buf);
}

static id
ck_stub_sig(id self, SEL cmd, SEL aSel)
{
	(void)self; (void)cmd; (void)aSel;
	return ((id (*)(id, SEL, const char *))objc_msgSend)(
	    (id)objc_getClass("NSMethodSignature"),
	    sel_registerName("signatureWithObjCTypes:"), "v@:");
}

static void
ck_stub_fwd(id self, SEL cmd, id inv)
{
	(void)self; (void)cmd; (void)inv;
}

static id
ck_stub_id(id self, SEL cmd)
{
	(void)self; (void)cmd;
	return fallback_icloud_id();
}

static id
ck_stub_self(id self, SEL cmd)
{
	(void)cmd;
	return self;
}

static void
ck_stub_acct(id self, SEL cmd, id block)
{
	(void)self; (void)cmd;
	if (block != NULL) {
		((void (^)(long long, id))block)(3, NULL);
	}
}

static void
ck_stub_fetch(id self, SEL cmd, id block)
{
	(void)self; (void)cmd;
	if (block != NULL) {
		id dom = ((id (*)(id, SEL, const char *))objc_msgSend)(
		    (id)objc_getClass("NSString"), sel_registerName("stringWithUTF8String:"), "CKErrorDomain");
		id err = ((id (*)(id, SEL, id, long long, id))objc_msgSend)(
		    (id)objc_getClass("NSError"), sel_registerName("errorWithDomain:code:userInfo:"),
		    dom, (long long)9, NULL);
		((void (^)(id, id))block)(NULL, err);
	}
}

static id
make_ck_stub(void)
{
	static Class stub_cls = NULL;
	if (stub_cls == NULL) {
		Class nsobj = objc_getClass("NSObject");
		stub_cls = objc_allocateClassPair(nsobj, "RedwoodCKStub", 0);
		if (stub_cls != NULL) {
			class_addMethod(stub_cls, sel_registerName("methodSignatureForSelector:"), (IMP)ck_stub_sig, "@@::");
			class_addMethod(stub_cls, sel_registerName("forwardInvocation:"), (IMP)ck_stub_fwd, "v@:@");
			class_addMethod(stub_cls, sel_registerName("containerIdentifier"), (IMP)ck_stub_id, "@@:");
			class_addMethod(stub_cls, sel_registerName("privateCloudDatabase"), (IMP)ck_stub_self, "@@:");
			class_addMethod(stub_cls, sel_registerName("publicCloudDatabase"), (IMP)ck_stub_self, "@@:");
			class_addMethod(stub_cls, sel_registerName("sharedCloudDatabase"), (IMP)ck_stub_self, "@@:");
			class_addMethod(stub_cls, sel_registerName("accountStatusWithCompletionHandler:"), (IMP)ck_stub_acct, "v@:@?");
			class_addMethod(stub_cls, sel_registerName("fetchUserRecordIDWithCompletionHandler:"), (IMP)ck_stub_fetch, "v@:@?");
			objc_registerClassPair(stub_cls);
		}
	}
	return stub_cls ? ((id (*)(id, SEL))objc_msgSend)((id)stub_cls, sel_registerName("new")) : NULL;
}

static id (*orig_ck_default)(id, SEL);
static id
watched_ck_default(id self, SEL cmd)
{
	(void)self; (void)cmd;
	return make_ck_stub();
}

static id (*orig_ck_with_id)(id, SEL, id);
static id
watched_ck_with_id(id self, SEL cmd, id ident)
{
	(void)self; (void)cmd; (void)ident;
	return make_ck_stub();
}

static id (*orig_ck_init_id)(id, SEL, id);
static id
watched_ck_init_id(id self, SEL cmd, id ident)
{
	(void)self; (void)cmd; (void)ident;
	return make_ck_stub();
}

typedef struct {
	double width, height;
} rw_size_t;

typedef struct {
	double x, y, width, height;
} rw_rect_t;

static id (*orig_image_for_view)(id, SEL, id);
static id (*orig_known_extensions)(id, SEL);
static void (*orig_found_extensions)(id, SEL, id, id);
static id (*orig_ns_ext_match)(id, SEL, id, id *);
static id (*orig_ex_identities)(id, SEL);
static id (*orig_ex_res_identities)(id, SEL);

static BOOL
is_blocked_poster_extension(id ext)
{
	id bid_obj = NULL;
	const char *bid = NULL;
	Class cls;

	if (ext == NULL) {
		return NO;
	}
	cls = object_getClass(ext);
	if (class_respondsToSelector(cls, sel_registerName("pr_posterExtensionBundleIdentifier"))) {
		bid_obj = ((id (*)(id, SEL))objc_msgSend)(ext, sel_registerName("pr_posterExtensionBundleIdentifier"));
	} else if (class_respondsToSelector(cls, sel_registerName("posterExtensionBundleIdentifier"))) {
		bid_obj = ((id (*)(id, SEL))objc_msgSend)(ext, sel_registerName("posterExtensionBundleIdentifier"));
	} else if (class_respondsToSelector(cls, sel_registerName("bundleIdentifier"))) {
		bid_obj = ((id (*)(id, SEL))objc_msgSend)(ext, sel_registerName("bundleIdentifier"));
	} else if (class_respondsToSelector(cls, sel_registerName("identifier"))) {
		bid_obj = ((id (*)(id, SEL))objc_msgSend)(ext, sel_registerName("identifier"));
	}
	if (bid_obj == NULL) {
		return NO;
	}
	bid = ((const char *(*)(id, SEL))objc_msgSend)(bid_obj, sel_registerName("UTF8String"));
	if (bid == NULL) {
		return NO;
	}
	return strncmp(bid, "com.apple.weather.", 18) == 0 ||
	       strcmp(bid, "com.apple.NanoUniverse.AegirProxyApp.AegirPoster") == 0;
}

static id
filter_poster_extensions(id collection)
{
	BOOL is_set;
	id dst, enumerator, item;
	unsigned dropped = 0;

	if (collection == NULL) {
		return NULL;
	}
	is_set = ((BOOL (*)(id, SEL, Class))objc_msgSend)(
	    collection, sel_registerName("isKindOfClass:"), objc_getClass("NSSet"));
	dst = is_set
	    ? ((id (*)(id, SEL))objc_msgSend)((id)objc_getClass("NSMutableSet"), sel_registerName("set"))
	    : ((id (*)(id, SEL))objc_msgSend)((id)objc_getClass("NSMutableArray"), sel_registerName("array"));
	if (dst == NULL) {
		return collection;
	}
	enumerator = ((id (*)(id, SEL))objc_msgSend)(collection, sel_registerName("objectEnumerator"));
	while ((item = ((id (*)(id, SEL))objc_msgSend)(enumerator, sel_registerName("nextObject"))) != NULL) {
		if (is_blocked_poster_extension(item)) {
			dropped++;
		} else {
			((void (*)(id, SEL, id))objc_msgSend)(dst, sel_registerName("addObject:"), item);
		}
	}
	if (dropped > 0) {
		static int logged_drop = 0;
		if (!logged_drop) {
			char line[160];
			int n = snprintf(line, sizeof(line), "redwood: %s: filtered %u Metal poster extension(s)\n",
			    who ? who : "PosterBoard", dropped);
			if (n > 0) {
				say(line, (size_t)n);
			}
			logged_drop = 1;
		}
	}
	return ((id (*)(id, SEL))objc_msgSend)(
	    ((id (*)(id, SEL))objc_msgSend)(dst, sel_registerName("copy")),
	    sel_registerName("autorelease"));
}

static id
watched_known_extensions(id self, SEL cmd)
{
	id res = orig_known_extensions != NULL ? orig_known_extensions(self, cmd) : NULL;
	return filter_poster_extensions(res);
}

static void
watched_found_extensions(id self, SEL cmd, id provider, id extensions)
{
	if (orig_found_extensions != NULL) {
		orig_found_extensions(self, cmd, provider, filter_poster_extensions(extensions));
	}
}

static id
watched_ns_ext_match(id self, SEL cmd, id attrs, id *err)
{
	id res = orig_ns_ext_match != NULL ? orig_ns_ext_match(self, cmd, attrs, err) : NULL;
	return filter_poster_extensions(res);
}

static id
watched_ex_identities(id self, SEL cmd)
{
	id res = orig_ex_identities != NULL ? orig_ex_identities(self, cmd) : NULL;
	return filter_poster_extensions(res);
}

static id
watched_ex_res_identities(id self, SEL cmd)
{
	id res = orig_ex_res_identities != NULL ? orig_ex_res_identities(self, cmd) : NULL;
	return filter_poster_extensions(res);
}

static id
watched_image_for_view(id self, SEL cmd, id view)
{
	static int mtl_checked;
	static BOOL has_mtl;

	if (!mtl_checked) {
		typedef id (*mtl_fn_t)(void);
		mtl_fn_t mtl_create = (mtl_fn_t)dlsym(RTLD_DEFAULT, "MTLCreateSystemDefaultDevice");
		has_mtl = (mtl_create != NULL && mtl_create() != NULL);
		mtl_checked = 1;
	}
	if (has_mtl && orig_image_for_view != NULL) {
		return orig_image_for_view(self, cmd, view);
	}
	if (view == NULL) {
		return ((id (*)(id, SEL))objc_msgSend)((id)objc_getClass("UIImage"), sel_registerName("image"));
	}
	id layer = ((id (*)(id, SEL))objc_msgSend)(view, sel_registerName("layer"));
	rw_rect_t bounds = { 0, 0, 0, 0 };
	double scale = 2.0;
	if (layer != NULL) {
		bounds = ((rw_rect_t (*)(id, SEL))objc_msgSend)(layer, sel_registerName("bounds"));
		scale = ((double (*)(id, SEL))objc_msgSend)(layer, sel_registerName("contentsScale"));
	}
	if (bounds.width < 1.0) bounds.width = 1.0;
	if (bounds.height < 1.0) bounds.height = 1.0;
	if (scale < 1.0 || scale > 4.0) scale = 2.0;

	Class fmt_cls = objc_getClass("UIGraphicsImageRendererFormat");
	Class rnd_cls = objc_getClass("UIGraphicsImageRenderer");
	id fmt = fmt_cls != NULL ? ((id (*)(id, SEL))objc_msgSend)((id)fmt_cls, sel_registerName("preferredFormat")) : NULL;
	if (fmt != NULL) {
		((void (*)(id, SEL, double))objc_msgSend)(fmt, sel_registerName("setScale:"), scale);
		((void (*)(id, SEL, BOOL))objc_msgSend)(fmt, sel_registerName("setOpaque:"), NO);
	}
	rw_size_t sz = { bounds.width, bounds.height };
	id renderer = rnd_cls != NULL
	    ? ((id (*)(id, SEL, rw_size_t, id))objc_msgSend)(
	        ((id (*)(id, SEL))objc_msgSend)((id)rnd_cls, sel_registerName("alloc")),
	        sel_registerName("initWithSize:format:"), sz, fmt)
	    : NULL;
	if (renderer != NULL && layer != NULL) {
		id img = ((id (*)(id, SEL, void (^)(id)))objc_msgSend)(renderer, sel_registerName("imageWithActions:"), ^(id rctx) {
			void *cg = ((void *(*)(id, SEL))objc_msgSend)(rctx, sel_registerName("CGContext"));
			if (cg != NULL) {
				((void (*)(id, SEL, void *))objc_msgSend)(layer, sel_registerName("renderInContext:"), cg);
			}
		});
		((void (*)(id, SEL))objc_msgSend)(renderer, sel_registerName("release"));
		if (img != NULL) {
			return img;
		}
	} else if (renderer != NULL) {
		((void (*)(id, SEL))objc_msgSend)(renderer, sel_registerName("release"));
	}
	return ((id (*)(id, SEL))objc_msgSend)((id)objc_getClass("UIImage"), sel_registerName("image"));
}

/* Put ours in the place of a method, keeping the one that was there. */
static void
watch_class(const char *name, const char *selector, IMP ours, void *theirs)
{
	Class class = objc_getClass(name);
	Method method = class != NULL ? class_getClassMethod(class, sel_registerName(selector)) : NULL;

	if (method != NULL && method_getImplementation(method) != ours) {
		*(IMP *)theirs = method_setImplementation(method, ours);
	}
}

static void
watch(const char *name, const char *selector, IMP ours, void *theirs)
{
	Class class = objc_getClass(name);
	Method method = class != NULL ? class_getInstanceMethod(class, sel_registerName(selector)) : NULL;

	if (method != NULL && method_getImplementation(method) != ours) {
		*(IMP *)theirs = method_setImplementation(method, ours);
	}
}

#define MTL_DEVICE_ARRAY 0x1e1efe9a0UL
extern id objc_retain(id object);

static void
strip_metal_for_ext_host(void)
{
	static bool done;
	unsigned long (*ask)(id, SEL) = (unsigned long (*)(id, SEL))objc_msgSend;
	void (*tell)(id, SEL) = (void (*)(id, SEL))objc_msgSend;
	id (*create)(void) = (id (*)(void))dlsym(RTLD_DEFAULT, "MTLCreateSystemDefaultDevice");
	id *slot = (id *)(MTL_DEVICE_ARRAY + slide);
	id device, array;

	if (done || create == NULL) {
		return;
	}
	done = true;
	if ((device = create()) == NULL) {
		return;
	}
	if ((array = *slot) != NULL &&
	    ((BOOL (*)(id, SEL, Class))objc_msgSend)(array, sel_registerName("isKindOfClass:"),
	    objc_getClass("NSMutableArray"))) {
		objc_retain(device);
		tell(array, sel_registerName("removeAllObjects"));
		char msg[160];
		int n = snprintf(msg, sizeof(msg), "redwood: %s: stripped Metal device (kept %lu)\n",
		    who, ask(array, sel_registerName("count")));
		if (n > 0) {
			say(msg, (size_t)(n < (int)sizeof(msg) ? n : (int)sizeof(msg) - 1));
		}
	}
}

static void
app_image_added(__unused const struct mach_header *header, __unused intptr_t image_slide)
{
	strip_metal_for_ext_host();
}

static id
dnd_nil_0(id self, SEL cmd)
{
	(void)self;
	(void)cmd;
	return nil;
}

static id
dnd_empty_array(id self, SEL cmd)
{
	(void)self;
	(void)cmd;
	return ((id (*)(id, SEL))objc_msgSend)((id)objc_getClass("NSArray"), sel_registerName("array"));
}

static id
dnd_nil_err(id self, SEL cmd, id *err)
{
	(void)self;
	(void)cmd;
	if (err != NULL) {
		*err = nil;
	}
	return nil;
}

static id
dnd_nil_arg_err(id self, SEL cmd, id arg, id *err)
{
	(void)self;
	(void)cmd;
	(void)arg;
	if (err != NULL) {
		*err = nil;
	}
	return nil;
}

static id
dnd_empty_dict_err(id self, SEL cmd, id *err)
{
	(void)self;
	(void)cmd;
	if (err != NULL) {
		*err = nil;
	}
	return ((id (*)(id, SEL))objc_msgSend)((id)objc_getClass("NSDictionary"), sel_registerName("dictionary"));
}

__attribute__((constructor))
static void
redwood_app_init(void)
{
	static const int signals[] = { SIGTRAP, SIGABRT, SIGILL, SIGSEGV, SIGBUS, SIGSYS };
	struct sigaction action = { 0 };
	const char *name = getprogname();
	char line[200];
	size_t length = 0;
	int n;

	if (name == NULL) {
		return;
	}
	who = name;
	slide = (uintptr_t)_dyld_get_shared_cache_range(&length) - CACHE_BASE;
	/*
	 * An application's standard error goes nowhere here, and that is where the Swift runtime says
	 * what it is about to die of ("Fatal error: ..."), so it is pointed at the console.
	 */
	console = open("/dev/console", O_WRONLY);
	if (console >= 0) {
		dup2(console, 2);
	}
	action.sa_sigaction = killed;
	action.sa_flags = SA_SIGINFO | SA_NODEFER | SA_RESETHAND;
	sigemptyset(&action.sa_mask);
	for (unsigned i = 0; i < sizeof(signals) / sizeof(signals[0]); i++) {
		sigaction(signals[i], &action, NULL);
	}
	if (strcmp(name, "Sileo") == 0) {
		dispatch_async(dispatch_get_main_queue(), ^{ keep_to_the_repositories(); });
	}
	if (strcmp(name, "PosterBoard") == 0 || strcmp(name, "PaperBoard") == 0 || strcmp(name, "chronod") == 0) {
		if (strcmp(name, "chronod") == 0) {
			strip_metal_for_ext_host();
			_dyld_register_func_for_add_image(app_image_added);
		}
		dispatch_async(dispatch_get_main_queue(), ^{ strip_metal_for_ext_host(); });
		dlopen("/System/Library/Frameworks/ExtensionFoundation.framework/ExtensionFoundation", RTLD_LAZY);
		watch_class("NSExtension", "extensionsWithMatchingAttributes:error:",
		    (IMP)watched_ns_ext_match, &orig_ns_ext_match);
		watch("_EXQueryController", "extensionIdentities",
		    (IMP)watched_ex_identities, &orig_ex_identities);
		watch("_EXQueryResult", "identities",
		    (IMP)watched_ex_res_identities, &orig_ex_res_identities);
		if (strcmp(name, "PosterBoard") == 0 || strcmp(name, "PaperBoard") == 0) {
			dlopen("/System/Library/Frameworks/UIKit.framework/UIKit", RTLD_LAZY);
			dlopen("/System/Library/PrivateFrameworks/PosterBoard.framework/PosterBoard", RTLD_LAZY);
			dlopen("/System/Library/PrivateFrameworks/DoNotDisturb.framework/DoNotDisturb", RTLD_LAZY);
			dlopen("/System/Library/PrivateFrameworks/Focus.framework/Focus", RTLD_LAZY);
			IMP dnd_orig = NULL;
			int fc_cnt = 0, dnd_cnt = 0;
			watch("FCActivityManager", "activeActivity", (IMP)dnd_nil_0, &dnd_orig);
			if (dnd_orig) fc_cnt++;
			dnd_orig = NULL;
			watch("FCActivityManager", "availableActivities", (IMP)dnd_empty_array, &dnd_orig);
			if (dnd_orig) fc_cnt++;
			dnd_orig = NULL;
			watch("DNDModeSelectionService", "activeModeAssertionWithError:", (IMP)dnd_nil_err, &dnd_orig);
			if (dnd_orig) dnd_cnt++;
			dnd_orig = NULL;
			watch("DNDModeSelectionService", "modeConfigurationForModeIdentifier:error:", (IMP)dnd_nil_arg_err, &dnd_orig);
			if (dnd_orig) dnd_cnt++;
			dnd_orig = NULL;
			watch("DNDModeSelectionService", "allModeConfigurationsWithError:", (IMP)dnd_empty_dict_err, &dnd_orig);
			if (dnd_orig) dnd_cnt++;
			dnd_orig = NULL;
			watch("DNDStateService", "queryCurrentStateWithError:", (IMP)dnd_nil_err, &dnd_orig);
			watch("PBFHomeScreenPreviewImageBuilder", "_imageForView:",
			    (IMP)watched_image_for_view, &orig_image_for_view);
			watch("PBFPosterExtensionDefaultDataSource", "knownPosterExtensions",
			    (IMP)watched_known_extensions, &orig_known_extensions);
			watch("PBFPosterExtensionDataStore", "posterExtensionProvider:foundExtensions:",
			    (IMP)watched_found_extensions, &orig_found_extensions);
		}
		char msg[160];
		int mn = snprintf(msg, sizeof(msg),
		    "redwood: %s: CPU snapshot fallback + Weather/Metal extension filter installed\n", name);
		if (mn > 0) {
			say(msg, (size_t)(mn < (int)sizeof(msg) ? mn : (int)sizeof(msg) - 1));
		}
	} else {
		_dyld_register_func_for_add_image(app_image_added);
	}
extern void redwood_install_docpicker_hook(void);

	if (objc_getClass("UIApplication") != NULL) {
		watch("UIApplication", "beginBackgroundTaskWithExpirationHandler:", (IMP)watched_begin_task, &begin_task);
		redwood_install_docpicker_hook();
	}
	/*
	 * NSURLSessionTask alone: its subclasses inherit the very same method, and watching it twice
	 * would leave ours as the "original" of itself -- a call that never returns.
	 */
	watch("NSURLSessionTask", "resume", (IMP)watched_resume_task, &resume_task);
	watch("NSFileManager", "moveItemAtURL:toURL:error:", (IMP)watched_move_url, &move_url);
	watch("NSFileManager", "copyItemAtURL:toURL:error:", (IMP)watched_copy_url, &copy_url);
	watch("NSFileManager", "moveItemAtPath:toPath:error:", (IMP)watched_move_path, &move_path);
	watch("NSFileManager", "copyItemAtPath:toPath:error:", (IMP)watched_copy_path, &copy_path);
	watch("NSFileManager", "containerURLForSecurityApplicationGroupIdentifier:", (IMP)watched_group_url, &orig_group_url);
	if (objc_getClass("CKContainer") != NULL || objc_getClass("UIApplication") != NULL) {
		dlopen("/System/Library/Frameworks/CloudKit.framework/CloudKit", RTLD_LAZY);
		watch_class("CKContainer", "defaultContainer", (IMP)watched_ck_default, &orig_ck_default);
		watch_class("CKContainer", "containerWithIdentifier:", (IMP)watched_ck_with_id, &orig_ck_with_id);
		watch("CKContainer", "initWithContainerIdentifier:", (IMP)watched_ck_init_id, &orig_ck_init_id);
	}
	prev_exc_preproc = (id (*)(id))objc_setExceptionPreprocessor((void *)watched_exception_preproc);
	n = snprintf(line, sizeof(line), "redwood: %s: started as uid %d (effective %d), watching for what kills it\n",
	    name, (int)getuid(), (int)geteuid());
	say(line, (size_t)(n > 0 ? n : 0));
}
