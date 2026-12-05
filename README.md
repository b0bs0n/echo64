# cannoli-linux64

Mainline **64-bit AArch64 Linux 6.12 LTS** + **Alpine Linux v3.25 (`aarch64`)** port and wireless A/B OTA toolchain for the **Amazon Echo Dot 5th Gen** (`cannoli`, MT8519, 4× Cortex-A55), built for [TECHO5](https://github.com/HuskerMinion/techo5).

> **Legal & flash safety:** No proprietary blobs (stock bootloaders, vendor audio tuning) are shipped here; MT7663 Wi-Fi/BT firmware (`mt7663pr2h.bin`, `mt7663_n9_v3.bin`) is fetched at build time from upstream `linux-firmware`. In DTS, `mtd0..mtd6` are `read-only;` and `ubi0` (`mtd7`) stops at `0x1fe00000` before the factory SPI-NAND BBT.

---

## Hardware Support

| Subsystem | Driver / Implementation | Status |
|---|---|---|
| **CPU / SMP / DVFS** | 4× Cortex-A55 (`EL2` VHE via BL31 SiP AArch64 boot), `mtk-cpufreq-hw` (`0.6–1.8 GHz`), `mtk-wdt` | Verified |
| **SPI-NAND & UBI** | `spi-mtk-snfi` v10 (2048 B subpage writes + empty-sector recovery), `ubi0` RW, SquashFS `ubiblock` + tmpfs overlay | Verified |
| **Wi-Fi (MT7663S)** | Mainline `mt7663s` (1×1 WF1 chainmask, factory MAC from DT `idme`, `power_save off`) | Verified |
| **Bluetooth (MT7663S)** | Mainline `btmtksdio`, BlueZ `bluetoothd -E` (factory BDADDR, class `0x000414`), `bluez-alsa` (`bluealsad`) | Verified |
| **Speaker Amp (multi-SKU)** | Mainline `max98396` & `tas2764` via `cannoli-board-probe` (`of_changeset`) | MAX98396 verified; TAS2764 untested on HW |
| **Mic ADC (multi-SKU)** | `ak5704` (96 kHz 6-ch `UL9` + HW loopback) & mainline `tlv320adcx140` via `of_changeset` | AK5704 verified; TLV320ADC5140 untested on HW |
| **LED Ring (multi-SKU)** | `leds-is31fl3246` & mainline `leds-lp50xx` (`LP5036`, GRB `multi_index`) via `of_changeset` | IS31FL3246 verified; LP5036 untested on HW |
| **Buttons & Mute** | `gpio-amzncpld` + mainline `gpio-keys` (`KEY_VOLUMEUP/DOWN/HELP/MUTE`, `SW_MUTE_DEVICE`) | Verified |
| **ALS** | Out-of-tree IIO `drivers/iio/light/tsl2540.c` (`in_intensity{0,1}_raw`, `calibscale`, `integration_time`) | Verified |
| **Thermal** | `mt8519-thermal` (`cpu-thermal`) with OP-TEE eFuse calibration | Verified |
| **USB Console** | Mainline `mtu3` + `phy-mtk-tphy` CDC-ACM `/dev/ttyGS0` (unauthenticated root recovery shell) | Verified |
| **Streaming & Voice** | AirPlay 1 (`shairport-sync`), AirPlay 2 (`techo5-shairport-sync` + `techo5-nqptp` + `avahi`), 64-bit `echod` | Verified |

Live measurement at pinned `1300 MHz` during active AirPlay 2 playback: 64-bit `echod` uses **28.6% of 1 core** (vs 46.9% on 32-bit 5.4 `main`, 36.7% on optimized 32-bit).

### Known Gaps / Not Built or Tested Yet

- **Alternate board SKUs (wired, need physical HW test):** `TAS2764`, `TLV320ADC5140`, `LP5036`.
- **Optional TECHO5 helpers not bundled yet:** `techo5-librespot` (Spotify Connect), `techo5-aec` (`webrtc-audio-processing-1`), captive-portal AP (`hostapd`/`dnsmasq`) + `iptables` firewall.
- **Unwired hardware:** Echo Dot 5 **with Clock** 7-segment LED matrix, tap-to-snooze accelerometer.

---

## Installing from TECHO5 (Linux 5.4)

Installs 64-bit Linux 6.12 + Alpine 3.25 into **slot `_a`** (`boot_a` + `system_a`), keeping TECHO5 5.4 intact on **slot `_b`** as a **Vol+** hardware fallback. Existing `/data` config (Wi-Fi, SSH keys, Dropbear host key, BlueZ pairings, timezone, wake words, audio-algorithms) is reused automatically.

**Host tools:** `podman` (or `docker`; add `--platform linux/amd64` on ARM64 hosts), `fastboot`, `git`, `python3`, Go 1.27+.
*(Note: Steps 1, 4, and 5 use `ssh` pipes rather than `scp` because TECHO5 5.4 Dropbear lacks `sftp-server`. Once running `cannoli-linux64`, `scp`/`sftp` work natively.)*

### 1. Back up `uboot_a`

```bash
mkdir -p out/backup

# Resolve uboot_a by UBI volume name (must be 1,032,192 bytes)
ssh root@<ECHO_IP> '
  for v in /sys/class/ubi/ubi0/ubi0_*; do
    [ -f "$v/name" ] && [ "$(cat "$v/name")" = "uboot_a" ] && exec cat "/dev/${v##*/}"
  done
  exit 1
' > out/backup/uboot_a.orig.img
```

### 2. Build container, Linux 6.12 kernel, and DTB

```bash
podman build -t cannoli-linux64:24.04 -f Containerfile .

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

mkdir -p out/kbuild-p3
podman run --rm -v "$PWD":/work cannoli-linux64:24.04 bash -c '
  set -euo pipefail
  cp /work/configs/cannoli-612-full.defconfig /work/out/kbuild-p3/.config
  make -C /work/src/linux-6.12 O=/work/out/kbuild-p3 ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- olddefconfig
  for sym in CONFIG_GPIO_AMZNCPLD=y CONFIG_REGULATOR_MT6395=y CONFIG_LEDS_IS31FL3246=y \
             CONFIG_MT8519_CANNOLI_BOARD_PROBE=y CONFIG_SND_SOC_MT8519_MENDOCINO=y \
             CONFIG_SND_SOC_AK5704=y CONFIG_TSL2540=y CONFIG_ARM_MEDIATEK_CPUFREQ_HW=y \
             CONFIG_MTK_SOC_THERMAL=y CONFIG_MTD_UBI_BLOCK=y CONFIG_SQUASHFS_ZSTD=y; do
    grep -q "^${sym}$" /work/out/kbuild-p3/.config || { echo "MISSING: ${sym}" >&2; exit 1; }
  done
  make -C /work/src/linux-6.12 O=/work/out/kbuild-p3 ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- -j$(nproc) Image
  cp /work/out/kbuild-p3/arch/arm64/boot/Image /work/out/Image-alpine
  dtc -I dts -O dtb -i /work/dts -o /work/out/mt8519-amazon-cannoli-flash.dtb /work/dts/mt8519-amazon-cannoli.dts
'
```

### 3. Build AirPlay 2, 64-bit `echod`, and flash images

```bash
# AirPlay 2 (techo5-shairport-sync + techo5-nqptp)
podman run --rm -v "$PWD":/work docker.io/library/alpine:3.22 /work/scripts/build-airplay2.sh

# 64-bit echod (requires TECHO5 PR #879+)
REPO="$PWD"
(cd /path/to/techo5/echod && \
  GOOS=linux GOARCH=arm64 CGO_ENABLED=0 go build -tags 'dot,cannoli' -ldflags '-s -w' \
    -o "$REPO/out/echod" ./cmd/echod)

# Alpine 3.25 SquashFS (~37 MiB) + boot_a FIT (~12 MiB, limit 13.04 MiB)
# (Automatically fetches & SHA-256-verifies MT7663 firmware from upstream linux-firmware)
podman run --rm -v "$PWD":/work cannoli-linux64:24.04 bash -c '
  set -euo pipefail
  rm -rf /work/out/alpine-rootfs-flash
  OUT_DIR=/work/out/alpine-rootfs-flash SSH_PUBKEY_FILE="" WPA_CONF_FILE="" \
    /work/scripts/build-alpine-rootfs.sh
  /work/scripts/build-alpine-flash.sh
'
```

### 4. Unlock `uboot_a` for unsigned `arm64` FIT boot

```bash
python3 scripts/patch-uboot-unlocked.py \
  --in out/backup/uboot_a.orig.img \
  --out out/uboot_a-unlocked.img
```

*(Optional: test in RAM first via `--ram-boot --firebreak /path/to/firebreak`.)*

Flash `uboot_a` with volume-name lookup, SHA-256 readback, and automatic rollback on mismatch:

```bash
ssh root@<ECHO_IP> 'cat > /tmp/uboot_a-unlocked.img' < out/uboot_a-unlocked.img
ssh root@<ECHO_IP> '
  set -e
  find_vol() { for v in /sys/class/ubi/ubi0/ubi0_*; do [ -f "$v/name" ] && [ "$(cat "$v/name")" = "$1" ] && { echo "${v##*/}"; return 0; }; done; return 1; }
  uvol="$(find_vol uboot_a)"
  usize="$(cat "/sys/class/ubi/ubi0/$uvol/data_bytes")"
  [ "$usize" -eq 1032192 ] || { echo "unexpected uboot_a size $usize" >&2; exit 1; }
  head -c "$usize" "/dev/$uvol" > /tmp/uboot_a.orig.img
  orig_sha="$(sha256sum /tmp/uboot_a.orig.img | awk "{print \$1}")"
  exp="$(sha256sum /tmp/uboot_a-unlocked.img | awk "{print \$1}")"
  ubiupdatevol "/dev/$uvol" /tmp/uboot_a-unlocked.img && sync
  got="$(head -c "$usize" "/dev/$uvol" | sha256sum | awk "{print \$1}")"
  if [ "$exp" != "$got" ]; then
    echo "MISMATCH (exp=$exp got=$got) -- rolling back, do NOT reboot!" >&2
    ubiupdatevol "/dev/$uvol" /tmp/uboot_a.orig.img && sync
    rb="$(head -c "$usize" "/dev/$uvol" | sha256sum | awk "{print \$1}")"
    [ "$rb" = "$orig_sha" ] && echo "Rollback OK." >&2 || echo "CRITICAL: rollback mismatch!" >&2
    exit 1
  fi
  rm -f /tmp/uboot_a-unlocked.img /tmp/uboot_a.orig.img
  echo "uboot_a ($uvol) OK: $got"
'
```

### 5. Flash slot `_a` and boot

**Option A — Over Wi-Fi from TECHO5 5.4 (running on slot `_b`):**

```bash
ssh root@<ECHO_IP> 'cat > /tmp/cannoli-612-boot-a.itb' < out/cannoli-612-boot-a.itb
ssh root@<ECHO_IP> 'cat > /tmp/system-alpine-3.25.sqfs' < out/system-alpine-3.25.sqfs
ssh root@<ECHO_IP> '
  set -e
  grep -q "androidboot.slot_suffix=_b" /proc/cmdline || { echo "ERROR: not booted on slot _b" >&2; exit 1; }
  find_vol() { for v in /sys/class/ubi/ubi0/ubi0_*; do [ -f "$v/name" ] && [ "$(cat "$v/name")" = "$1" ] && { echo "${v##*/}"; return 0; }; done; return 1; }
  flash_vol() {
    vol="$(find_vol "$1")"; sz="$(stat -c %s "$2")"; exp="$(sha256sum "$2" | awk "{print \$1}")"
    ubiupdatevol "/dev/$vol" "$2" && sync
    got="$(head -c "$sz" "/dev/$vol" | sha256sum | awk "{print \$1}")"
    [ "$exp" = "$got" ] || { echo "SHA-256 mismatch on $1!" >&2; exit 1; }
    echo "OK $1 ($vol): $got"
  }
  flash_vol system_a /tmp/system-alpine-3.25.sqfs
  flash_vol boot_a /tmp/cannoli-612-boot-a.itb
  rm -f /tmp/system-alpine-3.25.sqfs /tmp/cannoli-612-boot-a.itb
'
```

Hold **Vol+** while power-cycling to boot slot `_a`.

**Option B — USB `fastboot`:**

Reboot to bootloader (`ssh root@<ECHO_IP> 'sync && reboot bootloader'`, or `/sbin/reboot-bootloader` on `cannoli-linux64`), then:

```bash
fastboot flash boot_a out/cannoli-612-boot-a.itb
fastboot flash system_a out/system-alpine-3.25.sqfs
fastboot reboot
```

Once verified on slot `_a` (SSH up in ~12 s), make it the power-on default:

```bash
cannoli-ota status
cannoli-ota set-default a
```

---

## Running & Debugging `echod`

- **Auto-start:** `/sbin/cannoli-init` brings up `dbus-daemon`, `bluetoothd -E`, `bluealsad`, `dropbear` (key-only), `wpa_supplicant`/`udhcpc`, and automatically supervises `/usr/local/bin/echod run` once `wlan0` has an IP and `bluealsad` is up. `echod` itself manages `avahi-daemon`, `techo5-shairport-sync`, and `techo5-nqptp` using your existing `/data` config.
- **Logs:** `/data/techo5-linux/echod.log` (rotated at 5 MB; falls back to `/var/log/echod.log` if `/data` is read-only).
- **Pause auto-respawn / run manually:**
  ```bash
  touch /run/techo5/hold && killall -TERM echod
  /usr/local/bin/echod run   # or run audioprobe / echod tools ...
  rm /run/techo5/hold
  ```
- **Hot-swap a new `echod` build without reflashing** (rootfs is SquashFS + RW tmpfs overlay):
  ```bash
  ssh root@<ECHO_IP> 'touch /run/techo5/hold && killall -TERM echod'
  scp /tmp/echod-arm64 root@<ECHO_IP>:/usr/local/bin/echod
  ssh root@<ECHO_IP> 'chmod 755 /usr/local/bin/echod && rm /run/techo5/hold'
  ```

---

## Wireless A/B OTA (`cannoli-ota`)

Always flash the **inactive** slot (`b` when on `_a`, `a` when on `_b`). `cannoli-ota` checks magic bytes, volume bounds, active-slot guard, and full SHA-256 readback, and backs up/rolls back `uboot_a` on `set-default`.

```bash
scp out/cannoli-612-boot-a.itb out/system-alpine-3.25.sqfs root@<ECHO_IP>:/tmp/
ssh root@<ECHO_IP> '
  set -e
  cannoli-ota flash-slot b /tmp/cannoli-612-boot-a.itb /tmp/system-alpine-3.25.sqfs
  rm -f /tmp/cannoli-612-boot-a.itb /tmp/system-alpine-3.25.sqfs
  cannoli-ota set-default b
  reboot
'
```

- `cannoli-ota status` — active slot, `uboot_a` default, and `lsubi` volume/bad-block table.
- **Fallback:** Hold **Vol+** at power-on to boot the alternate slot; `/dev/ttyGS0` USB serial shell is always available offline.

---

## Layout & License

- `Containerfile`, `configs/`, `dts/`, `patches/mt8519-612/` (0001–0017 + drivers), `patches/airplay2/`, `scripts/`, `docs/DEV-WORKFLOW.md`.
- Licensed under **GPL-2.0-only** ([LICENSE](LICENSE)); third-party notices in [NOTICE](NOTICE) and [LICENSES/MIT](LICENSES/MIT).

*Amazon, Echo, Echo Dot, and Alexa are trademarks of Amazon.com, Inc. or its affiliates. MediaTek is a trademark of MediaTek Inc. Independent community project, not affiliated with or endorsed by Amazon or MediaTek.*
