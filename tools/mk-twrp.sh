#!/bin/bash
# Build the boot image for TWRP: UEFI + xnuloader + kernel + root.apfs, with the loader staying
# resident and taking commands over USB. The 2.4 GB system image is not inside it -- xnuloader
# reads that from the free tail of the phone's super partition at boot (docs/vayu-twrp.md,
# tools/write-sysimg.sh).
#
#   tools/mk-twrp.sh
#   -> out/vayu-twrp-boot.img
set -e
cd "$(dirname "$(readlink -f "$0")")/.."

# vayu's addresses, from common/devices/vayu.conf
FD_BASE=0x9FC00000
FD_SIZE=0x300000
PAYLOAD_BASE=0xF0000000
UEFI_TARGET=vayu

# the KD command line the proven vayu run uses (docs/vayu-run.md); no loader_return_after:
# a real boot should stay in iOS, not come back to the menu by itself
CMDLINE='debug=0 cpus=8 rd=md0 touchscreen=1 ts_norst=1 ts_poll=1 touch_poll_us=8000 touch_log=0 bootcpu=7 buttons=1 cpufreq=1 cpufreq_profile=1 ddr=2 gpu=1 adreno_speed=4 battery=1 caenv=FD_MESA_DEBUG=sysmem ca_vbl=1 fbscale=3 fb_filter=0 fb_threads=6 fb_pri=92 fb_hz=60 fb_queue=2 glwait=0 hv_wdt_pet=1 loader_return_after=300'

# Wi-Fi: WCN3990, step 1 = read fw only; step 2 = ask TrustZone about PAS; step 3 = load the
# modem image into modem_region@8e000000 and start it over QRTR/WLFW. Needs fw-wifi + fw-modem in
# the image. Keep at step 1 until the firmware path is proven -- step 3 starts MPSS on the phone.
if [ -n "$WIFI_STEP" ]; then
	CMDLINE="$CMDLINE wifi=1 wifi_step=$WIFI_STEP"
fi

# USB_NET=1: the kernel takes the USB controller from the loader (vayu_usbnet=3 usb_handover=1)
# after usbnet_delay seconds and brings up a CDC-ECM Ethernet interface; en0 then carries frames
# between iOS and the host's usb0. Without it the loader keeps USB and xl can fetch logs mid-run.
if [ -n "$USB_NET" ]; then
	CMDLINE="$CMDLINE vayu_usbnet=3 usb_handover=1 usbnet_delay=${USB_NET_DELAY:-10}"
fi

# RETURN_AFTER=N: the kernel hands control back to the loader after N seconds so the log of a
# boot that never reaches the home screen can still be fetched. Debug only.
if [ -n "$RETURN_AFTER" ]; then
	CMDLINE="$CMDLINE loader_return_after=$RETURN_AFTER"
fi

