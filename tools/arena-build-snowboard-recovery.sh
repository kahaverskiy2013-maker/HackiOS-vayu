#!/bin/bash
set -euo pipefail
cd /home/nik/vayu-build/hackios
D=out/recovery-root-stage
rm -rf "$D"; mkdir -p "$D"
mv userland/root.apfs "$D/root.apfs.canonical"
cleanup(){ [ ! -f "$D/root.apfs.canonical" ] || { rm -f userland/root.apfs; mv "$D/root.apfs.canonical" userland/root.apfs; }; }
trap cleanup EXIT
cp userland/root.apfs.lsr-snowboard userland/root.apfs
STOCK_BOOT=out/stock-boot.img KERNEL_IMAGE=out/mach.camera-imx582 tools/mk-twrp-zip.sh
cp -f out/HackiOS-vayu-Installer.zip release/HackiOS-vayu-iOS16.5-120Hz-RECOVERY.zip
sha256sum release/HackiOS-vayu-iOS16.5-120Hz-RECOVERY.zip > release/HackiOS-vayu-iOS16.5-120Hz-RECOVERY.zip.sha256
unzip -t release/HackiOS-vayu-iOS16.5-120Hz-RECOVERY.zip >/dev/null
cat release/HackiOS-vayu-iOS16.5-120Hz-RECOVERY.zip.sha256
