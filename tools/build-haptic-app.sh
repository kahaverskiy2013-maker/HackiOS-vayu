#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$(readlink -f "$0")")/.."
sdk="${THEOS:-$HOME/theos}/sdks/iPhoneOS16.5.sdk"
mkdir -p apps/VayuHaptic.app
/usr/bin/clang -target arm64-apple-ios16.5 --ld-path=/usr/bin/ld64.lld \
 -isysroot "$sdk" -fobjc-arc -fblocks -O2 \
 -Wl,-arch,arm64,-platform_version,ios,16.5,16.5 -framework UIKit -framework Foundation \
 -o apps/VayuHaptic.app/VayuHaptic userland/src/vayu_haptic_app.m
chmod 755 apps/VayuHaptic.app/VayuHaptic
chmod 644 apps/VayuHaptic.app/Info.plist
