#!/bin/bash
set -u
cd /home/nik/vayu-build/hackios || exit 1
export PATH="$HOME/.local/vayu-tools/usr/bin:$HOME/.local/platform-tools/platform-tools:$PATH"
export LD_LIBRARY_PATH="$HOME/.local/vayu-tools/usr/lib/x86_64-linux-gnu:$HOME/.local/platform-tools/platform-tools:${LD_LIBRARY_PATH:-}"
H=logs/arena-strict-all-tweaks.host.log
L=logs/arena-strict-all-tweaks.live.log
fetch_log() {
  fastboot oem log >/dev/null 2>&1 || return 1
  rm -f "$L.raw"
  fastboot get_staged "$L.raw" >/dev/null 2>&1 || return 1
  tr -d '\0' < "$L.raw" > "$L"
  rm -f "$L.raw"
}
fail_reboot() {
  echo "STRICT FAIL: $* -- rebooting at $(date -Is)" | tee -a "$H"
  cp "$L" logs/arena-strict-all-tweaks-failed.log 2>/dev/null || true
  fastboot reboot >>"$H" 2>&1 || true
  exit 10
}
echo "strict LockScreenRestore+Liquid launch begins $(date -Is)" > "$H"
fastboot reboot >>"$H" 2>&1 || true
sleep 10
while [ "$(./xl state)" != loader ]; do sleep 1; done
fastboot oem ramdisk >>"$H" 2>&1 || fail_reboot ramdisk-window
fastboot stage userland/system.apfs.all-tweaks >>"$H" 2>&1 || fail_reboot system-upload
fastboot stage out/run-all-tweaks-120.bin >>"$H" 2>&1 || fail_reboot payload-upload
fastboot oem run >>"$H" 2>&1 || fail_reboot run-command
echo "XNU requested $(date -Is)" >> "$H"
for i in $(seq 1 30); do
  sleep 5
  fetch_log || { [ "$i" -lt 4 ] && continue; fail_reboot log-unavailable; }
  bytes=$(stat -c %s "$L" 2>/dev/null || echo 0)
  swaps=$(grep -ac 'MiniIOMobileFramebuffer: swap [0-9].*(#' "$L" 2>/dev/null || true)
  frames=$(grep -ac 'redwood-gl: frame' "$L" 2>/dev/null || true)
  powers=$(grep -ac 'MiniIOMobileFramebuffer: display power on' "$L" 2>/dev/null || true)
  echo "check $i: bytes=$bytes swaps=$swaps frames=$frames powers=$powers" >> "$H"
  grep -aEq 'Kernel panic|panic\(cpu|Debugger message: panic|SIGSEGV|EXC_BAD_ACCESS|watchdog.*terminat' "$L" && fail_reboot fatal-log
  if [ "$swaps" -ge 6 ] && [ "$frames" -ge 6 ] && \
     grep -aq 'System shell .*finished startup' "$L" && \
     grep -aq 'LockScreenRestore.dylib' "$L" && \
     grep -aq 'LiquidAssRWB.dylib' "$L" && \
     grep -aq 'LiquidAssBackboardd.dylib' "$L"; then
    echo "STRICT PASS: LockScreenRestore+Liquid desktop presenting frames $(date -Is)" >> "$H"
    exit 0
  fi
done
fail_reboot no-stable-desktop-or-tweaks-after-150s
