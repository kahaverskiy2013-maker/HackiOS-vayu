#!/bin/bash
set -euo pipefail
cd /home/nik/vayu-build/hackios
D=out/lsr-only-disabled-stage
rm -rf "$D"; mkdir -p "$D"
T=jb/root/var/jb/usr/lib/TweakInject
[ -f "$T/LockScreenRestore.dylib" ] || { echo 'LockScreenRestore missing'; exit 2; }
[ ! -f "$T/liquidass.dylib" ] || { echo 'Liquid already present; refusing lsr-only build'; exit 2; }
mv "$T/Cylinder.dylib" "$T/Cylinder.plist" "$D"/
mv userland/root.apfs "$D/root.apfs.original"
mv userland/system.apfs "$D/system.apfs.original"
cleanup() {
  [ ! -f "$D/Cylinder.dylib" ] || mv "$D/Cylinder.dylib" "$D/Cylinder.plist" "$T"/
  [ ! -f "$D/root.apfs.original" ] || mv "$D/root.apfs.original" userland/root.apfs
  [ ! -f "$D/system.apfs.original" ] || mv "$D/system.apfs.original" userland/system.apfs
}
trap cleanup EXIT
rm -f userland/root.apfs.lsr-only userland/system.apfs.lsr-only
cd userland
PREBUILT=1 GL=1 CHECK=1 ./build.sh
mv root.apfs root.apfs.lsr-only
mv system.apfs system.apfs.lsr-only
cd ..
sha256sum userland/root.apfs.lsr-only userland/system.apfs.lsr-only
stat -c '%s %y %n' userland/root.apfs.lsr-only userland/system.apfs.lsr-only
