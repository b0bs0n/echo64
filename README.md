# echo64

Mainline **64-bit AArch64 Linux 6.12 LTS** + **Alpine Linux v3.25 (`aarch64`)** port, **`malloc`-free ARMv8 NEON ALSA `extplug` playback DSP**, **unified resident mic capture + in-process NEON FlushLock v2 DSP**, Alpine `apk` repository, native cross-platform USB flasher, and on-device A/B OTA toolchain for MT8519 smart speakers — **Echo Dot 5th Gen (`cannoli`)** and **Echo Pop 1st Gen (`churro`)**, built for [TECHO5](https://github.com/HuskerMinion/techo5).

> **Quick Start — Installation:** See the **[Installation Guide (docs/INSTALL.md)](docs/INSTALL.md)** to flash with the zero-dependency native C11 installer ([`flasher-v0.2.0`](https://github.com/b0bs0n/echo64/releases/tag/flasher-v0.2.0) for macOS, Linux, and Windows) or migrate over Wi-Fi from 32-bit TECHO5.

> **Legal & flash safety:** No proprietary blobs (stock bootloaders, vendor audio tuning tables) are shipped here; MT7663 Wi-Fi/BT firmware (`mt7663pr2h.bin`, `mt7663_n9_v3.bin`) is fetched at build time from upstream `linux-firmware` (tag-pinned & SHA-256 verified), and the `dsp/` playback plugins use clean-room parametric RBJ filters only. In DTS, `mtd0..mtd6` are `read-only;` and `ubi0` (`mtd7`) stops at `0x1fe00000` before the factory SPI-NAND BBT.

---

## Supported Boards

| Board | SoC / RAM | Amp / Audio Rate | Mic ADC | LEDs | Buttons & Mute | Status |
|---|---|---|---|---|---|---|
| **Echo Dot 5th Gen (`cannoli`)** | MT8519 (4× A55, 512 MiB) | `MAX98396` / `TAS2764` @ **96 kHz** | `AK5704` / `TLV320ADC5140` (3-mic 96 kHz) | `IS31FL3246` / `LP5036` (12 RGB) | CPLD + Action (`Vol±`, `Action`, `Mute`, `SW_MUTE_DEVICE`) | Verified (`MAX98396` + `AK5704` + `IS31FL3246`) |
| **Echo Pop 1st Gen (`churro`)** | MT8519 (4× A55, 512 MiB) | `TAS5805M` / `MAX98396` @ **48 kHz** | Dual `ES7243L` / `TLV320ADC5120` (3-mic 48 kHz) | `LP5018` / `AW21018` (5 RGB front bar) | CPLD (`Vol±`, `Mute`, `SW_MUTE_DEVICE`, PWM mute LED; no Action) | Verified (`TAS5805M` + dual `ES7243L` + `LP5018`) |

## Hardware Support

| Subsystem | Driver / Implementation | Status |
|---|---|---|
| **CPU / SMP / DVFS** | 4× Cortex-A55 (`EL2` VHE via BL31 SiP AArch64 boot), `mtk-cpufreq-hw` (`0.6–1.8 GHz`), `mtk-wdt` | Verified |
| **SPI-NAND & UBI** | `spi-mtk-snfi` v10 (2048 B subpage writes + empty-sector recovery), `ubi0` RW, SquashFS `ubiblock` + tmpfs overlay | Verified |
| **Wi-Fi (MT7663S)** | Mainline `mt7663s` (1×1 WF1 chainmask, factory MAC from DT `idme`, `power_save off`) | Verified |
| **Bluetooth (MT7663S)** | Mainline `btmtksdio`, BlueZ `bluetoothd -E` (factory BDADDR, class `0x000414`), `bluez-alsa` (`bluealsad`) | Verified |
| **Playback DSP (`dsp/`)** | `malloc`-free ARMv8 NEON `float64x2_t` ALSA `extplug` per board (`cannoli_dsp` @ 96 kHz + `speexrate_medium`, `churro_dsp` @ 48 kHz), static `echo-dsp-ctl`, `echo-dsp-play`, lock-free `/run/echo-dsp/state` | Verified on both boards |
| **Mic Capture & DSP (`mic/`)** | Resident `echo-micd` owning `UL9` (`hw:0,9`) + hardware `DL2` AEC loopback (`O30`/`O31`), in-process NEON FlushLock v2 (Kalman AEC + 6×6 WPD + multi-slot LiveKit v2 `.lkww` Conformer wake + DOA), ALSA `ioplug` (`pcm.!default` clean 16 kHz + `pcm.echo_mic_raw` 5-ch native), static `echo-mic-ctl` | Verified on `churro` (`ES7243L`) |
| **Speaker Amp (multi-SKU)** | Mainline `max98396`, `tas2764`, and `tas5805m` (`MONO_MINI`) via `cannoli-board-probe` (`of_changeset`) | `MAX98396` & `TAS5805M` verified |
| **Mic ADC (multi-SKU)** | `ak5704`, `es7243l`, and mainline `tlv320adcx140` (`ADC5140`/`ADC5120`) + `UL9` hardware AEC loopback | `AK5704` & `ES7243L` verified |
| **LEDs (multi-SKU)** | `leds-is31fl3246`, `leds-aw210xx`, and mainline `leds-lp50xx` (`LP5036`/`LP5018`, `vled` regulator hold) | `IS31FL3246` & `LP5018` verified |
| **Buttons & Mute** | `gpio-amzncpld` + mainline `gpio-keys` + MT8519 `pwm-mediatek` (churro mute LED) | Verified |
| **ALS (`cannoli`)** | Out-of-tree IIO `drivers/iio/light/tsl2540.c` (`in_intensity{0,1}_raw`, `calibscale`, `integration_time`) | Verified |
| **Thermal** | `mt8519-thermal` (`cpu-thermal`) with OP-TEE eFuse calibration | Verified |
| **USB Console** | Mainline `mtu3` + `phy-mtk-tphy` CDC-ACM `/dev/ttyGS0` (unauthenticated root recovery shell) | Verified |
| **Streaming & Voice** | AirPlay 2 + classic fallback (`techo5-shairport-sync` + `techo5-nqptp` + `shairport-sync` + `avahi`), Spotify Connect (`techo5-librespot`), pinned wake word models (`techo5-models`), 64-bit `echod`, optional `techo5-aec` & `techo5-tailscale` | Verified |
| **Packaging & OTA** | Alpine 3.25 `apk` repo (`aports/`), on-device RAM A/B SquashFS rebuild (`echo64-ota`), atomic `UBI_IOCEBCH` LEB-3 slot switcher (`echo64-slot-ctl`) | Verified on `churro` |

### Playback DSP Architecture (`dsp/`)

Every Linux audio client (`echod` via `echo-dsp-play`, `techo5-shairport-sync`, `bluealsad`, `aplay`) plays through `/etc/alsa/conf.d/40-echo64-dsp.conf` & `50-echo64.conf` → `pcm.echo_dsp` (`libasound_module_pcm_<board>_dsp.so`) → `hw:0,1` (`DL2` → `ETDM2`), keeping hardware AEC loopback to `UL9` intact and removing per-board Go playback tuning from `echod`:

- **Shared control ABI (`dsp/echo_dsp_ctl.h`):** 64-byte `mmap`'d seqlock state at `/run/echo-dsp/state` (`volume`, `bass_db`, `mid_db`, `treble_db`, `flags` [`BYPASS`/`MUTE`/`SPEECH_CUT`], `thermal_mode`, `ultrasound_hz`). Live inspection and A/B testing via `-static` musl `echo-dsp-ctl` (`echo-dsp-ctl status`, `echo-dsp-ctl bypass 1|0`).
- **`cannoli_dsp` (96 kHz native, `N = 768` / 8 ms, `~31 KB` `.so`, `1.5 MB` RSS / `3%` of 1 core live):** continuous 31-step C1 Hermite volume curve, 4-shelf `UserEQ` + `SpeechCut`, 2-shelf continuous `VolEQ` (20 ms smoothing), 10-section clean-room RBJ `DriverEQ`, 4-band stereo-linked `MBLimiter_LR` (`200/900/5000 Hz`, absolute thermal caps `0/-2/-3/-5 dB`), `DriverFBL_LR` (`-0.1 dBFS` + `USPDFBLThrottling`), mono downmix, and post-FBL `24–44 kHz` ultrasound presence tone. Paired with Alpine's `alsa-plugins` (`speexrate_medium`) for 44.1 / 48 kHz clients.
- **`churro_dsp` (48 kHz native, `N = 384` / 8 ms, `~30 KB` `.so`):** continuous softplus-knee volume curve, `UserEQ` + `SpeechCut`, 4-band stereo-linked `MBCompressor` (`70/200/5000 Hz`), 4-section continuous `VolEQ` with sliding HPF (20 ms smoothing), 12-section clean-room RBJ `DriverEQ`, 4-band `MBLimiter_LR` (`70/165/4000 Hz`), `DriverFBL_LR` (`-1.0 dBFS` with absolute thermal caps `0/-3/-8/-15 dB`), `speexrate_medium` for 44.1 kHz clients, and mono PBTL `S32_LE` output.

### Unified Mic Capture Architecture (`mic/`)

The capture counterpart to `dsp/` keeps `hw:0,9` (`UL9`) open continuously inside a 4-thread resident daemon (`echo-micd`) and exposes both raw and echo-canceled streams concurrently to `echod` and any root Linux ALSA client via `/etc/alsa/conf.d/50-echo64.conf` (`asym` combining playback `echo_dsp_plug` + capture `echo_mic_clean_plug`):

- **Dual versioned SPMC rings (`/run/echo-mic/{raw,clean}.ring`, `0600`):** `raw.ring` carries native `96 kHz` (`cannoli`) or `48 kHz` (`churro`) 5-channel `S32_LE` (`3` canonical mics + `2` hardware `DL2` AEC loopback channels via `O30 I40`/`O31 I41`); `clean.ring` carries `16 kHz` mono `S16_LE` voice processed by the synchronous single-threaded NEON **FlushLock** engine (NEON 240/120-tap Kaiser FIR decimation, Kalman PBFDAF + Hammerstein NL-AEC, WNG-bounded 6×6 2-tap WPD beamformer with continuous directional focus, STFT SNR-selected multi-slot LiveKit v2 `.lkww` Conformer wake engine, speech-gated leveler, and off-thread `.lkww` hot-swap).
- **Zero-copy `echod` bridge & ALSA `ioplug`:** `echod` stays pure Go (`CGO_ENABLED=0`), attaching over `/run/echo-mic/ctl.sock` (`SCM_RIGHTS` ring FDs + async control/model RPCs) without spawning an external-ASP subprocess. Standard Linux clients use `libasound_module_pcm_echo_mic.so` (`arecord -D default` for clean voice, `arecord -D echo_mic_raw` for 5-ch raw).
- **Privacy & CLI:** `--start-muted` boot gate, `evdev` `SW_MUTE_DEVICE` latch with `SYN_DROPPED` resync, ring scrub on persistent mute, and `-static` `echo-mic-ctl` (`status`, `watch`, `mute`, `hush`, `gain`, `load`, `unload`, `slot`). See [mic/README.md](mic/README.md) for the full ABI, mixer SKU table, and test commands.

### Known Gaps / Not Tested Yet

- **Alternate board SKUs (wired, need physical HW test):** `TAS2764`, `TLV320ADC5140`, `TLV320ADC5120`, `LP5036`, `AW21018`.
- **Kernel firewall & captive-portal hotspot:** `configs/mt8519-612-base.config` does not yet enable `CONFIG_IP_NF_IPTABLES` / `CONFIG_IP6_NF_IPTABLES` / `CONFIG_NF_CONNTRACK` / `CONFIG_NETFILTER_XT_MATCH_{STATE,RECENT}`, so `techo5-firewall` is omitted (running it without kernel `xt_recent` would disable AirPlay 2); captive-portal hotspot (`hostapd`/`dnsmasq`) is also disabled in upstream `echod` for `cannoli`/`churro` (`here_cannoli.go`).
- **Unwired hardware:** Echo Dot 5 **with Clock** 7-segment LED matrix, tap-to-snooze accelerometer.

---

## Prebuilt Images & `apk` Repository

Every push to `main` builds and publishes:

- **Alpine 3.25 (`aarch64`) `apk` repository:** `https://b0bs0n.github.io/echo64/apk/v3.25` (includes all `echo64-*`, `echo64-boot-*`, `techo5-models`, `techo5-airplay2`, `techo5-librespot`, `techo5-aec`, `techo5-tailscale`, and `techo5-echod-*` packages).
- **Rolling prebuilt flash images:** [GitHub Releases (`rolling`)](https://github.com/b0bs0n/echo64/releases/tag/rolling) — `system-{cannoli,churro}-{base,techo5}.sqfs` (~13 MiB `base`, ~38.5 MiB `techo5`), `{cannoli,churro}-612-boot-a.itb` (~11 MiB), and `SHA256SUMS`.

Verify downloaded release images against the public key committed in git before flashing:

```bash
openssl dgst -sha256 -verify keys/echo64-2026.rsa.pub \
  -signature SHA256SUMS.sig SHA256SUMS
sha256sum -c --ignore-missing SHA256SUMS
```

See **[docs/INSTALL.md](docs/INSTALL.md)** for the zero-dependency native C11 `echo64` flasher ([`flasher/`](flasher/)) supporting both BL2 USB RAM-boot flashing (`cannoli` & `churro`) and cable-free Wi-Fi SSH migration (`./echo64 migrate root@<ECHO_IP>`, `cannoli`).

---

## Wireless A/B OTA & On-Device Package Management (`echo64-ota`)

`echo64` keeps the runtime rootfs as an immutable read-only SquashFS (`system_a` / `system_b`, 125 MiB limit) + RAM `tmpfs` overlay, while using native Alpine `apk` packages to rebuild the **inactive** A/B slot directly in RAM (~45 s, ~192 MiB `MemAvailable` headroom on 512 MiB RAM, zero temporary NAND writes to `/data`):

```bash
# Check board, active slot, uboot_a default, and UBI volume health
echo64-ota status

# Upgrade userspace packages + Linux 6.12 boot FIT into the inactive slot and reboot
echo64-ota upgrade --reboot

# Add or remove Alpine / echo64 packages (e.g. diagnostics or Bluetooth)
echo64-ota add echo64-debug --reboot
echo64-ota del echo64-debug --reboot

# Preview dependency resolution and no-op status without touching flash
echo64-ota upgrade --dry-run
```

- **Atomic slot switching (`echo64-slot-ctl`):** every patched byte in `uboot_a` lies inside UBI LEB 3 (`0xBD000..0xFBFFF`), updated atomically via `UBI_IOCEBCH` with full FIT SHA-256 verification and fail-closed checks on static/unknown volumes.
- **Automatic boot sync & Vol+ fallback:** `echo64-ota` keeps `boot_<target>` synchronized via FIT header SHA-256 comparison, protects the critical flash phase against SSH disconnects (`/run/echo64-ota.log`), and preserves the previous slot on **Vol+** at power-on.
- **Manual image flashing:** `echo64-ota flash-slot <a|b> <boot.itb> [system.sqfs]` and `echo64-ota set-default <a|b>` remain available for testing custom local images.

---

## Building from Source

All packages, Linux 6.12 boot FITs, and SquashFS images build natively inside an `aarch64` `alpine:3.25` container (on ARM64 Linux or macOS via Docker/Podman/Colima):

```bash
# 1. Build reproducible Linux 6.12.120 boot FIT images (cannoli & churro)
docker run --rm --platform linux/arm64 \
  -v "$PWD":/work \
  docker.io/library/alpine:3.25 \
  /work/scripts/build-boot-fit.sh all

# 2. Build all echo64 & TECHO5 apk packages (use ECHO64_DEV_KEYS=1 for local dev signing)
docker run --rm --platform linux/arm64 \
  -v "$PWD":/work \
  -v /path/to/techo5:/techo5:ro \
  -e TECHO5_SRC=/techo5 \
  -e ECHO64_DEV_KEYS=1 \
  docker.io/library/alpine:3.25 \
  /work/scripts/build-aports.sh all

# 3. Assemble flashable SquashFS images (TARGET_DEVICE=cannoli|churro, PROFILE=base|techo5|full)
docker run --rm --platform linux/arm64 \
  -v "$PWD":/work \
  -v "$PWD/out/apk-repo":/repo:ro \
  -e TARGET_DEVICE=cannoli \
  -e PROFILE=techo5 \
  -e LOCAL_APK_REPO=/repo/v3.25 \
  -e TRUST_KEYS_DIR=/repo/keys \
  docker.io/library/alpine:3.25 \
  /work/scripts/build-image-from-apk.sh

# 4. Run host ASan/UBSan playback DSP and mic/FlushLock unit tests
make -C dsp test
make -C mic test
```

See [aports/README.md](aports/README.md) for package inventory, release signing/key rotation, and mirror switching, and [docs/DEV-WORKFLOW.md](docs/DEV-WORKFLOW.md) for incremental kernel/DTB development, packaging a local kernel (`KERNEL_IMAGE=`/`DTB=`), and USB RAM-boot testing.

---

## Running & Debugging

- **Init & supervision:** Static C11 `/sbin/echo64-init` feeds `/dev/watchdog` in-process, starts `dbus-daemon`, supervises `dropbear` (key-only), `wpa_supplicant`/`udhcpc`, and declarative `/etc/echo64/services.d/*.conf` daemons (`bluetoothd -n -E`/`bluealsad`, `echo-micd --start-muted`, `echod run`), runs one-shot `services.d/*.sh` and reverse-ordered `shutdown.d/*.sh` hooks, and stamps `/data/echo64/boot-ok-_<slot>` once network and `echod` are healthy.
- **Logs:** `/data/techo5-linux/echod.log` (rotated at 5 MB), `/var/log/echo-micd.log`, `/var/log/dbus.log`, `/var/log/bluetooth.log`, and `/run/echo64-ota.log`.
- **Live DSP control:** `echo-dsp-ctl status`, `echo-dsp-ctl bypass 1|0`, `echo-dsp-ctl volume 0.5`; `echo-mic-ctl status`, `echo-mic-ctl watch`.
- **Pause auto-respawn:** `touch /run/techo5/hold && killall -TERM echod` (and `/run/echo-mic/hold` for `echo-micd`).

---

## Layout & License

- `aports/`, `flasher/`, `keys/`, `configs/`, `dts/`, `dsp/`, `mic/`, `patches/mt8519-612/` (0001–0020 + drivers), `patches/airplay2/`, `patches/librespot/`, `scripts/`, `docs/` (`INSTALL.md`, `DEV-WORKFLOW.md`).
- Licensed under **GPL-2.0-only** ([LICENSE](LICENSE)); third-party notices in [NOTICE](NOTICE), [LICENSES/MIT](LICENSES/MIT), and [LICENSES/Apache-2.0](LICENSES/Apache-2.0).

*Amazon, Echo, Echo Dot, Echo Pop, and Alexa are trademarks of Amazon.com, Inc. or its affiliates. MediaTek is a trademark of MediaTek Inc. Independent community project, not affiliated with or endorsed by Amazon or MediaTek.*
