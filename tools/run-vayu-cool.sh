#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$(readlink -f "$0")")/.."
# vayu candidate profile; XL_SECS=0 runs until explicitly stopped.
# All hardware arguments fit the loader boot line.
export XL_CMDLINE="$(cat common/devices/vayu-lowlatency.args)"
export XL_RAMDISK="${XL_RAMDISK:-userland/root.optimized.apfs}"
export XL_SECS="${XL_SECS:-0}"
export XL_KERNEL="${XL_KERNEL:-out/mach.vayu-balanced}"
export XL_FOLLOW=10 XL_FOLLOW_KEEP=1
exec ./xl run
