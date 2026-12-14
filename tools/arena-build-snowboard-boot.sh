#!/bin/bash
set -euo pipefail
cd /home/nik/vayu-build/hackios
cp -a out/HackiOS-vayu-iOS16.5-boot.img out/HackiOS-vayu-iOS16.5-boot.img.pre-snowboard
D=out/snowboard-boot-root-stage
rm -rf "$D"; mkdir -p "$D"
mv userland/root.apfs "$D/root.apfs.canonical"
cleanup(){ [ ! -f "$D/root.apfs.canonical" ] || { rm -f userland/root.apfs; mv "$D/root.apfs.canonical" userland/root.apfs; }; }
trap cleanup EXIT
cp userland/root.apfs.lsr-snowboard userland/root.apfs
KERNEL_IMAGE=out/mach.camera-imx582 tools/mk-twrp.sh
sha256sum out/HackiOS-vayu-iOS16.5-boot.img
stat -c '%s %y %n' out/HackiOS-vayu-iOS16.5-boot.img
