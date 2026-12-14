#!/bin/bash
# Install one or more rootless iphoneos-arm64 .deb packages into an offline
# Procursus tree. Nothing is executed from the package: files and dpkg metadata
# are staged for the next RAM image only.
set -euo pipefail

if [ "$#" -lt 2 ]; then
    echo "usage: $0 JB_ROOT PACKAGE.deb..." >&2
    exit 2
fi

ROOT=$(readlink -f "$1")
shift
PREFIX="$ROOT/var/jb"
STATUS="$PREFIX/Library/dpkg/status"
INFO="$PREFIX/Library/dpkg/info"

[ -d "$PREFIX" ] || { echo "jb-install-deb: no rootless prefix at $PREFIX" >&2; exit 1; }
[ -f "$STATUS" ] || { echo "jb-install-deb: no dpkg status at $STATUS" >&2; exit 1; }
mkdir -p "$PREFIX/usr/lib/TweakInject" "$PREFIX/Library/MobileSubstrate" "$INFO"

install_one() {
    local deb=$1 tmp data control package version arch dynamic
    [ -s "$deb" ] || { echo "jb-install-deb: missing package: $deb" >&2; return 1; }

    package=$(dpkg-deb -f "$deb" Package)
    version=$(dpkg-deb -f "$deb" Version)
    arch=$(dpkg-deb -f "$deb" Architecture)
    case "$arch" in
        iphoneos-arm64|all) ;;
        *) echo "jb-install-deb: $package has unsupported architecture $arch" >&2; return 1 ;;
    esac

    tmp=$(mktemp -d)
    data="$tmp/data"
    control="$tmp/control"
    mkdir -p "$data" "$control"
    dpkg-deb -x "$deb" "$data"
    dpkg-deb -e "$deb" "$control"
    [ -d "$data/var/jb" ] || {
        echo "jb-install-deb: $package is not a rootless /var/jb package" >&2
        rm -rf "$tmp"
        return 1
    }

    # ElleKit's canonical rootless directory is usr/lib/TweakInject. Packages
    # commonly ship the compatibility path as a real directory; normalize it
    # before copying so an absolute symlink in the offline tree is never followed
    # on the build host.
    dynamic="$data/var/jb/Library/MobileSubstrate/DynamicLibraries"
    if [ -d "$dynamic" ] && [ ! -L "$dynamic" ]; then
        mkdir -p "$data/var/jb/usr/lib/TweakInject"
        cp -a "$dynamic/." "$data/var/jb/usr/lib/TweakInject/"
        rm -rf "$dynamic"
    fi

    cp -a "$data/var/jb/." "$PREFIX/"

    # Preserve dpkg's package metadata so Sileo sees the package as installed.
    for name in conffiles md5sums preinst postinst prerm postrm triggers; do
        [ -f "$control/$name" ] && cp -a "$control/$name" "$INFO/$package.$name"
    done
    (
        cd "$data"
        printf '/.\n'
        find . -mindepth 1 -printf '/%P\n' | LC_ALL=C sort
    ) > "$INFO/$package.list"

    python3 - "$STATUS" "$control/control" "$package" <<'PY'
import sys
status_path, control_path, package = sys.argv[1:]
with open(status_path, encoding="utf-8") as f:
    stanzas = [s for s in f.read().split("\n\n") if s.strip()]
kept = []
for stanza in stanzas:
    fields = dict(line.split(": ", 1) for line in stanza.splitlines() if ": " in line)
    if fields.get("Package") != package:
        kept.append(stanza)
with open(control_path, encoding="utf-8") as f:
    control = [line for line in f.read().splitlines() if not line.startswith("Status:")]
control.append("Status: install ok installed")
kept.append("\n".join(control))
with open(status_path, "w", encoding="utf-8") as f:
    f.write("\n\n".join(kept) + "\n\n")
PY

    rm -rf "$tmp"
    echo "jb-install-deb: installed $package $version ($arch)"
}

for deb in "$@"; do
    install_one "$deb"
done

# Keep the compatibility path after all package payloads have been merged.
rm -rf "$PREFIX/Library/MobileSubstrate/DynamicLibraries"
ln -s /var/jb/usr/lib/TweakInject "$PREFIX/Library/MobileSubstrate/DynamicLibraries"
