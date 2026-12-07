#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Build flashable Phase A artifacts for Amazon Echo Dot 5th Gen (cannoli):
#   1. out/system-alpine-3.25.sqfs   (< 125.02 MiB for system_a, zstd SquashFS)
#   2. out/initramfs-boot-a.cpio.zst (~1.4 MiB switch_root initramfs + early mt7663 fw for boot_a FIT)
#   3. out/cannoli-612-boot-a.itb    (<= 0xD0B000 / 13.04 MiB for boot_a, when ITS/kernel/DTB exist)
#
# Safety invariants:
#   - Zero secrets baked into system_a or boot_a: Wi-Fi config, SSH authorized_keys,
#     and Dropbear ed25519 host key are read at boot from userdata (/data),
#     and unsquashfs -l verifies none of those paths appear in the packed SquashFS.
#   - BL2/reserve partitions (mtd0..mtd6) are strictly read-only in DTS; ubi0 (mtd7)
#     uses MT8519 2048-byte sub-page writes (subpage_sft=1) for safe RW UBI/UBIFS & A/B OTA.
#   - Resolves system_<slot> and userdata by UBI volume name, never hardcoded volume numbers.
#   - Pre-flight verifies mtd0..mtd6 are read-only, "ubi0" exists, kernel has
#     CONFIG_MTD_UBI_BLOCK=y + CONFIG_SQUASHFS_ZSTD=y + CONFIG_ARM_MEDIATEK_CPUFREQ_HW=y +
#     CONFIG_MTK_SOC_THERMAL=y, initramfs ELF binaries only depend on musl, and boot_a FIT <= 0xD0B000.

set -euo pipefail

TARGET_DEVICE="${TARGET_DEVICE:-cannoli}"
ROOTFS_DIR="${ROOTFS_DIR:-/work/out/alpine-rootfs-flash}"
SQFS_OUT="${SQFS_OUT:-/work/out/system-alpine-3.25.sqfs}"
INITRD_DIR="${INITRD_DIR:-/work/out/initramfs-boot-a}"
INITRD_OUT="${INITRD_OUT:-/work/out/initramfs-boot-a.cpio.zst}"
REBOOT_BL_BIN="${REBOOT_BL_BIN:-/work/out/reboot-bootloader-arm64}"
KERNEL_IMG="${KERNEL_IMG:-/work/out/Image-alpine}"
DTB_IMG="${DTB_IMG:-/work/out/mt8519-amazon-${TARGET_DEVICE}-flash.dtb}"
ITS_FILE="${ITS_FILE:-/work/configs/${TARGET_DEVICE}-612-boot-a.its}"
FIT_OUT="${FIT_OUT:-/work/out/${TARGET_DEVICE}-612-boot-a.itb}"
KCONFIG_FILE="${KCONFIG_FILE:-/work/out/kbuild-p3/.config}"
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"

if [ ! -d "${ROOTFS_DIR}/etc" ]; then
  echo "[flash] Building clean secret-free Alpine v3.25 rootfs first..."
  TARGET_DEVICE="${TARGET_DEVICE}" OUT_DIR="${ROOTFS_DIR}" SSH_PUBKEY_FILE="" WPA_CONF_FILE="" bash "${SCRIPT_DIR}/build-alpine-rootfs.sh"
fi

# Strip any build-time credentials before packing flashable system_a SquashFS
rm -f "${ROOTFS_DIR}/root/.ssh/authorized_keys" \
      "${ROOTFS_DIR}/etc/wpa_supplicant/wpa_supplicant.conf" \
      "${ROOTFS_DIR}/etc/dropbear/dropbear_"*_host_key

# Install /sbin/cannoli-init inside system_<slot> (invoked by switch_root from boot initramfs)
cat > "${ROOTFS_DIR}/sbin/cannoli-init" << 'STAGE2'
#!/bin/sh
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
export HOME=/root
export TERM=xterm-256color

# Cleanly stop echod and unmount or remount-RO /data (RW UBIFS) before forced reboot/halt/poweroff
shutdown_fs() {
  mkdir -p /run/techo5 2>/dev/null || true
  : > /run/techo5/hold 2>/dev/null || true
  killall -TERM echod 2>/dev/null || true
  for _ in $(seq 1 20); do
    pidof echod >/dev/null 2>&1 || break
    usleep 100000
  done
  sync
  umount /data 2>/dev/null || mount -o remount,ro /data 2>/dev/null || true
  sync
}

# Handle standard BusyBox reboot/halt/poweroff/thermal critical signals sent to PID 1
trap 'shutdown_fs; /bin/busybox reboot -f' TERM INT
trap 'shutdown_fs; /bin/busybox halt -f' USR1
trap 'shutdown_fs; /bin/busybox poweroff -f' USR2

# Ensure every busybox applet has a symlink without clobbering real Alpine binaries
for _a in $(/bin/busybox --list-full); do
  [ -e "/$_a" ] || [ -L "/$_a" ] || /bin/busybox ln -s /bin/busybox "/$_a" 2>/dev/null || true
done

mkdir -p /proc /sys /dev /run /var/log /etc/dropbear /etc/wpa_supplicant /root/.ssh
mountpoint -q /proc || mount -t proc proc /proc
mountpoint -q /sys || mount -t sysfs sysfs /sys
mountpoint -q /dev || mount -t devtmpfs devtmpfs /dev 2>/dev/null || true
mountpoint -q /run || mount -t tmpfs tmpfs /run
mkdir -p /dev/pts /dev/shm /run/dbus /run/techo5
mountpoint -q /dev/pts || mount -t devpts devpts /dev/pts
mountpoint -q /dev/shm || mount -t tmpfs tmpfs /dev/shm
mountpoint -q /sys/kernel/debug || mount -t debugfs debugfs /sys/kernel/debug 2>/dev/null || true

_hn="$(cat /etc/hostname 2>/dev/null || echo cannoli)"
[ -e /run/hosts ] || printf '127.0.0.1\tlocalhost localhost.localdomain %s\n::1\t\tlocalhost localhost.localdomain %s\n' "$_hn" "$_hn" > /run/hosts

hostname -F /etc/hostname
ip link set lo up

# Keep MT8519 hardware watchdog fed
if ! pidof watchdog >/dev/null 2>&1 && [ -c /dev/watchdog ]; then
  watchdog -T 30 -t 10 /dev/watchdog &
fi

# Helper: format & validate 12-hex-char MAC from /sys/firmware/devicetree/base/idme
parse_idme_mac() {
  raw="$(tr -d '\0\r\n ' < "$1" 2>/dev/null | tr 'A-F' 'a-f' || true)"
  mac=""
  case "$raw" in
    ????????????)
      mac="$(printf '%s:%s:%s:%s:%s:%s' \
        "$(printf '%s' "$raw" | cut -c1-2)" \
        "$(printf '%s' "$raw" | cut -c3-4)" \
        "$(printf '%s' "$raw" | cut -c5-6)" \
        "$(printf '%s' "$raw" | cut -c7-8)" \
        "$(printf '%s' "$raw" | cut -c9-10)" \
        "$(printf '%s' "$raw" | cut -c11-12)")"
      ;;
    ??:??:??:??:??:??)
      mac="$raw"
      ;;
  esac
  case "$mac" in
    ""|"00:00:00:00:00:00"|"ff:ff:ff:ff:ff:ff") return 1 ;;
  esac
  printf '%s' "$mac"
}

WIFI_MAC=""
BT_MAC=""
if [ -d /sys/firmware/devicetree/base/idme ]; then
  for f in mac_addr wifi_mac_addr wifi_mac; do
    if [ -f "/sys/firmware/devicetree/base/idme/${f}/value" ]; then
      WIFI_MAC="$(parse_idme_mac "/sys/firmware/devicetree/base/idme/${f}/value" || true)"
      [ -n "$WIFI_MAC" ] && break
    fi
  done
  if [ -f "/sys/firmware/devicetree/base/idme/bt_mac_addr/value" ]; then
    BT_MAC="$(parse_idme_mac "/sys/firmware/devicetree/base/idme/bt_mac_addr/value" || true)"
  fi
  # Restrict world-readable factory identifiers/secrets in sysfs DT
  chmod -R go-rwx /sys/firmware/devicetree/base/idme 2>/dev/null || true
fi
chmod go-rwx /sys/firmware/devicetree/base/chosen/bootargs 2>/dev/null || true

# Start D-Bus + BlueZ (program factory BT BDADDR before starting bluetoothd -E)
mkdir -p /run/dbus
if [ -x /usr/bin/dbus-daemon ]; then
  dbus-uuidgen --ensure=/etc/machine-id 2>/dev/null || true
  dbus-daemon --system --fork >/var/log/dbus.log 2>&1 || true
fi
if [ -x /usr/lib/bluetooth/bluetoothd ]; then
  /usr/lib/bluetooth/bluetoothd -E >/var/log/bluetoothd.log 2>&1 &
  if [ -n "$BT_MAC" ] && [ -x /usr/bin/btmgmt ]; then
    (
      # Wait for bluetoothd to bring hci0 up and finish initial HCI_AUTO_OFF setup
      for _ in $(seq 1 50); do
        btmgmt info 2>/dev/null | grep -q 'current settings:.*powered' && break
        usleep 200000
      done
      if btmgmt info 2>/dev/null | grep -q 'hci0:'; then
        {
          btmgmt --index 0 power off || true
          btmgmt --index 0 public-addr "$BT_MAC" || true
          for _ in $(seq 1 30); do
            btmgmt info 2>/dev/null | grep -q 'hci0:' && break
            usleep 200000
          done
          btmgmt --index 0 power on || true
          btmgmt --index 0 info || true
        } >>/var/log/bluetoothd.log 2>&1
      fi
      if [ -x /usr/bin/bluealsad ] && ! pidof bluealsad >/dev/null 2>&1; then
        /usr/bin/bluealsad -p a2dp-source -p a2dp-sink >/var/log/bluealsa.log 2>&1 &
      fi
    ) &
  elif [ -x /usr/bin/bluealsad ]; then
    (
      sleep 2
      /usr/bin/bluealsad -p a2dp-source -p a2dp-sink >/var/log/bluealsa.log 2>&1 &
    ) &
  fi
fi

# Start key-only Dropbear SSH immediately (reusing host key copied from /data if present)
if [ -x /usr/sbin/dropbear ]; then
  (
    [ -f /etc/dropbear/dropbear_ed25519_host_key ] || dropbearkey -t ed25519 -f /etc/dropbear/dropbear_ed25519_host_key >/dev/null 2>&1
    dropbear -s -g -R -p 22 -P /run/dropbear.pid 2>/var/log/dropbear.log || true
  ) &
fi

# Bring up Wi-Fi (with factory MAC from idme if present) + DHCP + NTP in background
(
  for _ in $(seq 1 40); do
    [ -d /sys/class/net/wlan0 ] && break
    usleep 200000
  done

  if [ -d /sys/class/net/wlan0 ]; then
    if [ -n "$WIFI_MAC" ]; then
      ip link set wlan0 down 2>/dev/null || true
      ip link set dev wlan0 address "$WIFI_MAC" 2>/dev/null || true
    fi
    ip link set wlan0 up 2>/dev/null || true
    iw dev wlan0 set power_save off 2>/dev/null || true
    if [ -f /etc/wpa_supplicant/wpa_supplicant.conf ]; then
      wpa_supplicant -B -i wlan0 -D nl80211 -c /etc/wpa_supplicant/wpa_supplicant.conf >/var/log/wpa.log 2>&1 || true
      udhcpc -i wlan0 -s /usr/share/udhcpc/default.script -b -t 10 -p /run/udhcpc.pid >/var/log/udhcpc.log 2>&1 &
    fi
  fi

  for _ in $(seq 1 30); do
    ip route | grep -q '^default' && break
    sleep 1
  done
  if ip route | grep -q '^default'; then
    ntpd -q -n -p pool.ntp.org >/dev/null 2>&1 &
  fi
) &

# Supervise echo-micd (unified UL9 capture + in-process FlushLock v2 + raw/clean rings) when bundled
# Touch /run/echo-mic/hold to pause auto-respawn during hardware debugging.
if [ -x /usr/local/bin/echo-micd ]; then
  mkdir -p /run/echo-mic
  (
    while true; do
      while [ -e /run/echo-mic/hold ]; do sleep 2; done
      MIC_ARGS=""
      if [ -x /usr/local/bin/echod ]; then
        MIC_ARGS="--start-muted"
      fi
      # shellcheck disable=SC2086
      /usr/local/bin/echo-micd ${MIC_ARGS} >> /var/log/echo-micd.log 2>&1 || true
      [ -e /run/echo-mic/hold ] || sleep 2
    done
  ) &
fi

# Supervise 64-bit echod when bundled in /usr/local/bin/echod
# Touch /run/techo5/hold to pause auto-respawn during audio/hardware debugging.
if [ -x /usr/local/bin/echod ]; then
  (
    if [ -x /usr/local/bin/echo-micd ] && [ ! -e /run/echo-mic/hold ]; then
      for _ in $(seq 1 30); do
        [ -S /run/echo-mic/ctl.sock ] && break
        usleep 100000
      done
    fi
    if [ -f /etc/wpa_supplicant/wpa_supplicant.conf ]; then
      for _ in $(seq 1 30); do
        ip -4 addr show wlan0 2>/dev/null | grep -q 'inet ' && break
        sleep 1
      done
    fi
    if [ -x /usr/bin/bluealsad ]; then
      for _ in $(seq 1 35); do
        pidof bluealsad >/dev/null 2>&1 && break
        usleep 200000
      done
    fi
    while true; do
      while [ -e /run/techo5/hold ]; do sleep 2; done
      if [ -w /data ] && mkdir -p /data/techo5-linux 2>/dev/null; then
        LOG=/data/techo5-linux/echod.log
      else
        LOG=/var/log/echod.log
      fi
      if [ -f "$LOG" ] && [ "$(stat -c %s "$LOG" 2>/dev/null || echo 0)" -gt 5000000 ]; then
        mv -f "$LOG" "${LOG}.1" 2>/dev/null || true
      fi
      [ -e "$LOG" ] || (umask 077; : > "$LOG")
      chmod 600 "$LOG" "${LOG}.1" 2>/dev/null || true
      echo "cannoli-init: starting echod at $(date)" >> "$LOG"
      /usr/local/bin/echod run >> "$LOG" 2>&1 || true
      [ -e /run/techo5/hold ] || sleep 2
    done
  ) &
fi

# Wait briefly for USB CDC-ACM gadget console
for _ in $(seq 1 20); do
  [ -c /dev/ttyGS0 ] && break
  usleep 100000
done

# Run console shell loop in background so PID 1 stays in `wait` and handles TERM/USR1/USR2 immediately
if [ -c /dev/ttyGS0 ]; then
  echo "[cannoli64] Alpine $(cat /etc/alpine-release) aarch64 (flash system_a) ready on /dev/ttyGS0!" > /dev/kmsg
  (
    while true; do
      setsid sh -c 'exec /bin/bash -l </dev/ttyGS0 >/dev/ttyGS0 2>&1'
      sleep 0.5
    done
  ) &
else
  (
    while true; do
      /bin/bash -l
      sleep 0.5
    done
  ) &
fi

while true; do
  wait
done
STAGE2
chmod 0755 "${ROOTFS_DIR}/sbin/cannoli-init"

# Link /etc/localtime and /etc/timezone to userdata so system tools and echod share one timezone
ln -sfn /data/misc/echolocal/localtime "${ROOTFS_DIR}/etc/localtime"
ln -sfn /data/misc/echolocal/timezone "${ROOTFS_DIR}/etc/timezone"

echo "[flash] Building zstd SquashFS ${SQFS_OUT}..."
rm -f "${SQFS_OUT}"
mksquashfs "${ROOTFS_DIR}" "${SQFS_OUT}" -comp zstd -Xcompression-level 19 -b 262144 -no-exports -all-root -noappend
ls -lh "${SQFS_OUT}"

# Verify packed SquashFS contains no baked-in credentials or host keys
if unsquashfs -l "${SQFS_OUT}" | grep -Eq '(/authorized_keys|/etc/wpa_supplicant/wpa_supplicant\.conf|/dropbear_.*_host_key)$'; then
  echo "ERROR: ${SQFS_OUT} contains baked-in credentials or host keys!" >&2
  exit 1
fi
echo "[flash] SquashFS secret-free check passed."

SQFS_BYTES="$(stat -c '%s' "${SQFS_OUT}")"
MAX_SYSA_BYTES=$((508 * 258048))
if [ "${SQFS_BYTES}" -gt "${MAX_SYSA_BYTES}" ]; then
  echo "ERROR: ${SQFS_OUT} (${SQFS_BYTES} B) exceeds system_a (${MAX_SYSA_BYTES} B)!" >&2
  exit 1
fi

echo "[flash] Assembling minimal boot_a switch_root initramfs..."
rm -rf "${INITRD_DIR}"
mkdir -p "${INITRD_DIR}"/{bin,sbin,lib,usr/sbin,proc,sys,dev,run,tmp,mnt/lower,mnt/overlay,mnt/data,newroot}
chmod 1777 "${INITRD_DIR}/tmp"

# Copy musl dynamic linker + libc + busybox + ubiattach/ubiblock from Alpine rootfs
cp -a "${ROOTFS_DIR}"/lib/ld-musl-aarch64.so.1 "${INITRD_DIR}/lib/"
cp -a "${ROOTFS_DIR}"/lib/libc.musl-aarch64.so.1 "${INITRD_DIR}/lib/" 2>/dev/null || true
cp -a "${ROOTFS_DIR}"/bin/busybox "${INITRD_DIR}/bin/busybox"
cp -a "${ROOTFS_DIR}"/usr/sbin/ubiattach "${INITRD_DIR}/usr/sbin/ubiattach"
cp -a "${ROOTFS_DIR}"/usr/sbin/ubiblock "${INITRD_DIR}/usr/sbin/ubiblock"
cp -a "${ROOTFS_DIR}"/usr/sbin/ubiupdatevol "${INITRD_DIR}/usr/sbin/ubiupdatevol"
REBOOT_BL_SRC="${REBOOT_BL_SRC:-${SCRIPT_DIR}/reboot-bootloader-arm64.S}"
if [ ! -f "${REBOOT_BL_BIN}" ] && [ -f "${REBOOT_BL_SRC}" ]; then
  echo "[flash] Compiling ${REBOOT_BL_BIN} from ${REBOOT_BL_SRC}..."
  mkdir -p "$(dirname "${REBOOT_BL_BIN}")"
  aarch64-linux-gnu-gcc -nostdlib -static -s -o "${REBOOT_BL_BIN}" "${REBOOT_BL_SRC}"
fi
if [ -f "${REBOOT_BL_BIN}" ]; then
  install -m 0755 "${REBOOT_BL_BIN}" "${INITRD_DIR}/sbin/reboot-bootloader"
else
  echo "[flash] WARNING: ${REBOOT_BL_BIN} not found (rescue shell will not have /sbin/reboot-bootloader)" >&2
fi

# Include Wi-Fi/BT firmware needed by built-in mt7663s/btmtksdio during early SDIO probe
# (which runs at ~0.9s before stage-1 ubiattach + switch_root finishes at ~1.7s)
if [ -d "${ROOTFS_DIR}/lib/firmware/mediatek" ]; then
  mkdir -p "${INITRD_DIR}/lib/firmware/mediatek"
  for fw in mt7663pr2h.bin mt7663_n9_v3.bin; do
    [ -f "${ROOTFS_DIR}/lib/firmware/mediatek/${fw}" ] && \
      cp -a "${ROOTFS_DIR}/lib/firmware/mediatek/${fw}" "${INITRD_DIR}/lib/firmware/mediatek/"
  done
fi
for reg in regulatory.db regulatory.db.p7s; do
  if [ -f "${ROOTFS_DIR}/lib/firmware/${reg}" ]; then
    mkdir -p "${INITRD_DIR}/lib/firmware"
    cp -a "${ROOTFS_DIR}/lib/firmware/${reg}" "${INITRD_DIR}/lib/firmware/"
  fi
done

# Verify stage-1 ELF binaries have no missing shared library dependencies outside musl
command -v readelf >/dev/null 2>&1 || { echo "ERROR: readelf not found!" >&2; exit 1; }
for bin in "${INITRD_DIR}/bin/busybox" "${INITRD_DIR}/usr/sbin/ubiattach" "${INITRD_DIR}/usr/sbin/ubiblock" "${INITRD_DIR}/usr/sbin/ubiupdatevol"; do
  BAD_LIBS="$(readelf -d "$bin" | awk '/NEEDED/{print $5}' | grep -v 'libc\.musl-aarch64\.so\.1' || true)"
  if [ -n "$BAD_LIBS" ]; then
    echo "ERROR: $bin requires extra shared libraries not in initramfs: $BAD_LIBS" >&2
    exit 1
  fi
done
echo "[flash] Stage-1 ELF NEEDED check passed (musl only)."

for app in sh ash mount umount mkdir cp cat grep awk sed tr cut head ls sleep usleep chmod chown rm mv ln echo dd base64 sha256sum stat sync stty wc mktemp printf; do
  ln -s /bin/busybox "${INITRD_DIR}/bin/${app}"
done
for app in switch_root watchdog reboot; do
  ln -s /bin/busybox "${INITRD_DIR}/sbin/${app}"
done

cat > "${INITRD_DIR}/init" << 'STAGE1'
#!/bin/sh
export PATH=/usr/sbin:/sbin:/bin

mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t devtmpfs devtmpfs /dev 2>/dev/null || true

if [ -c /dev/watchdog ]; then
  watchdog -T 30 -t 10 /dev/watchdog &
fi

rescue_shell() {
  # Release any partial root mounts/ubiblock so USB installer can update system_a/system_b cleanly
  umount /newroot/data 2>/dev/null || true
  umount /newroot 2>/dev/null || true
  umount /mnt/overlay 2>/dev/null || true
  umount /mnt/lower 2>/dev/null || true
  if [ -n "${ROOT_VOL:-}" ] && [ -e "/dev/ubiblock${ROOT_VOL#ubi}" ]; then
    ubiblock --remove "/dev/${ROOT_VOL}" >/dev/kmsg 2>&1 || true
  fi
  echo "[boot_a] $1 -- dropping to rescue shell on /dev/ttyGS0 (use 'reboot -f' or '/sbin/reboot-bootloader')" > /dev/kmsg
  for _ in 1 2 3 4 5 6 7 8 9 10; do
    [ -c /dev/ttyGS0 ] && break
    usleep 200000
  done
  while true; do
    if [ -c /dev/ttyGS0 ]; then
      /bin/sh </dev/ttyGS0 >/dev/ttyGS0 2>&1
    else
      /bin/sh
    fi
    sleep 1
  done
}

# Find MTD index for "ubi0" by name
UBI_MTD="$(awk -F: '/"ubi0"/{gsub(/^mtd/,"",$1); print $1; exit}' /proc/mtd)"
[ -n "$UBI_MTD" ] || rescue_shell "ERROR: mtd partition 'ubi0' not found"

# Attach ubi0 (subpage_sft=1 automatically uses vid_hdr_offs=2048)
if [ ! -d /sys/class/ubi/ubi0 ]; then
  ubiattach -d 0 -m "$UBI_MTD" >/dev/kmsg 2>&1 || rescue_shell "ERROR: ubiattach -d 0 -m $UBI_MTD failed"
fi

# Explicit USB installer / rescue request via DTB /chosen/echo64,install-mode (untouched by U-Boot fdt_chosen and CONFIG_CMDLINE_FORCE)
if [ -r /sys/firmware/devicetree/base/chosen/echo64,install-mode ]; then
  _im="$(tr -d '\0' < /sys/firmware/devicetree/base/chosen/echo64,install-mode 2>/dev/null || true)"
  if [ -n "$_im" ]; then
    rescue_shell "echo64 USB installer mode"
  fi
fi

# Determine active slot suffix (_a or _b) from U-Boot's chosen/bootargs (default _a)
SLOT_SUFFIX="_a"
if [ -r /sys/firmware/devicetree/base/chosen/bootargs ]; then
  _s="$(tr '\0' '\n' < /sys/firmware/devicetree/base/chosen/bootargs | tr ' ' '\n' | sed -n 's/^androidboot\.slot_suffix=//p' | head -n 1)"
  case "$_s" in
    _a|_b) SLOT_SUFFIX="$_s" ;;
  esac
fi

# Resolve system_<slot> volume ID by name
ROOT_VOL_NAME="system${SLOT_SUFFIX}"
ROOT_VOL=""
for v in /sys/class/ubi/ubi0/ubi0_*; do
  [ -f "$v/name" ] || continue
  if [ "$(cat "$v/name")" = "$ROOT_VOL_NAME" ]; then
    ROOT_VOL="${v##*/}"
    break
  fi
done
[ -n "$ROOT_VOL" ] || rescue_shell "UBI volume '$ROOT_VOL_NAME' not found"

# Create ubiblock device for SquashFS if not already created
UBIBLK="ubiblock${ROOT_VOL#ubi}"
if [ ! -b "/dev/${UBIBLK}" ]; then
  ubiblock --create "/dev/${ROOT_VOL}" >/dev/kmsg 2>&1 || rescue_shell "ubiblock --create /dev/${ROOT_VOL} failed"
  for _ in 1 2 3 4 5 6 7 8 9 10; do
    [ -b "/dev/${UBIBLK}" ] && break
    usleep 100000
  done
fi
[ -b "/dev/${UBIBLK}" ] || rescue_shell "/dev/${UBIBLK} did not appear"

# Mount SquashFS RO + RAM tmpfs overlayfs
mount -t squashfs -o ro "/dev/${UBIBLK}" /mnt/lower || rescue_shell "squashfs mount failed"
mount -t tmpfs -o mode=0755 tmpfs /mnt/overlay || rescue_shell "tmpfs overlay mount failed"
mkdir -p /mnt/overlay/upper /mnt/overlay/work
mount -t overlay overlay -o lowerdir=/mnt/lower,upperdir=/mnt/overlay/upper,workdir=/mnt/overlay/work /newroot || rescue_shell "overlayfs mount failed"

# Verify stage-2 init exists before moving /proc /sys /dev
STAGE2_INIT="/sbin/echo64-init"
[ -x "/newroot${STAGE2_INIT}" ] || STAGE2_INIT="/sbin/cannoli-init"
[ -x "/newroot${STAGE2_INIT}" ] || rescue_shell "/newroot/sbin/echo64-init missing or not executable"

# Mount userdata at /newroot/data (RW when ubi0 is writable, with RO fallback)
mkdir -p /newroot/data
echo "$SLOT_SUFFIX" > /newroot/etc/echo64-slot
ln -sfn echo64-slot /newroot/etc/cannoli-slot
DATA_MODE="rw,noatime"
[ "$(cat /sys/class/ubi/ubi0/ro_mode 2>/dev/null || echo 1)" = "1" ] && DATA_MODE="ro"
if mount -t ubifs -o "$DATA_MODE" ubi0:userdata /newroot/data >/dev/kmsg 2>&1 || \
   mount -t ubifs -o ro ubi0:userdata /newroot/data >/dev/kmsg 2>&1; then
  mkdir -p /newroot/etc/wpa_supplicant /newroot/root/.ssh /newroot/etc/dropbear
  chmod 0700 /newroot/root/.ssh
  if [ -f /newroot/data/techo5-linux/wpa_supplicant.conf ]; then
    cp /newroot/data/techo5-linux/wpa_supplicant.conf /newroot/etc/wpa_supplicant/wpa_supplicant.conf
    chmod 0600 /newroot/etc/wpa_supplicant/wpa_supplicant.conf
  fi
  for k in /newroot/data/cannoli64/authorized_keys /newroot/data/techo5-linux/authorized_keys /newroot/data/misc/echolocal/ssh/authorized_keys; do
    if [ -f "$k" ]; then
      cp "$k" /newroot/root/.ssh/authorized_keys
      chmod 0600 /newroot/root/.ssh/authorized_keys
      break
    fi
  done
  if [ -f /newroot/data/techo5-linux/dropbear/dropbear_ed25519_host_key ]; then
    cp /newroot/data/techo5-linux/dropbear/dropbear_ed25519_host_key /newroot/etc/dropbear/dropbear_ed25519_host_key
    chmod 0600 /newroot/etc/dropbear/dropbear_ed25519_host_key
  fi
  # Seed default UTC timezone files and BlueZ storage dir on fresh userdata when mounted writable
  if [ "$DATA_MODE" != "ro" ] && [ -w /newroot/data ]; then
    mkdir -p /newroot/data/misc/echolocal 2>/dev/null || true
    mkdir -p -m 0700 /newroot/data/techo5-linux/bluetooth/bluez /newroot/data/techo5-linux/bluetooth/bluealsa 2>/dev/null || true
    if [ ! -f /newroot/data/misc/echolocal/localtime ] && [ -f /newroot/usr/share/zoneinfo/UTC ]; then
      cp /newroot/usr/share/zoneinfo/UTC /newroot/data/misc/echolocal/localtime 2>/dev/null || true
    fi
    if [ ! -f /newroot/data/misc/echolocal/timezone ]; then
      echo "UTC" > /newroot/data/misc/echolocal/timezone 2>/dev/null || true
    fi
  fi
fi

# Move pseudo-filesystems and switch_root into Alpine 3.25
mount --move /proc /newroot/proc 2>/dev/null || umount /proc
mount --move /sys /newroot/sys 2>/dev/null || umount /sys
mount --move /dev /newroot/dev 2>/dev/null || umount /dev

exec switch_root /newroot "$STAGE2_INIT"
STAGE1
chmod 0755 "${INITRD_DIR}/init"

(
  cd "${INITRD_DIR}"
  find . -print0 | cpio --null --create --format=newc --owner=0:0 2>/dev/null | zstd -f -19 -T0 -o "${INITRD_OUT}"
)
ls -lh "${INITRD_OUT}"

# Pre-flight + FIT packaging (required unless SKIP_FIT=1 is explicitly set)
if [ "${SKIP_FIT:-0}" = "1" ]; then
  echo "[flash] SKIP_FIT=1 set; skipping FIT packaging."
  exit 0
fi
for req in "${KERNEL_IMG}" "${DTB_IMG}" "${ITS_FILE}" "${KCONFIG_FILE}"; do
  if [ ! -f "${req}" ]; then
    echo "ERROR: required FIT input missing: ${req} (build kernel+DTB first, or set SKIP_FIT=1)" >&2
    exit 1
  fi
done
echo "[flash] Running pre-flight checks before mkimage..."
for cfg in CONFIG_MTD_UBI_BLOCK=y CONFIG_SQUASHFS_ZSTD=y CONFIG_ARM_MEDIATEK_CPUFREQ_HW=y CONFIG_MTK_SOC_THERMAL=y; do
  grep -q "^${cfg}$" "${KCONFIG_FILE}" || { echo "ERROR: ${cfg} missing in ${KCONFIG_FILE}!" >&2; exit 1; }
done
command -v dtc >/dev/null 2>&1 || { echo "ERROR: dtc not found for DTB pre-flight check!" >&2; exit 1; }
DTB_DTS="$(dtc -I dtb -O dts "${DTB_IMG}" 2>/dev/null)"
printf '%s\n' "${DTB_DTS}" | grep -q 'label = "ubi0";' || { echo "ERROR: ${DTB_IMG} does not contain fixed-partition 'ubi0'!" >&2; exit 1; }
# Safety invariant: BL2/reserve MTD partitions (everything except ubi0) MUST remain read-only,
# and ubi0 must start at 0x340000 (past mtd0..mtd6) and end at 0x1fe00000 (before tail BBT).
printf '%s\n' "${DTB_DTS}" | grep -q 'reg = <0x340000 0x1fac0000>;' || {
  echo "ERROR: ${DTB_IMG} ubi0 reg != <0x340000 0x1fac0000>!" >&2
  exit 1
}
RW_PARTS="$(printf '%s\n' "${DTB_DTS}" | awk '
  /partition@/ { in_part=1; has_ro=0; is_ubi=0; name=$1 }
  in_part && /read-only;/ { has_ro=1 }
  in_part && /label = "ubi0";/ { is_ubi=1 }
  in_part && /\};/ { if (!has_ro && !is_ubi) print name; in_part=0 }
')"
if [ -n "${RW_PARTS}" ]; then
  echo "ERROR: ${DTB_IMG} has writable non-ubi0 MTD partition(s): ${RW_PARTS}" >&2
  exit 1
fi
echo "[flash] DTB pre-flight check passed (ubi0 present, all BL2/reserve partitions read-only)."
mkimage -f "${ITS_FILE}" "${FIT_OUT}"
FIT_BYTES="$(stat -c '%s' "${FIT_OUT}")"
MAX_BOOTA_BYTES=$((0xD0B000))
echo "[flash] ${FIT_OUT}: ${FIT_BYTES} bytes (limit: ${MAX_BOOTA_BYTES} bytes = 13.04 MiB)"
if [ "${FIT_BYTES}" -gt "${MAX_BOOTA_BYTES}" ]; then
  echo "ERROR: ${FIT_OUT} (${FIT_BYTES} B) exceeds boot_a limit (${MAX_BOOTA_BYTES} B)!" >&2
  exit 1
fi
echo "[flash] Pre-flight & FIT packaging PASSED!"
