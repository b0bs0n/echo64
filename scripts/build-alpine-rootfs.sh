#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Build a full 64-bit Alpine Linux (aarch64) RAM rootfs for Amazon Echo Dot 5th Gen (cannoli).
#
# Runs on x86_64 Linux (e.g., inside the cannoli-linux64:24.04 container) using
# Alpine's native x86_64 apk.static with `--arch aarch64 --root ... --no-scripts` so no
# QEMU user emulation is required and /lib/apk/db/installed stays valid for live `apk add`.
#
# Optional environment variables (kept out of git):
#   ALPINE_BRANCH       (default: v3.25)
#   ALPINE_MIRROR       (default: https://dl-cdn.alpinelinux.org/alpine)
#   OUT_DIR             (default: /work/out/alpine-rootfs)
#   CPIO_OUT            (default: /work/out/initramfs-alpine.cpio.zst)
#   MT7663_FW_DIR       (default: /work/out/mt7663-fw)
#   REBOOT_BL_BIN       (default: /work/out/reboot-bootloader-arm64)
#   SSH_PUBKEY_FILE     (optional: path to authorized_keys / *.pub)
#   WPA_CONF_FILE       (optional: path to wpa_supplicant.conf)

set -euo pipefail

ALPINE_BRANCH="${ALPINE_BRANCH:-v3.25}"
ALPINE_MIRROR="${ALPINE_MIRROR:-https://dl-cdn.alpinelinux.org/alpine}"
TARGET_DEVICE="${TARGET_DEVICE:-cannoli}"
OUT_DIR="${OUT_DIR:-/work/out/alpine-rootfs}"
CPIO_OUT="${CPIO_OUT:-/work/out/initramfs-alpine.cpio.zst}"
MT7663_FW_DIR="${MT7663_FW_DIR:-/work/out/mt7663-fw}"
REBOOT_BL_BIN="${REBOOT_BL_BIN:-/work/out/reboot-bootloader-arm64}"
SSH_PUBKEY_FILE="${SSH_PUBKEY_FILE:-}"
WPA_CONF_FILE="${WPA_CONF_FILE:-}"

HOST_ARCH="$(uname -m)"
WORK_TMP="$(mktemp -d)"
trap 'rm -rf "$WORK_TMP"' EXIT

echo "[alpine] Fetching native apk-tools-static (${ALPINE_BRANCH}, ${HOST_ARCH})..."
curl -fsSL "${ALPINE_MIRROR}/${ALPINE_BRANCH}/main/${HOST_ARCH}/APKINDEX.tar.gz" -o "${WORK_TMP}/APKINDEX.tar.gz"
tar -xzf "${WORK_TMP}/APKINDEX.tar.gz" -C "${WORK_TMP}" APKINDEX
APK_VER="$(awk 'BEGIN{RS="";FS="\n"} {n="";v=""; for(i=1;i<=NF;i++){if($i=="P:apk-tools-static")n=1; if($i~/^V:/)v=substr($i,3)} if(n){print v; exit}}' "${WORK_TMP}/APKINDEX")"
echo "[alpine] apk-tools-static version: ${APK_VER}"
curl -fsSL "${ALPINE_MIRROR}/${ALPINE_BRANCH}/main/${HOST_ARCH}/apk-tools-static-${APK_VER}.apk" -o "${WORK_TMP}/apk-static.apk"
tar -xzf "${WORK_TMP}/apk-static.apk" -C "${WORK_TMP}" sbin/apk.static
APK="${WORK_TMP}/sbin/apk.static"

rm -rf "${OUT_DIR}"
mkdir -p "${OUT_DIR}/etc/apk/keys"

# Fetch official Alpine aarch64 signing keys
curl -fsSL "${ALPINE_MIRROR}/${ALPINE_BRANCH}/main/aarch64/APKINDEX.tar.gz" -o "${WORK_TMP}/APKINDEX-arm64.tar.gz"
tar -xzf "${WORK_TMP}/APKINDEX-arm64.tar.gz" -C "${WORK_TMP}" APKINDEX
KEYS_VER="$(awk 'BEGIN{RS="";FS="\n"} {n="";v=""; for(i=1;i<=NF;i++){if($i=="P:alpine-keys")n=1; if($i~/^V:/)v=substr($i,3)} if(n){print v; exit}}' "${WORK_TMP}/APKINDEX")"
curl -fsSL "${ALPINE_MIRROR}/${ALPINE_BRANCH}/main/aarch64/alpine-keys-${KEYS_VER}.apk" -o "${WORK_TMP}/alpine-keys.apk"
tar -xzf "${WORK_TMP}/alpine-keys.apk" -C "${OUT_DIR}" etc/apk/keys 2>/dev/null || true

cat > "${OUT_DIR}/etc/apk/repositories" << REPOS
${ALPINE_MIRROR}/${ALPINE_BRANCH}/main
${ALPINE_MIRROR}/${ALPINE_BRANCH}/community
REPOS

PACKAGES=(
  alpine-baselayout
  alpine-keys
  alpine-release
  apk-tools
  busybox
  busybox-binsh
  musl
  musl-utils
  tzdata
  ca-certificates-bundle
  bash
  fastfetch
  htop
  nano
  curl
  less
  file
  i2c-tools
  mtd-utils
  usbutils
  wpa_supplicant
  iw
  wireless-regdb
  iproute2-minimal
  dropbear
  dropbear-scp
  openssh-sftp-server
  dbus
  bluez
  bluez-btmgmt
  bluez-alsa
  alsa-lib
  alsa-utils
  avahi
  shairport-sync
  libconfig
  popt
  soxr
  libplist
  libsodium
  libgcrypt
  libuuid
)

echo "[alpine] Installing ${#PACKAGES[@]} Alpine ${ALPINE_BRANCH} aarch64 packages..."
"${APK}" --arch aarch64 --root "${OUT_DIR}" --initdb --no-scripts --no-cache \
  --keys-dir "${OUT_DIR}/etc/apk/keys" \
  --repositories-file "${OUT_DIR}/etc/apk/repositories" \
  add "${PACKAGES[@]}"

# Create essential busybox symlinks normally created by busybox.post-install trigger
echo "[alpine] Populating busybox applet symlinks..."
mkdir -p "${OUT_DIR}/bin" "${OUT_DIR}/sbin" "${OUT_DIR}/usr/bin" "${OUT_DIR}/usr/sbin"
for app in ash cat chgrp chmod chown cp date dd df dmesg echo false grep gunzip gzip \
           hostname kill ln login ls mkdir mknod mktemp more mount mv netstat ping ps \
           pwd rm rmdir sed sh sleep stat stty su sync tar touch true umount uname usleep vi watch zcat; do
  [ -e "${OUT_DIR}/bin/${app}" ] || [ -L "${OUT_DIR}/bin/${app}" ] || ln -s /bin/busybox "${OUT_DIR}/bin/${app}"
done
for app in arp depmod fdisk fsck getty halt hwclock ifconfig ifdown ifup init insmod \
           klogd lsmod modprobe poweroff reboot rmmod route swapoff swapon switch_root \
           sysctl syslogd udhcpc watchdog; do
  [ -e "${OUT_DIR}/sbin/${app}" ] || [ -L "${OUT_DIR}/sbin/${app}" ] || ln -s /bin/busybox "${OUT_DIR}/sbin/${app}"
done
for app in awk basename clear cmp cttyhack cut dirname du env expr find free head hexdump id \
           killall logger md5sum mkfifo nproc ntpd od printf readlink realpath reset seq setsid \
           sha256sum sort strings tail tee test time top tr tty uniq uptime wc wget which xargs yes; do
  [ -e "${OUT_DIR}/usr/bin/${app}" ] || [ -L "${OUT_DIR}/usr/bin/${app}" ] || ln -s /bin/busybox "${OUT_DIR}/usr/bin/${app}"
done
for app in chroot crond; do
  [ -e "${OUT_DIR}/usr/sbin/${app}" ] || [ -L "${OUT_DIR}/usr/sbin/${app}" ] || ln -s /bin/busybox "${OUT_DIR}/usr/sbin/${app}"
done

# Ensure required runtime directories exist
mkdir -p "${OUT_DIR}"/{dev,proc,sys,run,tmp,root/.ssh,var/log,var/empty,var/lib,var/run/dbus,vendor/etc,etc/bluetooth,etc/dropbear,etc/wpa_supplicant,lib/firmware/mediatek,usr/local/bin,usr/share/udhcpc}
chmod 1777 "${OUT_DIR}/tmp"
chmod 700 "${OUT_DIR}/root/.ssh"

# Share speaker tuning, volume curves, BlueZ pairings, and bluez-alsa state from userdata when present
ln -sfn /data/techo5-store "${OUT_DIR}/store"
ln -sfn /data/techo5-store/techo5/audio-algorithms "${OUT_DIR}/vendor/etc/audio-algorithms"
rm -rf "${OUT_DIR}/var/lib/bluetooth" "${OUT_DIR}/var/lib/bluealsa" "${OUT_DIR}/usr/var/lib/bluealsa"
mkdir -p "${OUT_DIR}/usr/var/lib"
ln -sfn /data/techo5-linux/bluetooth/bluez "${OUT_DIR}/var/lib/bluetooth"
ln -sfn /data/techo5-linux/bluetooth/bluealsa "${OUT_DIR}/var/lib/bluealsa"
ln -sfn /data/techo5-linux/bluetooth/bluealsa "${OUT_DIR}/usr/var/lib/bluealsa"

# Advertise Audio/Video Loudspeaker class (0x000414) in BlueZ
if [ -f "${OUT_DIR}/etc/bluetooth/main.conf" ]; then
  sed -i 's/^#Class = .*/Class = 0x000414/' "${OUT_DIR}/etc/bluetooth/main.conf"
fi

# Copy AirPlay 2 binaries (shairport-sync + nqptp) if built via scripts/build-airplay2.sh
AIRPLAY2_DIR="${AIRPLAY2_DIR:-/work/out/airplay2}"
for bin in techo5-shairport-sync techo5-nqptp; do
  if [ -f "${AIRPLAY2_DIR}/${bin}" ]; then
    install -m 0755 "${AIRPLAY2_DIR}/${bin}" "${OUT_DIR}/usr/local/bin/${bin}"
  else
    echo "[alpine] WARNING: ${AIRPLAY2_DIR}/${bin} not found (run scripts/build-airplay2.sh to bundle AirPlay 2)" >&2
  fi
done

# Copy 64-bit echod binary if staged
ECHOD_BIN="${ECHOD_BIN:-/work/out/echod}"
if [ -f "${ECHOD_BIN}" ]; then
  install -m 0755 "${ECHOD_BIN}" "${OUT_DIR}/usr/local/bin/echod"
else
  echo "[alpine] WARNING: ${ECHOD_BIN} not found (image will boot without echod)" >&2
fi

# Copy echo64 userspace ALSA extplug playback DSP bundle if built via scripts/build-dsp.sh
DSP_DIR="${DSP_DIR:-/work/out/dsp}"
DSP_SO="libasound_module_pcm_${TARGET_DEVICE}_dsp.so"
DSP_CONF="asound.${TARGET_DEVICE}.conf"
if [ -f "${DSP_DIR}/${DSP_SO}" ]; then
  mkdir -p "${OUT_DIR}/usr/lib/alsa-lib"
  install -m 0755 "${DSP_DIR}/${DSP_SO}" "${OUT_DIR}/usr/lib/alsa-lib/${DSP_SO}"
  install -m 0755 "${DSP_DIR}/echo-dsp-ctl" "${OUT_DIR}/usr/local/bin/echo-dsp-ctl"
  install -m 0755 "${DSP_DIR}/echo-dsp-play" "${OUT_DIR}/usr/local/bin/echo-dsp-play"
  install -m 0644 "${DSP_DIR}/${DSP_CONF}" "${OUT_DIR}/etc/asound.conf"
  if [ -f "${DSP_DIR}/libasound_module_rate_speexrate.so" ]; then
    install -m 0755 "${DSP_DIR}/libasound_module_rate_speexrate.so" "${OUT_DIR}/usr/lib/alsa-lib/libasound_module_rate_speexrate.so"
    ln -sf libasound_module_rate_speexrate.so "${OUT_DIR}/usr/lib/alsa-lib/libasound_module_rate_speexrate_medium.so"
    ln -sf libasound_module_rate_speexrate.so "${OUT_DIR}/usr/lib/alsa-lib/libasound_module_rate_speexrate_best.so"
  fi
else
  echo "[alpine] WARNING: ${DSP_DIR}/${DSP_SO} not found (run scripts/build-dsp.sh ${TARGET_DEVICE} to bundle playback DSP)" >&2
fi

# Copy echo64 unified mic capture bundle if built via scripts/build-mic.sh
MIC_DIR="${MIC_DIR:-/work/out/mic}"
MIC_SO="libasound_module_pcm_echo_mic.so"
MIC_CONF="asound.${TARGET_DEVICE}.mic.conf"
if [ -f "${MIC_DIR}/${MIC_SO}" ] && [ -f "${MIC_DIR}/echo-micd" ]; then
  mkdir -p "${OUT_DIR}/usr/lib/alsa-lib"
  install -m 0755 "${MIC_DIR}/${MIC_SO}" "${OUT_DIR}/usr/lib/alsa-lib/${MIC_SO}"
  install -m 0755 "${MIC_DIR}/echo-micd" "${OUT_DIR}/usr/local/bin/echo-micd"
  install -m 0755 "${MIC_DIR}/echo-mic-ctl" "${OUT_DIR}/usr/local/bin/echo-mic-ctl"
  # Only switch /etc/asound.conf to the combined asym playback+capture layout when playback DSP is also installed.
  if [ -f "${OUT_DIR}/usr/lib/alsa-lib/${DSP_SO}" ] && [ -f "${MIC_DIR}/${MIC_CONF}" ]; then
    install -m 0644 "${MIC_DIR}/${MIC_CONF}" "${OUT_DIR}/etc/asound.conf"
  fi
fi

# Copy MT7663 Wi-Fi/BT firmware (auto-fetch & SHA-256 verify from upstream linux-firmware if not cached)
LINUX_FW_BASE="${LINUX_FW_BASE:-https://git.kernel.org/pub/scm/linux/kernel/git/firmware/linux-firmware.git/plain/mediatek}"
mkdir -p "${MT7663_FW_DIR}"
fetch_mt7663_fw() {
  local fname="$1" expected_sha="$2"
  local dst="${MT7663_FW_DIR}/${fname}"
  if [ ! -f "${dst}" ]; then
    echo "[alpine] Fetching ${fname} from upstream linux-firmware..."
    curl -fsSL "${LINUX_FW_BASE}/${fname}" -o "${dst}"
  fi
  echo "${expected_sha}  ${dst}" | sha256sum -c - >/dev/null
  cp -a "${dst}" "${OUT_DIR}/lib/firmware/mediatek/"
}
fetch_mt7663_fw mt7663pr2h.bin    534f2152f9b0f48dfcec9c1727b0bab9a3727a655d76d5ec818cc39a55602336
fetch_mt7663_fw mt7663_n9_v3.bin  d8b8488f37f65e41ded9a911950afb000d236b36e5aa94ad9650ad0c3a86fd45

# Build (if needed) and copy native AArch64 reboot-bootloader helper
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REBOOT_BL_SRC="${REBOOT_BL_SRC:-${SCRIPT_DIR}/reboot-bootloader-arm64.S}"
if [ ! -f "${REBOOT_BL_BIN}" ] && [ -f "${REBOOT_BL_SRC}" ]; then
  echo "[alpine] Compiling ${REBOOT_BL_BIN} from ${REBOOT_BL_SRC}..."
  mkdir -p "$(dirname "${REBOOT_BL_BIN}")"
  aarch64-linux-gnu-gcc -nostdlib -static -s -o "${REBOOT_BL_BIN}" "${REBOOT_BL_SRC}"
fi
if [ -f "${REBOOT_BL_BIN}" ]; then
  install -m 0755 "${REBOOT_BL_BIN}" "${OUT_DIR}/sbin/reboot-bootloader"
else
  echo "[alpine] WARNING: ${REBOOT_BL_BIN} not found (/sbin/reboot-bootloader will be omitted)" >&2
fi

# Hostname, writable /run/hosts symlink (so echod localnames can add .local entries), shadow
echo "${TARGET_DEVICE}" > "${OUT_DIR}/etc/hostname"
rm -f "${OUT_DIR}/etc/hosts"
ln -s /run/hosts "${OUT_DIR}/etc/hosts"

# Root shell = /bin/bash, root home = /root; add /bin/bash to /etc/shells and
# service users/groups skipped by --no-scripts so Dropbear, D-Bus, Avahi, and AirPlay work cleanly
sed -i 's|^root:.*|root:x:0:0:root:/root:/bin/bash|' "${OUT_DIR}/etc/passwd"
sed -i 's|^root::|root:*:|' "${OUT_DIR}/etc/shadow" 2>/dev/null || true
grep -qx '/bin/bash' "${OUT_DIR}/etc/shells" 2>/dev/null || echo '/bin/bash' >> "${OUT_DIR}/etc/shells"
grep -q '^messagebus:' "${OUT_DIR}/etc/passwd" || echo 'messagebus:x:100:101:messagebus:/dev/null:/sbin/nologin' >> "${OUT_DIR}/etc/passwd"
grep -q '^messagebus:' "${OUT_DIR}/etc/group" || echo 'messagebus:x:101:' >> "${OUT_DIR}/etc/group"
grep -q '^avahi:' "${OUT_DIR}/etc/passwd" || echo 'avahi:x:102:103:avahi:/dev/null:/sbin/nologin' >> "${OUT_DIR}/etc/passwd"
grep -q '^avahi:' "${OUT_DIR}/etc/group" || echo 'avahi:x:103:' >> "${OUT_DIR}/etc/group"
grep -q '^streaming:' "${OUT_DIR}/etc/passwd" || echo 'streaming:x:88:88:streaming:/var/empty:/sbin/nologin' >> "${OUT_DIR}/etc/passwd"
grep -q '^streaming:' "${OUT_DIR}/etc/group" || echo 'streaming:x:88:' >> "${OUT_DIR}/etc/group"
grep -q '^inet:' "${OUT_DIR}/etc/group" || echo 'inet:x:3003:avahi,streaming' >> "${OUT_DIR}/etc/group"
rm -f "${OUT_DIR}"/etc/avahi/services/*.service
cat > "${OUT_DIR}/etc/profile" << PROFILE
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
export HOME=/root
export TERM="\${TERM:-xterm-256color}"
export PS1='\[\e[1;36m\]root@${TARGET_DEVICE}64\[\e[0m\]:\[\e[1;34m\]\w\[\e[0m\]# '
PROFILE
cp "${OUT_DIR}/etc/profile" "${OUT_DIR}/root/.bashrc"

# udhcpc script for DHCP lease + DNS (/etc/resolv.conf)
cat > "${OUT_DIR}/usr/share/udhcpc/default.script" << 'DHCP'
#!/bin/sh
case "$1" in
  deconfig)
    ip addr flush dev "$interface" 2>/dev/null || true
    ;;
  bound|renew)
    ip addr flush dev "$interface" 2>/dev/null || true
    ip addr add "${ip}/${mask:-24}" dev "$interface"
    if [ -n "$router" ]; then
      ip route del default dev "$interface" 2>/dev/null || true
      for r in $router; do
        ip route add default via "$r" dev "$interface" && break
      done
    fi
    if [ -n "$dns" ]; then
      : > /etc/resolv.conf
      for d in $dns; do
        echo "nameserver $d" >> /etc/resolv.conf
      done
    fi
    ;;
esac
DHCP
chmod 0755 "${OUT_DIR}/usr/share/udhcpc/default.script"

# Helper: mic ADC + UL9 4-ch capture mixer setup (AK5704, TLV320ADC5120, or ES7243L)
cat > "${OUT_DIR}/usr/local/bin/cannoli-mic-init" << 'MICINIT'
#!/bin/sh
set -e
ctls="$(amixer -D hw:0 controls 2>/dev/null || true)"
if printf '%s\n' "$ctls" | grep -q 'AK5704 Clock Mode Select'; then
  for kv in \
    "AK5704 Pull-down Disable bits PSW0N=1" \
    "AK5704 Pull-down Disable bits PSW1N=1" \
    "AK5704 Pull-down Disable bits PSW2N=1" \
    "AK5704 Clock Mode Select=2" \
    "AK5704 SDTO Data Length=2" \
    "AK5704 TDM Mode Select=1" \
    "AK5704 ADC1A Enable=1" \
    "AK5704 ADC1B Enable=1" \
    "AK5704 ADC2A Enable=1" \
    "AK5704 ADC2B Enable=1" \
    "AK5704 SDTO1 MUX=0" \
    "AK5704 SDTO2 MUX=0"
  do
    amixer -D hw:0 cset name="${kv%=*}" "${kv#*=}" >/dev/null
  done
  rate=96000
else
  rate=48000
fi
for kv in \
  "O26 I45 Switch=1" \
  "O27 I44 Switch=1" \
  "O28 I43 Switch=1" \
  "O29 I42 Switch=1"
do
  amixer -D hw:0 cset name="${kv%=*}" "${kv#*=}" >/dev/null
done
echo "UL9 4-ch ${rate}Hz capture route initialized (use: arecord -D hw:0,9 -f S32_LE -r ${rate} -c 4 -d 2 /tmp/mic.wav)"
MICINIT
chmod 0755 "${OUT_DIR}/usr/local/bin/cannoli-mic-init"
if [ "${TARGET_DEVICE}" != "cannoli" ]; then
  ln -sf /usr/local/bin/cannoli-mic-init "${OUT_DIR}/usr/local/bin/${TARGET_DEVICE}-mic-init"
fi

# Helper: quick Wi-Fi connect from USB shell (writes /etc/wpa_supplicant/wpa_supplicant.conf in RAM)
cat > "${OUT_DIR}/usr/local/bin/wifi-connect" << 'WIFICONN'
#!/bin/sh
set -e
if [ $# -lt 2 ]; then
  echo "Usage: wifi-connect <SSID> <PSK>"
  exit 1
fi
SSID="$1"
PSK="$2"
killall wpa_supplicant udhcpc 2>/dev/null || true
umask 077
wpa_passphrase "$SSID" "$PSK" > /etc/wpa_supplicant/wpa_supplicant.conf
ip link set wlan0 up
wpa_supplicant -B -i wlan0 -D nl80211 -c /etc/wpa_supplicant/wpa_supplicant.conf
udhcpc -i wlan0 -s /usr/share/udhcpc/default.script -n -q -t 10
echo "Connected! IP:"
ip -4 addr show wlan0 | grep inet
WIFICONN
chmod 0755 "${OUT_DIR}/usr/local/bin/wifi-connect"

# Helper: multicolor RGB LED ring/bar control (IS31FL3246, LP5036, AW21018, or LP5018)
cat > "${OUT_DIR}/usr/local/bin/cannoli-leds" << 'LEDS'
#!/bin/sh
# Usage: cannoli-leds <r> <g> <b> [brightness]  |  cannoli-leds off
if [ "${1:-off}" = "off" ]; then
  for d in /sys/class/leds/*:ledmod_*; do
    [ -e "$d/brightness" ] && echo 0 > "$d/brightness" 2>/dev/null || true
  done
  exit 0
fi
R="${1:-0}" G="${2:-64}" B="${3:-128}" BR="${4:-80}"
for d in /sys/class/leds/*:ledmod_*; do
  [ -e "$d/multi_intensity" ] && echo "$R $G $B" > "$d/multi_intensity" 2>/dev/null || true
  [ -e "$d/brightness" ] && echo "$BR" > "$d/brightness" 2>/dev/null || true
done
LEDS
chmod 0755 "${OUT_DIR}/usr/local/bin/cannoli-leds"
if [ "${TARGET_DEVICE}" != "cannoli" ]; then
  ln -sf /usr/local/bin/cannoli-leds "${OUT_DIR}/usr/local/bin/${TARGET_DEVICE}-leds"
fi

# Helper: lsblk-style overview of attached UBI devices, volumes, RO/RW mode, and mountpoints
cat > "${OUT_DIR}/usr/local/bin/lsubi" << 'LSUBI'
#!/bin/sh
found=0
for u in /sys/class/ubi/ubi[0-9]*; do
  [ -d "$u" ] || continue
  case "${u##*/}" in *_*) continue ;; esac
  found=1
  dev="${u##*/}"
  mtd="mtd$(cat "$u/mtd_num" 2>/dev/null || echo ?)"
  ro="$(cat "$u/ro_mode" 2>/dev/null || echo 1)"
  mode="$([ "$ro" = "1" ] && echo ro || echo rw)"
  bad="$(cat "$u/bad_peb_count" 2>/dev/null || echo 0)"
  tot="$(cat "$u/total_eraseblocks" 2>/dev/null || echo 0)"
  printf "%s (%s, %s PEBs, %s bad, %s)\n" "$dev" "$mtd" "$tot" "$bad" "$mode"
  printf "%-8s %-12s %10s  %-4s  %s\n" "VOL" "NAME" "SIZE" "UBI" "MOUNT"
  for v in $(ls -d "${u}/${dev}_"* 2>/dev/null | sort -t_ -k2 -n); do
    [ -d "$v" ] || continue
    id="${v##*/}"
    name="$(cat "$v/name" 2>/dev/null || echo ?)"
    sz="$(awk '{printf "%.2f MiB", $1/1048576}' "$v/data_bytes" 2>/dev/null || echo ?)"
    blk="ubiblock${id#ubi}"
    mnt="$(awk -v id="$id" -v nm="$name" -v dev="$dev" -v blk="/dev/$blk" '
      $1==blk || $1==dev":"nm || $1=="/dev/"id {
        split($4, o, ",")
        print $2" ("$3","o[1]")"
        f=1
      }
      END { if (!f) print "-" }
    ' /proc/mounts)"
    if [ "$mnt" = "-" ] && [ -b "/dev/$blk" ]; then
      if awk '$2=="/" && $3=="overlay" {found=1} END{exit !found}' /proc/mounts; then
        mnt="ubiblock -> / (overlay,rw-tmpfs)"
      else
        mnt="/dev/$blk (unmounted)"
      fi
    fi
    printf "%-8s %-12s %10s  %-4s  %s\n" "$id" "$name" "$sz" "$mode" "$mnt"
  done
done
if [ "$found" = "0" ]; then
  echo "No attached UBI devices. Raw MTD partitions:"
  cat /proc/mtd
fi
LSUBI
chmod 0755 "${OUT_DIR}/usr/local/bin/lsubi"
ln -sf /usr/local/bin/lsubi "${OUT_DIR}/usr/bin/lsubi"

# Helper: native Linux-side A/B OTA updater (writes inactive boot/system via ubiupdatevol + SHA-256 readback)
cat > "${OUT_DIR}/usr/local/bin/cannoli-ota" << 'OTA'
#!/bin/sh
set -eu

usage() {
  cat << 'EOF'
Usage:
  cannoli-ota status
  cannoli-ota flash-slot <a|b> <boot.itb> [system.sqfs] [--force]
  cannoli-ota set-default <a|b>

Notes:
  - Always resolves UBI volumes by name, checks image magic & volume size, and
    verifies full SHA-256 readback.
  - Refuses to overwrite the active slot's boot/system unless --force is passed.
  - set-default validates the original uboot_a FIT hash and branch pair, saves a
    backup to /data/uboot_a.bak, verifies the patched image before writing, and
    rolls back with SHA-256 verification if writing fails.
EOF
  exit 1
}

find_vol() {
  for v in /sys/class/ubi/ubi0/ubi0_*; do
    [ -f "$v/name" ] || continue
    if [ "$(cat "$v/name")" = "$1" ]; then
      echo "${v##*/}"
      return 0
    fi
  done
  return 1
}

active_slot() {
  if [ -f /etc/cannoli-slot ]; then
    s="$(cat /etc/cannoli-slot)"
    case "$s" in
      _a|_b) echo "$s"; return 0 ;;
    esac
  fi
  if [ -r /sys/firmware/devicetree/base/chosen/bootargs ]; then
    s="$(tr '\0' '\n' < /sys/firmware/devicetree/base/chosen/bootargs | tr ' ' '\n' | sed -n 's/^androidboot\.slot_suffix=//p' | head -n 1)"
    case "$s" in
      _a|_b) echo "$s"; return 0 ;;
    esac
  fi
  echo "unknown"
  return 1
}

uboot_layout() {
  [ -r /proc/device-tree/compatible ] || return 1
  if tr '\0' '\n' < /proc/device-tree/compatible | grep -qx 'amazon,churro'; then
    UBOOT_HASH_OFF=$((0xEFDC4))
    UBOOT_PAY_LEN=982128
    UBOOT_I1_OFF=$((0xCC + 0xD5254))
    UBOOT_I2_OFF=$((0xCC + 0xD5264))
  elif tr '\0' '\n' < /proc/device-tree/compatible | grep -qx 'amazon,cannoli'; then
    UBOOT_HASH_OFF=$((0xF16BC))
    UBOOT_PAY_LEN=988520
    UBOOT_I1_OFF=$((0xCC + 0xD5634))
    UBOOT_I2_OFF=$((0xCC + 0xD5644))
  else
    return 1
  fi
}

uboot_default_slot() {
  uvol="$(find_vol uboot_a || true)"
  [ -n "$uvol" ] || { echo "unknown"; return 0; }
  usize="$(cat "/sys/class/ubi/ubi0/$uvol/data_bytes" 2>/dev/null || echo 0)"
  [ "$usize" -eq 1032192 ] || { echo "n/a (size=$usize)"; return 0; }
  uboot_layout || { echo "unknown board"; return 0; }
  i1="$(dd if="/dev/$uvol" bs=1 skip="$UBOOT_I1_OFF" count=4 2>/dev/null | hexdump -v -e '4/1 "%02x"')"
  i2="$(dd if="/dev/$uvol" bs=1 skip="$UBOOT_I2_OFF" count=4 2>/dev/null | hexdump -v -e '4/1 "%02x"')"
  case "${i1}:${i2}" in
    01020054:81010054) echo "a (boot_a default, Vol+ = boot_b)" ;;
    a1000054:80010054) echo "b (boot_b default, Vol+ = boot_a)" ;;
    *) echo "custom (${i1}:${i2})" ;;
  esac
}

flash_vol_verified() {
  vname="$1"
  img="$2"
  expected_magic="$3"

  [ -f "$img" ] || { echo "ERROR: file not found: $img" >&2; exit 1; }
  magic="$(dd if="$img" bs=1 count=4 2>/dev/null | hexdump -v -e '4/1 "%02x"')"
  if [ "$magic" != "$expected_magic" ]; then
    echo "ERROR: $img magic is 0x$magic (expected 0x$expected_magic for $vname)" >&2
    exit 1
  fi
  vol="$(find_vol "$vname" || true)"
  [ -n "$vol" ] || { echo "ERROR: UBI volume '$vname' not found" >&2; exit 1; }
  rebs="$(cat "/sys/class/ubi/ubi0/$vol/reserved_ebs")"
  ueb="$(cat "/sys/class/ubi/ubi0/$vol/usable_eb_size")"
  maxb=$((rebs * ueb))
  sz="$(stat -c '%s' "$img")"
  if [ "$sz" -le 0 ] || [ "$sz" -gt "$maxb" ]; then
    echo "ERROR: $img ($sz B) exceeds $vname volume capacity ($maxb B)" >&2
    exit 1
  fi
  ro="$(cat /sys/class/ubi/ubi0/ro_mode 2>/dev/null || echo 1)"
  [ "$ro" = "0" ] || { echo "ERROR: ubi0 is read-only (ro_mode=$ro)" >&2; exit 1; }

  exp="$(sha256sum "$img" | awk '{print $1}')"
  echo "[ota] Writing $img ($sz B) -> /dev/$vol ($vname)..."
  ubiupdatevol "/dev/$vol" "$img"
  sync
  got="$(head -c "$sz" "/dev/$vol" | sha256sum | awk '{print $1}')"
  if [ "$exp" != "$got" ]; then
    echo "ERROR: SHA-256 readback mismatch on $vname! exp=$exp got=$got" >&2
    exit 1
  fi
  echo "[ota] Verified $vname ($vol): sha256=$got"
}

cmd="${1:-}"
case "$cmd" in
  status)
    echo "Active slot:   $(active_slot || true)"
    echo "Default boot:  $(uboot_default_slot)"
    echo ""
    lsubi
    ;;
  flash-slot)
    [ $# -ge 3 ] || usage
    slot="$2"
    boot_img="$3"
    sys_img=""
    force=0
    shift 3
    for arg in "$@"; do
      if [ "$arg" = "--force" ]; then
        force=1
      elif [ -z "$sys_img" ]; then
        sys_img="$arg"
      else
        usage
      fi
    done
    case "$slot" in
      a|b) ;;
      *) echo "ERROR: slot must be 'a' or 'b'" >&2; exit 1 ;;
    esac
    cur="$(active_slot || true)"
    if [ "$cur" = "unknown" ] && [ "$force" != "1" ]; then
      echo "ERROR: could not determine active slot (pass --force only if you are sure slot _${slot} is inactive)" >&2
      exit 1
    fi
    if [ "_$slot" = "$cur" ] && [ "$force" != "1" ]; then
      echo "ERROR: refusing to overwrite active slot _${slot} (pass --force to override)" >&2
      exit 1
    fi
    if [ -n "$sys_img" ]; then
      flash_vol_verified "system_${slot}" "$sys_img" "68737173"
    fi
    flash_vol_verified "boot_${slot}" "$boot_img" "d00dfeed"
    echo "[ota] Slot _${slot} update complete!"
    ;;
  set-default)
    [ $# -eq 2 ] || usage
    target="$2"
    case "$target" in
      a|b) ;;
      *) echo "ERROR: target must be 'a' or 'b'" >&2; exit 1 ;;
    esac
    uvol="$(find_vol uboot_a || true)"
    [ -n "$uvol" ] || { echo "ERROR: uboot_a volume not found" >&2; exit 1; }
    ro="$(cat /sys/class/ubi/ubi0/ro_mode 2>/dev/null || echo 1)"
    [ "$ro" = "0" ] || { echo "ERROR: ubi0 is read-only" >&2; exit 1; }

    usize="$(cat "/sys/class/ubi/ubi0/$uvol/data_bytes")"
    [ "$usize" -eq 1032192 ] || { echo "ERROR: unexpected uboot_a size $usize (expected 1032192)" >&2; exit 1; }

    tmp_orig="/tmp/uboot_a.orig.$$"
    tmp_new="/tmp/uboot_a.new.$$"
    head -c "$usize" "/dev/$uvol" > "$tmp_orig"
    orig_sha="$(sha256sum "$tmp_orig" | awk '{print $1}')"
    uboot_layout || { rm -f "$tmp_orig"; echo "ERROR: unsupported board compatible; refusing to touch uboot_a" >&2; exit 1; }

    # Verify original FIT layout: stored hash-1 MUST match sha256(payload[0xCC : 0xCC+UBOOT_PAY_LEN])
    stored_hash="$(dd if="$tmp_orig" bs=1 skip="$UBOOT_HASH_OFF" count=32 2>/dev/null | hexdump -v -e '32/1 "%02x"')"
    calc_orig_hash="$(dd if="$tmp_orig" bs=1 skip=$((0xCC)) count="$UBOOT_PAY_LEN" 2>/dev/null | sha256sum | awk '{print $1}')"
    if [ "$stored_hash" != "$calc_orig_hash" ]; then
      rm -f "$tmp_orig"
      printf 'ERROR: uboot_a FIT hash-1 at 0x%x does not match payload; refusing to touch uboot_a\n' "$UBOOT_HASH_OFF" >&2
      exit 1
    fi

    # Verify BOTH known branch instructions before patching
    i1="$(dd if="$tmp_orig" bs=1 skip="$UBOOT_I1_OFF" count=4 2>/dev/null | hexdump -v -e '4/1 "%02x"')"
    i2="$(dd if="$tmp_orig" bs=1 skip="$UBOOT_I2_OFF" count=4 2>/dev/null | hexdump -v -e '4/1 "%02x"')"
    case "${i1}:${i2}" in
      01020054:81010054) cur_def="a" ;;
      a1000054:80010054) cur_def="b" ;;
      *)
        rm -f "$tmp_orig"
        echo "ERROR: unrecognized uboot_a branch pair (${i1}:${i2}); refusing to touch uboot_a" >&2
        exit 1
        ;;
    esac
    if [ "$cur_def" = "$target" ]; then
      rm -f "$tmp_orig"
      echo "[ota] uboot_a already defaults to slot $target"
      exit 0
    fi

    # Persist backup on /data if writable so backup survives any failure
    if [ -d /data ] && [ -w /data ]; then
      cp "$tmp_orig" /data/uboot_a.bak
      sync
    fi

    cp "$tmp_orig" "$tmp_new"
    if [ "$target" = "a" ]; then
      exp_i1="01020054"; exp_i2="81010054"
      printf '\x01\x02\x00\x54' | dd of="$tmp_new" bs=1 seek="$UBOOT_I1_OFF" count=4 conv=notrunc 2>/dev/null
      printf '\x81\x01\x00\x54' | dd of="$tmp_new" bs=1 seek="$UBOOT_I2_OFF" count=4 conv=notrunc 2>/dev/null
    else
      exp_i1="a1000054"; exp_i2="80010054"
      printf '\xa1\x00\x00\x54' | dd of="$tmp_new" bs=1 seek="$UBOOT_I1_OFF" count=4 conv=notrunc 2>/dev/null
      printf '\x80\x01\x00\x54' | dd of="$tmp_new" bs=1 seek="$UBOOT_I2_OFF" count=4 conv=notrunc 2>/dev/null
    fi

    # Recompute and write FIT /images/kernel-1/hash-1 over payload [0xCC .. 0xCC + UBOOT_PAY_LEN)
    hash_hex="$(dd if="$tmp_new" bs=1 skip=$((0xCC)) count="$UBOOT_PAY_LEN" 2>/dev/null | sha256sum | awk '{print $1}')"
    printf "$(echo "$hash_hex" | sed 's/../\\x&/g')" | dd of="$tmp_new" bs=1 seek="$UBOOT_HASH_OFF" count=32 conv=notrunc 2>/dev/null

    # Pre-write verification of patched image before touching flash
    chk_i1="$(dd if="$tmp_new" bs=1 skip="$UBOOT_I1_OFF" count=4 2>/dev/null | hexdump -v -e '4/1 "%02x"')"
    chk_i2="$(dd if="$tmp_new" bs=1 skip="$UBOOT_I2_OFF" count=4 2>/dev/null | hexdump -v -e '4/1 "%02x"')"
    chk_hash="$(dd if="$tmp_new" bs=1 skip="$UBOOT_HASH_OFF" count=32 2>/dev/null | hexdump -v -e '32/1 "%02x"')"
    chk_sz="$(stat -c '%s' "$tmp_new")"
    diff_cnt="$(cmp -l "$tmp_orig" "$tmp_new" | wc -l)"
    if [ "$chk_sz" -ne "$usize" ] || [ "$chk_i1" != "$exp_i1" ] || [ "$chk_i2" != "$exp_i2" ] || \
       [ "$chk_hash" != "$hash_hex" ] || [ "$diff_cnt" -le 0 ] || [ "$diff_cnt" -gt 40 ]; then
      rm -f "$tmp_orig" "$tmp_new"
      echo "ERROR: pre-write validation failed (sz=$chk_sz i1=$chk_i1 i2=$chk_i2 diff=$diff_cnt); uboot_a untouched!" >&2
      exit 1
    fi

    exp="$(sha256sum "$tmp_new" | awk '{print $1}')"
    echo "[ota] Updating uboot_a default -> slot $target (diff=${diff_cnt}B, sha256=$exp)..."
    write_ok=0
    if ubiupdatevol "/dev/$uvol" "$tmp_new"; then
      sync
      got="$(head -c "$usize" "/dev/$uvol" | sha256sum | awk '{print $1}')"
      [ "$exp" = "$got" ] && write_ok=1
    fi

    if [ "$write_ok" != "1" ]; then
      echo "ERROR: uboot_a write/readback failed! Rolling back immediately (keeping $tmp_orig)..." >&2
      if ubiupdatevol "/dev/$uvol" "$tmp_orig"; then
        sync
        rb_got="$(head -c "$usize" "/dev/$uvol" | sha256sum | awk '{print $1}')"
        if [ "$rb_got" = "$orig_sha" ]; then
          echo "ERROR: rollback verified OK (sha256=$rb_got); original uboot_a restored." >&2
        else
          echo "CRITICAL: rollback readback mismatch (exp=$orig_sha got=$rb_got)! Backup kept at $tmp_orig and /data/uboot_a.bak" >&2
        fi
      else
        echo "CRITICAL: rollback ubiupdatevol failed! Do NOT reboot! Backup kept at $tmp_orig and /data/uboot_a.bak" >&2
      fi
      rm -f "$tmp_new"
      exit 1
    fi

    rm -f "$tmp_orig" "$tmp_new"
    echo "[ota] uboot_a updated and verified! Default boot is now: $(uboot_default_slot)"
    ;;
  *)
    usage
    ;;
esac
OTA
chmod 0755 "${OUT_DIR}/usr/local/bin/cannoli-ota"
ln -sf /usr/local/bin/cannoli-ota "${OUT_DIR}/usr/bin/cannoli-ota"
if [ "${TARGET_DEVICE}" != "cannoli" ]; then
  ln -sf /usr/local/bin/cannoli-ota "${OUT_DIR}/usr/local/bin/${TARGET_DEVICE}-ota"
fi

# Optional SSH authorized_keys + Wi-Fi config (strictly out-of-tree at build time)
if [ -n "${SSH_PUBKEY_FILE}" ] && [ -f "${SSH_PUBKEY_FILE}" ]; then
  install -m 0600 "${SSH_PUBKEY_FILE}" "${OUT_DIR}/root/.ssh/authorized_keys"
fi
if [ -n "${WPA_CONF_FILE}" ] && [ -f "${WPA_CONF_FILE}" ]; then
  install -m 0600 "${WPA_CONF_FILE}" "${OUT_DIR}/etc/wpa_supplicant/wpa_supplicant.conf"
fi

# Clean, fast /init for RAM-booted Alpine 3.25 aarch64
cat > "${OUT_DIR}/init" << 'INITSH'
#!/bin/sh
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
export HOME=/root
export TERM=xterm-256color

# Ensure every busybox applet has a symlink without clobbering real Alpine binaries
for _a in $(/bin/busybox --list-full); do
  [ -e "/$_a" ] || [ -L "/$_a" ] || /bin/busybox ln -s /bin/busybox "/$_a" 2>/dev/null || true
done

mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t devtmpfs devtmpfs /dev 2>/dev/null || true
mkdir -p /dev/pts /dev/shm /run/dbus
mount -t devpts devpts /dev/pts
mount -t tmpfs tmpfs /dev/shm
mount -t tmpfs tmpfs /run
mkdir -p /run/dbus /run/techo5
_hn="$(cat /etc/hostname 2>/dev/null || echo cannoli)"
[ -e /run/hosts ] || printf '127.0.0.1\tlocalhost localhost.localdomain %s\n::1\t\tlocalhost localhost.localdomain %s\n' "$_hn" "$_hn" > /run/hosts
mount -t debugfs debugfs /sys/kernel/debug 2>/dev/null || true

hostname -F /etc/hostname
ip link set lo up

# Keep MT8519 hardware watchdog fed
if [ -c /dev/watchdog ]; then
  watchdog -T 30 -t 10 /dev/watchdog &
fi

# Start D-Bus + BlueZ in background if available
mkdir -p /run/dbus
if [ -x /usr/bin/dbus-daemon ]; then
  dbus-uuidgen --ensure=/etc/machine-id 2>/dev/null || true
  dbus-daemon --system --fork >/var/log/dbus.log 2>&1 || true
fi
if [ -x /usr/lib/bluetooth/bluetoothd ]; then
  /usr/lib/bluetooth/bluetoothd >/var/log/bluetoothd.log 2>&1 &
fi

# Start key-only Dropbear SSH immediately (ephemeral ed25519 host key in RAM)
if [ -x /usr/sbin/dropbear ]; then
  (
    [ -f /etc/dropbear/dropbear_ed25519_host_key ] || dropbearkey -t ed25519 -f /etc/dropbear/dropbear_ed25519_host_key >/dev/null 2>&1
    dropbear -s -g -R -p 22 -P /run/dropbear.pid 2>/var/log/dropbear.log || true
  ) &
fi

# Bring up Wi-Fi + DHCP + NTP in background so USB shell is instant
(
  # Wait up to 8s for wlan0 to appear
  for _ in $(seq 1 40); do
    [ -d /sys/class/net/wlan0 ] && break
    usleep 200000
  done

  if [ -d /sys/class/net/wlan0 ]; then
    iw dev wlan0 set power_save off 2>/dev/null || true
    if [ -f /etc/wpa_supplicant/wpa_supplicant.conf ]; then
      ip link set wlan0 up
      wpa_supplicant -B -i wlan0 -D nl80211 -c /etc/wpa_supplicant/wpa_supplicant.conf >/var/log/wpa.log 2>&1 || true
      udhcpc -i wlan0 -s /usr/share/udhcpc/default.script -b -t 10 -p /run/udhcpc.pid >/var/log/udhcpc.log 2>&1 &
    fi
  fi

  # Sync wall clock once Wi-Fi has a route (non-blocking)
  for _ in $(seq 1 30); do
    ip route | grep -q '^default' && break
    sleep 1
  done
  if ip route | grep -q '^default'; then
    ntpd -q -n -p pool.ntp.org >/dev/null 2>&1 &
  fi
) &

# Wait briefly for USB CDC-ACM gadget console
for _ in $(seq 1 20); do
  [ -c /dev/ttyGS0 ] && break
  usleep 100000
done

if [ -c /dev/ttyGS0 ]; then
  echo "[cannoli64] Alpine $(cat /etc/alpine-release) aarch64 ready on /dev/ttyGS0!" > /dev/kmsg
  while true; do
    setsid sh -c 'exec /bin/bash -l </dev/ttyGS0 >/dev/ttyGS0 2>&1'
    sleep 0.5
  done
else
  exec /bin/bash -l
fi
INITSH
chmod 0755 "${OUT_DIR}/init"

# Trim docs/manpages/locale bloat to keep RAM FIT compact (< 22 MiB compressed)
rm -rf "${OUT_DIR}/usr/share/doc" "${OUT_DIR}/usr/share/man" "${OUT_DIR}/usr/share/info" \
       "${OUT_DIR}/usr/share/gtk-doc" "${OUT_DIR}/usr/include"

UNCOMP_MB="$(du -sm "${OUT_DIR}" | awk '{print $1}')"
echo "[alpine] Rootfs uncompressed size: ${UNCOMP_MB} MiB"

echo "[alpine] Packing ${CPIO_OUT} (newc + zstd -19)..."
(
  cd "${OUT_DIR}"
  find . -print0 | cpio --null --create --format=newc --owner=0:0 2>/dev/null | zstd -f -19 -T0 -o "${CPIO_OUT}"
)
ls -lh "${CPIO_OUT}"
