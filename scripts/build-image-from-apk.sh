#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Assemble a flashable zstd-19 SquashFS rootfs natively on aarch64 Alpine 3.25
# directly from upstream Alpine + echo64 apk repositories (no --no-scripts hacks).
#
# Uses container-local /tmp for rootfs staging (avoids APFS/virtiofs chown issues on macOS),
# binds /dev and /proc cleanly during package scripts, and preserves real package UIDs/GIDs.
#
# Env vars:
#   TARGET_DEVICE     cannoli | churro (default: cannoli)
#   PROFILE           base | techo5 | full (default: base)
#   EXTRA_PACKAGES    additional apk packages to include
#   ALPINE_BRANCH     default: v3.25
#   ALPINE_MIRROR     default: https://dl-cdn.alpinelinux.org/alpine
#   LOCAL_APK_REPO    local repo dir (default: /work/out/apk-repo/<branch>)
#   TRUST_KEYS_DIR    dir containing echo64 *.pub keys trusted during apk add
#                     (default: /work/out/apk-repo/keys if present, else /work/keys)
#   SQFS_OUT          output SquashFS path
#   SOURCE_DATE_EPOCH build timestamp for the image (default: last commit time, else 0)
set -eu

TARGET_DEVICE="${TARGET_DEVICE:-cannoli}"
PROFILE="${PROFILE:-base}"
EXTRA_PACKAGES="${EXTRA_PACKAGES:-}"
ALPINE_BRANCH="${ALPINE_BRANCH:-v3.25}"
ALPINE_MIRROR="${ALPINE_MIRROR:-https://dl-cdn.alpinelinux.org/alpine}"
WORK_ROOT="${WORK_ROOT:-/work}"
LOCAL_APK_REPO="${LOCAL_APK_REPO:-${WORK_ROOT}/out/apk-repo/${ALPINE_BRANCH}}"
if [ -z "${TRUST_KEYS_DIR:-}" ]; then
	if [ -d "${WORK_ROOT}/out/apk-repo/keys" ] && ls "${WORK_ROOT}/out/apk-repo/keys"/*.pub >/dev/null 2>&1; then
		TRUST_KEYS_DIR="${WORK_ROOT}/out/apk-repo/keys"
	else
		TRUST_KEYS_DIR="${WORK_ROOT}/keys"
	fi
fi
SQFS_OUT="${SQFS_OUT:-${WORK_ROOT}/out/system-${TARGET_DEVICE}-${PROFILE}.sqfs}"
ROOTFS_DIR="${ROOTFS_DIR:-/tmp/apk-rootfs-${TARGET_DEVICE}-${PROFILE}}"

case "${TARGET_DEVICE}" in
	cannoli|churro) ;;
	*) echo "ERROR: TARGET_DEVICE must be 'cannoli' or 'churro'" >&2; exit 1 ;;
esac

# Fixed build time so identical inputs give an identical image
if [ -z "${SOURCE_DATE_EPOCH:-}" ]; then
	SOURCE_DATE_EPOCH="$(git -c safe.directory="${WORK_ROOT}" -C "${WORK_ROOT}" log -1 --format=%ct 2>/dev/null || true)"
	SOURCE_DATE_EPOCH="${SOURCE_DATE_EPOCH:-0}"
fi
case "${SOURCE_DATE_EPOCH}" in
	*[!0-9]*) echo "ERROR: SOURCE_DATE_EPOCH must be a numeric Unix time ('${SOURCE_DATE_EPOCH}')" >&2; exit 1 ;;
esac
echo "[image] SOURCE_DATE_EPOCH=${SOURCE_DATE_EPOCH}"

if [ "$(uname -m)" != "aarch64" ]; then
	echo "ERROR: build-image-from-apk.sh expects an aarch64 container (--platform linux/arm64)" >&2
	exit 1
fi

[ -f "${LOCAL_APK_REPO}/aarch64/APKINDEX.tar.gz" ] || {
	echo "ERROR: local apk repo not found at ${LOCAL_APK_REPO}/aarch64/APKINDEX.tar.gz (run scripts/build-aports.sh first)" >&2
	exit 1
}

mkdir -p "${WORK_ROOT}/work/aports-cache/apk"
apk add --cache-dir "${WORK_ROOT}/work/aports-cache/apk" squashfs-tools >/dev/null

PKGS="echo64-board-${TARGET_DEVICE}"
case "${PROFILE}" in
	base) ;;
	techo5)
		PKGS="${PKGS} echo64-bluetooth techo5-airplay2 techo5-librespot techo5-echod"
		;;
	full)
		PKGS="${PKGS} echo64-bluetooth echo64-debug techo5-airplay2 techo5-librespot techo5-aec techo5-tailscale techo5-echod"
		;;
	*)
		echo "ERROR: unknown PROFILE '${PROFILE}' (expected: base | techo5 | full)" >&2
		exit 1
		;;
esac
[ -n "${EXTRA_PACKAGES}" ] && PKGS="${PKGS} ${EXTRA_PACKAGES}"

BUILD_KEYS="/tmp/apk-trust-keys.$$"
BUILD_REPOS="/tmp/repositories.build.$$"
cleanup_rootfs() {
	umount "${ROOTFS_DIR}/dev" 2>/dev/null || true
	umount "${ROOTFS_DIR}/proc" 2>/dev/null || true
	rm -rf "${BUILD_KEYS}" "${BUILD_REPOS}"
}
trap 'cleanup_rootfs; exit 130' HUP INT TERM
trap cleanup_rootfs EXIT

rm -rf "${ROOTFS_DIR}" "${BUILD_KEYS}"
mkdir -p "${ROOTFS_DIR}/etc/apk" "${ROOTFS_DIR}/dev" "${ROOTFS_DIR}/proc" "${BUILD_KEYS}"

# Trust official Alpine aarch64 keys + echo64 signing key(s) via a temp --keys-dir ONLY.
# Do NOT pre-populate ${ROOTFS_DIR}/etc/apk/keys/ so every key in the resulting SquashFS is
# strictly owned and installed by alpine-keys and echo64-keys.
cp -a /etc/apk/keys/* "${BUILD_KEYS}/"
if [ ! -d "${TRUST_KEYS_DIR}" ] || ! ls "${TRUST_KEYS_DIR}"/*.pub >/dev/null 2>&1; then
	echo "ERROR: no *.pub signing keys found in TRUST_KEYS_DIR (${TRUST_KEYS_DIR})" >&2
	exit 1
fi
for k in "${TRUST_KEYS_DIR}"/*.pub; do
	[ -f "$k" ] && cp -a "$k" "${BUILD_KEYS}/"
done

# Runtime /etc/apk/repositories contains upstream Alpine; echo64-keys owns /etc/apk/repositories.d/echo64.list
cat > "${ROOTFS_DIR}/etc/apk/repositories" << EOF
${ALPINE_MIRROR}/${ALPINE_BRANCH}/main
${ALPINE_MIRROR}/${ALPINE_BRANCH}/community
EOF

# Build-time repositories file resolves echo64 packages from LOCAL_APK_REPO without touching remote Pages
cat > "${BUILD_REPOS}" << EOF
${ALPINE_MIRROR}/${ALPINE_BRANCH}/main
${ALPINE_MIRROR}/${ALPINE_BRANCH}/community
${LOCAL_APK_REPO}
EOF

echo "[image] Installing packages natively for ${TARGET_DEVICE} (${PROFILE}): ${PKGS}"
mount --bind /dev "${ROOTFS_DIR}/dev" 2>/dev/null || true
mount --bind /proc "${ROOTFS_DIR}/proc" 2>/dev/null || true

apk --root "${ROOTFS_DIR}" --initdb --no-network add >/dev/null
# Bootstrap alpine-baselayout + busybox first so /etc/passwd, /etc/group, and adduser/addgroup
# exist before upstream pre-install hooks (e.g. dbus creating 'messagebus') execute.
apk --root "${ROOTFS_DIR}" --no-cache \
	--keys-dir "${BUILD_KEYS}" \
	--repositories-file "${BUILD_REPOS}" \
	add -- alpine-baselayout busybox >/dev/null
# shellcheck disable=SC2086
apk --root "${ROOTFS_DIR}" --no-cache \
	--keys-dir "${BUILD_KEYS}" \
	--repositories-file "${BUILD_REPOS}" \
	add -- ${PKGS}

cleanup_rootfs

# Verify dbus system user was created whenever dbus-daemon is installed
if [ -x "${ROOTFS_DIR}/usr/bin/dbus-daemon" ]; then
	grep -q '^messagebus:' "${ROOTFS_DIR}/etc/passwd" || {
		echo "ERROR: messagebus user missing from /etc/passwd despite dbus-daemon being installed!" >&2
		exit 1
	}
fi

# Verify echo64-keys installed at least one echo64 public key into the rootfs
if ! ls "${ROOTFS_DIR}/etc/apk/keys"/echo64-*.pub >/dev/null 2>&1; then
	echo "ERROR: echo64-keys did not install /etc/apk/keys/echo64-*.pub into rootfs!" >&2
	exit 1
fi

# Verify init exists and zero secrets leaked
[ -x "${ROOTFS_DIR}/sbin/echo64-init" ] || {
	echo "ERROR: /sbin/echo64-init missing from rootfs!" >&2
	exit 1
}
printf 'board=%s\nprofile=%s\nbuilt=%s\n' \
	"${TARGET_DEVICE}" "${PROFILE}" "$(date -u -d "@${SOURCE_DATE_EPOCH}" +%Y-%m-%dT%H:%M:%SZ)" \
	> "${ROOTFS_DIR}/etc/echo64-release"

rm -f "${ROOTFS_DIR}/root/.ssh/authorized_keys" \
      "${ROOTFS_DIR}/etc/wpa_supplicant/wpa_supplicant.conf" \
      "${ROOTFS_DIR}/etc/dropbear/dropbear_"*_host_key
rm -rf "${ROOTFS_DIR}/usr/share/doc" "${ROOTFS_DIR}/usr/share/man" \
       "${ROOTFS_DIR}/usr/share/info" "${ROOTFS_DIR}/usr/share/gtk-doc"

UNCOMP_MB="$(du -sm "${ROOTFS_DIR}" | awk '{print $1}')"
echo "[image] Installed package inventory (uncompressed=${UNCOMP_MB} MiB):"
apk --root "${ROOTFS_DIR}" --no-network info -vv | sort

mkdir -p "$(dirname "${SQFS_OUT}")"
rm -f "${SQFS_OUT}"
# Time comes from flags only: mksquashfs also reads SOURCE_DATE_EPOCH from the environment
# and refuses it together with -mkfs-time.
env -u SOURCE_DATE_EPOCH mksquashfs "${ROOTFS_DIR}" "${SQFS_OUT}" \
	-comp zstd -Xcompression-level 19 -b 262144 -no-exports -noappend \
	-reproducible -mkfs-time "${SOURCE_DATE_EPOCH}"

if unsquashfs -l "${SQFS_OUT}" | grep -Eq '(/authorized_keys|/etc/wpa_supplicant/wpa_supplicant\.conf|/dropbear_.*_host_key)$'; then
	echo "ERROR: ${SQFS_OUT} contains baked-in credentials or host keys!" >&2
	exit 1
fi

SQFS_BYTES="$(stat -c '%s' "${SQFS_OUT}")"
MAX_SYSA_BYTES=$((508 * 258048))
if [ "${SQFS_BYTES}" -gt "${MAX_SYSA_BYTES}" ]; then
	echo "ERROR: ${SQFS_OUT} (${SQFS_BYTES} B) exceeds system_a capacity (${MAX_SYSA_BYTES} B)!" >&2
	exit 1
fi

echo "[image] Built ${SQFS_OUT}: $(ls -lh "${SQFS_OUT}" | awk '{print $5}') (limit 125.02 MiB)."
