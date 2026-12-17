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

---

## 📦 How to join the two archive parts

GitHub limits a release file to 2 GiB, so the ROM is published as two 7-Zip volumes:

| File | Size |
|---|---|
| `HackiOS-vayu-1.0-kugg_tech.zip.7z.001` | 1,992,294,400 bytes |
| `HackiOS-vayu-1.0-kugg_tech.zip.7z.002` | 487,855,732 bytes |

1. Download **both** files into the **same folder**, don't rename them.
2. **Windows**: install [7-Zip](https://www.7-zip.org/), right-click `.001` → **7-Zip → Extract Here**. `.002` is picked up automatically.
3. **Linux**: `7z x HackiOS-vayu-1.0-kugg_tech.zip.7z.001` (package `p7zip-full`).
4. **macOS**: `brew install p7zip`, then `7z x HackiOS-vayu-1.0-kugg_tech.zip.7z.001`.
5. You get one **`HackiOS-vayu-1.0-kugg_tech.zip`** (~2.5 GB) — **do not unzip it**, it is the TWRP flashable.
6. Verify SHA-256 (`sha256sum -c SHA256SUMS.txt`, or `certutil -hashfile <file> SHA256` on Windows):

```
dd5bedca0261fa14bc75e87a3a1c480879bfc3b5472da3316585a27b5e29079e  HackiOS-vayu-1.0-kugg_tech.zip
16d478793ba44dbd1e3d1f4cd231bec7c3c159b3e532cb46ce06cc7d3c0348db  HackiOS-vayu-1.0-kugg_tech.zip.7z.001
3198fd74e2cfe003ff357cffc717daf6f1f3f9a6be49b87f8d7b527cdad85880  HackiOS-vayu-1.0-kugg_tech.zip.7z.002
4dc86b30d1dcace51913917624f89373ff6349dbd31e154a2dfd01ce31148aba  HackiOS-vayu-Restore-Android.zip
7921ca7d68cd1842463d795d37f1a49dff379bcf40db957a5a21343620918211  VayuTouch.ipa
```

> "Unexpected end of data" / "Data error" means a volume is incomplete — re-download and compare hashes.

## 🧩 What is inside the flashable zip
- `boot.img` — XNU 8796 (iOS 16.5) kernel + `xnuloader` + initramfs with `init`.
- `system/part_00..02` — `system.apfs` split into chunks ≤ 900 MiB (written to the tail of `super`).
- `tools/write-sysimg.sh`, `META-INF/` — TWRP installer (checks the device is `vayu`, writes `boot`, verifies blocks after writing).
- Install banner: `HackiOS v1.0 for POCO X3 Pro (vayu)` / `by kugg_tech`.

## 🔧 Other release files
- `HackiOS-vayu-Restore-Android.zip` — restore the stock Android boot (then **Format Data** in TWRP).
- `VayuTouch.ipa` — the VayuTouch app (already built into the ROM; the `.ipa` is for manual install via TrollStore).
- `SHA256SUMS.txt` — checksums.

## ❓ FAQ
**Will I lose Android data?** Yes — `userdata` is formatted to HFS+ on first boot. Back up first.
**Can I go back to Android?** Yes: `Restore-Android.zip` in TWRP + Format Data.
**Other phones?** No, POCO X3 Pro (`vayu`) only; the installer refuses other devices.
**One half of the screen is mirrored.** Open VayuTouch and pick mode 1–13 (persists across reboots).
**Hot phone / poor battery.** No deep sleep yet. Use the Balanced profile in VayuPerformance; refresh is capped at 60–65 Hz.
**Won't boot.** Pick `Reboot to Android` in the `xnuloader` menu and flash `Restore-Android.zip`; file an Issue with a log (`fastboot oem log`).
**App Store apps?** No (no SEP/FairPlay). Use `.ipa` via TrollStore or packages via Sileo.

## 🌱 The project is actively developed
v1.0 is just the beginning: better battery (deep sleep), Bluetooth/GPS, calls, Metal and more panel support are planned. New versions will appear in **Releases**.

## 💬 Feedback
- Questions, ideas, comments — **Discussions** tab (any GitHub user can comment).
- Bugs — **Issues** tab (attach a log and your screen panel model).
- TikTok: https://www.tiktok.com/@kugg_tech

## Credits and disclaimer
OOSEX GANG — original XNU port, `xnuloader`, Snapdragon drivers. kugg_tech — v1.0 for `vayu`, 60–65 Hz/thermal work, mic/camera fixes, VayuTouch, unified TWRP installer. No proprietary Apple IPSW images are in this repo. iOS, iPhone and Apple are trademarks of Apple Inc.; this research project is not affiliated with Apple.
