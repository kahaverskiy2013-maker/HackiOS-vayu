#!/bin/bash
set -u
cd /home/nik/vayu-build/hackios || exit 1
export PATH="$HOME/.local/vayu-tools/usr/bin:$HOME/.local/platform-tools/platform-tools:$PATH"
export LD_LIBRARY_PATH="$HOME/.local/vayu-tools/usr/lib/x86_64-linux-gnu:$HOME/.local/platform-tools/platform-tools:${LD_LIBRARY_PATH:-}"
H=logs/arena-strict-cylinder.host.log
L=logs/arena-strict-cylinder.live.log
fetch_log() {
  fastboot oem log >/dev/null 2>&1 || return 1
  rm -f "$L.raw"
  fastboot get_staged "$L.raw" >/dev/null 2>&1 || return 1
  tr -d '\0' < "$L.raw" > "$L"
  rm -f "$L.raw"
}
fail_reboot() {
  echo "STRICT FAIL: $* -- rebooting at $(date -Is)" | tee -a "$H"
  cp "$L" logs/arena-strict-cylinder-failed.log 2>/dev/null || true
  fastboot reboot >>"$H" 2>&1 || true
  exit 10
}
echo "strict launch begins $(date -Is)" > "$H"
fastboot reboot >>"$H" 2>&1 || true
while [ "$(./xl state)" != loader ]; do sleep 1; done
fastboot oem ramdisk >>"$H" 2>&1 || fail_reboot ramdisk-window
fastboot stage userland/system.apfs >>"$H" 2>&1 || fail_reboot system-upload
fastboot stage run-payload.bin >>"$H" 2>&1 || fail_reboot payload-upload
fastboot oem run >>"$H" 2>&1 || fail_reboot run-command
echo "XNU requested $(date -Is)" >> "$H"
unblank_at=0
for i in $(seq 1 36); do
  sleep 5
  fetch_log || { [ "$i" -lt 4 ] && continue; fail_reboot log-unavailable; }
  bytes=$(stat -c %s "$L" 2>/dev/null || echo 0)
  swaps=$(grep -ac 'MiniIOMobileFramebuffer: swap [0-9].*(#' "$L" 2>/dev/null || true)
  frames=$(grep -ac 'redwood-gl: frame' "$L" 2>/dev/null || true)
  powers=$(grep -ac 'MiniIOMobileFramebuffer: display power on' "$L" 2>/dev/null || true)
  echo "check $i: bytes=$bytes swaps=$swaps frames=$frames powers=$powers" >> "$H"
  grep -aEq 'Kernel panic|panic\(cpu|Debugger message: panic|SIGSEGV|EXC_BAD_ACCESS|watchdog.*terminat|GPU.*hang' "$L" && fail_reboot fatal-log
  if grep -aq 'Main will unblank' "$L"; then
    [ "$unblank_at" -ne 0 ] || unblank_at=$i
    if [ $((i-unblank_at)) -ge 3 ] && { [ "$powers" -lt 2 ] || [ "$swaps" -lt 5 ]; }; then
      fail_reboot unblank-without-power-and-swap5
    fi
  fi
  [ "$i" -lt 6 ] || grep -aq 'Darwin Kernel Version 22.5.0' "$L" || fail_reboot no-kernel-milestone
  [ "$i" -lt 14 ] || grep -aq 'redwood: unlock: SpringBoard launched' "$L" || fail_reboot no-springboard-milestone
  if [ "$i" -ge 22 ] && ! grep -aq 'Main will unblank' "$L"; then
    fail_reboot no-unblank-milestone
  fi
  if [ "$swaps" -ge 6 ] && [ "$frames" -ge 6 ] && grep -aq 'System shell .*finished startup' "$L"; then
    echo "STRICT PASS: desktop is presenting frames $(date -Is)" >> "$H"
    exit 0
  fi
done
fail_reboot no-stable-desktop-after-180s
