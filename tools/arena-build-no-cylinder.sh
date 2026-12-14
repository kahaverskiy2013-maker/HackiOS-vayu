#!/bin/bash
set -euo pipefail
cd /home/nik/vayu-build/hackios
D=out/cylinder-disabled-stage
rm -rf "$D"
mkdir -p "$D"
T=jb/root/var/jb/usr/lib/TweakInject
mv "$T/Cylinder.dylib" "$T/Cylinder.plist" "$D"/
mv userland/root.apfs userland/root.apfs.with-cylinder
mv userland/system.apfs userland/system.apfs.with-cylinder
cleanup() {
  [ ! -f "$D/Cylinder.dylib" ] || mv "$D/Cylinder.dylib" "$D/Cylinder.plist" "$T"/
  [ ! -f userland/root.apfs.with-cylinder ] || mv userland/root.apfs.with-cylinder userland/root.apfs
  [ ! -f userland/system.apfs.with-cylinder ] || mv userland/system.apfs.with-cylinder userland/system.apfs
}
trap cleanup EXIT
rm -f userland/root.apfs.no-cylinder userland/system.apfs.no-cylinder
cd userland
PREBUILT=1 GL=1 CHECK=1 ./build.sh
mv root.apfs root.apfs.no-cylinder
mv system.apfs system.apfs.no-cylinder
cd ..
stat -c '%s %y %n' userland/root.apfs.no-cylinder userland/system.apfs.no-cylinder
