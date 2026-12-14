#!/bin/bash
set -euo pipefail
cd /home/nik/vayu-build/hackios
export PATH="$HOME/.local/platform-tools/platform-tools:$PATH"
IMG=userland/system.apfs.lsr-snowboard
SIZE=$(stat -c %s "$IMG")
MIB=1048576
TOTAL=$(( (SIZE + MIB - 1) / MIB ))
CHUNK=256
for ((off=0; off<TOTAL; off+=CHUNK)); do
  n=$CHUNK; [ $((off+n)) -le "$TOTAL" ] || n=$((TOTAL-off))
  echo "chunk off=${off}MiB count=${n}MiB"
  dd if="$IMG" bs=1M skip="$off" count="$n" status=none | \
    adb exec-in "su -c 'dd of=/dev/block/by-name/super bs=1M seek=$((5120+off)) count=$n conv=notrunc 2>/data/local/tmp/hackios-dd.log'"
done
adb shell "su -c 'sync'" >/dev/null
echo "stream complete: $SIZE bytes"
