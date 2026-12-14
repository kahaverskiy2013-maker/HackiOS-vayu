#include <dlfcn.h>
#include <stddef.h>
#include <unistd.h>

typedef int (*ns_ext_main_t)(int, char **);

int main(int argc, char **argv)
{
	(void)getpid();
	dlopen("/System/Library/Frameworks/Foundation.framework/Foundation", RTLD_NOW | RTLD_GLOBAL);
	dlopen("/System/Library/PrivateFrameworks/DocumentManagerUICore.framework/DocumentManagerUICore", RTLD_NOW | RTLD_GLOBAL);
	dlopen("/System/Library/Frameworks/FileProvider.framework/FileProvider", RTLD_NOW | RTLD_GLOBAL);
	ns_ext_main_t fn = (ns_ext_main_t)dlsym(RTLD_DEFAULT, "NSExtensionMain");
	if (fn) {
		return fn(argc, argv);
	}
	return 1;
}
