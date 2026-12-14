#!/bin/bash
set -euo pipefail
cd /home/nik/vayu-build/hackios
cp -an out/HackiOS-vayu-iOS16.5-boot.img out/HackiOS-vayu-iOS16.5-boot.img.pre-liquid
cp -an tools/mk-twrp.sh packages/backups/mk-twrp.sh.before-final-profile
python3 - <<'PY2'
p='tools/mk-twrp.sh'
s=open(p).read()
old="CMDLINE='debug=0 cpus=8 rd=md0 touchscreen=1 ts_norst=1 ts_poll=1 touch_poll_us=8000 touch_log=0 bootcpu=7 buttons=1 cpufreq=1 cpufreq_profile=1 ddr=2 gpu=1 adreno_speed=4 battery=1 caenv=FD_MESA_DEBUG=sysmem ca_vbl=1 fbscale=3 fb_filter=2 fb_threads=6 fb_pri=92 fb_hz=120 fb_ca_hz=120 fb_queue=2 glwait=0 wallpaper_fallback=1 cam=5 cam_after=0'"
new="CMDLINE='debug=0 battery_shared_pa=0x00000000a1017000 cpus=8 rd=md0 touchscreen=1 ts_norst=1 ts_poll=1 touch_poll_us=8000 touch_log=0 bootcpu=7 buttons=1 cpufreq=1 cpufreq_profile=1 ddr=2 gpu=1 adreno_speed=4 battery=1 caenv=FD_MESA_DEBUG=sysmem ca_vbl=1 fbscale=3 fb_filter=0 fb_threads=6 fb_pri=0 fb_hz=120 fb_ca_hz=120 fb_queue=0 glwait=0 wallpaper_fallback=1 cam=0 touch_lat=1 fbtrace=100'"
if old in s: s=s.replace(old,new)
elif new not in s: raise SystemExit('CMDLINE pattern not found')
open(p,'w').write(s)
PY2
D=out/final-boot-root-stage
rm -rf "$D"; mkdir -p "$D"
mv userland/root.apfs "$D/root.apfs.canonical"
cleanup() { [ ! -f "$D/root.apfs.canonical" ] || mv "$D/root.apfs.canonical" userland/root.apfs; }
trap cleanup EXIT
cp userland/root.apfs.all-tweaks-safe userland/root.apfs
KERNEL_IMAGE=out/mach.camera-imx582 tools/mk-twrp.sh
sha256sum out/HackiOS-vayu-iOS16.5-boot.img
stat -c '%s %y %n' out/HackiOS-vayu-iOS16.5-boot.img
