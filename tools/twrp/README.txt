HackiOS for POCO X3 Pro (vayu)
==============================

What this is
------------
HackiOS boots Apple's XNU kernel and the iOS 16.5 user space on the POCO X3 Pro.
The phone's boot image carries the UEFI firmware, the xnuloader and the kernel; the big
system image (system.apfs, about 2.4 GB) lives in the free tail of the phone's `super`
partition (past Android's dynamic partitions), and xnuloader copies it into RAM at every boot.

Nothing of Android is erased. `userdata`, `cust` and the Android system are left alone.
The boot partition, however, is replaced: to start Android again, flash
HackiOS-vayu-Restore-Android.zip (or the stock boot image) in TWRP.

Install
-------
1. Copy to the phone:
     HackiOS-vayu-Installer.zip
     system.apfs
2. TWRP -> Install -> select HackiOS-vayu-Installer.zip -> swipe.
   It writes the boot image and, if it finds system.apfs on the storage, writes that too.
3. Reboot. The xnuloader menu appears; after 15 s iOS starts by itself, or press Power.
   Volume +/- chooses an item.

If system.apfs was not on the phone yet, put it there and run from TWRP -> Terminal:
     sh /sdcard/HackiOS/write-sysimg.sh /sdcard/system.apfs

Return to Android
-----------------
TWRP -> Install -> HackiOS-vayu-Restore-Android.zip -> swipe. Reboot.

Update
------
- new system.apfs: run write-sysimg.sh again (no need to reflash boot);
- new kernel or root.apfs: flash HackiOS-vayu-Installer.zip again.

Checks
------
In the loader's USB fastboot interface (if a computer is connected):
     fastboot getvar product        # xnuloader
     fastboot oem sysimg           # size and super block of the system image
     fastboot get_staged log.txt   # the loader log
