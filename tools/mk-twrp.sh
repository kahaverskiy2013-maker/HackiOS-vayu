#!/bin/bash
# Build the boot image for TWRP: UEFI + xnuloader + kernel + root.apfs, with the loader staying
# resident and taking commands over USB. The 2.4 GB system image is not inside it -- xnuloader
# reads that from the free tail of the phone's super partition at boot (docs/vayu-twrp.md,
# tools/write-sysimg.sh).
#
#   tools/mk-twrp.sh
#   -> out/HackiOS-vayu-iOS16.5-boot.img
set -e
cd "$(dirname "$(readlink -f "$0")")/.."

# vayu's addresses, from common/devices/vayu.conf
FD_BASE=0x9FC00000
FD_SIZE=0x300000
PAYLOAD_BASE=0xF0000000
UEFI_TARGET=vayu

# the KD command line the proven vayu run uses (docs/vayu-run.md); no loader_return_after:
# a real boot should stay in iOS, not come back to the menu by itself
CMDLINE='cpus=8 bootcpu=7 touchscreen=1 nvt_qup=1 ts_norst=1 buttons=1 cpufreq=1 cpufreq_vayu=1 cpufreq_gov=1 ddr=2 gpu=1 vayu_gpu=1 vayu_speed=4 battery=1 caenv=FD_MESA_DEBUG=sysmem,noubwc vblur=0 ca_vbl=1 fbscale=2 fb_filter=0 vayu_vsync=2 ufs=2 ufs_write=1 var_hfs=1 var_userdata=1 vayu_wifi_ios=1 vayu_lte=1 vayu_ipa_ssr=0 vayu_nfc_ios=2 vayu_camera=6 vayu_camera_af=1 torch=3 vayu_wled=2 vayu_audio=4 vayu_sound=5 vayu_audio_amp=1 vayu_audio_xnu_tlmm=1 vayu_haptic=3 vayu_jack=3 vayu_mic=1'

# COOL=1 keeps the 60 Hz UI and dynamic CPU/GPU policies, but skips optional work seen
# in the latest boot log: cellular/LTE services, NFC, jack detection and haptics; camera streams
# stay off unless requested. Torch remains available on demand; it starts off and has temperature/time guards.
# The profile also drops the high DDR bandwidth vote and keeps the kernel's 65/80 C thermal guard.
if [ "${COOL:-0}" = 1 ]; then
	CMDLINE="${CMDLINE/ ddr=2/}"
	CMDLINE="${CMDLINE/ vayu_lte=1/}"
	CMDLINE="${CMDLINE/ vayu_ipa_ssr=0/}"
	CMDLINE="${CMDLINE/ vayu_nfc_ios=2/}"
	CMDLINE="${CMDLINE/ vayu_camera=6/}"
	CMDLINE="${CMDLINE/ vayu_camera_af=1/}"
	CMDLINE="${CMDLINE/ vayu_jack=3/}"
	CMDLINE="${CMDLINE/ vayu_haptic=3/}"
	CMDLINE="$CMDLINE vayu_thermal_hot=65 fb_queue=1 touch_hz=125"
	if [ "${COOL_CAMERA:-0}" = 1 ]; then
		camera_fps=${COOL_CAMERA_FPS:-15}
		case "$camera_fps" in
			1[5-9]|[2-5][0-9]|60) ;;
			*) echo "mk-twrp: COOL_CAMERA_FPS must be 15..60 (got '$camera_fps')" >&2; exit 2 ;;
		esac
		CMDLINE="$CMDLINE vayu_camera=6 vayu_camera_af=1 vayu_camera_fps=$camera_fps"
		echo "mk-twrp: COOL_CAMERA=1: real camera support kept at ${camera_fps} fps"
	fi
	echo "mk-twrp: COOL=1: UI stays at 60 Hz; touch poll=125 Hz, queue=1, thermal=65 C; jack/LTE/NFC off, torch available"
fi

# Wi-Fi: WCN3990, step 1 = read fw only; step 2 = ask TrustZone about PAS; step 3 = load the
# modem image into modem_region@8e000000 and start it over QRTR/WLFW. Needs fw-wifi + fw-modem in
# the image. Keep at step 1 until the firmware path is proven -- step 3 starts MPSS on the phone.
if [ -n "$WIFI_STEP" ]; then
	# Starting PAS 4 releases MPSS and is not a harmless probe. Require an explicit,
	# separately reviewed opt-in so a stale environment cannot boot step 3.
	case "$WIFI_STEP" in
		3|[4-9]|[1-9][0-9]*)
			[ "${WIFI_ALLOW_MPSS:-}" = 1 ] || {
				echo "mk-twrp: refusing Wi-Fi step $WIFI_STEP (starts MPSS); set WIFI_ALLOW_MPSS=1 after review" >&2
				exit 2
			}
			;;
	esac
	CMDLINE="$CMDLINE wifi=1 wifi_step=$WIFI_STEP"
fi

# USB_NET=1: the kernel takes the USB controller from the loader (vayu_usbnet=3 usb_handover=1)
# after usbnet_delay seconds and brings up a CDC-ECM Ethernet interface; en0 then carries frames
# between iOS and the host's usb0. Without it the loader keeps USB and xl can fetch logs mid-run.
if [ -n "$USB_NET" ]; then
	CMDLINE="$CMDLINE vayu_usbnet=3 usb_handover=1 usbnet_delay=${USB_NET_DELAY:-10} usbnet_static=1"
fi

# RETURN_AFTER=N: the kernel hands control back to the loader after N seconds so the log of a
# boot that never reaches the home screen can still be fetched. Debug only.
if [ -n "$RETURN_AFTER" ]; then
	CMDLINE="$CMDLINE loader_return_after=$RETURN_AFTER"
fi

CMDLINE_BYTES=${#CMDLINE}
if [ "$CMDLINE_BYTES" -gt 487 ]; then
	echo "mk-twrp: CMDLINE is $CMDLINE_BYTES bytes (maximum 487)" >&2
	exit 1
fi
echo "mk-twrp: CMDLINE is $CMDLINE_BYTES bytes"

# Use the loader.efi from xnuloader build or prebuilt
L=xnuloader/loader.efi
[ -f "$L" ] || L=prebuilt/loader.efi

# Build the complete payload. The loader alone is not a bootable image: XNU and the
# root APFS must be carried in the XNUP container as kernel and ramdisk entries.
K=${KERNEL_IMAGE:-xnu-src/xnu-8796.121.2/BUILD/obj/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837}
[ -f "$K" ] || K=prebuilt/mach.development.bcm2837
R=userland/root.apfs
[ -f "$R" ] || { echo "mk-twrp: missing $R; build userland first" >&2; exit 1; }
python3 xnuloader/mkpayload.py -o out/vayu-twrp-payload.bin \
    loader.efi=$L kernel=$K ramdisk=$R --usb --cmdline "$CMDLINE" > /dev/null

# Build boot image using mkxnuimg.py
# The UEFI FD and DTB paths
UEFI_FD=${UEFI_FD:-out/vayu-working-uefi.fd}
DTB=${DTB:-out/vayu-working.dtb}

export FD_BASE FD_SIZE PAYLOAD_BASE UEFI_TARGET UEFI_FD DTB
python3 mkxnuimg.py -p out/vayu-twrp-payload.bin -o out/HackiOS-vayu-iOS16.5-boot.img

echo "Built: out/HackiOS-vayu-iOS16.5-boot.img"
ls -la out/HackiOS-vayu-iOS16.5-boot.img
