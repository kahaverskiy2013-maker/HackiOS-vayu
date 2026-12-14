#!/bin/bash
set -euo pipefail
cd /home/nik/vayu-build/hackios
D=out/snowboard-disabled-stage
rm -rf "$D"; mkdir -p "$D"
T=jb/root/var/jb/usr/lib/TweakInject
for f in LockScreenRestore.dylib AAASnowBoardStub.dylib Snowboard.dylib; do [ -f "$T/$f" ] || { echo "$f missing"; exit 2; }; done
[ ! -f "$T/liquidass.dylib" ] || { echo liquid-still-present; exit 2; }
mv "$T/Cylinder.dylib" "$T/Cylinder.plist" "$D"/
mv userland/root.apfs "$D/root.apfs.canonical"
mv userland/system.apfs "$D/system.apfs.canonical"
cleanup() {
 [ ! -f "$D/Cylinder.dylib" ] || mv "$D/Cylinder.dylib" "$D/Cylinder.plist" "$T"/
 [ ! -f "$D/root.apfs.canonical" ] || { rm -f userland/root.apfs; mv "$D/root.apfs.canonical" userland/root.apfs; }
 [ ! -f "$D/system.apfs.canonical" ] || { rm -f userland/system.apfs userland/system.apfs.spool; mv "$D/system.apfs.canonical" userland/system.apfs; }
}
trap cleanup EXIT
rm -f userland/root.apfs.lsr-snowboard userland/system.apfs.lsr-snowboard
cd userland
PREBUILT=1 GL=1 CHECK=1 SYSTEM=1 ./build.sh
mv root.apfs root.apfs.lsr-snowboard
mv system.apfs system.apfs.lsr-snowboard
cd ..
sha256sum userland/root.apfs.lsr-snowboard userland/system.apfs.lsr-snowboard
stat -c '%s %y %n' userland/root.apfs.lsr-snowboard userland/system.apfs.lsr-snowboard
