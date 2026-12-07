# echo64

Mainline **64-bit AArch64 Linux 6.12 LTS** + **Alpine Linux v3.25 (`aarch64`)** port, **`malloc`-free ARMv8 NEON ALSA `extplug` playback DSP**, **unified resident mic capture + in-process NEON FlushLock v2 DSP**, and wireless A/B OTA toolchain for MT8519 smart speakers — **Echo Dot 5th Gen (`cannoli`)** and **Echo Pop 1st Gen (`churro`)**, built for [TECHO5](https://github.com/HuskerMinion/techo5).

> **Legal & flash safety:** No proprietary blobs (stock bootloaders, vendor audio tuning tables) are shipped here; MT7663 Wi-Fi/BT firmware (`mt7663pr2h.bin`, `mt7663_n9_v3.bin`) is fetched at build time from upstream `linux-firmware`, and the `dsp/` playback plugins use clean-room parametric RBJ filters only. In DTS, `mtd0..mtd6` are `read-only;` and `ubi0` (`mtd7`) stops at `0x1fe00000` before the factory SPI-NAND BBT.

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
| **Mic Capture & DSP (`mic/`)** | Resident `echo-micd` owning `UL9` (`hw:0,9`) + hardware `DL2` AEC loopback (`O30`/`O31`), in-process NEON FlushLock v2 (Kalman AEC + WPE + WPD + dynamic `microWakeWord` v2 + DOA), ALSA `ioplug` (`pcm.!default` clean 16 kHz + `pcm.echo_mic_raw` 5-ch native), static `echo-mic-ctl` | Verified on `churro` (`ES7243L`) |
| **Speaker Amp (multi-SKU)** | Mainline `max98396`, `tas2764`, and `tas5805m` (`MONO_MINI`) via `cannoli-board-probe` (`of_changeset`) | `MAX98396` & `TAS5805M` verified |
| **Mic ADC (multi-SKU)** | `ak5704`, `es7243l`, and mainline `tlv320adcx140` (`ADC5140`/`ADC5120`) + `UL9` hardware AEC loopback | `AK5704` & `ES7243L` verified |
| **LEDs (multi-SKU)** | `leds-is31fl3246`, `leds-aw210xx`, and mainline `leds-lp50xx` (`LP5036`/`LP5018`, `vled` regulator hold) | `IS31FL3246` & `LP5018` verified |
| **Buttons & Mute** | `gpio-amzncpld` + mainline `gpio-keys` + MT8519 `pwm-mediatek` (churro mute LED) | Verified |
| **ALS (`cannoli`)** | Out-of-tree IIO `drivers/iio/light/tsl2540.c` (`in_intensity{0,1}_raw`, `calibscale`, `integration_time`) | Verified |
| **Thermal** | `mt8519-thermal` (`cpu-thermal`) with OP-TEE eFuse calibration | Verified |
| **USB Console** | Mainline `mtu3` + `phy-mtk-tphy` CDC-ACM `/dev/ttyGS0` (unauthenticated root recovery shell) | Verified |
| **Streaming & Voice** | AirPlay 1 (`shairport-sync`), AirPlay 2 (`techo5-shairport-sync` + `techo5-nqptp` + `avahi`), 64-bit `echod` | Verified |

### Playback DSP Architecture (`dsp/`)

Every Linux audio client (`echod` via `echo-dsp-play`, `shairport-sync`, `bluealsad`, `aplay`) plays through `/etc/asound.conf` → `pcm.echo_dsp` (`libasound_module_pcm_<board>_dsp.so`) → `hw:0,1` (`DL2` → `ETDM2`), keeping hardware AEC loopback to `UL9` intact and removing per-board Go playback tuning from `echod`:

- **Shared control ABI (`dsp/echo_dsp_ctl.h`):** 64-byte `mmap`'d seqlock state at `/run/echo-dsp/state` (`volume`, `bass_db`, `mid_db`, `treble_db`, `flags` [`BYPASS`/`MUTE`/`SPEECH_CUT`], `thermal_mode`, `ultrasound_hz`). Live inspection and A/B testing via `-static` musl `echo-dsp-ctl` (`echo-dsp-ctl status`, `echo-dsp-ctl bypass 1|0`).
- **`cannoli_dsp` (96 kHz native, `N = 768` / 8 ms, `~31 KB` `.so`, `1.5 MB` RSS / `3%` of 1 core live):** continuous 31-step C1 Hermite volume curve, 4-shelf `UserEQ` + `SpeechCut`, 2-shelf continuous `VolEQ` (20 ms smoothing), 10-section clean-room RBJ `DriverEQ`, 4-band stereo-linked `MBLimiter_LR` (`200/900/5000 Hz`, absolute thermal caps `0/-2/-3/-5 dB`), `DriverFBL_LR` (`-0.1 dBFS` + `USPDFBLThrottling`), mono downmix, and post-FBL `24–44 kHz` ultrasound presence tone. `asound.cannoli.conf` pairs it with Alpine's standalone `speexrate_medium` (`libasound_module_rate_speexrate.so`) for 44.1 / 48 kHz clients.
- **`churro_dsp` (48 kHz native, `N = 384` / 8 ms, `~30 KB` `.so`):** continuous softplus-knee volume curve, `UserEQ` + `SpeechCut`, 4-band stereo-linked `MBCompressor` (`70/200/5000 Hz`), 4-section continuous `VolEQ` with sliding HPF (20 ms smoothing), 12-section clean-room RBJ `DriverEQ`, 4-band `MBLimiter_LR` (`70/165/4000 Hz`), `DriverFBL_LR` (`-1.0 dBFS` with absolute thermal caps `0/-3/-8/-15 dB`), `speexrate_medium` for 44.1 kHz clients, and mono PBTL `S32_LE` output.

### Unified Mic Capture Architecture (`mic/`)

The capture counterpart to `dsp/` keeps `hw:0,9` (`UL9`) open continuously inside a 3-thread resident daemon (`echo-micd`) and exposes both raw and echo-canceled streams concurrently to `echod` and any root Linux ALSA client via `/etc/asound.conf` (`asym` combining playback `echo_dsp_plug` + capture `echo_mic_clean_plug`):

- **Dual versioned SPMC rings (`/run/echo-mic/{raw,clean}.ring`, `0600`):** `raw.ring` carries native `96 kHz` (`cannoli`) or `48 kHz` (`churro`) 5-channel `S32_LE` (`3` canonical mics + `2` hardware `DL2` AEC loopback channels via `O30 I40`/`O31 I41`); `clean.ring` carries `16 kHz` mono `S16_LE` voice processed by in-process NEON **FlushLock v2** (240/120-tap polyphase Kaiser decimation, Kalman PBFDAF + Hammerstein NL-AEC, causal RLS-WPE, 4-tap WPD beamformer, quiet-room 1-MWW / noisy 8–9-MWW idle gate, speech-gated leveler, and dynamic `.tflite` hot-swap).
- **Zero-copy `echod` bridge & ALSA `ioplug`:** `echod` stays pure Go (`CGO_ENABLED=0`), attaching over `/run/echo-mic/ctl.sock` (`SCM_RIGHTS` ring FDs + async control/model RPCs) without spawning an external-ASP subprocess. Standard Linux clients use `libasound_module_pcm_echo_mic.so` (`arecord -D default` for clean voice, `arecord -D echo_mic_raw` for 5-ch raw).
- **Privacy & CLI:** `--start-muted` boot gate, `evdev` `SW_MUTE_DEVICE` latch with `SYN_DROPPED` resync, ring scrub on persistent mute, and `-static` `echo-mic-ctl` (`status`, `watch`, `mute`, `hush`, `gain`, `load`, `unload`). See [mic/README.md](mic/README.md) for the full ABI, mixer SKU table, and test commands.

### Known Gaps / Not Tested Yet

- **Alternate board SKUs (wired, need physical HW test):** `TAS2764`, `TLV320ADC5140`, `TLV320ADC5120`, `LP5036`, `AW21018`.
- **Optional TECHO5 helpers not bundled yet:** `techo5-librespot` (Spotify Connect), `techo5-aec` (`webrtc-audio-processing-1`), captive-portal AP (`hostapd`/`dnsmasq`) + `iptables` firewall.
- **Unwired hardware:** Echo Dot 5 **with Clock** 7-segment LED matrix, tap-to-snooze accelerometer.

---

## Building from Source

Set `TARGET_DEVICE=cannoli` (Echo Dot 5th Gen) or `TARGET_DEVICE=churro` (Echo Pop 1st Gen).

**Host tools:** `podman` (or `docker`; add `--platform linux/amd64` on ARM64 hosts), `fastboot`, `git`, `python3`, Go 1.27+.

### 1. Build container, Linux 6.12 kernel, and DTB

```bash
export TARGET_DEVICE=cannoli   # or churro

podman build -t echo64:24.04 -f Containerfile .

mkdir -p src
curl -fL -o src/linux-6.12.120.tar.xz \
  https://cdn.kernel.org/pub/linux/kernel/v6.x/linux-6.12.120.tar.xz
echo "00cef364529fbbb19aa0b69b28292af615d60d395caff411c76c753e3292ac24  src/linux-6.12.120.tar.xz" \
  | sha256sum -c -
tar -xJf src/linux-6.12.120.tar.xz -C src && mv src/linux-6.12.120 src/linux-6.12

cp -a patches/mt8519-612/{drivers,include,sound} src/linux-6.12/
for p in patches/mt8519-612/00*.patch; do
  patch -d src/linux-6.12 -p1 < "$p"
done

mkdir -p "out/kbuild-${TARGET_DEVICE}"
podman run --rm -e TARGET_DEVICE -v "$PWD":/work echo64:24.04 bash -c '
  set -euo pipefail
  cp "/work/configs/${TARGET_DEVICE}-612-full.defconfig" "/work/out/kbuild-${TARGET_DEVICE}/.config"
  make -C /work/src/linux-6.12 "O=/work/out/kbuild-${TARGET_DEVICE}" ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- olddefconfig
  make -C /work/src/linux-6.12 "O=/work/out/kbuild-${TARGET_DEVICE}" ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- -j$(nproc) Image
  cp "/work/out/kbuild-${TARGET_DEVICE}/arch/arm64/boot/Image" /work/out/Image-alpine
  dtc -I dts -O dtb -i /work/dts \
    -o "/work/out/mt8519-amazon-${TARGET_DEVICE}-flash.dtb" \
    "/work/dts/mt8519-amazon-${TARGET_DEVICE}.dts"
'
```

### 2. Build AirPlay 2, playback DSP, 64-bit `echod`, and flash images

```bash
# AirPlay 2 (techo5-shairport-sync + techo5-nqptp)
podman run --rm -v "$PWD":/work docker.io/library/alpine:3.22 /work/scripts/build-airplay2.sh

# Playback DSP (libasound_module_pcm_<board>_dsp.so, static echo-dsp-ctl, echo-dsp-play, speexrate)
podman run --rm -v "$PWD":/work docker.io/library/alpine:3.22 /work/scripts/build-dsp.sh all

# Unified mic capture & FlushLock v2 (echo-micd, static echo-mic-ctl, libasound_module_pcm_echo_mic.so)
podman run --rm -v "$PWD":/work docker.io/library/alpine:3.22 /work/scripts/build-mic.sh

# Run host ASan/UBSan playback DSP and mic capture/FlushLock unit tests
make -C dsp test
make -C mic test

# 64-bit echod (tags: 'dot,cannoli' for Dot 5, 'dot,cannoli,churro' for Echo Pop)
REPO="$PWD"
TAGS=$([ "$TARGET_DEVICE" = churro ] && echo 'dot,cannoli,churro' || echo 'dot,cannoli')
(cd /path/to/techo5/echod && \
  GOOS=linux GOARCH=arm64 CGO_ENABLED=0 go build -tags "$TAGS" -ldflags '-s -w' \
    -o "$REPO/out/echod" ./cmd/echod)

# Alpine 3.25 SquashFS + boot_a FIT (limit 13.04 MiB)
podman run --rm -e TARGET_DEVICE -v "$PWD":/work echo64:24.04 bash -c '
  set -euo pipefail
  rm -rf /work/out/alpine-rootfs-flash
  OUT_DIR=/work/out/alpine-rootfs-flash SSH_PUBKEY_FILE="" WPA_CONF_FILE="" \
    KCONFIG_FILE="/work/out/kbuild-${TARGET_DEVICE}/.config" \
    /work/scripts/build-alpine-rootfs.sh
  KCONFIG_FILE="/work/out/kbuild-${TARGET_DEVICE}/.config" \
    /work/scripts/build-alpine-flash.sh
'
```

### 3. Unlock `uboot_a` & Flash

Unlock your unit's backed-up `uboot_a` (`1,032,192` B for `cannoli` / `churro` shadowed `root-a`):

```bash
python3 scripts/patch-uboot-unlocked.py \
  --in out/backup/uboot_a.orig.img \
  --out out/uboot_a-unlocked.img
```

Flash `out/${TARGET_DEVICE}-612-boot-a.itb` and `out/system-alpine-3.25.sqfs` via:
- **Existing 32-bit TECHO5 Dot 5 (Wi-Fi SSH OTA, zero USB):** `scripts/echo64-migrate-ssh.py`
- **USB RAM-boot installer (`cannoli` / `churro`, zero TWRP, bypasses 30 MiB fastboot cap):** `scripts/echo64-install.py`
- **Subsequent updates (wireless A/B OTA):** `cannoli-ota` / `churro-ota`

See [docs/INSTALL.md](docs/INSTALL.md) for both install paths and [docs/DEV-WORKFLOW.md](docs/DEV-WORKFLOW.md) for kernel/rootfs development details.

---

## Wireless A/B OTA (`cannoli-ota`)

Always flash the **inactive** slot (`b` when on `_a`, `a` when on `_b`). `cannoli-ota` checks magic bytes, volume bounds, active-slot guard, and full SHA-256 readback, and backs up/rolls back `uboot_a` on `set-default`.

```bash
scp "out/${TARGET_DEVICE}-612-boot-a.itb" out/system-alpine-3.25.sqfs root@<ECHO_IP>:/tmp/
ssh root@<ECHO_IP> '
  set -e
  cannoli-ota flash-slot b /tmp/*-612-boot-a.itb /tmp/system-alpine-3.25.sqfs
  rm -f /tmp/*-612-boot-a.itb /tmp/system-alpine-3.25.sqfs
  cannoli-ota set-default b
  reboot
'
```

- `cannoli-ota status` — active slot, `uboot_a` default, and `lsubi` volume/bad-block table.
- **Fallback:** Hold **Vol+** at power-on to boot the alternate slot; `/dev/ttyGS0` USB serial shell is always available offline.

---

## Running & Debugging

- **Auto-start:** `/sbin/cannoli-init` brings up `dbus-daemon`, `bluetoothd -E`, `bluealsad`, `dropbear` (key-only), `wpa_supplicant`/`udhcpc`, and supervises `/usr/local/bin/echo-micd --start-muted` and `/usr/local/bin/echod run`.
- **Logs:** `/data/techo5-linux/echod.log` (rotated at 5 MB) and `/var/log/echo-micd.log`.
- **Live DSP control:** `echo-dsp-ctl status`, `echo-dsp-ctl bypass 1|0`, `echo-dsp-ctl volume 0.5`; `echo-mic-ctl status`, `echo-mic-ctl watch`.
- **Pause auto-respawn:** `touch /run/techo5/hold && killall -TERM echod` (and `/run/echo-mic/hold` for `echo-micd`).

---

## Layout & License

- `Containerfile`, `configs/`, `dts/`, `dsp/`, `mic/`, `patches/mt8519-612/` (0001–0020 + drivers), `patches/airplay2/`, `scripts/`, `docs/DEV-WORKFLOW.md`.
- Licensed under **GPL-2.0-only** ([LICENSE](LICENSE)); third-party notices in [NOTICE](NOTICE) and [LICENSES/MIT](LICENSES/MIT).

*Amazon, Echo, Echo Dot, Echo Pop, and Alexa are trademarks of Amazon.com, Inc. or its affiliates. MediaTek is a trademark of MediaTek Inc. Independent community project, not affiliated with or endorsed by Amazon or MediaTek.*
