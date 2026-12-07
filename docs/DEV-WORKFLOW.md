# Kernel & Linux Development Workflow (`echo64`)

Practical guide for developing, building, flashing, testing, and recovering **64-bit Linux 6.12 LTS + Alpine Linux `v3.25` (`aarch64`)** on **Echo Dot 5th Gen (`cannoli`)** and **Echo Pop 1st Gen (`churro`)** (MT8519).

---

## 1. Repository Layout & Design Principles

- **Mainline-first kernel**: Keep Linux 6.12 drivers, sysfs attributes, ALSA control names, and DT bindings strictly mainline-style (`multi_intensity`, `cpu-thermal`, mainline `max98396`/`tas2764`/`tlv320adcx140`/`leds-lp50xx`, out-of-tree IIO `tsl2540`), and adapt userspace (`echod`) to mainline interfaces rather than adding vendor 5.4 compatibility shims to the kernel.
- **Secret-free images**: Never bake Wi-Fi credentials, SSH keys, Dropbear host keys, MAC addresses, or serial numbers into `system-<board>-*.sqfs` or `<board>-612-boot-a.itb`. Stage-1 `/init` (`scripts/stage1-init.sh`) reads per-device runtime config from `/data` (`ubi0:userdata`) and factory MACs from `/sys/firmware/devicetree/base/idme/`.
- **Flash safety invariants**:
  - `mtd0..mtd6` (`brhgptlk_0..3`, `reserve_0..2`) stay strictly `read-only;` in DTS.
  - `mtd7` (`ubi0`) stops at `0x1fe00000` before the 8-block factory SPI-NAND BBT tail.
  - `boot_b` / `system_b` remain an independent fallback slot (reachable anytime by holding **Vol+** on power-on).

---

## 2. Build Environment

The primary build pipeline runs natively inside an `aarch64` **`docker.io/library/alpine:3.25`** container (via Docker, Podman, or Colima with `--platform linux/arm64`) with the repo mounted at `/work`:

| Container / Script | Purpose |
|---|---|
| `alpine:3.25` + `scripts/build-boot-fit.sh` | Reproducible Linux `6.12.120` kernel, DTB, deterministic stage-1 initramfs (`scripts/stage1-init.sh`), and `*-612-boot-a.itb` FIT packaging |
| `alpine:3.25` + `scripts/build-aports.sh` | Native `abuild` compilation of all `aports/` packages (`echo64-*`, `echo64-boot-*`, `techo5-airplay2`, `techo5-echod-*`) + signed static `apk` repository |
| `alpine:3.25` + `scripts/build-image-from-apk.sh` | Native `apk` SquashFS rootfs assembly (`base` / `techo5` / `full`) from the signed repository |
| `echo64:24.04` (`Containerfile`, optional) | Legacy x86_64 cross-compilation environment for incremental `out/kbuild-*` kernel hacking |

Keep parallel jobs moderate (`-j4`) when sharing the build host with other services. See [aports/README.md](../aports/README.md) for package details, signing isolation, and CI publishing.

---

## 3. Building the Linux 6.12 Kernel & DTB

### 3.1 Applying Drop-In Drivers & Patch Series

On a fresh upstream Linux `6.12.120` tree at `/work/src/linux-6.12`:

1. Copy drop-in sources from `patches/mt8519-612/{drivers,include,sound}/` into `src/linux-6.12/`.
2. Apply `patches/mt8519-612/0001-*.patch` through `0020-*.patch` with `patch -p1` (`0016` wires all drop-in Kconfig and Makefile entries).

### 3.2 Incremental Kernel + DTB Build

```bash
podman run --rm -v "$PWD":/work echo64:24.04 bash -c '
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

## 4. Building `apk` Packages, Boot FITs & Flash Images

### 4.1 Native `aarch64` Alpine 3.25 Pipeline (Primary)

```bash
# 1. Host ASan/UBSan playback DSP and mic/FlushLock unit tests
make -C dsp test
make -C mic test

# 2. Reproducible Linux 6.12.120 boot FIT images (cannoli & churro)
docker run --rm --platform linux/arm64 \
  -v "$PWD":/work \
  docker.io/library/alpine:3.25 \
  /work/scripts/build-boot-fit.sh all

# 3. All echo64 & TECHO5 apk packages (use ECHO64_DEV_KEYS=1 for ephemeral local dev signing)
docker run --rm --platform linux/arm64 \
  -v "$PWD":/work \
  -v /path/to/techo5:/techo5:ro \
  -e TECHO5_SRC=/techo5 \
  -e ECHO64_DEV_KEYS=1 \
  docker.io/library/alpine:3.25 \
  /work/scripts/build-aports.sh all

# 4. Assemble flashable zstd-19 SquashFS images (PROFILE: base | techo5 | full)
docker run --rm --platform linux/arm64 \
  -v "$PWD":/work \
  -v "$PWD/out/apk-repo":/repo:ro \
  -e TARGET_DEVICE=cannoli \
  -e PROFILE=techo5 \
  -e LOCAL_APK_REPO=/repo/v3.25 \
  -e TRUST_KEYS_DIR=/repo/keys \
  docker.io/library/alpine:3.25 \
  /work/scripts/build-image-from-apk.sh
```

Outputs (with automatic pre-flight checks):
- `out/cannoli-612-boot-a.itb` & `out/churro-612-boot-a.itb` — reproducible `boot_a`/`boot_b` FIT images (`~11 MiB`, verified `<= 13.04 MiB` / `0xD0B000`, stage-1 initramfs ELF deps musl-only, all `mtd0..mtd6` partitions verified `read-only;` in packed DTB).
- `out/apk-repo/v3.25/aarch64/*.apk` + `APKINDEX.tar.gz` — signed `apk` repository (19 packages including `echo64-boot-{cannoli,churro}`).
- `out/system-<board>-{base,techo5}.sqfs` — zstd-19 SquashFS (`~13 MiB` `base`, `~34 MiB` `techo5`; verified free of baked-in credentials/host keys and verified `messagebus` user created).

### 4.2 Legacy Cross-Compile Scripts (Optional)

Standalone `zig` cross-compile scripts (`scripts/build-airplay2.sh`, `scripts/build-dsp.sh`, `scripts/build-mic.sh`) and `scripts/build-alpine-rootfs.sh` / `scripts/build-alpine-flash.sh` remain in `scripts/` for quick local cross-builds against `alpine:3.22` / `Containerfile`.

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

### 5.2 Wireless A/B OTA (`echo64-ota`)

Because `spi-mtk-snfi` (`0011`) implements MT8519 2048-byte sub-page writes cleanly and `scripts/stage1-init.sh` selects `system_a` or `system_b` from U-Boot's `androidboot.slot_suffix`, full A/B updates run directly over Wi-Fi:

```bash
# Check board, active slot, default boot target, and UBI health
echo64-ota status

# On-device apk rebuild & upgrade (userspace + signed echo64-boot-<board> FIT)
echo64-ota upgrade --dry-run
echo64-ota upgrade --reboot
echo64-ota add echo64-debug --reboot

# Manual flash of a local test boot FIT / SquashFS into the INACTIVE slot
echo64-ota flash-slot b /tmp/<board>-612-boot-a.itb /tmp/system-<board>-techo5.sqfs
echo64-ota set-default b   # atomic UBI_IOCEBCH LEB-3 switch via echo64-slot-ctl
```

### 5.3 Fastboot Flashing (`boot_a` and/or Active `system_a`)

When updating `system_a` (which is mounted as `ubiblock0_9` while booted in slot `_a`):

```bash
# On the Echo Dot 5 (via SSH or USB console):
sync && /sbin/reboot-bootloader

# On the host once `fastboot devices` shows the unit:
fastboot flash boot_a out/<board>-612-boot-a.itb
fastboot flash system_a out/system-<board>-techo5.sqfs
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
# 1. Kernel, OTA status, boot-ok stamp & UBI/NAND health (0 bad/corrupted blocks, 0 ECC failures)
uname -a
echo64-ota status
cat /data/echo64/boot-ok-*
cat /sys/class/mtd/mtd7/ecc_stats

# 2. Multi-SKU detection, TSL2540 ALS, ALSA card, DSP/mic daemons, LEDs, thermal
dmesg | grep -iE 'cannoli-board|tsl2540|pwrseq|mt7663s|btmtk|mt8519-thermal'
cat /proc/asound/cards
echo-dsp-ctl status
echo-mic-ctl status
for d in /sys/bus/iio/devices/iio:device*; do
  [ -f "$d/name" ] && [ "$(cat "$d/name")" = "tsl2540" ] && \
    cat "$d/name" "$d/in_intensity0_raw" "$d/in_intensity1_raw"
done
ls /sys/class/leds/
cat /sys/class/thermal/thermal_zone0/type /sys/class/thermal/thermal_zone0/temp

# 3. Wi-Fi, BlueZ (factory BDADDR + Class 0x000414 + -E), AirPlay 2, timezone
ip -4 addr show wlan0
bluetoothctl show | grep -E 'Controller|Class|Powered|Roles'
/usr/sbin/avahi-daemon --version
/usr/bin/techo5-shairport-sync -V
/usr/bin/techo5-nqptp -V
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
