# echo64

Mainline **64-bit AArch64 Linux 6.18 LTS (`6.18.56`)** + **Alpine Linux v3.25 (`aarch64`)** port, **`malloc`-free ARMv8 NEON ALSA `extplug` playback DSP**, **unified resident mic capture + in-process NEON FlushLock v2 DSP**, **direct DRM/KMS + Panfrost + SDL3 display stack**, Alpine `apk` repository, native cross-platform USB flasher, and on-device A/B OTA toolchain for MediaTek Echo devices — **Echo Dot 5th Gen (`cannoli`)**, **Echo Pop 1st Gen (`churro`)**, and **Echo Show 8 1st Gen (`crown`)**.

> **Quick Start — Installation:** See the **[Installation Guide (docs/INSTALL.md)](docs/INSTALL.md)** to flash with the zero-dependency native C11 installer ([`flasher-v0.3.1`](https://github.com/b0bs0n/echo64/releases/tag/flasher-v0.3.1) for macOS, Linux, and Windows, or built from [`flasher/`](flasher/)), migrate `cannoli` over Wi-Fi from 32-bit TECHO5, or install onto an unlocked `crown` over Fastboot + USB serial.

> **Verification Status (Linux 6.18.56 LTS):**
> - **`crown` (Echo Show 8 1st Gen / `C7H6N3`):** **Live-verified** on Linux 6.18.56 (eMMC A/B OTA, Panfrost 61 fps KMS/SDL3, touch, ALS, RT5616 stereo playback + jack hotplug, 4-mic FlushLock v2 capture, MT7668S Wi-Fi/BT/CSI, 6h+ soak). See [docs/CROWN-BRINGUP.md](docs/CROWN-BRINGUP.md).
> - **`cannoli` (Echo Dot 5th Gen) & `churro` (Echo Pop 1st Gen):** **Build-verified** on Linux 6.18.56 (previously live-verified on Linux 6.12 LTS; 6.18 live hardware re-verification pending).

> **Legal & flash safety:** No proprietary blobs (stock bootloaders, vendor audio tuning tables, MT7668 wireless firmware, or Lattice FPGA bitstreams) are shipped here. MT7663 Wi-Fi/BT firmware (`mt7663pr2h.bin`, `mt7663_n9_v3.bin`) is fetched at build time from upstream `linux-firmware` (tag-pinned & SHA-256 verified); `crown` unit-owned wireless and FPGA firmware files are extracted read-only from each unit's own stock partitions during installation. The `dsp/` playback plugins use clean-room parametric RBJ filters only. On MT8519, `mtd0..mtd6` are `read-only;` in DTS and `ubi0` (`mtd7`) stops at `0x1fe00000` before the factory SPI-NAND BBT. On `crown`, firmware partitions (`lk`, `tee1`, `tee2`, `expdb`, `mmcblk0boot*`) are backed up and write-protected unless `--allow-firmware` is explicitly passed.

---

## Supported Boards

| Board | SoC / RAM / Storage | Amp / Audio Rate | Mic ADC | Display / LEDs / Sensors | Wireless | Buttons & Mute | Status |
|---|---|---|---|---|---|---|---|
| **Echo Dot 5th Gen (`cannoli`)** | MT8519 (4× A55, 512 MiB, SPI-NAND UBI) | `MAX98396` / `TAS2764` @ **96 kHz** | `AK5704` / `TLV320ADC5140` (3-mic 96 kHz) | `IS31FL3246` / `LP5036` (12 RGB) + `TSL2540` ALS | `MT7663S` Wi-Fi/BT/CSI (in-tree `mt7663s`) | CPLD + Action (`Vol±`, `Action`, `Mute`, `SW_MUTE_DEVICE`) | Build-verified on 6.18.56 (live-verified on 6.12; 6.18 HW test pending) |
| **Echo Pop 1st Gen (`churro`)** | MT8519 (4× A55, 512 MiB, SPI-NAND UBI) | `TAS5805M` / `MAX98396` @ **48 kHz** | Dual `ES7243L` / `TLV320ADC5120` (3-mic 48 kHz) | `LP5018` / `AW21018` (5 RGB front bar) | `MT7663S` Wi-Fi/BT/CSI (in-tree `mt7663s`) | CPLD (`Vol±`, `Mute`, `SW_MUTE_DEVICE`, PWM mute LED; no Action) | Build-verified on 6.18.56 (live-verified on 6.12; 6.18 HW test pending) |
| **Echo Show 8 1st Gen (`crown` / `C7H6N3`)** | MT8163 (4× A53 ARMv8.0-A, 2 GiB, 8 GB eMMC) | `RT5616` DAC + Class-D stereo amp @ **48 kHz `S24_LE`** + 3.5 mm jack | Lattice 6-ch SPI FPGA + dual `TLV320AIC3101` (4-mic 16 kHz) | 800×1280 MIPI-DSI + Mali-T720 MP2 (`panfrost`) + `FT5426` touch + `JSA1214` ALS + `OV9734` camera | `MT7668S` Wi-Fi/BT/CSI (`mt76x8_wlan.ko` + in-tree `btmtksdio`) | Silego hardware mute latch (`amazon-gating`) + `Vol±` + camera shutter | **Live-verified on 6.18.56** |

## Hardware Support

| Subsystem | Driver / Implementation | Status |
|---|---|---|
| **CPU / SMP / DVFS** | MT8519: 4× Cortex-A55 (`EL2` VHE via BL31 SiP AArch64 boot), `mtk-cpufreq-hw` (`0.6–1.8 GHz`). MT8163 (`crown`): 4× Cortex-A53 (ARMv8.0-A, `0.6–1.3 GHz` via `SYM827`, `ondemand` 30 ms governor, no-op Vproc skip). Both use `mtk-wdt`. | `crown` live-verified on 6.18; MT8519 verified on 6.12 |
| **Storage (UBI & eMMC)** | MT8519: `spi-mtk-snfi` v10 (2048 B subpage writes + empty-sector recovery), `ubi0` RW, SquashFS `ubiblock` + tmpfs overlay. `crown`: 8 GB eMMC GPT, ext4 `/store` (`system` partition) holding A/B SquashFS + boot images + `/store/fw/`, tmpfs overlay. | `crown` live-verified on 6.18; MT8519 verified on 6.12 |
| **Wi-Fi & Hardware CSI** | MT8519 (`MT7663S`): mainline `mt7663s` (1×1 WF1 chainmask, factory MAC from DT `idme`, `power_save off`, gen4m CSI via `/dev/mt76_csi`). `crown` (`MT7668S`): hardened out-of-tree `mt76x8_wlan.ko` built via `patches/mt7668-618/build-modules.sh` (not yet bundled by CI until wired), WPA3-SAE, CAM + `KeepFullPwr` + `EnArpFilter 0`, factory MAC via `wifi.cfg`, and `/dev/mt76_csi` matching the MT7663S ABI. | `crown` live-verified on 6.18; MT8519 verified on 6.12 |
| **Bluetooth** | Mainline `btmtksdio` across both MT7663S and MT7668S (`mt7668_patch_e2_hdr.bin` on `crown`, loaded after `wlan0` is up via `05-crown-wireless.sh`), BlueZ `bluetoothd -E` (factory BDADDR), `bluez-alsa` (`bluealsad`). | Live-verified |
| **Display, GPU, Touch & Camera (`crown`)** | `mediatek-drm` (`/dev/dri/card1`) + `jd9365da-h3` / `ili9881c` 800×1280 MIPI-DSI (`270°` physical landscape mount), Mali-T720 MP2 `panfrost` (`/dev/dri/card0`, 61.1 fps verified), `FT5426` native 1280×800 landscape touch, `OV9734` camera (`/dev/video0`), and `echo64-display` (KMS/Panfrost/SDL3/SDL3_ttf/eudev + `echo64-splash`). | **Live-verified on 6.18** |
| **Playback DSP (`dsp/`)** | `malloc`-free ARMv8 NEON `float64x2_t` ALSA `extplug` per board (`cannoli_dsp` @ 96 kHz, `churro_dsp` @ 48 kHz, `crown_dsp` @ 48 kHz stereo `S24_LE`), `echo-jackd` (`crown` RT5616 `GPIO1` Class-D amp control & 3.5 mm jack hotplug), static `echo-dsp-ctl`, `echo-dsp-play`, lock-free `/run/echo-dsp/state`. | Verified across all 3 boards |
| **Mic Capture & DSP (`mic/`)** | Resident `echo-micd` owning `UL9` (`hw:0,9` on MT8519) or Lattice 6-ch SPI FPGA (`plughw:0,1` on `crown`) + hardware AEC loopback, in-process NEON FlushLock v2 (Kalman PBFDAF + Hammerstein NL-AEC, 6/8/9-dim WPD beamformer, multi-slot LiveKit v2 `.lkww` Conformer wake + DOA, opt-in `WAKE_HELPERS`), ALSA `ioplug` (`pcm.!default` clean 16 kHz + `pcm.echo_mic_raw`), static `echo-mic-ctl`. | Live-verified on `crown` (6.18) & `churro` (6.12) |
| **Speaker Amp / DAC (multi-SKU)** | MT8519: mainline `max98396`, `tas2764`, and `tas5805m` (`MONO_MINI`) via `cannoli-board-probe` (`of_changeset`). `crown`: `rt5616` DAC (patch `0138` `realtek,amp-control;` `GPIO1`) + GPIO 35 `Ext_Speaker_Amp_Switch` + external Class-D stereo amp + 3.5 mm jack (`hp-det`). | `RT5616`, `MAX98396` & `TAS5805M` verified |
| **Mic ADC (multi-SKU)** | MT8519: `ak5704`, `es7243l`, and mainline `tlv320adcx140` (`ADC5140`/`ADC5120`). `crown`: dual `tlv320aic3101` + Lattice `iCE40UL1K` 6-ch SPI FPGA (`i2s_to_spi_6ch_v183.bin`). | `TLV320AIC3101`+FPGA, `AK5704` & `ES7243L` verified |
| **LEDs, Buttons & Mute** | MT8519: `leds-is31fl3246`, `leds-aw210xx`, `leds-lp50xx`, `gpio-amzncpld` + `gpio-keys` + `pwm-mediatek`. `crown`: Silego `amazon-gating` hardware mute latch (`/sys/devices/platform/amazon-gating/state`) + `gpio-keys` (`Vol±`) + camera shutter switch. | Live-verified |
| **ALS & Thermal** | ALS: `tsl2540` (`cannoli`), `jsa1214` (`crown`, damped backlight filter in `echo64-splash`). Thermal: `mt8519-thermal` (OP-TEE eFuse calibration), MT8163 `cpu/gpu/soc-thermal`. | Live-verified |
| **USB Console** | Mainline `mtu3` (MT8519) / `musb` (MT8163) CDC-ACM `/dev/ttyGS0` (`0525:a4a7`, unauthenticated root rescue shell). | Live-verified |
| **Packaging & OTA** | Alpine 3.25 `apk` repo (`aports/`), unified `echo64-ota` supporting RAM A/B SquashFS rebuild on both SPI-NAND UBI (atomic `UBI_IOCEBCH` LEB-3 `echo64-slot-ctl`) and eMMC A/B (`crown` `/store/slot.state` trial boot + auto-commit/rollback). | Live-verified on `crown` (6.18) & `churro` (6.12) |

### Playback DSP Architecture (`dsp/`)

Every Linux audio client (`echod` via `echo-dsp-play`, `techo5-shairport-sync`, `bluealsad`, `aplay`) plays through `/etc/alsa/conf.d/40-echo64-dsp.conf` & `50-echo64.conf` → `pcm.echo_dsp` (`libasound_module_pcm_<board>_dsp.so`) → `hw:0,1` (`DL2` → `ETDM2` on MT8519) or `hw:0,0` (`DL1` → `RT5616` on `crown`), keeping hardware AEC loopback intact and removing per-board Go playback tuning from `echod`:

- **Shared control ABI (`dsp/echo_dsp_ctl.h`):** 64-byte `mmap`'d seqlock state at `/run/echo-dsp/state` (`volume`, `bass_db`, `mid_db`, `treble_db`, `flags` [`BYPASS`/`MUTE`/`SPEECH_CUT`/`HEADPHONE`], `thermal_mode`, `ultrasound_hz`). Live inspection and A/B testing via `-static` musl `echo-dsp-ctl` (`echo-dsp-ctl status`, `echo-dsp-ctl bypass 1|0`, `echo-dsp-ctl headphone 1|0`).
- **`cannoli_dsp` (96 kHz native, `N = 768` / 8 ms, `~31 KB` `.so`, `1.5 MB` RSS / `3%` of 1 core live):** continuous 31-step C1 Hermite volume curve, 4-shelf `UserEQ` + `SpeechCut`, 2-shelf continuous `VolEQ` (20 ms smoothing), 10-section clean-room RBJ `DriverEQ`, 4-band stereo-linked `MBLimiter_LR` (`200/900/5000 Hz`, absolute thermal caps `0/-2/-3/-5 dB`), `DriverFBL_LR` (`-0.1 dBFS` + `USPDFBLThrottling`), mono downmix, and post-FBL `24–44 kHz` ultrasound presence tone. Paired with Alpine's `alsa-plugins` (`speexrate_medium`) for 44.1 / 48 kHz clients.
- **`churro_dsp` (48 kHz native, `N = 384` / 8 ms, `~30 KB` `.so`):** continuous softplus-knee volume curve, `UserEQ` + `SpeechCut`, 4-band stereo-linked `MBCompressor` (`70/200/5000 Hz`), 4-section continuous `VolEQ` with sliding HPF (20 ms smoothing), 12-section clean-room RBJ `DriverEQ`, 4-band `MBLimiter_LR` (`70/165/4000 Hz`), `DriverFBL_LR` (`-1.0 dBFS` with absolute thermal caps `0/-3/-8/-15 dB`), `speexrate_medium` for 44.1 kHz clients, and mono PBTL `S32_LE` output.
- **`crown_dsp` + `echo-jackd` (48 kHz native stereo `S24_LE`, `N = 384` / 8 ms):** separate calibrated speaker and headphone volume curves, `UserEQ` + `SpeechCut`, 4-band stereo-linked `MBCompressor` (`80/220/4000 Hz`), `VolEQ` loudness shelves + sliding LR4 HPF (`35–60 Hz`, 20 ms glide), 4-section clean-room RBJ `DriverEQ`, 4-band stereo-linked `MBLimiter` (`80/220/4000 Hz`), and `DriverFBL_LR` (`-1.0 dBFS`, thermal caps `0/-3/-6/-12 dB`) outputting `S24_LE` to `RT5616`. The supervised `echo-jackd` daemon watches `SW_HEADPHONE_INSERT` over `evdev` (0% idle CPU) to atomically toggle RT5616 speaker/headphone routing, RT5616 `GPIO1` (`RT5616_GPIO_CTRL2`, reg `0xc1`) + GPIO 35 (`Ext_Speaker_Amp_Switch`) Class-D amp control, and `/run/echo-dsp/state` headphone mode.

### Unified Mic Capture Architecture (`mic/`)

The capture counterpart to `dsp/` keeps the board's capture PCM (`hw:0,9` `UL9` on MT8519; `plughw:0,1` Lattice 6-ch SPI FPGA on `crown`) open continuously inside a 4-thread resident daemon (`echo-micd`) and exposes both raw and echo-canceled streams concurrently to `echod` and any root Linux ALSA client via `/etc/alsa/conf.d/50-echo64.conf` (`asym` combining playback `echo_dsp_plug` + capture `echo_mic_clean_plug`):

- **Dual versioned SPMC rings (`/run/echo-mic/{raw,clean}.ring`, `0600`):** `raw.ring` carries native `96 kHz` (`cannoli`, 5-ch `S32_LE`), `48 kHz` (`churro`, 5-ch `S32_LE`), or `16 kHz` (`crown`, 6-ch `S32_LE`: 4 mics + 2 hardware AEC loopback refs); `clean.ring` carries `16 kHz` mono `S16_LE` voice processed by the synchronous NEON **FlushLock v2** engine:
  - NEON Kaiser FIR decimation (`cannoli`/`churro`) or native 16 kHz ingest (`crown`).
  - Kalman PBFDAF + Hammerstein nonlinear AEC with **high-coupling headroom** (automatically scales covariance prior, upper clamp, and rollback ceiling when speaker-to-mic coupling exceeds `-8 dB`, such as `crown` with hot MICPGA gain) and an **echo-path-change divergence guard** (falls back to raw mics when a hop exceeds `1.25×` input power and resets after 6 consecutive adapting hops without erasing the room estimate during frozen double-talk or quiet pauses).
  - Shared WNG-bounded WPD MVDR beamformer: 2-tap `[0,4]` **6-dim** on `cannoli`, 3-tap `[0,2,4]` **9-dim** on `churro`, and 2-tap `[0,4]` **8-dim** on 4-mic `crown` (`[0°, 180°]` linear-array hemisphere DOA, 4 wake beams at `0°/60°/120°/180°`).
  - **Unfocused speech preservation (`cannoli` and `crown`):** when capture starts without a bearing (e.g. button press), the unfocused target preserves the in-phase signal common to all capsules (defaulting to broadside `90°` on `crown`) outside playback/AEC tail, and clears stale headings on unlocalized wakes.
  - STFT SNR-selected multi-slot LiveKit v2 `.lkww` Conformer wake engine (up to 4 slots), speech-gated leveler, off-thread `.lkww` hot-swap, and **opt-in parallel Conformer evaluation** (`make -C mic release WAKE_HELPERS=2`) to prevent chunk backlog when multiple wake models run concurrently during playback.
- **Zero-copy `echod` bridge & ALSA `ioplug`:** `echod` stays pure Go (`CGO_ENABLED=0`), attaching over `/run/echo-mic/ctl.sock` (`SCM_RIGHTS` ring FDs + async control/model RPCs). Standard Linux clients use `libasound_module_pcm_echo_mic.so` (`arecord -D default` for clean voice, `arecord -D echo_mic_raw` for raw capture).
- **Privacy & CLI:** `--start-muted` boot gate, `evdev` `SW_MUTE_DEVICE` latch with `SYN_DROPPED` resync on MT8519 plus `/sys/devices/platform/amazon-gating/state` sysfs fallback on `crown`, ring scrub on persistent mute, and `-static` `echo-mic-ctl`. See [mic/README.md](mic/README.md) for the full ABI, mixer SKU table, and test commands.

### Display & Graphics Stack (`echo64-display`)

For `crown` (and future display boards), `echo64-display` provides a lightweight direct-KMS/Panfrost stack with no X11 or Wayland compositor overhead:

- **Runtime:** `libdrm`, Mesa Panfrost (`mesa-dri-gallium`, `mesa-egl`, `mesa-gbm`, `mesa-gles`), `sdl3`, `sdl3_ttf`, `ttf-dejavu`, `libinput`, and `eudev` (`04-echo64-udev.sh`) for touch and key enumeration.
- **Fallback splash & ALS (`echo64-splash`):** supervised service (`25-echo64-splash.conf`, `--rotate 270`) that scans `/dev/dri/card*` for a connected KMS panel, applies damped low-lux EMA + hysteresis `jsa1214` ALS backlight control, and immediately drops DRM master whenever a primary UI client creates `/run/echo64/display-hold`.

### Known Gaps / Not Tested Yet

- **MT8519 Linux 6.18.56 live hardware re-verification:** `cannoli` and `churro` kernels, DTBs, FITs, and rootfs images are build-verified on Linux 6.18.56 in CI, and were previously live-verified on Linux 6.12; live hardware re-verification on 6.18 is pending.
- **Out-of-tree `mt76x8_wlan.ko` CI bundling (`crown`):** `mt76x8_wlan.ko` is built out-of-tree via `patches/mt7668-618/build-modules.sh` (or `MT7668_AMZSRC=/path/to/gpl-tree scripts/build-boot-fit.sh crown`) against the open-source GPL wireless driver tree and is **not yet bundled automatically by CI** into `echo64-modules-crown` until wired.
- **Alternate MT8519 board SKUs:** [Dot 5 playback field notes](docs/DEV-WORKFLOW.md#playback-checks-on-alternate-dot-5-boards) cover a `TAS2764` unit and a separate unit with an `LP5036` ring. Full validation with the stock client remains open. `TLV320ADC5140`, `TLV320ADC5120`, and `AW21018` still need a hardware test.
- **Kernel firewall & captive-portal hotspot:** `configs/mt8519-618-base.config` does not yet enable `CONFIG_IP_NF_IPTABLES` / `CONFIG_IP6_NF_IPTABLES` / `CONFIG_NF_CONNTRACK` / `CONFIG_NETFILTER_XT_MATCH_{STATE,RECENT}`, so `techo5-firewall` is omitted; captive-portal hotspot (`hostapd`/`dnsmasq`) is also disabled in upstream `echod` for `cannoli`/`churro`.
- **Unwired hardware:** Echo Dot 5 **with Clock** 7-segment LED matrix, tap-to-snooze accelerometer.

---

## Prebuilt Images & `apk` Repository

Every push to `main` builds and publishes:

- **Alpine 3.25 (`aarch64`) `apk` repository:** `https://b0bs0n.github.io/echo64/apk/v3.25` (includes all `echo64-*`, `echo64-display`, `echo64-modules-crown`, and `echo64-boot-*` packages; note `mt76x8_wlan.ko` is built out-of-tree locally via `patches/mt7668-618/build-modules.sh` and is not yet bundled by CI).
- **Rolling prebuilt flash images:** [GitHub Releases (`rolling`)](https://github.com/b0bs0n/echo64/releases/tag/rolling) — `cannoli-618-boot-a.itb`, `churro-618-boot-a.itb`, `crown-618-boot.img`, `system-{cannoli,churro,crown}-base.sqfs`, `system-crown-display.sqfs`, `SHA256SUMS`, and `SHA256SUMS.sig`.

Verify downloaded release images against the public key committed in git before flashing:

```bash
openssl dgst -sha256 -verify keys/echo64-2026.rsa.pub \
  -signature SHA256SUMS.sig SHA256SUMS
sha256sum -c --ignore-missing SHA256SUMS
```

See **[docs/INSTALL.md](docs/INSTALL.md)** for the zero-dependency native C11 `echo64` flasher ([`flasher/`](flasher/)) supporting BL2 USB RAM-boot flashing (`cannoli` & `churro`), cable-free Wi-Fi SSH migration (`./echo64 migrate root@<ECHO_IP>`, `cannoli`), and unlocked Fastboot + USB serial installation (`crown`).

---

## Wireless A/B OTA & On-Device Package Management (`echo64-ota`)

`echo64` keeps the runtime rootfs as an immutable read-only SquashFS + RAM `tmpfs` overlay on both **SPI-NAND UBI** (`cannoli`/`churro`, 125 MiB limit) and **eMMC A/B** (`crown`, `/store/slots/{a,b}`), while using native Alpine `apk` packages to rebuild the **inactive** A/B slot directly in RAM (zero temporary flash writes to `/data`):

```bash
# Check board, active slot, default/trial state, and UBI or eMMC slot health
echo64-ota status

# Upgrade userspace packages + Linux 6.18 boot image into the inactive slot and reboot
echo64-ota upgrade --reboot

# Add or remove Alpine / echo64 packages (e.g. diagnostics, Bluetooth, or display stack)
echo64-ota add echo64-debug --reboot
echo64-ota del echo64-debug --reboot

# Preview dependency resolution and no-op status without touching flash
echo64-ota upgrade --dry-run
```

- **SPI-NAND UBI (`cannoli` & `churro`):** `echo64-slot-ctl` updates the active slot inside `uboot_a` UBI LEB 3 (`0xBD000..0xFBFFF`) atomically via `UBI_IOCEBCH` with full FIT SHA-256 verification and fail-closed checks on static/unknown volumes. `echo64-ota` keeps `boot_<target>` synchronized via FIT SHA-256 comparison, protects the critical flash phase against SSH disconnects (`/run/echo64-ota.log`), and preserves the previous slot on **Vol+** at power-on.
- **eMMC A/B (`crown`):** `echo64-ota` stages `/store/slots/<target>/{system.sqfs,boot.img,sha256}`, writes a 2-phase trial entry (`trial=1, tries=2`) to `/store/slot.state` before flashing `/dev/block/by-name/boot` with SHA-256 readback, and automatically commits the slot via `echo64-ota commit` from `echo64-init` once the booted system is healthy. If a trial boot fails and exhausts its tries, `stage1-init.sh` automatically restores and SHA-256-verifies the previous slot's `boot.img` and reboots back into the last known-good slot.
- **Manual image flashing:** `echo64-ota flash-slot <a|b> <boot.itb|boot.img> [system.sqfs]` and `echo64-ota set-default <a|b>` remain available for testing custom local images.

---

## Building from Source

All packages, Linux 6.18.56 boot images, and SquashFS rootfs images build natively inside an `aarch64` `alpine:3.25` container (on ARM64 Linux or macOS via Docker/Podman/Colima):

```bash
# 1. Build reproducible Linux 6.18.56 boot images (cannoli, churro, crown)
#    Optional for crown Wi-Fi: pass -e MT7668_AMZSRC=/work/path/to/gpl-tree
#    (or run patches/mt7668-618/build-modules.sh directly against the built MT8163 kernel)
docker run --rm --platform linux/arm64 \
  -v "$PWD":/work \
  docker.io/library/alpine:3.25 \
  /work/scripts/build-boot-fit.sh all

# 2. Build all echo64 apk packages (use ECHO64_DEV_KEYS=1 for local dev signing)
docker run --rm --platform linux/arm64 \
  -v "$PWD":/work \
  -e ECHO64_DEV_KEYS=1 \
  docker.io/library/alpine:3.25 \
  /work/scripts/build-aports.sh all

# 3. Assemble flashable SquashFS images
#    TARGET_DEVICE=cannoli|churro|crown, PROFILE=base|full|display
docker run --rm --platform linux/arm64 \
  -v "$PWD":/work \
  -v "$PWD/out/apk-repo":/repo:ro \
  -e TARGET_DEVICE=crown \
  -e PROFILE=display \
  -e LOCAL_APK_REPO=/repo/v3.25 \
  -e TRUST_KEYS_DIR=/repo/keys \
  docker.io/library/alpine:3.25 \
  /work/scripts/build-image-from-apk.sh

# 4. Run host ASan/UBSan unit tests (playback DSP, mic/FlushLock, flasher)
make -C dsp test
make -C mic test
make -C flasher test
```

See [aports/README.md](aports/README.md) for package inventory, release signing/key rotation, and mirror switching, [docs/DEV-WORKFLOW.md](docs/DEV-WORKFLOW.md) for incremental kernel/DTB development and USB RAM-boot testing, and [docs/CROWN-BRINGUP.md](docs/CROWN-BRINGUP.md) for `crown` hardware details.

---

## Running & Debugging

- **Init & supervision:** Static C11 `/sbin/echo64-init` feeds `/dev/watchdog` in-process, starts `dbus-daemon`, supervises `dropbear` (key-only), `wpa_supplicant`/`udhcpc`, and declarative `/etc/echo64/services.d/*.conf` daemons (`bluetoothd -n -E`/`bluealsad`, `echo-micd --start-muted`, `echo-jackd`, `echo64-splash`, `echod run`), runs one-shot `services.d/*.sh` (`04-echo64-udev.sh`, `05-crown-wireless.sh`, `06-crown-audio.sh`) and reverse-ordered `shutdown.d/*.sh` hooks, stamps `/data/echo64/boot-ok-_<slot>` once network and `echod` are healthy, and runs `echo64-ota commit` on eMMC boards.
- **Logs:** `/data/techo5-linux/echod.log` (rotated at 5 MB), `/var/log/echo-micd.log`, `/var/log/echo-jackd.log`, `/var/log/echo64-splash.log`, `/var/log/dbus.log`, `/var/log/bluetooth.log`, `/var/log/ota-commit.log`, and `/run/echo64-ota.log`.
- **Live DSP control:** `echo-dsp-ctl status`, `echo-dsp-ctl bypass 1|0`, `echo-dsp-ctl volume 0.5`; `echo-mic-ctl status`, `echo-mic-ctl watch`.
- **Pause auto-respawn:** `touch /run/techo5/hold && killall -TERM echod` (`/run/echo-mic/hold` for `echo-micd`, `/run/echo64/display-hold` to release DRM KMS from `echo64-splash`).

---

## Layout & License

- `aports/`, `flasher/`, `keys/`, `configs/`, `dts/`, `dsp/`, `mic/`, `patches/mt8519-618/` (`0001–0021` + drivers), `patches/mt8163-618/` (84 patches), `patches/mt7668-618/` (`0001–0012` + `build-modules.sh`), `scripts/`, `docs/` (`INSTALL.md`, `CROWN-BRINGUP.md`, `DEV-WORKFLOW.md`).
- Licensed under **GPL-2.0-only** ([LICENSE](LICENSE)); third-party notices in [NOTICE](NOTICE), [LICENSES/MIT](LICENSES/MIT), and [LICENSES/Apache-2.0](LICENSES/Apache-2.0).

*Amazon, Echo, Echo Dot, Echo Pop, Echo Show, and Alexa are trademarks of Amazon.com, Inc. or its affiliates. MediaTek is a trademark of MediaTek Inc. Independent community project, not affiliated with or endorsed by Amazon or MediaTek.*
