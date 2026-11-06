# Vayu subsystems — redwood assumptions vs. POCO X3 Pro hardware

Companion to `docs/VAYU.md`. For each subsystem: what the redwood driver talks to, what vayu has,
and what a port costs. Every claim carries a file:line; where the trees are silent, the entry says
**unknown** — nothing here is guessed.

## 0. Sources used

| Tag | What | Where |
|---|---|---|
| `dts` | the phone's own device tree, decompiled (model `VAYU`, `qcom,sm8150`, board-id `0x2f`, `qcom,msm-id = <0x153 0x20000>`) | `../mu/vayu.dts:1-12` |
| `dsdt` | Mu-Silicium's ACPI tables for vayu (Windows-on-ARM target) | `../mu/vayu-DSDT.dsl` |
| `vendor` | Xiaomi's kernel, branch `vayu-r-oss` (MiCode/Xiaomi_Kernel_OpenSource), paths under `arch/arm64/boot/dts/qcom/` | `vayu-sm8150.dtsi`, `vayu-audio-overlay.dtsi`, `vayu-sm8150-camera-sensor-mtp.dtsi`, `vayu-pinctrl.dtsi`, `drivers/input/misc/qti-haptics.c` |
| `uefi` | Mu-Silicium `Platforms/Xiaomi/vayuPkg` at `main` | `Include/DXE.inc`, `Include/APRIORI.inc` |

`dts` is the SoC and board dtsi merged: panel (`dts:26260`), touch (`dts:27438`), battery profiles
(`dts:27249`) and haptics (`dts:6426`) are the phone's own. Its camera nodes are anonymous
(`dts:3729`), so part numbers come only from the vendor dtsi's comments, and the AFE port ids live
in Android's machine driver. `dsdt` is a Windows target: `ADSP` (`dsdt:65459`), `GLNK`
(`dsdt:81257`), `CAMP/CAMS/CAMF` (`dsdt:83434`), battery (`QCOMBATT01`, `dsdt:526`) — but **no WLAN
node at all**.

## 1. Wi-Fi

**Redwood's driver.** `redwood_wifi.c` starts a **WCN6750** whose firmware runs on the SoC's own **WPSS** Hexagon: PAS
id 6, `wpss.mdt` + `wpss.b02..b07`, 25 MB at `0x9ae00000`, authenticated through TrustZone
(`redwood_wifi.c:1260-1262`, `:1321`). Then SMEM (`0x80900000`, `:454-457`), SMP2P against remote
pid 13 (`:457`), IPCC client 24 (`:837`), GLINK + QRTR, and the "WLFW" QMI service
(`redwood_wlfw.c:4-32`). Above it: the ath11k port (`redwood_lx.c`), `redwood_net.c` (en0 over the
interface KPI, `:1-12`), `redwood_apple80211.c` (Apple80211 ioctls, `:1-33`).

### What vayu has
| Item | Value | Source |
|---|---|---|
| Radio | **WCN3990** via `qcom,icnss` — register window `0x18800000`, 8 MB, SMMU IOVA windows `0xa0000000` (256 MB) and `0xb0000000` (64 KB) | `dts:11130-11133` |
| Bus | **not PCIe**: 12 copy-engine interrupts 414..425, `iommus = <&apps_smmu 0x640 1>` — SNOC-style WCSS. `PCIe0` (`dts:21135`, `pci-ids 17cb:0108` + MHI) is not referenced by icnss; `wil6210` sits on `pcie1` (`dts:11154`) | `dts:11134-11135`, `dts:11152-11155` |
| Firmware | host-loaded into MSA `0x8bc00000`, `0x180000`, cap `0x100000`; **no PAS/SCM node** for Wi-Fi and no WPSS node anywhere | `dts:11136-11137`, `dts:27737-27742` |
| Rails | `vdd-cx-mx` = PM8150 L1 at 752 mV, `vdd-1.8-xo` = PM8150 L7, `vdd-1.3-rfa` = PM8150L L2, `vdd-3.3-ch0` = PM8150L L11 (3.104–3.312 V) | `dts:11138-11143` |
| Pins | the icnss node has no `wlan-en-gpio`; the tree's only one belongs to the separate `qcom,cnss-qca6390@a0000000` node (TLMM 169) | `dts:11130-11150`, `dts:11027-11035` |
| Signalling | SMP2P "wlan" from the **modem** (remote pid 1): "force-fatal-error" / "early-crash-ind" | `dts:11146-11149`, `dts:22529-22534` |
| Bluetooth | separate: WCN3990 on SLIMbus `0x17240000` | `dts:10873-10878` |

**Cost: not feasible in this port** (new driver, largest item). Nothing of the radio bring-up transfers: no WPSS, no PAS, no QRTR/WLFW service, and the MAC is a
WCN3990-class part, not ath11k. Reusable is everything above the radio: `redwood_net.c`,
`redwood_apple80211.c` and `sys/redwood_sta.h` only need a station driver behind them
(`redwood_net.c:11-12`), plus the SMEM/SMP2P/GLINK coding style from `redwood_adsp.c`.

**First step:** identify the firmware set on the device (`adb shell ls /vendor/firmware_mnt/image |
grep -i wlan`) and check whether the WLAN subsystem is booted by the modem image (`qcom,mss@4080000`,
`qcom,firmware-name = "modem"`, `dts:7085-7096`, 150 MB region `dts:27758-27762`). Only then choose
ath10k-snoc vs. vendor cnss/icnss; the 1.5 MB MSA already rules out a self-hosted full-MAC image.

**Unknown:** WCN3990 firmware file names (the DT names none); whether the "modem" image must run
first; the WLAN block's register layout (no datasheet, redwood's WCN6750 offsets do not apply).

## 2. Audio

### 2.1 The audio DSP (`redwood_adsp.c`)
Redwood: `qcom,lpass@3700000`, PAS id 1, `adsp.mdt` + `b02..b36`, 64 MB at `0x86700000`
(`redwood_adsp.c:964-966`, `:1112`); SMEM `0x80900000` (`:289`), SMP2P pid 2 with items 429/443 and
crash item 423 (`:325-327`), GLINK items 478-480 (`:1765-1767`), **IPCC client 3** (`:613`), rails
LCX/LMX through RPMh (`:771-772`); then QRTR (`:2269`) and APR (`:2435-2444`), then ASM/ADM/AFE in
`redwood_sound.c`.

| Item | vayu | Source |
|---|---|---|
| Node | `qcom,lpass@17300000`, `compatible = "qcom,pil-tz-generic"`, `reg = <0x17300000 0x100>`, `qcom,pas-id = <1>`, `qcom,firmware-name = "adsp"` | `dts:7116-7131` |
| Memory | `pil_adsp_region@8be00000`, `0x2200000` (34 MB), `no-map` | `dts:27751-27756` |
| SMEM | `0x86000000`, 2 MB | `dts:27718-27722`, `dts:7565-7570` |
| SMP2P | `qcom,smp2p-adsp@1799000c`, `qcom,remote-pid = <2>`, smem hosts `0x1bb/0x1ad`, doorbell `qcom,ipc = <&syscon 0 0x0a>` | `dts:22537-22543` |
| Doorbell | **no IPCC on SM8150**: APCS HMSS mailbox `mailbox@17c00000` (`qcom,sm8150-apcs-hmss-global`); GLINK adsp uses `mboxes = <&apcs_glb 8>` | `dts:7838-7843`, `dts:7918-7923` |
| IPC register | `syscon@17c0000c` (the old APCS IPC word, not `0x408000`) | `dts:7572-7575`, `dts:28161` |
| RPMh | `mailbox@18220000` (`qcom,tcs-drv`, `drv-id = 2`, TCS at `0x18220d00`); **cmd-db at `0xc3f000c`, 8 bytes** — not `0x80860000` | `dts:7816-7824`, `dts:8211-8214` |
| Rails | `vdd_cx` only, level `0x181`, no MX | `dts:7119-7120` |

**Cost: mechanical + a new doorbell path** (medium). PAS/SCM, MDT parsing, SMEM, SMP2P, GLINK, QRTR, APR and the ASM/ADM/AFE message sets are the same
QDSP6 family and carry over. Three things must be rewritten: the doorbell (APCS IPC word instead of
IPCC client 3), the RPMh resource table (cmd-db v1 at `0xc3f000c`), and every hard-coded item number.

**First step:** a read-only step 1-5 clone — map `0x86000000`, dump the SMEM host table and the APCS
IPC registers, and print the SMP2P/GLINK item ids for pid 2 before touching any of them (redwood's
item numbers are *not* the DT's; only `dts:22537-22543` is authoritative).

**Unknown:** vayu's SMP2P/GLINK SMEM item ids (read at runtime); whether the SM8150 ADSP needs an LMX
vote as redwood's does.

### 2.2 Speakers and amplifiers
Redwood: two **Awinic AW88261** (ID `0x2113`) on serial engine 3, bit-banged I2C on GPIO 12/13
(`redwood_speaker.c:5-11`, `:140-148`, `:356`), fed by `PRI_TDM_RX_0` — AFE port `0x9000`, group
`0x9100`, GPIO 97/100/98/99 (`redwood_sound.c:11`, `:338-339`, `:54-60`), ACF profile from
`/vendor/etc/aw882xx_acf.bin` (`redwood_speaker.c:22-27`).

| Item | vayu | Source |
|---|---|---|
| Amp | **TI TAS256x**, one node at `0x4c`; `ti,right-channel = 0x4c` (speaker), `ti,left-channel = 0x4d` (receiver) | `vendor vayu-sm8150.dtsi:337-343` |
| Bus | `qupv3_se7_i2c` = `i2c@89c000` (GENI, IRQ 0x260), pins **GPIO 98/99** function `qup7` | `dts:23139-23154`, `dts:12495-12507` |
| Pins | `ti,reset-gpio` TLMM 89, `ti,reset-gpio2` 92, `ti,irq-gpio` 90, `ti,irq-gpio2` 91 | `vendor vayu-sm8150.dtsi:344-350` |
| Link | I2S; the DT only names the pinctrl groups (`quat_mi2s_enable`, `quat_tdm_enable`), no AFE port id | `vendor sm8150-audio-overlay.dtsi:118-126` |
| Other amps | `tas2557@4c`, `cs35l41@40`, `fsa4480@42` all `status = "disabled"` on SE4/SE7 | `vendor vayu-sm8150.dtsi:283-333`, `dts:22931` |

**Cost: new driver, medium** (simpler chip than AW88261). TAS256x is a plain I2C regmap device (page/register), no DSP firmware blob, no ACF binary; the
volume/mute/power sequence is short. Bit-banged I2C as in `redwood_speaker.c:58-60` works on pins
98/99, and `redwood_sound.c`'s AFE path is reusable with a different port id.

**First step:** bit-bang I2C on GPIO 98/99 with reset pins 89/92 high and read the chip-ID/status
registers at `0x4c`/`0x4d` — pure reads, like `speaker_probe=2`.

**Unknown:** which MI2S instance (and AFE port) Android uses for the amp; which address is
acoustically the earpiece.

### 2.3 Microphones and headset
Redwood: **WCD938x over SoundWire**, TX macro at `0x03230000` (`redwood_mic.c:396-397`), decimator
1 → `TX_CDC_DMA_TX_3` (AFE `0xB037`, `:42`), reset GPIO 83 (`:27`), 19.2 MHz AFE clocks `0x30c/0x30d`
(`:16-17`).

| Item | vayu | Source |
|---|---|---|
| Codec | **WCD934x ("tavil") on SLIMbus**, `slim@171c0000`, card `qcom,sm8150-asoc-snd-tavil` | `dts:10414-10473`, `dts:24777-24779` |
| Mics | analog `AMIC1/2/3/5` + headset MBHC, biases 2.7 V, `qcom,tavil-mclk-clk-freq = <9600000>` | `vendor vayu-audio-overlay.dtsi:17-46`; `vendor sm8150-audio-overlay.dtsi:100-106` |
| Pins | codec reset **GPIO 143**, codec IRQ **GPIO 123**, MCLK on `quin_mi2s_mclk` pins, ref clock 19.2 MHz (`qcom,codec-lpass-clk-id = 278`) | `vendor sm8150-audio-overlay.dtsi:136`, `:141-160` |
| DSP side | same ASM/ADM/AFE services, but SLIMbus TX ports instead of SoundWire/CDC-DMA | — |

**Cost: new driver, large.** Different codec family, different bus (SLIMbus NGD at `0x171c0000`), different decimator/port path.
The DSP half of `redwood_sound.c`/`redwood_mic.c` (APR framing, ASM session, ADM path, AFE start) is
reusable as-is.

**First step:** SLIMbus is the gate — enumerate `0x171c0000`, read the tavil ID, then port `mic=1`
(clocks/votes only, no register writes) to see whether the LPASS audio clocks can be voted from the AP.

**Unknown:** the exact AFE port ids for tavil TX/RX (Android's mixer paths, not the DT); whether
Mu-Silicium leaves the codec powered.

## 3. Camera

**Redwood's driver.** Four sensors on bit-banged CCI, power from a **PM8008i** over SE1 I2C GPIO 4/5
(`redwood_camera.c:12-44`, `:630-639`), `camcc` at `0x0ad00000` (`:826`), CSIPHY `0x0ace0000+`
(`:2294`), CSID `0x0acc8000` (`:2292`), IFE `0x0acc4000` (`:2293`), apps SMMU `0x15000000` with IFE
stream `0x800` mask `0x4e0` (`:1645-1652`).

### What vayu has
| Item | Value | Source |
|---|---|---|
| Sensors | 5 nodes: `@0` main (csiphy1, CCI0/master1, MCLK1, rst 30), `@2` front (csiphy2, CCI0/master0, MCLK0, rst 54), `@1` rear aux (csiphy3, CCI1/master1, MCLK2, rst 23), `@3` ultra-wide (csiphy0, CCI1/master1, MCLK3, rst 28), `@4` macro (csiphy3, CCI1/master1, MCLK3, rst 27) | `vendor vayu-sm8150-camera-sensor-mtp.dtsi:156-203`, `:205-249`, `:365-410`, `:412-455`, `:457-503` |
| Part hints | vendor comments: main `//imx582`, front `//s5k3t2`, ultra-wide `//ov8856`, macro `//hi259`; `@1` unnamed | same file, `:155`, `:204`, `:411`, `:456` |
| Rails | `cam_vio` = PM8150L L1 (1.8 V), `cam_vdig` = PM8150L S8 (1.352 V), `cam_vana` = PM8150 S5 or PM8150L BoB (3.0–4.0 V) — **no PM8008** | `:167-178`, `:214-224`, `:374-382`, `:422-430`, `:467-475` |
| Pins | resets GPIO 30/54/23/28/27; MCLK GPIO 14/13/15/16 = `CAM_CC_MCLK1/0/2/3` at 19.2 MHz; VANA switch GPIO 94 (aux, wide, macro); standby GPIO 125 (aux), PWDN GPIO 84 (macro) | `:185-202`, `:231-248`, `:389-409`, `:437-453`, `:482-494`; `vendor vayu-pinctrl.dtsi:357-468` |
| CCI | CCI0 = GPIO 17/18, CCI1 = GPIO 19/20, function `cci_i2c` | `dts:16170-16213` |
| Blocks | `camcc@0xad00000` 64 KB, CSIPHY `0xac65000/0xac66000/0xac67000/0xac68000`, CSID `0xacc8000`, IFE `0xacc4000`, CCI `0xac4a000/0xac4b000` | `dts:5516`, `dts:3475-3538`, `dts:4518`, `dts:4538`, `dts:3561`, `dts:3816` |
| SMMU | apps SMMU `0x15000000`; IFE streams `0x840/0x860/0xa40/0xa60/0xc40/0xc60/0xe40/0xe60`, mask `0x620` | `dts:22648-22650`, `dts:4128-4130` |

**Cost: mechanical-to-medium** (closest subsystem to redwood). `camcc`, CSID and IFE are at *identical* addresses, so the clock/PLL/gdsc and CSI capture code
transfers with new stream ids and CSIPHY offsets. Removing the PM8008 makes the power sequence
*simpler* (three PMIC LDOs + GPIO switches instead of an I2C regulator chip).

**First step:** port `cam=1`/`cam=2` for `cam_sensor=main` — MCLK1 (GPIO 14, camcc), rails L1/S8/S5,
reset GPIO 30, then bit-bang CCI0 master 1 on GPIO 17/18 for the chip ID.

**Unknown:** the sensors' chip-ID registers (only in `/vendor/lib64/camera/com.qti.sensormodule.vayu_*.bin`);
the actuator (`dts:56-64` uses GPIO 24 as a fixed `cam_vaf` regulator); CSIPHY lane type (D-PHY vs
C-PHY) per sensor.

## 4. Haptics

**Redwood's driver.** **Awinic AW86927** (ID `0x9270`) on SE9 I2C `0xa84000`, address `0x5a`, GPIO 36/37, reset 35, IRQ 18
(`redwood_haptic.c:3`, `:7-12`, `:127-137`); effects come from `/vendor/firmware/aw8697_haptic.bin`
as 11 RAM waveforms (`:14-17`).

### What vayu has
| Item | Value | Source |
|---|---|---|
| Block | **PM8150B's own haptics**, `qcom,haptics@c000` under `qcom,pm8150b@3` (SPMI USID 3), 256 bytes | `dts:6391`, `dts:6426-6428` |
| Type | `qcom,actuator-type = "lra"`, `vmax-mv = 2800`, `play-rate-us = 5102` (≈196 Hz), sine shape, auto-resonance `qwd` | `dts:6431-6436` |
| Effects | six waveform nodes `wf_0..wf_5` with `wf-pattern`, `wf-brake-pattern`, per-effect vmax | `dts:6439-6496` |
| Android driver | `drivers/input/misc/qti-haptics.c` matches `qcom,haptics` (`:2076-2080`) — the node's compatible (`dts:6427`); `aw8697_haptic_xm` exists in the tree but **vayu's DT has no aw8697 node** | `vendor qti-haptics.c:2076-2080` |

**Cost: new driver, small.** No I2C chip, no firmware blob: SPMI register writes plus the DT's waveform patterns. The SPMI
arbiter path already exists in `redwood_torch.c:154-183` and can be lifted. The iOS side
(`/dev/redwood-haptic`, `haptic=5`) stays as it is.

**First step:** read-only probe of peripheral `0x3c0` (USID 3, base `0xc000`): revision/status and
the cached waveform registers, using the torch driver's arbiter code, with no play command.

**Unknown:** whether the PM8150B haptics supports the "external audio" (EXT_WF_AUDIO) source on this
firmware — that decides whether iOS's actuator stream can be played directly or must be mapped to DT
waveforms as redwood does (`redwood_haptic.c:30-39`).

---

## 5. Battery and charging

### What redwood's driver does
It **never touches the PMIC**: `redwood_battery.c:3-9` says charger limits and JEITA belong to the
firmware, and the kernel only reads a cache published by xnuloader (`loader.c:892-919`, magic
`RDWBATT!`, filled from `QcomChargerDxeLA`'s `GetChargingAction`, `loader.c:921-934`). The ADSP
battery manager (APR `BATTMGR`, `redwood_adsp.c:2630-2638`) is the second source.

### What vayu has
| Item | Value | Source |
|---|---|---|
| Charger | PM8150B `qcom,qpnp-smb5`, SPMI USID 2: `chgr@1000`, `dcdc@1100`, `batif@1200`, `usb@1300`, `dc@1400`, `typec@1500`, `misc@1600` | `dts:6199`, `dts:6242-6282` |
| Fuel gauge | `qpnp,fg` = `qcom,fg-gen4` under PM8150B, `vayu_batterydata` (NVT/Sunwoda 5160 mAh) | `dts:6323-6335`, `dts:27249-27308`; `vendor vayu-sm8150.dtsi:24-28`, `:262-265` |
| PD | `qcom,usb-pdphy@1700` | `dts:6295-6305` |
| Limits | `fcc-max-ua = 5900000` (5.9 A, `0x5a06e0`), `fv-max-uv = 4475000` (4.475 V, `0x444878`), ICL 3 A | `vendor vayu-sm8150.dtsi:66-79` |
| Secondary charger | `smb1390`/`smb1390_charger` explicitly **disabled**; `ln8000`/`bq2597x` exist in the vendor tree but not in the decompiled DT | `vendor vayu-sm8150.dtsi:357-363`, `dts:22940`, `vendor vayu-pinctrl.dtsi:32-47` |
| UEFI | vayuPkg loads `SPMIDxe`, `PmicDxeLa`, `ChargerExDxe`, `QcomChargerDxeLA` — the same pair redwood's loader talks to | `uefi DXE.inc:55-70`, `APRIORI.inc:44-77` |

### Port cost: **mechanical** (reuse) — with one verification
The loader-side cache and `redwood_battery.c` are charger-agnostic; both DXEs are present in
Mu-Silicium's vayu platform. Unverified is whether vayu's `BATTERY.PROVISION` /
`QcomChargerCfg.cfg` (shipped with `Binaries/vayu`, not in the Mu-Silicium repo) carries a profile
for the 5160 mAh pack.

**First step:** boot with `battery=1`, read `loader.c`'s log for the cache address, and check the
`ChargerExDxe` handle. If the cache stays invalid, fall back to the ADSP `BATTMGR` path, which needs
section 2.1 first.

**Unknown:** whether the vayu UEFI's battery profile matches this phone's pack; whether the SMB5 is
left in a state where iOS sees a plausible SOC without the FG driver.

---

## 6. Display and torch

### Display
Neither port has a display driver: the panel is brought up by ABL and the framebuffer lives at
`0x9C000000` (`common/devices/vayu.conf:16`). Vayu's blocks are MDSS `0xae00000`, DSI0
`0xae94000`/`0xae94400` (`xnu/files/bsd/dev/vayu_hw.h:41-46`), panel
`qcom,mdss_dsi_j20s_42_02_0b_dsc_video` (DSC, video mode) or `…tianma_fhd_nt36672a_video`
(`dts:3019`, `dts:26260`). **Cost: not applicable to the first milestone**; a real driver
(`redwood` has none to copy) is out of scope.

### Torch
| | redwood | vayu |
|---|---|---|
| Module | PM8350C, SPMI slave 2, peripheral base `0xee00`, id `0x2ee`, 4 channels (`redwood_torch.c:2-3`, `:192`) | **PM8150L**, USID 5, `qcom,leds@d300`, `qpnp-flash-led-v2`, LED ids 0–3 (`dts:6670`, `dts:6713-6728`) |
| Torch current | 125 mA, `ires-ua 12500` (`:9-12`) | 300 mA (`current-ma = 0x12c`), max 500 mA, `ires-ua = 0x30d4` (12.5 mA) — same resolution, different code: round(300/12.5)−1 = 23 (`dts:6772-6782`) |
| Channels | channel 0 alone (`:9-13`) | `led:torch_0..2`, `led:switch_0` mask `0x1`; id 3 is `flashlight` at 750 mA (`dts:6772-6840`) |
| Thermal | module's alarm peripheral `0x20a` (`:193`) | PM8150L `qcom,spmi-temp-alarm@2400` → peripheral `0x524` (`dts:6514-6515`) |

**Port cost: mechanical** — the driver is built around a `{slave << 8 | peripheral}` id
(`redwood_torch.c:185-193`), a register allow-list and the arbiter claim, all of which transfer.
**First step:** `torch=1` (read-only) with `flash.id = 0x5d3` and `alarm.id = 0x524`; verify the
module reads type `0x18`, subtype `0x07` before any write.

---

## 7. Summary

| Subsystem | Cost | Reference | First concrete step |
|---|---|---|---|
| Wi-Fi | **not feasible in this port** | `redwood_wifi.c`, `redwood_lx.c`, `redwood_wlfw.c` | identify the WLAN firmware set on the device; no code reuse below the station glue |
| Audio — ADSP | mechanical + new doorbell (medium) | `redwood_adsp.c` | read-only SMEM dump at `0x86000000` + APCS IPC registers |
| Audio — speaker | new driver, medium | `redwood_speaker.c` | bit-bang I2C GPIO 98/99, read TAS256x at `0x4c`/`0x4d` |
| Audio — mic/headset | new driver, large | `redwood_mic.c` | enumerate SLIMbus `0x171c0000`, read tavil ID |
| Camera | mechanical-to-medium | `redwood_camera.c` | `cam=2` for the main sensor: CCI0 master 1, GPIO 14/30, L1/S8/S5 |
| Haptics | new driver, small | `redwood_haptic.c` | read-only SPMI probe of peripheral `0x3c0` |
| Battery/charging | mechanical (reuse UEFI cache) | `redwood_battery.c`, `xnuloader/loader.c:892-945` | boot with `battery=1`, check the cache |
| Torch | mechanical | `redwood_torch.c` | `torch=1` with ids `0x5d3` / `0x524` |
| Display | out of scope | — | stay on the UEFI framebuffer at `0x9C000000` |

## 8. Everything the trees do not answer

- WLAN firmware file names and whether the modem image must run first (`dts:11130-11143` names none).
- vayu's SMEM item ids for SMP2P/GLINK (redwood's 429/443/478-480 are phone-specific).
- AFE port ids for the TAS256x I2S link and for tavil TX/RX (machine-driver data, not DT).
- Camera chip-ID registers and the `@1` sensor's part number (Android's `com.qti.sensormodule.vayu_*.bin`).
- Whether `Binaries/vayu` in Mu-Silicium ships a charger profile for the 5160 mAh pack.
- Whether PM8150B haptics accepts an external audio waveform source on this firmware.
