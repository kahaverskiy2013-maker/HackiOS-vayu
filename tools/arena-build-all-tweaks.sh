#!/bin/bash
set -euo pipefail
cd /home/nik/vayu-build/hackios
D=out/all-tweaks-disabled-stage
rm -rf "$D"; mkdir -p "$D"
T=jb/root/var/jb/usr/lib/TweakInject
for f in LockScreenRestore.dylib liquidass.dylib LiquidAssBackboardd.dylib LiquidAssRWB.dylib; do
  [ -f "$T/$f" ] || { echo "$f missing"; exit 2; }
done
mv "$T/Cylinder.dylib" "$T/Cylinder.plist" "$D"/
mv userland/root.apfs "$D/root.apfs.canonical"
mv userland/system.apfs "$D/system.apfs.canonical"
cleanup() {
  [ ! -f "$D/Cylinder.dylib" ] || mv "$D/Cylinder.dylib" "$D/Cylinder.plist" "$T"/
  [ ! -f "$D/root.apfs.canonical" ] || mv "$D/root.apfs.canonical" userland/root.apfs
  [ ! -f "$D/system.apfs.canonical" ] || mv "$D/system.apfs.canonical" userland/system.apfs
}
trap cleanup EXIT
rm -f userland/root.apfs.all-tweaks userland/system.apfs.all-tweaks
cd userland
PREBUILT=1 GL=1 CHECK=1 SYSTEM=1 ./build.sh
mv root.apfs root.apfs.all-tweaks
mv system.apfs system.apfs.all-tweaks
cd ..
sha256sum userland/root.apfs.all-tweaks userland/system.apfs.all-tweaks
stat -c '%s %y %n' userland/root.apfs.all-tweaks userland/system.apfs.all-tweaks
