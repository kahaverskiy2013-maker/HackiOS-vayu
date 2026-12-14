/*
 * Copyright (c) 2000-2007 Apple Inc. All rights reserved.
 */
#include <pexpert/pexpert.h>
#include <pexpert/boot.h>
#include <pexpert/device_tree.h>

/*
 * redwood/vayu: the boot arguments are the loader's whole command line when it has put one in the device tree as
 * /chosen "hakios-bootargs" (xnuloader 1.9): boot_args.CommandLine holds only BOOT_LINE_LENGTH - 1 = 607
 * characters, and a line of all the vayu drivers' arguments is longer (a test run, run 220922: cut at "vayu_cam", so
 * the camera, Bluetooth, NFC and sensor arguments never reached the kernel). Until the device tree can be read, and
 * with an older loader, boot_args' own copy is the answer, as before.
 */
static char hakios_bootargs[4096];
static volatile int hakios_bootargs_state;     /* 0: not looked for yet; 1: the device tree's copy; -1: boot_args' */

char *
PE_boot_args(
	void)
{
	if (hakios_bootargs_state == 0) {
		DTEntry chosen;
		void const *value;
		unsigned int size;

		if (SecureDTLookupEntry(NULL, "/chosen", &chosen) == kSuccess) {
			if (SecureDTGetProperty(chosen, "hakios-bootargs", &value, &size) == kSuccess && size > 1) {
				size = size < sizeof(hakios_bootargs) ? size : (unsigned int)sizeof(hakios_bootargs);
				memcpy(hakios_bootargs, value, size);
				hakios_bootargs[sizeof(hakios_bootargs) - 1] = 0;
				__asm__ volatile ("dmb ish" ::: "memory");
				hakios_bootargs_state = 1;
			} else {
				hakios_bootargs_state = -1;
			}
		}
	}
	if (hakios_bootargs_state == 1) {
		return hakios_bootargs;
	}
	return (char *)((boot_args *)PE_state.bootArgs)->CommandLine;
}
