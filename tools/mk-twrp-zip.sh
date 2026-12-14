#!/bin/bash
# Build the TWRP installers:
#
#   out/HackiOS-vayu-Installer.zip         boot image + system.apfs writer (~19 MB)
#   out/HackiOS-vayu-1.0-kugg_tech.zip     standalone full ROM zip (boot + split system.apfs)
#   out/HackiOS-vayu-Restore-Android.zip   the stock boot image, to leave HackiOS
#
# Set FULL_ZIP=0 to skip building the ~2.5 GB standalone ROM zip.
set -e
cd "$(dirname "$(readlink -f "$0")")/.."

BOOT=out/HackiOS-vayu-iOS16.5-boot.img
INSTALLER=out/HackiOS-vayu-Installer.zip
FULLZIP=out/HackiOS-vayu-1.0-kugg_tech.zip
RESTORE=out/HackiOS-vayu-Restore-Android.zip
SYSIMG=userland/system.apfs
STOCK=${STOCK_BOOT:-$HOME/vayu-build/backup/backup_boot.img}
[ -f "$STOCK" ] || STOCK=out/stock-boot.img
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

# --- standalone full ROM zip: boot + split system.apfs ----------------------------------------
if [ "${FULL_ZIP:-1}" = 1 ] && [ -e "$SYSIMG" ]; then
	SYSREAL=$(readlink -f "$SYSIMG")
	SYSSZ=$(stat -c %s "$SYSREAL")
	BS=4096
	TOTAL_BLOCKS=$((SYSSZ / BS))
	mkdir -p "$STAGE/full/META-INF/com/google/android" "$STAGE/full/boot" "$STAGE/full/tools" "$STAGE/full/system"
	cp "$BOOT" "$STAGE/full/boot/"
	cp tools/write-sysimg.sh "$STAGE/full/tools/"
	cp tools/twrp/README.txt "$STAGE/full/README.txt"
	cp tools/twrp/updater-script "$STAGE/full/META-INF/com/google/android/updater-script"
	cp tools/twrp/update-binary "$STAGE/full/META-INF/com/google/android/update-binary"
	chmod 755 "$STAGE/full/META-INF/com/google/android/update-binary" "$STAGE/full/tools/write-sysimg.sh"

	dd if="$SYSREAL" of="$STAGE/full/system/first.blk" bs="$BS" count=1 status=none
	dd if="$SYSREAL" of="$STAGE/full/system/last.blk" bs="$BS" skip=$((TOTAL_BLOCKS - 1)) count=1 status=none
	split -b 943718400 -d -a 2 "$SYSREAL" "$STAGE/full/system/part_"
	PARTS=$(cd "$STAGE/full/system" && ls part_* | tr '\n' ' ')
	PART_COUNT=$(cd "$STAGE/full/system" && ls -1 part_* | wc -l)
	cat > "$STAGE/full/system/system.meta" <<EOF
VERSION=1.0
AUTHOR=kugg_tech
TOTAL_SIZE=$SYSSZ
TOTAL_BLOCKS=$TOTAL_BLOCKS
PART_COUNT=$PART_COUNT
PARTS="$PARTS"
EOF
	rm -f "$FULLZIP"
	( cd "$STAGE/full" && zip -q -r -0 -X "$ROOT/$FULLZIP" META-INF boot tools README.txt system )
fi

# --- restore: the stock boot image -------------------------------------------------------------
mkdir -p "$STAGE/restore/META-INF/com/google/android" "$STAGE/restore/boot"
cp "$STOCK" "$STAGE/restore/boot/stock-boot.img"
cp tools/twrp/updater-script "$STAGE/restore/META-INF/com/google/android/updater-script"
cp tools/twrp/restore-binary "$STAGE/restore/META-INF/com/google/android/update-binary"
chmod 755 "$STAGE/restore/META-INF/com/google/android/update-binary"
rm -f "$RESTORE"
( cd "$STAGE/restore" && zip -q -r -9 -X "$ROOT/$RESTORE" META-INF boot )

cp tools/twrp/README-ru.txt out/HackiOS-vayu-README.txt

ls -lh "$BOOT" "$INSTALLER" ${FULLZIP:+"$FULLZIP"} "$RESTORE" out/HackiOS-vayu-README.txt 2>/dev/null || true
