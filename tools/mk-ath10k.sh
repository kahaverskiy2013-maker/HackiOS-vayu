#!/bin/bash
# tools/mk-ath10k.sh -- fetch Linux's ath10k, the reference for the WCN3990's side.
#
# vayu's radio is a WCN3990: ath10k's SNOC part, not redwood's WCN6750. Where redwood's driver
# (tools/mk-ath11k.sh) is built and its bus/firmware/station replaced by ours, ath10k is only a
# reference here:
#
#   snoc.c   the WLAN block's register offsets, the copy engines, the SMP2P/QRTR handshake
#   qmi.c    the WLFW service's messages as a WCN3990 speaks them (redwood_wlfw.c is ath11k's)
#   htc/     the host<->firmware mailbox protocol the firmware speaks once it runs
#   hw.h     the register names those files use
#
# Only drivers/net/wireless/ath/ath10k is unpacked, out of the stream: the whole kernel tree is
# 1.5 GB and this machine has a few GB free. Nothing of it is kept in the repository.
#
# usage: tools/mk-ath10k.sh [fetch]
set -u
set -o pipefail
ROOT=$(cd "$(dirname "$(readlink -f "$0")")/.." && pwd)
B=$ROOT/xnu-deps/build/ath10k
VERSION=${ATH10K_VERSION:-6.6.30}

say() { echo "mk-ath10k.sh: $*"; }
die() { echo "mk-ath10k.sh: $*" >&2; exit 1; }

fetch() {
	local get url comp tmp=$B/src.tmp X
	[ -f "$B/src/ath10k/snoc.c" ] && { say "sources are there: $B/src/ath10k ($(cat "$B/.release" 2>/dev/null))"; return 0; }
	if command -v curl >/dev/null; then get="curl -fsSL --retry 3 --retry-connrefused --max-time 900";
	elif command -v wget >/dev/null; then get="wget -qO- --tries=3 --timeout=60";
	else die "neither curl nor wget"; fi
	for url in \
		"https://cdn.kernel.org/pub/linux/kernel/v6.x/linux-$VERSION.tar.xz xz" \
		"https://mirrors.edge.kernel.org/pub/linux/kernel/v6.x/linux-$VERSION.tar.xz xz" \
		"https://github.com/torvalds/linux/archive/refs/tags/v${VERSION%.*}.tar.gz gz"
	do
		set -- $url; url=$1; comp=$2
		case $comp in xz) X=J ;; gz) X=z ;; *) die "bad compression $comp" ;; esac
		rm -rf "$tmp"; mkdir -p "$tmp" || die "cannot make $tmp"
		say "Linux $VERSION: $url"
		if $get "$url" | tar -x${X}f - -C "$tmp" --strip-components=5 --wildcards '*/drivers/net/wireless/ath/ath10k/*'; then
			if [ -f "$tmp/ath10k/snoc.c" ]; then
				mkdir -p "$B/src"
				rm -rf "$B/src/ath10k"
				mv "$tmp/ath10k" "$B/src/ath10k"
				rm -rf "$tmp"
				echo "ath10k $VERSION $url $(date -u +%FT%TZ)" > "$B/.release"
				say "$(ls -1 "$B/src/ath10k" | wc -l) files, $(du -sh "$B/src/ath10k" | cut -f1)"
				return 0
			fi
		fi
		rm -rf "$tmp"
	done
	die "could not fetch ath10k (no network to kernel.org/GitHub? put the sources at $B/src/ath10k by hand)"
}

case ${1:-} in
fetch|'') fetch ;;
*) die "usage: $0 [fetch]" ;;
esac
