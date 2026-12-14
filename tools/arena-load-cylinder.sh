#!/bin/bash
set -x
cd /home/nik/vayu-build/hackios || exit 1
export PATH="$HOME/.local/vayu-tools/usr/bin:$HOME/.local/platform-tools/platform-tools:$PATH"
export LD_LIBRARY_PATH="$HOME/.local/vayu-tools/usr/lib/x86_64-linux-gnu:$HOME/.local/platform-tools/platform-tools:${LD_LIBRARY_PATH:-}"
while [ "$(./xl state)" != loader ]; do sleep 1; done
fastboot oem ramdisk || exit 2
fastboot stage userland/system.apfs.with-cylinder || exit 3
fastboot stage run-payload.bin || exit 4
fastboot oem run || exit 5
fastboot getvar result
