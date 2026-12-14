#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$(readlink -f "$0")")/.."
sdk="${THEOS:-$HOME/theos}/sdks/iPhoneOS16.5.sdk"
/usr/bin/clang -target arm64-apple-ios16.5 --ld-path=/usr/bin/ld64.lld \
 -isysroot "$sdk" -fobjc-arc -fblocks -O2 \
 -Wl,-arch,arm64,-platform_version,ios,16.5,16.5 -framework UIKit -framework Foundation \
 -o apps/VayuPerformance.app/VayuPerformance userland/src/vayu_performance_app.m
chmod 755 apps/VayuPerformance.app/VayuPerformance
chmod 644 apps/VayuPerformance.app/Info.plist
