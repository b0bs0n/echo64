#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# echo64 stage-1 initramfs /init: attach ubi0, mount active system_<slot> SquashFS +
# tmpfs overlayfs + userdata (/data), copy per-unit credentials into RAM overlay, and
# switch_root to /sbin/echo64-init (with /sbin/cannoli-init compatibility fallback).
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
