[🏠 Main menu](README.md) · [Русский](README.ru.md) · **English**

# HackiOS v1.0 for POCO X3 Pro (`vayu`) — by kugg_tech

An experimental port of **Apple XNU (`xnu-8796.121.2`, iOS 16.5 `20F66`)** and the iOS 16.5 userland to the **POCO X3 Pro (`vayu`, Snapdragon 860 / SM8150)**.

Based on the original **HackiOS** work by OOSEX GANG, with drivers, bootloader, tools and build adapted for `vayu`.

> **Important:** this is an experimental port, not a replacement for an iPhone. Read the sections below about Android data and limitations before flashing. No warranty — use at your own risk.

## ⚠️ Android data warning (`userdata`)
1. **On first boot HackiOS formats your Android `userdata` partition as HFS+** (`var_hfs=1 var_userdata=1`). **All Android apps, photos and files will be ERASED. Back everything up first!**
2. Android system partitions (`super`, `cust`, `persist`, modem) are **not erased**: `system.apfs` is written only to the free tail of `super` (after 5 GiB, block `1310720`); the kernel/loader go to `boot`.
3. To go back to Android flash `HackiOS-vayu-Restore-Android.zip` in TWRP, then **Wipe → Format Data**.
4. Updating HackiOS over HackiOS keeps iOS data (`/private/var`, photos, `/var/jb`).
5. The v1.0 build contains no test or personal media.

## Honest status

### Works
- **Boot and UI**: UEFI + `xnuloader` (15 s menu: Boot iOS / Reboot to Android / Power off), SpringBoard, lock screen with passcode (`FakePass`) — works in software, natively in iOS, **without SEP** (it is not Apple's hardware-backed passcode), home screen, gestures, Control Center.
- **Graphics**: Adreno 640 via Mesa/freedreno (OpenGL ES), targeted at **60–65 Hz** on purpose (less heat/throttling than 120 Hz).
- **Touch**: Novatek NT36675 multitouch, plus the **"Тач Vayu" (VayuTouch)** app with 14 coordinate-remap modes (`kern.vayu_touch_mode`, default `0`) for panels where one half of the screen is mirrored.
- **Audio, haptics, microphone**: speakers, 3.5 mm jack, vibration control, built-in mic and Voice Memos recording.
- **Camera**: rear/front cameras, autofocus, flash, fast JPEG saving shown in Photos.
- **Wi-Fi** (WCN3990), Safari, downloads.
- **Tweaks and jailbreak**: performance/thermal profiles, Procursus (Sileo), TrollStore, Filza.

### Does NOT work / limited
- No hardware deep sleep (higher battery drain, may get warm).
- No Apple ID / App Store / iCloud / AirDrop / Apple Pay (no Secure Enclave/FairPlay). Install `.ipa` via TrollStore or Sileo.
- Bluetooth and GPS are not usable day to day.
- Cellular/calls are experimental; no reliable voice/VoLTE.
- No hardware video codec (CPU encoding); native Metal for heavy games is unfinished.
- Touch firmware is built for the Huaxing panel (`fw02`); other panels (e.g. Tianma) may have a mirrored half — use **VayuTouch**.
- Some Apple services (Siri, Weather widget, Health, analytics) are disabled.

## Install (Release v1.0) — `vayu` only
1. Back up all Android data.
2. Download the release volumes `HackiOS-vayu-1.0-kugg_tech.zip.7z.001` and `.002`, put both in one folder and extract with 7-Zip (open `.001`) to get `HackiOS-vayu-1.0-kugg_tech.zip`. Copy it to the phone.
3. Reboot to **TWRP** → **Install** → the zip → swipe.
4. **Reboot System**; iOS starts from the `xnuloader` menu automatically after 15 s.

## 🌱 The project is actively developed
v1.0 is just the beginning: better battery (deep sleep), Bluetooth/GPS, calls, Metal and more panel support are planned. New versions will appear in **Releases**.

## 💬 Feedback
- Questions, ideas, comments — **Discussions** tab (any GitHub user can comment).
- Bugs — **Issues** tab (attach a log and your screen panel model).
- TikTok: https://www.tiktok.com/@kugg_tech

## Credits and disclaimer
OOSEX GANG — original XNU port, `xnuloader`, Snapdragon drivers. kugg_tech — v1.0 for `vayu`, 60–65 Hz/thermal work, mic/camera fixes, VayuTouch, unified TWRP installer. No proprietary Apple IPSW images are in this repo. iOS, iPhone and Apple are trademarks of Apple Inc.; this research project is not affiliated with Apple.
