#!/bin/bash
# Point an applied XNU tree (xnu/apply.sh) at this phone's drivers.
#
# The port keeps one device per build: redwood's touch, button and UFS drivers leave the build
# and vayu's take their place (the UFS one keeps redwood's function names because the shared
# loader side, redwood_ufs.c, calls them). Running it twice changes nothing.
#
#   xnu/add-vayu.sh [DIR]        (default: $XNU_SRC, i.e. xnu-src/xnu-8796.121.2)
#
# What is still redwood's and therefore not built in: cpufreq, battery, Adreno, Wi-Fi, ADSP.
# They are not called from redwood_input.c either -- see the TODO(vayu) lines there.
set -e
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck disable=SC1090
source "$HERE/../xnu-env.sh"
TREE=${1:-$XNU_SRC}
CONF=$TREE/bsd/conf/files

[ -f "$CONF" ] || { echo "add-vayu: no $CONF (run xnu/apply.sh first)" >&2; exit 1; }

# the files under files/ may have changed since apply.sh copied them
cp -a "$HERE/files/." "$TREE/"

for f in redwood_goodix redwood_buttons redwood_ufshc redwood_adreno redwood_cpufreq; do
	sed -i "\#^bsd/dev/$f\.c#d" "$CONF"
done
for f in vayu_nvt vayu_touch vayu_buttons vayu_ufshc vayu_adreno vayu_cpufreq vayu_wifi vayu_smem vayu_glink \
    vayu_usbnet vayu_usbnet_ecm; do
	grep -q "^bsd/dev/$f\.c" "$CONF" || printf 'bsd/dev/%s.c\t\tstandard\n' "$f" >> "$CONF"
done
# the IOKit shim for the USB Ethernet interface lives in RedwoodWLAN.cpp (RedwoodWLAN.cpp is
# already in the tree for the Wi-Fi side), so there is nothing to add here.

echo "add-vayu: $TREE: $(grep -c '^bsd/dev/vayu_' "$CONF") vayu files, redwood touch/buttons/UFS out"
