#!/bin/bash
set -u
cd /home/nik/vayu-build/hackios || exit 1
export PATH="$HOME/.local/vayu-tools/usr/bin:$HOME/.local/platform-tools/platform-tools:$PATH"
export LD_LIBRARY_PATH="$HOME/.local/vayu-tools/usr/lib/x86_64-linux-gnu:$HOME/.local/platform-tools/platform-tools:${LD_LIBRARY_PATH:-}"
H=logs/arena-strict-diag-no-cylinder.host.log
L=logs/arena-strict-diag-no-cylinder.live.log
fetch_log() {
  fastboot oem log >/dev/null 2>&1 || return 1
  rm -f "$L.raw"
  fastboot get_staged "$L.raw" >/dev/null 2>&1 || return 1
  tr -d '\0' < "$L.raw" > "$L"
  rm -f "$L.raw"
}
fail_reboot() {
  echo "STRICT FAIL: $* -- rebooting at $(date -Is)" | tee -a "$H"
  cp "$L" logs/arena-strict-diag-no-cylinder-failed.log 2>/dev/null || true
  fastboot reboot >>"$H" 2>&1 || true
  sleep 10
  while [ "$(./xl state)" != loader ]; do sleep 1; done
  echo "loader held after recovery reboot $(date -Is)" >>"$H"
  exit 10
}
echo "strict diagnostic no-Cylinder launch begins $(date -Is)" > "$H"
fastboot reboot >>"$H" 2>&1 || true
# The USB identity can remain xnuloader during reset; allow the fresh loader to finish booting.
sleep 10
while [ "$(./xl state)" != loader ]; do sleep 1; done
fastboot oem ramdisk >>"$H" 2>&1 || fail_reboot ramdisk-window
fastboot stage userland/system.apfs.no-cylinder >>"$H" 2>&1 || fail_reboot system-upload
fastboot stage out/run-diag-no-cylinder.bin >>"$H" 2>&1 || fail_reboot payload-upload
fastboot oem run >>"$H" 2>&1 || fail_reboot run-command
echo "XNU requested $(date -Is)" >> "$H"
unblank_at=0
swap5_at=0
for i in $(seq 1 40); do
  sleep 5
  fetch_log || { [ "$i" -lt 4 ] && continue; fail_reboot log-unavailable; }
  bytes=$(stat -c %s "$L" 2>/dev/null || echo 0)
  swaps=$(grep -ac 'MiniIOMobileFramebuffer: swap [0-9].*(#' "$L" 2>/dev/null || true)
  frames=$(grep -ac 'redwood-gl: frame' "$L" 2>/dev/null || true)
  powers=$(grep -ac 'MiniIOMobileFramebuffer: display power on' "$L" 2>/dev/null || true)
  echo "check $i: bytes=$bytes swaps=$swaps frames=$frames powers=$powers" >> "$H"
  grep -aEq 'Kernel panic|panic\(cpu|Debugger message: panic|SIGSEGV|EXC_BAD_ACCESS|watchdog.*terminat|GPU.*hang' "$L" && fail_reboot fatal-log
  [ "$i" -lt 6 ] || grep -aq 'Darwin Kernel Version 22.5.0' "$L" || fail_reboot no-kernel-milestone
  [ "$i" -lt 16 ] || grep -aq 'checkInAndWaitForDataMigration:YES' "$L" || fail_reboot no-springboard-checkin
  if grep -aq 'Main will unblank' "$L"; then
    [ "$unblank_at" -ne 0 ] || unblank_at=$i
    if [ $((i-unblank_at)) -ge 3 ] && { [ "$powers" -lt 2 ] || [ "$swaps" -lt 5 ]; }; then
      fail_reboot unblank-without-power-and-swap5
    fi
  fi
  if [ "$swaps" -ge 5 ]; then [ "$swap5_at" -ne 0 ] || swap5_at=$i; fi
  if [ "$swap5_at" -ne 0 ] && [ $((i-swap5_at)) -ge 4 ]; then
    [ "$swaps" -ge 6 ] && [ "$frames" -ge 6 ] || fail_reboot frozen-after-swap5
  fi
  [ "$i" -lt 24 ] || grep -aq 'Main will unblank' "$L" || fail_reboot no-unblank-milestone
  if [ "$swaps" -ge 6 ] && [ "$frames" -ge 6 ] && grep -aq 'System shell .*finished startup' "$L" && grep -aq 'SpringBoard (com.apple.springboard): 2 of 2 opened' "$L"; then
    echo "STRICT PASS: no-Cylinder desktop presenting frames $(date -Is)" >> "$H"
    exit 0
  fi
done
fail_reboot no-stable-desktop-after-200s
