#!/bin/bash
# Build the two TWRP installers:
#
#   out/HackiOS-vayu-Installer.zip         boot image + system.apfs writer
#   out/HackiOS-vayu-Restore-Android.zip   the stock boot image, to leave HackiOS
#
# The boot image is out/HackiOS-vayu-iOS16.5-boot.img (tools/mk-twrp.sh); the stock image is
# ~/vayu-build/backup/backup_boot.img unless STOCK_BOOT says otherwise.
set -e
cd "$(dirname "$(readlink -f "$0")")/.."

BOOT=out/HackiOS-vayu-iOS16.5-boot.img
INSTALLER=out/HackiOS-vayu-Installer.zip
RESTORE=out/HackiOS-vayu-Restore-Android.zip
STOCK=${STOCK_BOOT:-$HOME/vayu-build/backup/backup_boot.img}
[ -f "$STOCK" ] || STOCK=../backup/backup_boot.img
[ -f "$STOCK" ] || { echo "mk-twrp-zip: no stock boot image (set STOCK_BOOT=...)" >&2; exit 1; }

command -v zip >/dev/null || { echo "mk-twrp-zip: zip is not installed" >&2; exit 1; }

./tools/mk-twrp.sh
[ -f "$BOOT" ] || { echo "mk-twrp-zip: $BOOT was not built" >&2; exit 1; }

ROOT=$(pwd)
mkdir -p "${TMPDIR:-/tmp/opencode}"
STAGE=$(mktemp -d "${TMPDIR:-/tmp/opencode}/hackios-zip.XXXXXX")
trap 'rm -rf "$STAGE"' EXIT

# --- installer: boot + the system-image writer ------------------------------------------------
mkdir -p "$STAGE/install/META-INF/com/google/android" "$STAGE/install/boot" "$STAGE/install/tools"
cp "$BOOT" "$STAGE/install/boot/"
cp tools/write-sysimg.sh "$STAGE/install/tools/"
cp tools/twrp/README.txt "$STAGE/install/README.txt"
cp tools/twrp/updater-script "$STAGE/install/META-INF/com/google/android/updater-script"
cp tools/twrp/update-binary "$STAGE/install/META-INF/com/google/android/update-binary"
chmod 755 "$STAGE/install/META-INF/com/google/android/update-binary" "$STAGE/install/tools/write-sysimg.sh"
rm -f "$INSTALLER"
( cd "$STAGE/install" && zip -q -r -9 -X "$ROOT/$INSTALLER" META-INF boot tools README.txt )

# --- restore: the stock boot image -------------------------------------------------------------
mkdir -p "$STAGE/restore/META-INF/com/google/android" "$STAGE/restore/boot"
cp "$STOCK" "$STAGE/restore/boot/stock-boot.img"
cp tools/twrp/updater-script "$STAGE/restore/META-INF/com/google/android/updater-script"
cp tools/twrp/restore-binary "$STAGE/restore/META-INF/com/google/android/update-binary"
chmod 755 "$STAGE/restore/META-INF/com/google/android/update-binary"
rm -f "$RESTORE"
( cd "$STAGE/restore" && zip -q -r -9 -X "$ROOT/$RESTORE" META-INF boot )

cp tools/twrp/README-ru.txt out/HackiOS-vayu-README.txt

ls -la "$BOOT" "$INSTALLER" "$RESTORE" out/HackiOS-vayu-README.txt
echo
echo "copy to the phone:"
echo "  out/HackiOS-vayu-README.txt"
echo "  $INSTALLER"
echo "  userland/system.apfs"
echo "and for going back to Android:"
echo "  $RESTORE"
