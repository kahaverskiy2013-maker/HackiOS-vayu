#!/bin/bash
set -x
cd /home/nik/vayu-build/hackios || exit 1
export PATH="$HOME/.local/vayu-tools/usr/bin:$HOME/.local/platform-tools/platform-tools:$PATH"
export LD_LIBRARY_PATH="$HOME/.local/vayu-tools/usr/lib/x86_64-linux-gnu:$HOME/.local/platform-tools/platform-tools:${LD_LIBRARY_PATH:-}"
echo "=== reboot $(date -Is) ==="
fastboot reboot || exit 2
while [ "$(./xl state)" != loader ]; do sleep 1; done
echo "=== loader $(date -Is) ==="
fastboot oem ramdisk || exit 3
fastboot stage userland/system.apfs.pre-cylinder || exit 4
echo "=== system staged $(date -Is) ==="
fastboot stage out/run-pre-cylinder.bin || exit 5
fastboot oem run || exit 6
echo "=== run requested $(date -Is) ==="
fastboot getvar result
