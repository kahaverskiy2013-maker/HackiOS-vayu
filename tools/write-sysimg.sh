#!/bin/sh
# Put userland/system.apfs into the free tail of the phone's `super` partition, where xnuloader
# reads it at boot (SUPER_IMAGE_BLOCK in xnuloader/loader.c). This is the file the loader copies
# into RAM instead of `xl ramdisk` over USB: after it, the phone starts iOS with no computer.
#
#   TWRP terminal:    sh /sdcard/HackiOS/write-sysimg.sh /sdcard/HackiOS/system.apfs
#   Android (root):   su -c 'sh /sdcard/HackiOS/write-sysimg.sh /sdcard/system.apfs'
#
# What is written: super's 4096-byte blocks from 1310720 (5 GiB into it) and on. On this phone
# Android's logical partitions (system, vendor, product, odm, system_ext) end below 5 GiB and
# super is 8.5 GiB, so that tail is free; nothing of Android is erased or moved. A later ROM
# update that creates a dynamic partition in that tail would overwrite the image -- write it
# again after such an update.
#
# The image carries its own length in its APFS superblock, so there is no header to keep in step
# and a rebuilt system.apfs only has to be written again with this script.
#
# Arithmetic warning: the shell in TWRP/OrangeFox is 32-bit, so 2538520576/4096 wraps around.
# awk is 64-bit and is used for every number that can be large; the offsets stay literal.
set -e

SRC=${1:-/sdcard/HackiOS/system.apfs}
BLOCK=1310720           # super's 4096-byte blocks: 5 GiB in (see xnuloader/loader.c)
SEEK_MB=5120            # the same offset in 1 MiB units: 1310720 * 4096 / 1048576
BS=4096

say() { echo "write-sysimg: $*" >&2; }
fail() { say "$*"; exit 1; }

[ "$(id -u)" = 0 ] || exec su -c "sh $0 $*"

DEV=$(readlink -f /dev/block/by-name/super 2>/dev/null || true)
[ -n "$DEV" ] && [ -b "$DEV" ] || fail "no super partition on this phone"
UEVENT=$(cat "/sys/class/block/$(basename "$DEV")/uevent" 2>/dev/null || true)
case "$UEVENT" in
*PARTNAME=super*) ;;
*) fail "refusing to write: $DEV is not super ($UEVENT)" ;;
esac
PRODUCT=$(getprop ro.product.device 2>/dev/null || true)
[ "$PRODUCT" = vayu ] || fail "refusing to write: expected vayu, got '$PRODUCT'"

# vayu's super metadata is not exposed as liblp in this boot environment. Restrict writes to
# the known vayu super geometry and require either an existing APFS slot or an all-zero span.
START=$(cat "/sys/class/block/$(basename "$DEV")/start" 2>/dev/null || true)
DSZ=$(cat "/sys/class/block/$(basename "$DEV")/size" 2>/dev/null || true) # 512-byte sectors
[ "$START" = 393216 ] || fail "unexpected vayu super start: $START sectors"
[ "$DSZ" = 17825792 ] || fail "unexpected vayu super size: $DSZ sectors"

[ -f "$SRC" ] || fail "no such file: $SRC"
SIZE=$(wc -c < "$SRC")
awk -v s="$SIZE" -v b="$BS" 'BEGIN { exit !(s > 0 && s % b == 0) }' ||
	fail "$SRC is not a whole number of $BS-byte blocks"
BLOCKS=$(awk -v s="$SIZE" -v b="$BS" 'BEGIN { printf "%.0f", s / b }')
[ -n "$BLOCKS" ] && [ "$BLOCKS" -gt 0 ] || fail "cannot measure $SRC"

T=$(mktemp -d 2>/dev/null || echo "/data/local/tmp/sysimg.$$")
mkdir -p "$T"

# Validate the complete source APFS header before touching the target.
dd if="$SRC" of="$T/src" bs="$BS" count=1 2>/dev/null
SRC_MAGIC=$(od -An -tx1 -j32 -N4 "$T/src" | tr -d '[:space:]')
[ "$SRC_MAGIC" = 4e585342 ] || { rm -rf "$T"; fail "$SRC is not an APFS image"; }
SRC_BS=$(od -An -tu4 -j36 -N4 "$T/src" | tr -d '[:space:]')
set -- $(od -An -tu4 -j40 -N8 "$T/src")
SRC_BLOCKS=$(awk -v lo="$1" -v hi="$2" 'BEGIN { printf "%.0f", lo + hi * 4294967296 }')
[ "$SRC_BS" = "$BS" ] && [ "$SRC_BLOCKS" = "$BLOCKS" ] || {
	rm -rf "$T"
	fail "$SRC has inconsistent APFS block size/count"
}

# Accept either an existing HackiOS image at this exact offset, or a completely zeroed
# destination span for a first install. Any other contents need a free-space audit first.
dd if="$DEV" of="$T/old" bs="$BS" skip="$BLOCK" count=1 2>/dev/null
OLD_MAGIC=$(od -An -tx1 -j32 -N4 "$T/old" | tr -d '[:space:]')
if [ "$OLD_MAGIC" = 4e585342 ]; then
	OLD_BS=$(od -An -tu4 -j36 -N4 "$T/old" | tr -d '[:space:]')
	set -- $(od -An -tu4 -j40 -N8 "$T/old")
	OLD_BLOCKS=$(awk -v lo="$1" -v hi="$2" 'BEGIN { printf "%.0f", lo + hi * 4294967296 }')
	[ "$OLD_BS" = "$BS" ] && [ "$OLD_BLOCKS" -gt 0 ] || {
		rm -rf "$T"
		fail "the existing image has an invalid APFS block size/count"
	}
	awk -v b="$BLOCK" -v old="$OLD_BLOCKS" -v d="$DSZ" \
		'BEGIN { exit !((b + old) * 8 <= d) }' || {
		rm -rf "$T"
		fail "the existing APFS image runs past the vayu super slot"
	}
	awk -v n="$BLOCKS" -v old="$OLD_BLOCKS" 'BEGIN { exit !(n <= old + 4096) }' || {
		rm -rf "$T"
		fail "new image grows by more than 16 MiB; audit the super free-space layout first"
	}
	say "updating the existing vayu APFS slot: $OLD_BLOCKS -> $BLOCKS blocks"
else
	NONZERO=$(dd if="$DEV" bs="$BS" skip="$BLOCK" count="$BLOCKS" 2>/dev/null | tr -d '\000' | wc -c)
	[ "$NONZERO" -eq 0 ] || {
		rm -rf "$T"
		fail "destination is neither an APFS image nor all zero; refusing first write"
	}
	say "provisioning a zeroed vayu APFS slot: $BLOCKS blocks"
fi
awk -v b="$BLOCK" -v n="$BLOCKS" -v d="$DSZ" 'BEGIN { exit !((b + n) * 8 <= d) }' || {
	rm -rf "$T"
	fail "the APFS image does not fit in the vayu super slot"
}
dd if="$SRC" of="$DEV" bs=1M seek="$SEEK_MB" conv=notrunc 2>/dev/null ||
	dd if="$SRC" of="$DEV" bs="$BS" seek="$BLOCK"
sync

# Spot-check both ends; the full image is hash-verified by the host after this script returns.
dd if="$SRC" of="$T/a" bs="$BS" count=1 2>/dev/null
dd if="$DEV" of="$T/b" bs="$BS" skip="$BLOCK" count=1 2>/dev/null
cmp -s "$T/a" "$T/b" || { rm -rf "$T"; fail "the first block did not read back the same"; }
LAST=$(awk -v b="$BLOCK" -v n="$BLOCKS" 'BEGIN { printf "%.0f", b + n - 1 }')
dd if="$SRC" of="$T/a" bs="$BS" skip=$((BLOCKS - 1)) count=1 2>/dev/null
dd if="$DEV" of="$T/b" bs="$BS" skip="$LAST" count=1 2>/dev/null
cmp -s "$T/a" "$T/b" || { rm -rf "$T"; fail "the last block did not read back the same"; }
rm -rf "$T"

say "done: the system image is in super; xnuloader copies it to RAM at boot"
