#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# echo64 stage-1 initramfs /init: supports UBI (MT8519) and eMMC A/B (MT8163),
# mounts active SquashFS + tmpfs overlayfs + userdata (/data), copies per-unit
# credentials into RAM overlay, and switch_root to /sbin/echo64-init.
export PATH=/usr/sbin:/sbin:/bin

mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t devtmpfs devtmpfs /dev 2>/dev/null || true

if [ -c /dev/watchdog ]; then
  watchdog -T 30 -t 10 /dev/watchdog &
fi

LOOP_DEV=""

rescue_shell() {
  # Release any partial root mounts/ubiblock/loop so USB installer can update storage cleanly
  umount /newroot/data 2>/dev/null || true
  mount --move /newroot/store /mnt/store 2>/dev/null || true
  umount /newroot 2>/dev/null || true
  umount /mnt/overlay 2>/dev/null || true
  umount -d /mnt/lower 2>/dev/null || umount /mnt/lower 2>/dev/null || true
  if [ -n "${LOOP_DEV:-}" ]; then
    losetup -d "$LOOP_DEV" 2>/dev/null || true
    LOOP_DEV=""
  fi
  umount /newroot/store 2>/dev/null || true
  umount /mnt/store 2>/dev/null || true
  if [ -n "${ROOT_VOL:-}" ] && [ -e "/dev/ubiblock${ROOT_VOL#ubi}" ]; then
    ubiblock --remove "/dev/${ROOT_VOL}" >/dev/kmsg 2>&1 || true
  fi
  echo "[boot_a] $1 -- dropping to rescue shell on /dev/ttyGS0 (use 'reboot -f' or '/sbin/reboot-bootloader')" > /dev/kmsg
  for _ in 1 2 3 4 5; do
    [ -c /dev/ttyGS0 ] && break
    usleep 200000
  done
  if [ ! -c /dev/ttyGS0 ]; then
    mount -t configfs none /sys/kernel/config 2>/dev/null || true
    _g=/sys/kernel/config/usb_gadget/echo64
    if mkdir -p "$_g/functions/acm.usb0" "$_g/configs/c.1/strings/0x409" "$_g/strings/0x409" 2>/dev/null; then
      echo 0x0525 > "$_g/idVendor" 2>/dev/null || true
      echo 0xa4a7 > "$_g/idProduct" 2>/dev/null || true
      echo "echo64" > "$_g/strings/0x409/manufacturer" 2>/dev/null || true
      echo "echo64 rescue" > "$_g/strings/0x409/product" 2>/dev/null || true
      echo "acm" > "$_g/configs/c.1/strings/0x409/configuration" 2>/dev/null || true
      ln -sf "$_g/functions/acm.usb0" "$_g/configs/c.1/" 2>/dev/null || true
      _udc="$(ls /sys/class/udc 2>/dev/null | head -n 1 || true)"
      [ -n "$_udc" ] && echo "$_udc" > "$_g/UDC" 2>/dev/null || true
    fi
    for _ in 1 2 3 4 5; do
      [ -c /dev/ttyGS0 ] && break
      usleep 200000
    done
  fi
  while true; do
    if [ -c /dev/ttyGS0 ]; then
      /bin/sh </dev/ttyGS0 >/dev/ttyGS0 2>&1
    else
      /bin/sh
    fi
    sleep 1
  done
}

check_install_mode() {
  # Explicit USB installer / rescue request via DTB /chosen/echo64,install-mode or cmdline echo64.install=1
  if [ -r /sys/firmware/devicetree/base/chosen/echo64,install-mode ]; then
    _im="$(tr -d '\0' < /sys/firmware/devicetree/base/chosen/echo64,install-mode 2>/dev/null || true)"
    if [ -n "$_im" ]; then
      rescue_shell "echo64 USB installer mode"
    fi
  fi
  if [ -r /proc/cmdline ]; then
    case " $(cat /proc/cmdline 2>/dev/null || true) " in
      *" echo64.install=1 "*)
        rescue_shell "echo64 USB installer mode"
        ;;
    esac
  fi
}

DATA_MODE="rw,noatime"
DATA_MOUNTED=0
SLOT_SUFFIX="_a"

# Find MTD index for "ubi0" by name (absent on eMMC boards)
UBI_MTD="$(awk -F: '/"ubi0"/{gsub(/^mtd/,"",$1); print $1; exit}' /proc/mtd 2>/dev/null || true)"

if [ -n "$UBI_MTD" ]; then
  # --- UBI (NAND) Backend ---

  # Attach ubi0 (subpage_sft=1 automatically uses vid_hdr_offs=2048)
  if [ ! -d /sys/class/ubi/ubi0 ]; then
    ubiattach -d 0 -m "$UBI_MTD" >/dev/kmsg 2>&1 || rescue_shell "ERROR: ubiattach -d 0 -m $UBI_MTD failed"
  fi

  # Explicit USB installer / rescue request (untouched by U-Boot fdt_chosen and CONFIG_CMDLINE_FORCE)
  check_install_mode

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
  [ -x /newroot/sbin/echo64-init ] || rescue_shell "/newroot/sbin/echo64-init missing or not executable"

  # Mount userdata at /newroot/data (RW when ubi0 is writable, with RO fallback)
  mkdir -p /newroot/data
  echo "$SLOT_SUFFIX" > /newroot/etc/echo64-slot
  DATA_MODE="rw,noatime"
  [ "$(cat /sys/class/ubi/ubi0/ro_mode 2>/dev/null || echo 1)" = "1" ] && DATA_MODE="ro"
  if mount -t ubifs -o "$DATA_MODE" ubi0:userdata /newroot/data >/dev/kmsg 2>&1; then
    DATA_MOUNTED=1
  elif mount -t ubifs -o ro ubi0:userdata /newroot/data >/dev/kmsg 2>&1; then
    DATA_MODE="ro"
    DATA_MOUNTED=1
  fi
else
  # --- eMMC A/B Backend ---

  # Populate /dev/block/by-name/<PARTNAME> symlinks from sysfs uevent files
  mkdir -p /dev/block/by-name
  scan_emmc_parts() {
    for _uev in /sys/class/block/mmcblk0p*/uevent; do
      [ -f "$_uev" ] || continue
      _dev="${_uev%/uevent}"
      _dev="${_dev##*/}"
      _pn="$(sed -n 's/^PARTNAME=//p' "$_uev" | head -n 1)"
      case "$_pn" in
        ""|*/*|*..*) continue ;;
      esac
      if [ -b "/dev/$_dev" ]; then
        ln -sf "/dev/$_dev" "/dev/block/by-name/$_pn"
      fi
    done
  }

  # Wait up to 5 s for /dev/mmcblk0 and GPT by-name symlinks (system/boot)
  for _ in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20 21 22 23 24 25; do
    if [ -b /dev/mmcblk0 ]; then
      scan_emmc_parts
      if [ -b /dev/block/by-name/system ] && [ -b /dev/block/by-name/boot ]; then
        break
      fi
    fi
    usleep 200000
  done
  [ -b /dev/mmcblk0 ] && scan_emmc_parts
  if [ ! -b /dev/block/by-name/system ] && [ ! -b /dev/block/by-name/boot ]; then
    rescue_shell "ERROR: eMMC GPT partitions did not appear"
  fi

  # Check installer/rescue mode BEFORE mounting /mnt/store so eMMC stays clean
  check_install_mode

  mkdir -p /mnt/store /mnt/lower /mnt/overlay /newroot
  STORE_DEV=""
  STORE_RO=0
  STORE_IS_USERDATA=0

  # Probe RO first (never replay a journal on a stock partition lacking slots/),
  # then promote to RW only after /mnt/store/slots is confirmed.
  probe_emmc_store() {
    _sdev="$1"
    [ -b "$_sdev" ] || return 1
    if ! mount -t ext4 -o ro,noload "$_sdev" /mnt/store >/dev/kmsg 2>&1; then
      mount -t ext4 -o ro "$_sdev" /mnt/store >/dev/kmsg 2>&1 || return 1
    fi
    if [ ! -d /mnt/store/slots ]; then
      umount /mnt/store 2>/dev/null || true
      return 1
    fi
    if mount -o remount,rw,noatime /mnt/store >/dev/kmsg 2>&1; then
      STORE_RO=0
    else
      umount /mnt/store 2>/dev/null || true
      if mount -t ext4 -o rw,noatime "$_sdev" /mnt/store >/dev/kmsg 2>&1; then
        STORE_RO=0
      elif mount -t ext4 -o ro "$_sdev" /mnt/store >/dev/kmsg 2>&1; then
        STORE_RO=1
      else
        return 1
      fi
    fi
    return 0
  }

  # Standardize on by-name/system as /mnt/store; fall back to by-name/userdata if system lacks slots/
  if [ -b /dev/block/by-name/system ] && probe_emmc_store /dev/block/by-name/system; then
    STORE_DEV="/dev/block/by-name/system"
  fi
  if [ -z "$STORE_DEV" ] && [ -b /dev/block/by-name/userdata ] && probe_emmc_store /dev/block/by-name/userdata; then
    STORE_DEV="/dev/block/by-name/userdata"
    STORE_IS_USERDATA=1
  fi
  [ -n "$STORE_DEV" ] || rescue_shell "ERROR: no echo64 slots/ store found on eMMC"

  # Parse /mnt/store/slot.state without executing shell code
  ACTIVE_SLOT="a"
  PREV_SLOT="a"
  TRIAL=0
  TRIES=0
  BOOT_RESTORED=0
  BOOT_SHA=""
  if [ -f /mnt/store/slot.state ]; then
    while IFS='=' read -r _k _v || [ -n "$_k" ]; do
      case "$_k" in
        active) case "$_v" in a|b) ACTIVE_SLOT="$_v" ;; esac ;;
        prev) case "$_v" in a|b) PREV_SLOT="$_v" ;; esac ;;
        trial) case "$_v" in 0|1) TRIAL="$_v" ;; esac ;;
        tries) case "$_v" in [0-9]|[0-9][0-9]) TRIES="$_v" ;; esac ;;
        boot_restored) case "$_v" in 0|1) BOOT_RESTORED="$_v" ;; esac ;;
        boot_sha) BOOT_SHA="$_v" ;;
      esac
    done < /mnt/store/slot.state
  fi

  write_slot_state() {
    [ "$STORE_RO" = "0" ] || return 1
    if printf 'active=%s\nprev=%s\ntrial=%s\ntries=%s\nboot_restored=%s\nboot_sha=%s\n' \
      "$ACTIVE_SLOT" "$PREV_SLOT" "$TRIAL" "$TRIES" "$BOOT_RESTORED" "$BOOT_SHA" \
      > /mnt/store/slot.state.tmp \
      && sync \
      && mv -f /mnt/store/slot.state.tmp /mnt/store/slot.state \
      && sync; then
      return 0
    fi
    rm -f /mnt/store/slot.state.tmp
    return 1
  }

  # Atomic A/B trial countdown and rollback
  if [ "$TRIAL" = "1" ] && [ "$TRIES" -gt 0 ]; then
    TRIES=$((TRIES - 1))
    write_slot_state || true
  elif [ "$TRIAL" = "1" ] && [ "$TRIES" -eq 0 ]; then
    _rb_slot="$PREV_SLOT"
    _bimg="/mnt/store/slots/${_rb_slot}/boot.img"
    _bsha_file="/mnt/store/slots/${_rb_slot}/sha256"
    # Restore & SHA-256-verify by-name/boot BEFORE clearing trial=0 so power loss during dd retries cleanly
    if [ "$BOOT_RESTORED" != "1" ]; then
      [ -f "$_bimg" ] && [ -f "$_bsha_file" ] && [ -b /dev/block/by-name/boot ] || \
        rescue_shell "ERROR: rollback prerequisites missing for slot $_rb_slot"
      _exp_bsha="$(awk '$2=="boot.img" || $2=="*boot.img"{print $1; exit}' "$_bsha_file" 2>/dev/null || true)"
      _img_bsha="$(sha256sum "$_bimg" 2>/dev/null | awk '{print $1}')"
      _bsz="$(wc -c < "$_bimg" | tr -d ' ')"
      if [ -z "$_exp_bsha" ] || [ "$_img_bsha" != "$_exp_bsha" ] || [ "${_bsz:-0}" -le 0 ]; then
        rescue_shell "ERROR: rollback boot.img checksum mismatch for slot $_rb_slot"
      fi
      echo 3 > /proc/sys/vm/drop_caches 2>/dev/null || true
      _live_bsha="$(head -c "$_bsz" /dev/block/by-name/boot 2>/dev/null | sha256sum | awk '{print $1}')"
      if [ "$_live_bsha" != "$_exp_bsha" ]; then
        _rb_ok=0
        for _try in 1 2; do
          if dd if="$_bimg" of=/dev/block/by-name/boot bs=65536 >/dev/kmsg 2>&1; then
            sync
            echo 3 > /proc/sys/vm/drop_caches 2>/dev/null || true
            _rb_bsha="$(head -c "$_bsz" /dev/block/by-name/boot 2>/dev/null | sha256sum | awk '{print $1}')"
            if [ "$_rb_bsha" = "$_exp_bsha" ]; then
              _rb_ok=1
              break
            fi
          fi
        done
        [ "$_rb_ok" = "1" ] || rescue_shell "ERROR: rollback boot write/verify failed for slot $_rb_slot"
        ACTIVE_SLOT="$_rb_slot"
        TRIAL=0
        TRIES=0
        BOOT_RESTORED=1
        BOOT_SHA="$_exp_bsha"
        write_slot_state || rescue_shell "ERROR: rollback failed to persist slot.state"
        mount -o remount,ro /mnt/store 2>/dev/null || umount /mnt/store 2>/dev/null || true
        sync
        reboot -f
      fi
      BOOT_RESTORED=1
      BOOT_SHA="$_exp_bsha"
    fi
    ACTIVE_SLOT="$_rb_slot"
    TRIAL=0
    TRIES=0
    write_slot_state || rescue_shell "ERROR: rollback failed to update slot.state"
  fi

  mount_emmc_slot() {
    _sl="$1"
    _sq="/mnt/store/slots/${_sl}/system.sqfs"
    [ -f "$_sq" ] || return 1
    LOOP_DEV="$(losetup -f 2>/dev/null || true)"
    if [ -n "$LOOP_DEV" ] && losetup -r "$LOOP_DEV" "$_sq" >/dev/kmsg 2>&1; then
      if mount -t squashfs -o ro "$LOOP_DEV" /mnt/lower >/dev/kmsg 2>&1; then
        return 0
      fi
      losetup -d "$LOOP_DEV" 2>/dev/null || true
    fi
    LOOP_DEV=""
    mount -t squashfs -o ro,loop "$_sq" /mnt/lower >/dev/kmsg 2>&1
  }

  # Try active slot, fall back to alternate slot before rescue_shell
  if ! mount_emmc_slot "$ACTIVE_SLOT"; then
    _alt="b"
    [ "$ACTIVE_SLOT" = "b" ] && _alt="a"
    if mount_emmc_slot "$_alt"; then
      ACTIVE_SLOT="$_alt"
    else
      rescue_shell "ERROR: squashfs mount failed for both eMMC slots"
    fi
  fi
  SLOT_SUFFIX="_${ACTIVE_SLOT}"

  mount -t tmpfs -o mode=0755 tmpfs /mnt/overlay || rescue_shell "tmpfs overlay mount failed"
  mkdir -p /mnt/overlay/upper /mnt/overlay/work
  mount -t overlay overlay -o lowerdir=/mnt/lower,upperdir=/mnt/overlay/upper,workdir=/mnt/overlay/work /newroot || rescue_shell "overlayfs mount failed"

  [ -x /newroot/sbin/echo64-init ] || rescue_shell "/newroot/sbin/echo64-init missing or not executable"

  mkdir -p /newroot/store /newroot/data
  echo "$SLOT_SUFFIX" > /newroot/etc/echo64-slot
  mount --move /mnt/store /newroot/store >/dev/kmsg 2>&1 || rescue_shell "mount --move /mnt/store failed"

  if [ "$STORE_IS_USERDATA" = "0" ] && [ -b /dev/block/by-name/userdata ]; then
    if mount -o rw,noatime /dev/block/by-name/userdata /newroot/data >/dev/kmsg 2>&1; then
      DATA_MOUNTED=1
    elif mount -o ro /dev/block/by-name/userdata /newroot/data >/dev/kmsg 2>&1; then
      DATA_MODE="ro"
      DATA_MOUNTED=1
    fi
  fi
  if [ "$DATA_MOUNTED" = "0" ]; then
    mkdir -p /newroot/store/data 2>/dev/null || true
    if mount --bind /newroot/store/data /newroot/data >/dev/kmsg 2>&1; then
      DATA_MOUNTED=1
      [ "$STORE_RO" = "1" ] && DATA_MODE="ro"
    fi
  fi

  # Expose unit-extracted firmware (/store/fw/*) in /lib/firmware without clobbering regulatory.db
  if [ -d /newroot/store/fw ]; then
    mkdir -p /newroot/lib/firmware
    for _fw in /newroot/store/fw/*; do
      [ -e "$_fw" ] || continue
      _bn="${_fw##*/}"
      case "$_bn" in
        regulatory.db|regulatory.db.p7s|*.sha256) continue ;;
      esac
      ln -sf "/store/fw/${_bn}" "/newroot/lib/firmware/${_bn}"
    done
  fi
fi

# Seed per-unit credentials into RAM overlay from mounted /newroot/data
if [ "$DATA_MOUNTED" = "1" ]; then
  mkdir -p /newroot/etc/wpa_supplicant /newroot/root/.ssh /newroot/etc/dropbear
  chmod 0700 /newroot/root/.ssh
  if [ -f /newroot/data/techo5-linux/wpa_supplicant.conf ]; then
    chmod 0600 /newroot/data/techo5-linux/wpa_supplicant.conf 2>/dev/null || true
    ln -sf /data/techo5-linux/wpa_supplicant.conf /newroot/etc/wpa_supplicant/wpa_supplicant.conf
  fi
  for k in /newroot/data/cannoli64/authorized_keys /newroot/data/techo5-linux/authorized_keys /newroot/data/misc/echolocal/ssh/authorized_keys /newroot/data/techo5-linux/ssh/authorized_keys /newroot/data/ssh/authorized_keys; do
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

exec switch_root /newroot /sbin/echo64-init
