# Kernel & Linux Development Workflow (`cannoli-linux64`)

Practical guide for developing, building, flashing, testing, and recovering **64-bit Linux 6.12 LTS + Alpine Linux `v3.25` (`aarch64`)** on the Amazon Echo Dot 5th Gen (`cannoli`, MT8519).

---

## 1. Repository Layout & Design Principles

- **Mainline-first kernel**: Keep Linux 6.12 drivers, sysfs attributes, ALSA control names, and DT bindings strictly mainline-style (`multi_intensity`, `cpu-thermal`, mainline `max98396`/`tas2764`/`tlv320adcx140`/`leds-lp50xx`, out-of-tree IIO `tsl2540`), and adapt userspace (`echod`) to mainline interfaces rather than adding vendor 5.4 compatibility shims to the kernel.
- **Secret-free images**: Never bake Wi-Fi credentials, SSH keys, Dropbear host keys, MAC addresses, or serial numbers into `system-alpine-3.25.sqfs` or `cannoli-612-boot-a.itb`. Stage-1 `/init` reads per-device runtime config from `/data` (`ubi0:userdata`) and factory MACs from `/sys/firmware/devicetree/base/idme/`.
- **Flash safety invariants**:
  - `mtd0..mtd6` (`brhgptlk_0..3`, `reserve_0..2`) stay strictly `read-only;` in DTS.
  - `mtd7` (`ubi0`) stops at `0x1fe00000` before the 8-block factory SPI-NAND BBT tail.
  - `boot_b` / `system_b` remain an independent fallback slot (reachable anytime by holding **Vol+** on power-on).

---

## 2. Build Environment

Builds run inside two reproducible containers with the repo mounted at `/work`:

| Container | Purpose |
|---|---|
| `cannoli-linux64:24.04` (build via `podman build -t cannoli-linux64:24.04 -f Containerfile .`; add `--platform linux/amd64` on Apple Silicon / ARM64 hosts) | Cross-compiling Linux 6.12 `arm64`, `dtc`, `mkimage`, `mksquashfs`, Alpine rootfs & FIT packaging |
| `docker.io/library/alpine:3.22` | Cross-compiling 64-bit AirPlay 2 (`techo5-shairport-sync` + `techo5-nqptp`) with `zig 0.14.1` against Alpine `v3.25` `aarch64` sysroot |

Keep parallel jobs moderate (`-j4`) when sharing the build host with other services.

---

## 3. Building the Linux 6.12 Kernel & DTB

### 3.1 Applying Drop-In Drivers & Patch Series

On a fresh upstream Linux `6.12.120` tree at `/work/src/linux-6.12`:

1. Copy drop-in sources from `patches/mt8519-612/{drivers,include,sound}/` into `src/linux-6.12/`.
2. Apply `patches/mt8519-612/0001-*.patch` through `0017-*.patch` with `patch -p1` (`0016` wires all drop-in Kconfig and Makefile entries).

### 3.2 Incremental Kernel + DTB Build

```bash
podman run --rm -v "$PWD":/work cannoli-linux64:24.04 bash -c '
  set -euo pipefail
  cp /work/configs/cannoli-612-full.defconfig /work/out/kbuild-p3/.config
  make -C /work/src/linux-6.12 O=/work/out/kbuild-p3 ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- olddefconfig

  # Check newly modified drivers with W=1 (must be 0 warnings)
  make -C /work/src/linux-6.12 O=/work/out/kbuild-p3 ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- W=1 \
    drivers/iio/light/tsl2540.o drivers/misc/cannoli-board-probe.o

  # Build kernel Image
  make -C /work/src/linux-6.12 O=/work/out/kbuild-p3 ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- -j4 Image
  cp /work/out/kbuild-p3/arch/arm64/boot/Image /work/out/Image-alpine

  # Compile Device Tree Blob
  dtc -I dts -O dtb -i /work/dts \
    -o /work/out/mt8519-amazon-cannoli-flash.dtb \
    /work/dts/mt8519-amazon-cannoli.dts
'
```

### 3.3 Multi-SKU Hardware Probing (`cannoli-board-probe`)

Echo Dot 5 boards vary across three I2C subsystems:
- **LED ring (`i2c0` @ `0x31`)**: ISSI `IS31FL3246` or TI `LP5036`
- **Speaker amp (`i2c3` @ `0x38` / `0x3e`)**: Maxim `MAX98396` or TI `TAS2764`
- **Mic ADC (`i2c4` @ `0x10` / `0x4c`)**: AKM `AK5704` or TI `TLV320ADC5140`

All 6 candidate I2C nodes plus `/sound` start with `status = "disabled"` in `dts/mt8519-amazon-cannoli.dts`. At boot, `drivers/misc/cannoli-board-probe.c` (`CONFIG_MT8519_CANNOLI_BOARD_PROBE=y`, selects `CONFIG_OF_DYNAMIC`) probes each subsystem read-only and applies two atomic `of_changeset` transactions:
1. Enables the detected I2C nodes (which fires `of_i2c_notify` to register the clients) and retargets `/sound`'s codec phandles and DAI names (`"tas2764 ASI1"`, `"tlv320adcx140-codec"`) if alternate TI chips are present.
2. Enables `/sound` (which fires `of_platform_notify` to probe `mt8519-mendocino`).

The ambient light sensor (`tsl2540@39`, `0013-iio-light-add-ams-tsl2540.patch`) verifies its hardware chip ID registers (`ID`, `REVID`, `REVID2`) on probe and exits cleanly with `-ENODEV` on units without it.

---

## 4. Building AirPlay 2 & the Alpine 3.25 Flash Images

### 4.1 Cross-Compile 64-bit AirPlay 2 (`techo5-shairport-sync` + `techo5-nqptp`)

Only needed when updating `shairport-sync`, `nqptp`, or their patches in `patches/airplay2/`:

```bash
podman run --rm -v "$PWD":/work docker.io/library/alpine:3.22 \
  /work/scripts/build-airplay2.sh
```

Outputs `out/airplay2/techo5-shairport-sync` (`5.6.3`, AirPlay 2 + static minimal FFmpeg ALAC/AAC/swresample) and `out/airplay2/techo5-nqptp` (`1.2.9`, static, `-u streaming`).

### 4.1.1 Cross-Compile Playback DSP (`dsp/`) and Unified Mic Stack (`mic/`)

```bash
# Playback ALSA extplug DSP + echo-dsp-ctl + echo-dsp-play
podman run --rm -v "$PWD":/work docker.io/library/alpine:3.22 \
  /work/scripts/build-dsp.sh all

# Unified mic daemon (in-process NEON FlushLock v2) + echo-mic-ctl + ALSA ioplug
podman run --rm -v "$PWD":/work docker.io/library/alpine:3.22 \
  /work/scripts/build-mic.sh

# Host ASan/UBSan verification
make -C dsp test
make -C mic test
```

When `out/mic/` is populated, `scripts/build-alpine-rootfs.sh` installs `echo-micd`, `echo-mic-ctl`, `libasound_module_pcm_echo_mic.so`, and the combined `asym` `/etc/asound.conf`, and `scripts/build-alpine-flash.sh` supervises `echo-micd --start-muted` ahead of `echod`.

### 4.2 Build Clean Secret-Free Rootfs, SquashFS, and `boot_a` FIT

Stage optional 64-bit `echod` at `out/echod` (MT7663 firmware is fetched and SHA-256-verified from upstream `linux-firmware` automatically), then run:

```bash
podman run --rm -v "$PWD":/work cannoli-linux64:24.04 bash -c '
  set -euo pipefail
  rm -rf /work/out/alpine-rootfs-flash
  OUT_DIR=/work/out/alpine-rootfs-flash SSH_PUBKEY_FILE="" WPA_CONF_FILE="" \
    /work/scripts/build-alpine-rootfs.sh
  /work/scripts/build-alpine-flash.sh
'
```

Outputs (and automatic pre-flight checks):
- `out/system-alpine-3.25.sqfs` — zstd-19 SquashFS (`~37 MiB` with `echod`, `~24 MiB` without; verified free of baked-in credentials/host keys)
- `out/initramfs-boot-a.cpio.zst` — ~1.4 MiB stage-1 `switch_root` initramfs with early MT7663 firmware (`mt7663pr2h.bin`, `mt7663_n9_v3.bin`), verified musl-only ELF deps
- `out/cannoli-612-boot-a.itb` — `boot_a` FIT image carrying all 15 stock configuration names, verified `<= 13.04 MiB` (`0xD0B000`) and verified that `mtd0..mtd6` are `read-only;` in the packed DTB

---

## 5. Testing & Flashing Workflows

### 5.1 Zero-Flash USB RAM Boot (Best for Risky Kernel Experiments)

Boots a test FIT image directly into DRAM via MediaTek BL2 USB (`0e8d:2000`) without modifying flash. Requires `pyusb` on the host (`pip install pyusb`) and a RAM-bootable fastboot U-Boot generated once from your `uboot_a` backup:

```bash
python3 scripts/patch-uboot-unlocked.py \
  --in out/backup/uboot_a.orig.img \
  --out out/uboot-unlocked-fastboot.img \
  --fastboot

python3 scripts/usb-ramboot.py out/cannoli-612-boot-a.itb \
  --firebreak /path/to/firebreak [--shelly <SMART_PLUG_IP>]
```

### 5.2 Wireless A/B OTA (`cannoli-ota`)

Because `spi-mtk-snfi` (`0011`) implements MT8519 2048-byte sub-page writes cleanly and stage-1 initramfs selects `system_a` or `system_b` from U-Boot's `androidboot.slot_suffix`, full A/B updates run directly over Wi-Fi:

```bash
# Check active slot, default boot target, and UBI health
cannoli-ota status

# Flash the INACTIVE slot (example: booted in _a -> flash slot _b; checks magic & SHA-256 readback)
cannoli-ota flash-slot b /tmp/cannoli-612-boot-a.itb /tmp/system-alpine-3.25.sqfs

# Switch power-on default between slot _a and slot _b
cannoli-ota set-default b   # or: cannoli-ota set-default a
```

### 5.3 Fastboot Flashing (`boot_a` and/or Active `system_a`)

When updating `system_a` (which is mounted as `ubiblock0_9` while booted in slot `_a`):

```bash
# On the Echo Dot 5 (via SSH or USB console):
sync && /sbin/reboot-bootloader

# On the host once `fastboot devices` shows the unit:
fastboot flash boot_a out/cannoli-612-boot-a.itb
fastboot flash system_a out/system-alpine-3.25.sqfs
fastboot reboot
```

### 5.4 Recovery & Automated Power Cycling

- **Switch to fallback slot `_b`**: Hold **Vol+** while powering on.
- **USB serial console**: Always available on `/dev/ttyGS0` (host `/dev/cu.usbmodem*` on macOS or `/dev/ttyACM*` on Linux), even if Wi-Fi is down.
- **Automated power cycle (if on a Gen1 smart plug)**:
  ```bash
  curl -fsS "http://<SMART_PLUG_IP>/relay/0?turn=off&timer=4"
  ```

---

## 6. Live Hardware Verification Checklist

After flashing a new kernel or rootfs, verify:

```bash
# 1. Kernel & UBI/NAND health (0 bad/corrupted blocks, 0 ECC failures)
uname -a
lsubi
cat /sys/class/mtd/mtd7/ecc_stats

# 2. Multi-SKU detection, TSL2540 ALS, ALSA card, LEDs, thermal
dmesg | grep -iE 'cannoli-board|tsl2540|pwrseq|mt7663s|btmtk|mt8519-thermal'
cat /proc/asound/cards
for d in /sys/bus/iio/devices/iio:device*; do
  [ -f "$d/name" ] && [ "$(cat "$d/name")" = "tsl2540" ] && \
    cat "$d/name" "$d/in_intensity0_raw" "$d/in_intensity1_raw"
done
ls /sys/class/leds/
cat /sys/class/thermal/thermal_zone0/type /sys/class/thermal/thermal_zone0/temp

# 3. Wi-Fi, BlueZ (factory BDADDR + Class 0x000414 + -E), AirPlay 1+2, timezone
ip -4 addr show wlan0
bluetoothctl show | grep -E 'Controller|Class|Powered|Roles'
/usr/sbin/avahi-daemon --version
/usr/bin/shairport-sync -V
/usr/local/bin/techo5-shairport-sync -V
/usr/local/bin/techo5-nqptp -V
date
ls -la /etc/localtime /store /vendor/etc/audio-algorithms /var/lib/bluetooth
```

Always test a plain `reboot` after kernel changes to confirm MT7663S Wi-Fi + Bluetooth come back cleanly across warm reboots.

---

## 7. Building & Testing 64-bit `echod`

From `/path/to/techo5/echod` (requires TECHO5 with mainline `cannoli` support, PR #879+):

```bash
# Cross-compile static aarch64 binary
GOOS=linux GOARCH=arm64 CGO_ENABLED=0 go build -tags 'dot,cannoli' -ldflags '-s -w' \
  -o /tmp/echod-arm64 ./cmd/echod

# Vet across all board build tags
for tags in "dot,cannoli" "" "dot" "dot,donut" "spot" "panel"; do
  if [ -n "$tags" ]; then
    GOOS=linux GOARCH=arm64 go vet -tags "$tags" ./internal/hardware/speaker
  else
    GOOS=linux GOARCH=arm64 go vet ./internal/hardware/speaker
  fi
done

# Cross-compile & execute targeted unit tests directly on the Echo Dot 5
GOOS=linux GOARCH=arm64 CGO_ENABLED=0 go test -c -tags 'dot,cannoli' -o /tmp/speaker.test ./internal/hardware/speaker
GOOS=linux GOARCH=arm64 CGO_ENABLED=0 go test -c -tags 'dot,cannoli' -o /tmp/mic.test ./internal/hardware/mic
GOOS=linux GOARCH=arm64 CGO_ENABLED=0 go test -c -o /tmp/led.test ./internal/hardware/led
```
