#!/bin/bash
set -u
cd /home/nik/vayu-build/hackios || exit 1
export PATH="$HOME/.local/vayu-tools/usr/bin:$HOME/.local/platform-tools/platform-tools:$PATH"
export LD_LIBRARY_PATH="$HOME/.local/vayu-tools/usr/lib/x86_64-linux-gnu:$HOME/.local/platform-tools/platform-tools:${LD_LIBRARY_PATH:-}"
H=logs/arena-live-lsr-only-second.host.log
L=logs/arena-live-lsr-only-second.log
fetch_log() {
  fastboot oem log >/dev/null 2>&1 || return 1
  rm -f "$L.raw"
  fastboot get_staged "$L.raw" >/dev/null 2>&1 || return 1
  tr -d '\0' < "$L.raw" > "$L"
  rm -f "$L.raw"
}
recover() {
  echo "LIVE FAIL: $* -- rebooting at $(date -Is)" | tee -a "$H"
  cp "$L" logs/arena-live-lsr-only-second-failed.log 2>/dev/null || true
  fastboot reboot >>"$H" 2>&1 || true
  sleep 10
  exit 10
}
echo "live 120-Hz monitor begins $(date -Is)" > "$H"
prev_v=-1; prev_g=-1; prev_y=-1; stagnant=0; vstagnant=0; misses=0
for i in $(seq 1 72); do
  sleep 5
  if ! fetch_log; then
    misses=$((misses+1)); echo "check $i: log miss $misses" >> "$H"
    [ "$misses" -lt 3 ] || recover log-unavailable
    continue
  fi
  misses=0
  v=$(grep -a '^tl: v [0-9]' "$L" | tail -1 | awk '{print $3}'); v=${v:--1}
  y=$(grep -a '^tl: y [0-9]' "$L" | tail -1 | awk '{print $3}'); y=${y:--1}
  g=$(grep -a 'redwood-gl: frame [0-9]' "$L" | tail -1 | sed -E 's/.*frame ([0-9]+):.*/\1/'); g=${g:--1}
  echo "check $i: presented=$v gl=$g vsync=$y bytes=$(stat -c %s "$L")" >> "$H"
  grep -aEq 'Kernel panic|panic\(cpu|Debugger message: panic|SIGSEGV|EXC_BAD_ACCESS|watchdog.*terminat|GPU.*hang' "$L" && recover fatal-log
  if [ "$v" = "$prev_v" ] && [ "$g" = "$prev_g" ]; then stagnant=$((stagnant+1)); else stagnant=0; fi
  if [ "$y" = "$prev_y" ]; then vstagnant=$((vstagnant+1)); else vstagnant=0; fi
  if [ "$i" -gt 3 ]; then [ "$vstagnant" -lt 4 ] || recover vsync-stopped-20s; fi
  [ "$stagnant" -lt 4 ] || recover presentation-stopped-20s
  prev_v=$v; prev_g=$g; prev_y=$y
done
echo "LIVE PASS: six minutes of increasing 120-Hz presentation $(date -Is)" >> "$H"
