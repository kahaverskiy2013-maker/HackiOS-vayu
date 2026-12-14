#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$(readlink -f "$0")")/.."
sdk="${THEOS:-$HOME/theos}/sdks/iPhoneOS16.5.sdk"
out="${1:-userland/obj/libredwood-media.dylib}"
"${MEDIA_CC:-/usr/bin/clang}" -target arm64-apple-ios16.5 \
  --ld-path="${MEDIA_LD:-/usr/bin/ld64.lld}" -isysroot "$sdk" -O2 -dynamiclib \
  -Wl,-arch,arm64,-platform_version,ios,16.5,16.5 \
  -install_name /redwood/lib/libredwood-media.dylib \
  -framework CoreFoundation -framework CoreMedia -framework CoreVideo -framework IOSurface \
  -lobjc -lSystem -o "$out" \
  userland/src/inject_media.c userland/src/camera_device.c userland/src/camera_isp.c
