#!/bin/bash
# tools/pull-wcn3990-fw.sh -- the POCO X3 Pro's Wi-Fi firmware, where the build looks for it.
#
# vayu carries a WCN3990: ath10k's SNOC part, not redwood's WCN6750. Its firmware is not started by
# the application processor through a WPSS Hexagon: the *modem* image loads it, over the WLAN bus
# (SNOC), through QMI's "WLFW" service -- the same service redwood_wlfw.c speaks to. So two sets
# are needed:
#
#   fw-wifi/    wlanmdsp.mbn, bdwlan.bin and the bdwlan.* board variants
#   fw-modem/   modem.mdt, modem.b00 .. modem.bNN   -- what serves WLFW and loads the WLAN firmware
#
# On vayu the stock tree has no 'firmware' partition: the files are in the ext4 'modem' partition
# (/mnt/modem/image once mounted). This takes them from a phone booted in TWRP (adb in recovery,
# NOT adb sideload) or from a directory already extracted from that partition.
#
# usage: tools/pull-wcn3990-fw.sh --adb [serial]
#        tools/pull-wcn3990-fw.sh --from DIR
set -u
ROOT=$(cd "$(dirname "$(readlink -f "$0")")/.." && pwd)
FW=$ROOT/fw-wifi
MODEM=$ROOT/fw-modem
ADB=${ADB:-adb}
SERIAL=

say() { echo "pull-wcn3990-fw: $*"; }
die() { echo "pull-wcn3990-fw: $*" >&2; exit 1; }

rx() { $ADB ${SERIAL:+-s "$SERIAL"} shell "$@" 2>/dev/null | tr -d '\r'; }

collect() { # collect <directory with the image's files>
	local d=$1 f n=0
	mkdir -p "$FW" "$MODEM"
	for f in wlanmdsp.mbn bdwlan.bin bdwlan.ini bdwlan.elf wlan_mac.bin regdb.bin; do
		[ -f "$d/$f" ] && { install -m 0644 "$d/$f" "$FW/$f"; say "fw-wifi/$f"; n=$((n + 1)); }
	done
	for f in "$d"/bdwlan.*; do
		[ -f "$f" ] || continue
		install -m 0644 "$f" "$FW/$(basename "$f")"; n=$((n + 1))
	done
	[ -f "$d/modem.mdt" ] && { install -m 0644 "$d/modem.mdt" "$MODEM/modem.mdt"; say "fw-modem/modem.mdt"; n=$((n + 1)); }
	for f in "$d"/modem.b[0-9][0-9]; do
		[ -f "$f" ] || continue
		install -m 0644 "$f" "$MODEM/$(basename "$f")"; n=$((n + 1))
	done
	[ $n -gt 0 ] || die "nothing found in $d (expected wlanmdsp.mbn, bdwlan*, modem.mdt, modem.b*)"
	say "$n files: $(ls -1 "$FW" 2>/dev/null | wc -l) in fw-wifi, $(ls -1 "$MODEM" 2>/dev/null | wc -l) in fw-modem"
}

adb_pull() { $ADB ${SERIAL:+-s "$SERIAL"} pull "$1" "$2/" >/dev/null 2>&1 && say "got $(basename "$1")"; }

find_image() {
	local img
	for img in /mnt/modem/image /vendor/firmware_mnt/image /firmware/image /vendor/firmware; do
		[ -n "$(rx "[ -f $img/wlanmdsp.mbn ] && echo yes")" ] && { echo "$img"; return 0; }
	done
	# vayu: the stock files are in the ext4 'modem' partition
	rx 'mkdir -p /mnt/modem; mount -o ro /dev/block/by-name/modem /mnt/modem' >/dev/null
	for img in /mnt/modem/image /vendor/firmware_mnt/image /firmware/image; do
		[ -n "$(rx "[ -f $img/wlanmdsp.mbn ] && echo yes")" ] && { echo "$img"; return 0; }
	done
	return 1
}

pull_adb() {
	local tmp=${TMPDIR:-/tmp}/vayu-wcn3990.$$ f img state
	mkdir -p "$tmp"
	state=$($ADB ${SERIAL:+-s "$SERIAL"} get-state 2>/dev/null) || state=
	if [ -z "$(rx 'echo up')" ]; then
		case $state in
		sideload) die "the phone is in ADB SIDELOAD: press Back/Cancel in TWRP and run again" ;;
		bootloader) die "the phone is in the bootloader: start TWRP first (fastboot boot twrp.img)" ;;
		*) die "no adb shell${SERIAL:+ on $SERIAL} (phone in TWRP, adb on?)" ;;
		esac
	fi
	img=$(find_image) || die "no firmware image found (is the 'modem' partition mountable in TWRP?)"
	say "firmware in $img"
	for f in wlanmdsp.mbn bdwlan.bin bdwlan.ini bdwlan.elf wlan_mac.bin regdb.bin; do
		adb_pull "$img/$f" "$tmp"
	done
	for f in $(rx "ls $img/bdwlan.* 2>/dev/null"); do adb_pull "$f" "$tmp"; done
	adb_pull "$img/modem.mdt" "$tmp"
	for f in $(rx "ls $img/modem.b* 2>/dev/null"); do adb_pull "$f" "$tmp"; done
	collect "$tmp"
	rm -rf "$tmp"
}

case ${1:-} in
--adb) shift; [ $# -gt 0 ] && SERIAL=$1; pull_adb ;;
--from) shift; [ $# -gt 0 ] || die "--from wants a directory"; [ -d "$1" ] || die "no $1"; collect "$1" ;;
*) die "usage: $0 --adb [serial] | --from DIR" ;;
esac
