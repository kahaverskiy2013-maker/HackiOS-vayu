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

# a sanity check that this really is the dynamic-partition super: its geometry and metadata
[ "$(dd if="$DEV" bs=1 skip=4096 count=4 2>/dev/null)" = "gDla" ] ||
	fail "$DEV does not begin with liblp geometry; refusing"
[ "$(dd if="$DEV" bs=1 skip=12288 count=4 2>/dev/null)" = "0PLA" ] ||
	fail "$DEV has no liblp metadata; refusing"

[ -f "$SRC" ] || fail "no such file: $SRC"
SIZE=$(wc -c < "$SRC")
[ $((SIZE % BS)) -eq 0 ] || fail "$SRC is not a whole number of $BS-byte blocks"
BLOCKS=$(awk -v s="$SIZE" -v b="$BS" 'BEGIN { printf "%d", s / b }')
[ -n "$BLOCKS" ] && [ "$BLOCKS" -gt 0 ] || fail "cannot measure $SRC"
[ "$(dd if="$SRC" bs=1 skip=32 count=4 2>/dev/null)" = "NXSB" ] || fail "$SRC is not an APFS image"

DSZ=$(cat "/sys/class/block/$(basename "$DEV")/size")       # in 512-byte sectors
awk -v b="$BLOCK" -v n="$BLOCKS" -v d="$DSZ" 'BEGIN { exit !((b + n) * 8 <= d) }' ||
	fail "the image does not fit in super"

say "writing $SIZE bytes ($BLOCKS blocks) to $DEV at super block $BLOCK (5 GiB)"
dd if="$SRC" of="$DEV" bs=1M seek="$SEEK_MB" conv=notrunc 2>/dev/null ||
	dd if="$SRC" of="$DEV" bs="$BS" seek="$BLOCK"
sync

# spot check the first and the last block: a write that did not land is a boot that cannot work
T=$(mktemp -d 2>/dev/null || echo "/data/local/tmp/sysimg.$$")
mkdir -p "$T"
dd if="$SRC" of="$T/a" bs="$BS" count=1 2>/dev/null
dd if="$DEV" of="$T/b" bs="$BS" skip="$BLOCK" count=1 2>/dev/null
cmp -s "$T/a" "$T/b" || { rm -rf "$T"; fail "the first block did not read back the same"; }
LAST=$((BLOCK + BLOCKS - 1))
dd if="$SRC" of="$T/a" bs="$BS" skip=$((BLOCKS - 1)) count=1 2>/dev/null
dd if="$DEV" of="$T/b" bs="$BS" skip="$LAST" count=1 2>/dev/null
cmp -s "$T/a" "$T/b" || { rm -rf "$T"; fail "the last block did not read back the same"; }
rm -rf "$T"

say "done: the system image is in super; xnuloader copies it to RAM at boot"
