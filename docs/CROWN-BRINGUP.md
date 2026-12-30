# Echo Show 8 1st Gen (`crown` / `C7H6N3`) Hardware Reference & Verification Record

Verified live-hardware reference, boot architecture, kernel quirks, and bring-up record for **Echo Show 8 1st Gen** (model `C7H6N3`, codename `crown`, board ID `AEOCW`) running unified **Linux 6.18.56 LTS + Alpine Linux 3.25 (`aarch64`)** `echo64`.

---

## 1. Hardware Platform & Architecture Constraints

| Component | Verified Hardware / Implementation | Notes |
|---|---|---|
| **SoC / CPU** | MediaTek MT8163 (4× Cortex-A53 @ 600–1300 MHz via `SYM827` buck) | **ARMv8.0-A** (no LSE atomics or dotprod). All shared `aarch64` packages compile with `-march=armv8-a -mtune=cortex-a55` (verified zero unguarded ARMv8.2-A instructions across built ELFs). |
| **Memory** | **2 GiB RAM** on PVT units (`1863–1907 MiB` usable) | Alpine 3.25.1 + full display/audio/mic stack idles around `96–102 MiB` used (`>1.7 GiB` available). |
| **Storage** | 8 GB eMMC (GPT) | `system` (`mmcblk0p12`, ~2.9 GB) is formatted as ext4 `/store` holding `/store/slots/{a,b}`, `/store/slot.state`, and `/store/fw/`. `userdata` mounts at `/data`. |
| **Display & GPU** | 800×1280 portrait MIPI-DSI (`ili9881c_wxga_dsi_vdo_crown_boe` / `jd9365da-h3`), Mali-T720 MP2 (`panfrost 1.4.0`, `shader_present=0x3`, `l2_present=0x1`) | Physical landscape mount is **`270°`** (`rotation = <270>` in DT; `echo64-splash --rotate 270`). `panfrost` probes as `/dev/dri/card0`, `mediatek-drm` as `/dev/dri/card1` (`800×1280 @ 61.25 Hz`). |
| **Touch & ALS** | FocalTech `FT5426` (`EP0430M09`), Solteam `JSA1214` ALS | `FT5426` firmware natively reports **1280×800 landscape** coordinates matching the 270° mount. |
| **Camera** | OmniVision `OV9734` (`/dev/video0`) + physical shutter switch | Hardware-gated alongside the privacy mute latch. |
| **Audio Playback** | Realtek `RT5616` DAC (`codec@1b`, `S24_LE` @ 48 kHz) + external Class-D stereo amp + 3.5 mm jack (`hp-det` GPIO 26) | Dual amp-control pins: MT8163 GPIO 35 (`Ext_Speaker_Amp_Switch`) **and** RT5616 `GPIO1` (`RT5616_GPIO_CTRL2`, reg `0xc1`). |
| **Mic Capture** | Lattice `iCE40UL1K` 6-ch SPI FPGA (`i2s_to_spi_6ch_v183.bin`) + dual `TLV320AIC3101` (`0x18`, `0x19`) | `plughw:0,1`, 16 kHz, 6-ch (`4 mics + 2 AEC loopback refs`), 1D linear top-edge array (`35 mm` pitch, `105 mm` aperture). |
| **Wireless** | MediaTek `MT7668S` SDIO (`037a:7608`) combo Wi-Fi + BT | Out-of-tree `mt76x8_wlan.ko` (`patches/mt7668-618/`, WPA3-SAE + `/dev/mt76_csi`) + mainline `btmtksdio`. |
| **Buttons, Mute & Thermal** | `gpio-keys` (`Vol±`), Silego `amazon-gating` mute latch, MT8163 `cpu/gpu/soc-thermal` | `tmp103` I2C2 sensors at `0x71..0x73` NACK on PVT units; SoC thermal zones report cleanly (~29 °C idle). |

---

## 2. Unlock, Fastboot & Android Boot Image Constraints

- **Unlock (`amonet` / `kaeru 2.0.0`):** Keep stock units offline before unlocking over external micro-USB. The `kaeru 2.0.0` unlock exploit payload lives in eMMC partition **`expdb`** — `flasher/echo64` always backs up `expdb` alongside `boot`, `recovery`, `lk`, `tee1`, `tee2`, and `misc`/`MISC` (stock GPT uses uppercase `MISC`) and refuses writes to firmware partitions including `expdb` unless `--allow-firmware` is explicitly passed.
- **Fastboot quirks:** `crown` fastboot enumerates as VID:PID `0x0BB4:0x0C01` (`product=CROWN`) when holding **Volume Down** at power-on (allow an ~8 s off-window when cold-cycling because the 30 W power brick holds charge for >4 s). Stock/hacked LK fastboot does **not** support `fastboot boot` (`FAILED (remote: unknown command)`), so `flasher/echo64` flashes `boot` + `fastboot continue` or attaches to an already-booted USB ACM rescue console via `--attach-console <port>`.
- **Android boot image v0 layout & stock LK ceilings:**
  - `kernel_addr=0x40080000`, `ramdisk_addr=0x44000000`, `tags_addr=0x48000000`, `page_size=2048`, eMMC `boot` partition cap `16 MiB`.
  - **~28 MiB uncompressed `Image` ceiling:** stock LK aborts silently before Linux starts if uncompressed `Image` reaches `29.4–30.0 MiB`. Trimming unused `arm64` drivers in `configs/mt8163-618-echo64.config` keeps full DRM + DSI + Panfrost + Audio + Camera `Image` at **`22 MiB`** (`Image.gz` `8.6 MiB`, packed `crown-618-boot.img` **`10.03 MiB`**), guarded by a `<= 26 MiB` assertion in `scripts/build-boot-fit.sh`.
  - **Earlycon fault:** stock LK prepends `earlycon=uart8250,mmio32,0x11002000` with the UART clock gated; `CONFIG_SERIAL_8250_CONSOLE` and `CONFIG_SERIAL_EARLYCON` must stay disabled (guarded in `scripts/build-boot-fit.sh`).
  - **DT memory & `ramoops`:** `dts/mt8163/mt8163-amazon-crown.dtsi` names the memory node `memory` (not `memory@40000000`) so LK's FDT patcher updates it in place instead of inserting a duplicate node, and marks `ramoops@44410000` and `minirdump@444f0000` as `no-map;` so `pstore` survives panics and reboots.
  - **Ramdisk & cmdline ceilings:** ramdisk at `0x44000000` must end below `ramoops` (`0x44400000`, `4 MiB` ceiling; `initramfs-crown.cpio.gz` is `1.27 MiB`). Show LK's boot header cmdline cap is **150 chars** (`scripts/pack-android-boot.py --board crown --trial-cmdline --cmdline-append "panic=5"` produces `103` chars; `120` chars with `echo64.install=1`).
- **USB `musb` `ttyGS0` pacing:** unpaced host writes >64 B overrun MT8163 `musb` RX FIFOs; `flasher/echo64.c` paces USB-serial uploads in 256 KiB acked chunks at 1 KiB/1 ms into RAM `/tmp/`.
- **Warm reboot fix (patch `0135`):** `mediatek-drm` is a child of `mtk-mmsys`, so `device_shutdown()` tore down display sub-components before `mtk_drm_shutdown()`, hanging `drm_atomic_helper_shutdown()` before `mtk_wdt_restart()`. Patch `0135` skips `drm_atomic_helper_shutdown()` on MT8163 (`late_mutex`), restoring clean native `reboot` (~8.7–9 s warm reboot back to 5 GHz Wi-Fi + SSH).

---

## 3. Verified Subsystems

### 3.1 Storage, Boot & eMMC A/B OTA (`echo64-ota`)

- **Verified live install:** `./flasher/echo64 install --board crown` backed up stock partitions, extracted and verified `i2s_to_spi_6ch_v183.bin` (`30,964 B`, SHA-256 `58d6afad21d97e87f8d996aec9ea6293943ab9135d2f3dba719eebd047d854b8`) from stock `boot.img` and the 6 unit-owned MT7668 wireless files from read-only mounted stock `system` (`/system/vendor/firmware/`) into `/store/fw/`, formatted `system` as ext4 `/store`, staged slot `_a`, and flashed + verified `boot` last.
- **Verified bidirectional A/B OTA:** tested live `_a → _b → _a → _b` with 2-phase `/store/slot.state` trial activation (`trial=1, tries=2`), automatic commit via `echo64-ota commit` from `echo64-init` (`Default boot: b (committed, prev=a)`), and automatic SHA-256-verified `boot` rollback in `scripts/stage1-init.sh` if a trial slot exhausts its tries.

### 3.2 Display, Panfrost 60 FPS KMS, Native C11/SDL3 UI, Touch & ALS

- **DSI scanout & DRM node ordering:** MT8163 DRM patches `0133` (enable mutex after DSI start) and `0134` (reset DSI at each power-on) in `patches/mt8163-618/` are required for reliable DSI scanout. Because `panfrost` registers `/dev/dri/card0` (+ `/dev/dri/renderD128`) and `mediatek-drm` registers `/dev/dri/card1` (`card1-DSI-1`, `800×1280 @ 61.251 Hz`, `pclk = 76 MHz`), KMS clients (`echo64-splash` and UI apps) scan `/dev/dri/card0..card7` for a connected connector rather than hardcoding `card0`.
- **Orientation & rotation:** the physical panel is an 800×1280 portrait panel mounted **`270°`** clockwise into landscape (`panel@0 { rotation = <270>; }` in DT; `echo64-splash --rotate 270`). Full-screen SDL3/GLES2 UI apps rendering a logical `1280×800` landscape target texture rotate **90°** (`--rotate 90` / 90° CW) when presenting to the `800×1280` framebuffer.
- **Verified Panfrost + native C11/SDL3/GLES2 stack (`echo64-display`):**
  - `echo64-display` ships `libdrm`, Mesa Panfrost (`mesa-dri-gallium`/`mesa-egl`/`mesa-gbm`/`mesa-gles`), `sdl3`, `sdl3_ttf`, `ttf-dejavu`, `libinput`, and `eudev` (`04-echo64-udev.sh`).
  - Zero-copy `kmsro` (`Mali-T720 MC2 (Panfrost)`, OpenGL ES 2.0 / EGL 1.5, Mesa `26.3.2`) + `GBM` + `drmModePageFlip` on `/dev/dri/card1` sustained **61.13 fps** across 300 frames (`vsync p50 = 16.30 ms`, `p99 = 16.34 ms`), with full-screen SDF shader draw+swap `0.58 ms` median (`0.79 ms` p99, `1.50 ms` max) at **4.2% CPU** (1 core) and GPU `devfreq` (`simple_ondemand`) boosting `299 → 520 MHz`.
  - A native C11 Clay 0.14 + `SDL3` (`kmsdrm` + `opengles2`) + `SDL3_ttf` UI test rendering a `1280×800` GPU target texture rotated 90° CW sustained `layout+draw p50 = 2.23 ms`, `p95 = 2.63 ms`, `vsync p50 = 16.31 ms` under the default `ondemand` (30 ms) CPUFreq governor, auto-discovering `/dev/dri/card1` and `EP0430M09` touch with zero environment overrides.
- **Touch (`FT5426` / `EP0430M09`):** `04-echo64-udev.sh` starts `eudev` so `libinput` enumerates `EP0430M09` (`/dev/input/event3`), `gpio-keys`, and `gating`. **Important hardware quirk:** the `FT5426` controller firmware natively reports **landscape `(0..1279, 0..799)`** coordinates matching the 270° physical display mount (top-left `(0,0)`, bottom-right `(1280,800)`). `dts/mt8163/mt8163-amazon-crown.dtsi` sets `touchscreen-size-x = <1280>; touchscreen-size-y = <800>;`, and UI applications must **not** apply a 90° touch rotation.
- **ALS backlight (`JSA1214`) & DRM handoff:** `echo64-splash` uses a damped low-lux curve (`log1p(als / 8.0)`) + EMA + ~2.5% hysteresis (`splash_als_filter_step`) to prevent 1-LSB dim-room flicker, updates brightness only while holding DRM master, and releases `/dev/dri/card1` immediately whenever `/run/echo64/display-hold` is created.

### 3.3 Stereo Playback (`RT5616`, `crown_dsp`, `echo-jackd`)

- **Format & DSP (`dsp/crown_dsp.c`):** Mainline `rt5616.c` supports `S16_LE | S20_3LE | S24_LE | S8` (**no `S32_LE`**). `crown_dsp` outputs 48 kHz stereo `S24_LE` to `hw:0,0` (`DL1`), with separate speaker and headphone volume curves, `UserEQ` + `SpeechCut`, 4-band `MBCompressor` (`80/220/4000 Hz`), `VolEQ` + sliding LR4 HPF (`35–60 Hz`), 4-section clean-room RBJ `DriverEQ`, 4-band `MBLimiter`, and `DriverFBL_LR` (`-1.0 dBFS`, thermal caps `0/-3/-6/-12 dB`).
- **Dual Class-D amp-control pins:** the external stereo Class-D amplifier is gated by **both**:
  1. MT8163 GPIO 35 (`Ext_Speaker_Amp_Switch`, active-low: `"On"` = muted, `"Off"` = unmuted), and
  2. **RT5616 `GPIO1` (`RT5616_GPIO_CTRL2`, reg `0xc1`):** `0x0006` (`GP1_DR_OUT | GP1_OUT_HI`) enables the amp and `0x0004` (`GP1_DR_OUT | GP1_OUT_LO`) shuts it down. Mainline `rt5616.c` leaves `0xc1 = 0x0000` (holding the amp in shutdown). Patch `0138` (`realtek,amp-control;` on `codec@1b` in DTS) toggles `0xc1` in `rt5616_lout_event()`, and `echo-jackd` (`22-crown-jackd.conf`) also drives `0xc1` via `/dev/i2c-2` on startup and `SW_HEADPHONE_INSERT` transitions.
- **Mixer routing (`06-crown-audio.sh`):** locks `I2S1_HD_Mux` and `I2S3_HD_Mux` to `Low_Jitter` (APLL2 24.576 MHz MCLK sync), routes `DAC1` (`173` = `-0.75 dB`) → `Stereo DAC MIX` → `OUT MIX` → `OUTVOL` (`29` = `-3.0 dB`) → `LOUT MIX` (speakers) or `HPO MIX HPVOL` (headphones), and unmutes `Ext_Speaker_Amp_Switch = Off` after charge-pump settle when `/sys/class/switch/h2w/state` != `1`.

### 3.4 4-Mic Capture (`echo-micd` & FlushLock v2)

- **Hardware capture (`mic/echo_mic_hw.c`):** dual `TLV320AIC3101` (`ADC_A/B MICPGA Volume Ctrl`, 0..119 in 0.5 dB steps) + Lattice `iCE40UL1K` 6-ch SPI FPGA (`plughw:0,1`, 16 kHz, 4 mics + 2 hardware AEC loopback refs) in a 1D linear array (`35 mm` pitch, `105 mm` aperture).
- **Verified live performance:** all 4 microphones matched within `2.6 dB` (`-70.1` to `-72.7 dBFS` room noise floor, DC offset `<= 0.000003`), both AEC reference channels silent (`-140 dBFS` when idle), clean stream `-50.3 dBFS` (`level_gain = 36 dB`), `0` ALSA xruns and `0` FPGA overruns across a 6h+ continuous soak.
- **4-mic FlushLock v2 tuning (`mic/echo_mic_flushlock.c`):**
  - 2-tap `[0,4]` **8-dim** WPD beamformer (fits Cortex-A53 CPU budget).
  - `[0°, 180°]` hemisphere Capon DOA (`35 mm` nearest-neighbor spacing → `4500 Hz`) with 4 wake beams at `0°, 60°, 120°, 180°`.
  - Default broadside (`90°`) focus with unfocused in-phase speech preservation (outside playback/AEC tail) and stale-DOA clearing on unlocalized wakes.
  - High-coupling AEC headroom (scales covariance prior/clamp/rollback when coupling exceeds `-8 dB`) and echo-path-change divergence guard (`> 1.25×` input power bypass + 6-hop reset).
  - Hardware privacy mute latch fallback polling `/sys/devices/platform/amazon-gating/state` (`0` = UNGATED, non-zero = GATED/ONGOING).

### 3.5 MT7668S Wi-Fi, Bluetooth & Hardware CSI (`patches/mt7668-618/`)

- **Out-of-tree `mt76x8_wlan.ko`:** built against the Linux 6.18.56 MT8163 kernel via `patches/mt7668-618/build-modules.sh` (or `MT7668_AMZSRC=/path/to/gpl-tree scripts/build-boot-fit.sh crown`) from the Echo Show 8 / Show 5 `6.5.7.1` open-source compliance archive (`vendor/amazon/wlan/mediatek/driver/mt76x8`). Not yet bundled automatically by CI until wired.
- **Key Linux 6.18 + GCC 13 fixes (`patches/mt7668-618/patches/0001..0012`):**
  - `0009`: downgrades `-fsanitize=bounds-strict` → `-fsanitize=bounds` in `CFLAGS_UBSAN` to avoid a false UBSAN flex-array trap in `rlmDomainSendPwrLimitCmd`.
  - `0010`: preserves `wpa_supplicant`'s `rRsnInfo.u2RsnCap` in `mtk_cfg80211_assoc()` / `rsnGenerateRSNIE()`, fixing `Deauth Reason 2` on strict `1-PTKSA-RC` APs in WPA3 (`CFG_SUPPORT_CFG80211_AUTH`) mode.
  - `0011`: exposes native hardware CSI (`CMD_ID_CSI_CONTROL 0x4c` / `EVENT_ID_CSI_DATA 0x3c`) via `/dev/mt76_csi` and `/sys/class/misc/mt76_csi/status` using the exact same 1072-byte `struct mt76_csi_frame` ABI as MT7663S (`0021`). Verified live on 5500 MHz 80 MHz beacons: `9.77 Hz` (`102.40 ms` median, 0 drops), 52 active tones around notch bin `160`, `SNR 52–55 dB`, static lag-4 correlation `0.9970`, sanitized phase jitter `0.0378 rad` (`2.17°`), multi-TA capture (`ta_filter=0 promisc=1`), and clean survival across active `wpa_cli scan`.
  - `0012`: enforces CAM (`CMD_ID_POWER_SAVE_MODE(CAM)`) + `CMD_ID_KEEP_FULL_PWR(1)` on both join complete and `EVENT_ID_ADD_PKEY_DONE`, skips idle SDIO `FW_OWN` handoffs while awake when `EnforcePSMode 0` (preserving suspend), and defaults `EnArpFilter` to disabled so broadcast ARP is never dropped when `CFG_GARP_KEEPALIVE=0`.
- **Wireless boot sequencing (`05-crown-wireless.sh`):** symlinks `/vendor/firmware -> /lib/firmware` (matching stock LK's `firmware_class.path=/vendor/firmware`) and `/store/fw/*` into `/lib/firmware`, injects the factory Wi-Fi MAC from `/proc/device-tree/idme/mac_addr/value` (`MacOverride 1` / `MacAddr`) into `/lib/firmware/wifi.cfg`, applies `RegP2pIfAtProbe 0`, `SetChip0 KeepFullPwr 1`, `EnforcePSMode/2G/5G 0`, `EnArpFilter 0`, and VHT A-MSDU in A-MPDU (`AmsduInAmpduTx/Rx 1`, `VhtAmsduInAmpduTx/Rx 1` — boosting raw TCP TX from `86.1` to **`120.4 Mbps`**; RX saturates 50 MHz 4-bit SDIO at `~154–156 Mbps`), loads `mt76x8_wlan.ko`, polls `wlan0` at 50 ms, and then loads `btmtk.ko` + `btmtksdio.ko` (`hci0` loads `mt7668_patch_e2_hdr.bin` in 21–43 ms). Verified across a 6h+ soak on a `780 MBit/s` VHT80 link with zero `p2p` warnings, Oops, UBSAN, or deauth events.

### 3.6 CPUFreq, SPI FPGA & Idle Power Optimization (Patches `0136`, `0137`)

- **Patch `0136` (`mediatek-cpufreq`):** populates `transition_latency` from OPP `clock-latency-ns = <20000000>` (`30 ms` `ondemand` sampling rate, set as default in `configs/mt8163-618-echo64.config`), and skips redundant `SYM827` I2C1 Vproc writes when `pre_vproc == target_vproc` (`600..1050 MHz` all share `1.15 V`).
- **Patch `0137` (`amzn-mt-spi-pcm`):** drops `sched_set_fifo()` on the `WQ_HIGHPRI` SPI capture worker, switches to `usleep_range_idle()`, raises the FPGA poll interval from `6–7 ms` to `9.5–10.5 ms` (`160/256` FIFO frames, 6 ms margin), and adds an explicit `spi_device_id` table.
- **Verified idle impact:** CPUFreq transitions `287.5 → 0.0 / s`, `i2c1` IRQs `1,722 → 0.0 / s`, `IPI1` `2,425 → 401 / s` (`-83%`), `spi0` IRQs `287 → 191 / s` (`-33%`, 0 FPGA overruns), load average `1.49 → 0.08`, idle CPU **`94%`**, wall power **`2.69–2.78 W → 2.44–2.50 W`**.

---

## 4. Roadmap: Replacing Out-of-Tree `mt76x8_wlan.ko` with Mainline `mt76`

Moving MT7668S (`SDIO 037a:7608`) into mainline `drivers/net/wireless/mediatek/mt76/mt7615/` removes the out-of-tree `mt76x8_wlan.ko` dependency and unifies Wi-Fi/CSI with MT7663S:

| Subsystem | MT7663S (already in mainline `mt7615`) | MT7668S (`037a:7608`) delta |
|---|---|---|
| **SDIO HIF** | `mt76_sdio` (`sdio.c`, `sdio_txrx.c`, `WHLPCR`/`WHISR`) | Same Connac1/MT7615-era SDIO HIF register map; add `0x7608` to `mt7663s_table` and verify `WHISR` RX/TX FIFO depths. |
| **Firmware boot** | Single N9 (`mt7663_n9_v3.bin`) + ROM patch (`mt7663pr2h.bin`) | Dual RAM image (`WIFI_RAM_CODE_MT7668.bin` N9 + `WIFI_RAM_CODE2_SDIO_MT7668.bin` CR4) + `mt7668_patch_e2_hdr.bin` ROM patch semaphore. |
| **MCU / WTBL** | `mt7615_mcu_ops` (V2/V3 offload, 1×1/2×2) | 2×2 802.11ac; uses MediaTek gen4 MCU TLV commands (`mt7615` already has gen4m hooks from `0021-wifi-mt76-mt7615-mt7663-gen4m-csi.patch`). |
| **EEPROM / Cal** | EFUSE / flash EEPROM | External file `EEPROM_MT7668.bin` loaded via `request_firmware()` (similar to `mt76_eeprom_override`). |
