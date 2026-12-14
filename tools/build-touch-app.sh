#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$(readlink -f "$0")")/.."
sdk="${THEOS:-$HOME/theos}/sdks/iPhoneOS16.5.sdk"
ldid="${LDID:-/home/nik/theos/toolchain/linux/iphone/bin/ldid}"

mkdir -p apps/VayuTouch.app out
/usr/bin/clang -target arm64-apple-ios16.5 --ld-path=/usr/bin/ld64.lld \
  -isysroot "$sdk" -fobjc-arc -fblocks -O2 \
  -Wl,-arch,arm64,-platform_version,ios,16.5,16.5 -framework UIKit -framework Foundation -framework CoreGraphics \
  -o apps/VayuTouch.app/VayuTouch userland/src/vayu_touch_app.m

if [ -x "$ldid" ]; then
  "$ldid" -Suserland/src/vayu_touch_app.entitlements apps/VayuTouch.app/VayuTouch
fi

python3 - apps/VayuTouch.app <<'PY'
import os, struct, sys, zlib

out = sys.argv[1]
for size, name in ((120, "Icon-60@2x.png"), (180, "Icon-60@3x.png")):
    rows = bytearray()
    cx = cy = (size - 1) / 2.0
    r_outer = size * 0.34
    r_inner = size * 0.14
    for y in range(size):
        rows.append(0)
        dy = y - cy
        for x in range(size):
            dx = x - cx
            dist = (dx * dx + dy * dy) ** 0.5
            top_half = y < size // 2
            r, g, b = (20, 110, 235) if top_half else (14, 155, 195)
            if abs(y - size // 2) < max(2, size // 40):
                r, g, b = 255, 255, 255
            elif abs(dist - r_outer) < max(3, size // 25) or dist < r_inner:
                r, g, b = 255, 255, 255
            rows += bytes((r, g, b))
    def chunk(kind, body):
        return struct.pack(">I", len(body)) + kind + body + struct.pack(">I", zlib.crc32(kind + body) & 0xffffffff)
    png = (
        b"\x89PNG\r\n\x1a\n"
        + chunk(b"IHDR", struct.pack(">IIBBBBB", size, size, 8, 2, 0, 0, 0))
        + chunk(b"IDAT", zlib.compress(bytes(rows)))
        + chunk(b"IEND", b"")
    )
    with open(os.path.join(out, name), "wb") as f:
        f.write(png)
PY

chmod 755 apps/VayuTouch.app/VayuTouch
chmod 644 apps/VayuTouch.app/Info.plist apps/VayuTouch.app/Icon-60@2x.png apps/VayuTouch.app/Icon-60@3x.png
printf 'APPL????' > apps/VayuTouch.app/PkgInfo

stage=$(mktemp -d)
trap 'rm -rf "$stage"' EXIT
mkdir -p "$stage/Payload"
cp -a apps/VayuTouch.app "$stage/Payload/VayuTouch.app"
rm -f out/VayuTouch.ipa
(cd "$stage" && zip -qr "$(pwd)/VayuTouch.ipa" Payload)
mv "$stage/VayuTouch.ipa" out/VayuTouch.ipa
ls -lh out/VayuTouch.ipa
