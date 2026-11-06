# Porting HackiOS to vayu (POCO X3 Pro)

Working notes for an **unofficial** port. Nothing here has run on a phone yet: this is the skeleton
that `docs/PORTING.md` asks for, with every value that can be read from the phone's own device tree
filled in.

- Device: POCO X3 Pro, `vayu`, Qualcomm **SM8150-AC** (Snapdragon 860), Adreno **640** (`chipid 0x6040001`),
  6 or 8 GB RAM, UFS 3.1, 1080x2400 Tianma NT36672A panel.
- Tested against: HackiOS `8e61187`, userland `a79ff07`, Mu-Silicium `e51cd877`.

## 1. What is already in place

Для повторения реального запуска на этом POCO X3 Pro см. [пошаговый туториал](vayu-run.md).

| Part | State |
|---|---|
| Device profile | `common/devices/vayu.conf` — addresses below |
| Loader platform | `common/devices/vayu.platform.c`, already pasted into `xnuloader/loader.c` as `platform_vayu` and listed in `platforms[]` |
| UEFI | **vayu is upstream in Mu-Silicium**: `Platforms/Xiaomi/vayuPkg`, `Resources/Configs/vayu.toml`, `Resources/DTBs/vayu.dtb` exist at our pinned commit. Only `uefi/mu-silicium.patch` has to be applied — it is device-agnostic (it only teaches `BootShim` and `BootManagerLib` to start our loader) |
| Kernel | **nothing device-specific yet** — the redwood drivers in `xnu/files/bsd/dev/` are still compiled in |
| Userland | device-agnostic: `redwood` in `userland/` is a name, not hardware. Reused as it is |

## 2. Addresses and where they come from

| Value | vayu | Source |
|---|---|---|
| `FB_BASE` | `0x9C000000` | DT `reserved-memory/cont_splash_region@9c000000` (`0x2400000`, 1080x2400); the UEFI GOP points there |
| `GIC` dist / redist | `0x17A00000` / `0x17A60000` | DT `interrupt-controller@17a00000`, `reg = <0x17a00000 0x10000 0x17a60000 0x100000>` |
| `io_base` / `io_size` | `0x00400000` / `0x3FC00000` | one window over all peripherals of SM8150 (everything is below `0x1C000000`); must not start at 0 |
| `cores`, `core_shift` | `8`, `8` | DT `cpu@0 … cpu@700`, `reg = <0x0 0x100> … <0x0 0x700>` |
| `small_cores` | `0x0f` | DT `capacity-dmips-mhz`: `0x400` on cpu@0..300 (A55), `0x6cc` on cpu@400..700 (A76) |
| `FD_BASE`, `FD_SIZE` | `0x9FC00000`, `0x300000` | Mu-Silicium `Resources/Configs/vayu.toml` `[uefi_fd]`, and `MemoryMapLib.c` "UEFI FD" |
| `PAYLOAD_BASE` | `0xB0000000` | free RAM above the DXE heap (`0xA0000000 + 0x6400000` in vayu's `MemoryMapLib.c`) |
| `WIFI_ATH11K` | `0` | DT `qcom,icnss@18800000` → **WCN3990** (ath10k family), not WCN6750 |

Other numbers a driver port will need, all from the DT:

| Block | DT node | Notes |
|---|---|---|
| storage | `ufshc@1d84000`, PHY `qcom,ufs-phy-qmp-v4` | `redwood_ufshc.c` / `redwood_ufs.c` are the reference |
| touch | `ts_novatek`, `compatible = "novatek,NVT-ts-spi"` | **Novatek over SPI**, `irq-gpio = <&tlmm 0x7a>`, `reset-gpio = <&tlmm 0x0c>`, swrst `0x3f0fe`; `redwood_goodix.c` (Goodix GT9916 over SPI) is the closest model |
| panel | `dsi_tianma_fhd_nt36672a_video`, `dsi_j20s_42_02_0b` | already initialised by ABL/UEFI into `cont_splash_region`, so the first milestone needs no display driver |
| GPU | `qcom,kgsl-3d0@2C00000` (`chipid 0x6040001`), GMU `qcom,gmu@0x2C6A000`, GPU_CC `0x2C90000` | Adreno 640 is `a6xx` for Mesa/freedreno; `redwood_adreno.c` is the model |
| WiFi | `qcom,icnss@18800000`, `wcn3990` | ath10k, not ath11k — see §4 |
| audio | ADSP (`adsp.mdt`, `adsp.b00..b36` in `/vendor/firmware_mnt/image`) | `redwood_adsp.c` + `redwood_audio.c` |
| debug UART | GENI serial at `0xa90000` (`ttyMSM0`) | not a PL011 — `struct platform.uart` stays 0, logs go over USB (`./xl log`) |

## 3. Getting to the first screenshot

Host: Linux x86-64, ~25 GB free (7.4 GB is the iOS 16.5 IPSW alone), `clang`, `lld-link`, `7z`,
`qemu-system-aarch64`, `adb`, `fastboot`, plus Mu-Silicium's build packages (`pip install -r
Mu-Silicium/pip-requirements.txt`, `aarch64-linux-gnu-gcc`, `nasm`, `mono` or the nasm workaround from
`uefi/README.md`).

```sh
# 0. one-time (already done in this tree)
common/setup.sh

# 1. UEFI for vayu: Mu-Silicium at our commit + our patch, then its own build system
uefi/apply.sh                      # clones ../Mu-Silicium, applies mu-silicium.patch, copies uefi/files/
#    (uefi/files/Platforms/Xiaomi/redwoodPkg lands there too -- harmless, we do not build it)
python3 -m venv venv && venv/bin/pip install -r Mu-Silicium/pip-requirements.txt
cd Mu-Silicium && source ../venv/bin/activate && python3 build_uefi.py -d vayu -r RELEASE
#    -> Build/vayuPkg/RELEASE_CLANGPDB/FV/SILICIUM_UEFI.fd

# 2. iOS out of Apple's IPSW onto this machine (7.4 GB, 5-15 min)
ios165/fetch.sh

# 3. images + boot image; mkxnuimg.py compiles BootShim with FD_BASE/FD_SIZE/PAYLOAD_BASE from vayu.conf
common/build.sh vayu GL=0
#    -> out/vayu-boot.img

# 4. sanity check of the whole pipeline without a phone
common/build.sh qemu-virt && common/run.sh qemu-virt 600

# 5. the phone: unlocked bootloader, adb + fastboot, nothing is flashed
common/run.sh vayu 900             # ./xl enter -> fastboot boot -> xl ramdisk -> xl run
./xl log ; ./xl screenshot shot.png ; ./xl reboot
```

### 3.1 The kernel build on a Linux box without root

`xnu-deps/setup.sh` assumes a machine where `clang`, `flex`, `bison` are installed system-wide and
the repository lives in a path without spaces. Neither is true here, so the build runs like this:

```sh
# flex and bison out of Ubuntu's packages, unpacked under $HOME (no root)
mkdir -p /tmp/vayu-apt && cd /tmp/vayu-apt && apt-get download flex bison
mkdir -p ~/.local/vayu-tools && for d in *.deb; do dpkg-deb -x "$d" ~/.local/vayu-tools; done

# theos carries clang 20 and the cctools linker; point the build at clang through $CLANG
# (xnu-deps/host/bin/xnu-clang honours it, see "Where clang is" in the script)
export PATH=$HOME/.local/vayu-tools/usr/bin:$PATH
export BISON_PKGDATADIR=$HOME/.local/vayu-tools/usr/share/bison
export CLANG=$HOME/.local/vayu-tools/usr/bin/clang     # a two-line wrapper around theos' clang

# automake's `make install` (mig) breaks on the space in "Default Project": build through a link
ln -s "$PWD/.." "$HOME/vayu-repo" && cd "$HOME/vayu-repo/hackios"

./xnu/apply.sh && ./xnu/add-vayu.sh && ./xnu-deps/setup.sh && ./xnu-build.sh -j8 -k
```

`xnu/add-vayu.sh` is what makes the tree this phone's: redwood's touch, button and UFS drivers leave
`bsd/conf/files` and `vayu_touch.c`, `vayu_buttons.c`, `vayu_ufshc.c` take their place. What is still
redwood's (cpufreq, battery, Adreno, Wi-Fi, ADSP) is not called from `redwood_input.c` at all — see
the `TODO(vayu)` lines there. Adding a port back is one line in that list plus one in `conf/files`.

Milestones, in order, and what each one tells you:

1. `./xl enter` prints the loader's own screen and `./xl log` answers → the Vayu UEFI + BootShim +
   `PAYLOAD_BASE` are right.
2. `display 1080 x 2400 at 0x9c000000` in the log → `platform_vayu` was matched. **If the address
   differs, fix `platform_vayu.fb_base`** — otherwise the loader falls back to QEMU's ramfb and the
   screen stays black.
3. XNU's verbose boot text → the kernel runs on this SoC.
4. lock screen → the userland half works; from here it is drivers only.
5. touch works → the Novatek driver is right. Without it there is no way to unlock anything, so this
   is the real gate for a usable port.

Until step 5 the kernel is the **redwood** one from `prebuilt/`, i.e. drivers probing 778G addresses
on an 860. Expect hangs; build the kernel with the port's changes early:
`xnu/apply.sh`, `xnu-deps/setup.sh`, `./xnu-build.sh -j8 -k` (theos + iPhoneOS16.5.sdk, or GitHub's
macOS runners — see `docs/PORTING.md`).

## 4. What a real port still needs

Ordered by what unblocks the next milestone. Line counts are the redwood originals, as a size hint.

| # | Work | Reference in `xnu/files/bsd/dev/` | Size |
|---|---|---|---|
| 1 | Novatek touch driver (`NVT-ts-spi`, GENI SPI, GPIO 122 IRQ / 12 reset) feeding `/dev/redwood-touch` | `redwood_goodix.c` (1.4k lines) | 300–600 lines + iterations |
| 2 | buttons, power, volume, PMIC (PM8150 over SPMI) | `redwood_input.c`, `redwood_buttons.c` | small, address swaps |
| 3 | UFS host + PHY at `0x1d84000` | `redwood_ufshc.c` (1.3k) | mostly addresses |
| 4 | CPU frequency / EPSS / ACD for the two SM8150 clusters | `redwood_cpufreq.c` (700) | medium |
| 5 | Adreno 640 via Mesa/freedreno (`GL=1`), firmware `a640_*` from the phone | `redwood_adreno.c` (6k!) | large |
| 6 | Wi-Fi: **WCN3990 is ath10k**, while `wifi/lx` + `tools/mk-ath11k.sh` + `redwood_wifi.c` (4.4k) are built around ath11k/WCN6750 | — | **largest single item** |
| 7 | audio over ADSP, speakers, mic | `redwood_adsp.c` (4.5k), `redwood_audio.c`, `redwood_speaker.c` | large |
| 8 | camera, haptics, battery, torch | `redwood_camera.c` (5k), `redwood_haptic.c` … | later |

A pragmatic target for a first usable build is 1–4 plus the framebuffer: lock screen, home screen,
touch, Settings, Safari-less. Wi-Fi/audio/GPU can follow.

## 5. Risks and honest caveats

- **It is a research bench, not a ROM.** A session lasts a fixed time, then the kernel returns to the
  loader (`loader_return_after=`). Charging does not work under our kernel — the phone only discharges.
- **No Secure Enclave, no Apple ID, no App Store, AMFI/sandbox switched off.** Nothing personal on it.
- **Firmware from the phone is not redistributable.** `xbl.img` drivers for the UEFI, `a640_*`, `adsp.*`
  stay on your machine; do not commit them.
- **The port is unofficial.** Upstream may not want a vayu target; Mu-Silicium's vayu is a
  Windows-on-ARM target, so its display/memory setup may need adjusting for iOS's assumptions.
- **6 GB model:** `PAYLOAD_BASE + 2.5 GB` resident image must fit in RAM — `0xB0000000` leaves ~2.5 GB
  of headroom, do not raise it much.
- **Legality:** iOS is downloaded from Apple's CDN by `ios165/fetch.sh`, nothing Apple-owned is in the
  repositories; installing iOS on non-Apple hardware is against Apple's EULA. Your call.

## 6. Files this skeleton touches

```
common/devices/vayu.conf          new   device profile (common/build.sh vayu, common/run.sh vayu)
common/devices/vayu.platform.c    new   the struct, with the DT provenance in comments
xnuloader/loader.c                edit  + platform_vayu, + &platform_vayu in platforms[]
docs/VAYU.md                      new   this file
```

`uefi/`, `xnu/`, `userland/` are untouched: the UEFI is upstream, the kernel and userland still need
the driver work of §4.

## 7. Touch latency and boot stability

The vayu profile uses the touch controller's hardware interrupt by default, so the kernel does not
perform an SPI transaction every few milliseconds while the screen is idle. For a board with a broken
interrupt line, temporarily restore polling with `TS_POLL=1`; `TOUCH_POLL_US=2000` controls its interval.
The same variables are accepted by `common/run.sh vayu` and `run_ios.sh`. The direct USB launcher retries
the payload stage three times and checks the kernel and ramdisk before touching the phone.

## 8. The loader's own screen (boot menu)

While nothing comes from the computer the loader now draws a screen of its own on the panel
(`xnuloader/bootmenu.h`, picture in [boot-menu.png](boot-menu.png)) and takes the phone's three
buttons (`xnuloader/vayu_keys.h`): **volume up/down** move, **power** chooses.

| Item | What it does |
|---|---|
| `Boot iOS` | runs the payload already staged in memory (`fastboot stage run-payload.bin`); dimmed as *nothing staged* until there is one |
| `Reboot to Android` | cold reset. Android comes back **only if the stock boot image is in the `boot` partition** — this port is booted from a flashed `vayu-boot.img`, so returning needs `fastboot flash boot backup_boot.img` from the host |
| `Power off` | asks first (`POWER` = power off, `VOL +/-` = back), then PSCI `SYSTEM_OFF` |

The status block under the items is the point of it: it says whether a kernel is staged and whether
the root image is in RAM, and when one of the two is missing it spells out the command that fixes it.
iOS cannot start without both — the kernel stops at `vfs_mountroot` on an empty `md0` and reaches
`panic: Failed to mount root device`.

When both are present the menu starts iOS by itself after 15 s; any key stops the countdown.

The buttons are read over SPMI through the PMIC arbiter, the same path `xnu/files/bsd/dev/vayu_buttons.c`
uses in the kernel (power = `KPDPWR_N`, volume down = `RESIN_N` of the PM8150's power-on block, volume up =
GPIO6 of the PM8150). If the arbiter or one of the two peripherals is not there, the menu still works —
it just waits for the host, and the log says why (`menu: buttons not readable (...)`).

The font of that screen is XNU's 8x16 console font, which is ASCII only, so the menu is in English.

### Where the boot image lives

`prebuilt/vayu-boot.img` is the built boot image (UEFI for vayu + our loader); `out/vayu-boot.img` is
the same file after a build. It is what `fastboot flash boot` takes. Rebuilding it after a change to
the loader:

```sh
xnuloader/build.sh
python3 xnuloader/mkpayload.py -o usb-payload.bin loader.efi=xnuloader/loader.efi --usb
# shim + UEFI FD + that payload, gzipped, as the boot image's kernel (mkxnuimg.py does the same
# through Mu-Silicium, but it wants a cross compiler for BootShim)
```
