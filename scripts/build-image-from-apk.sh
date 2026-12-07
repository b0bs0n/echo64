#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Assemble a flashable zstd-19 SquashFS rootfs natively on aarch64 Alpine 3.25
# directly from upstream Alpine + echo64 apk repositories (no --no-scripts hacks).
#
# Example:
#   podman run --rm --platform linux/arm64 -e TARGET_DEVICE=cannoli -e PROFILE=base \
#     -v "$PWD":/work docker.io/library/alpine:3.25 \
#     /work/scripts/build-image-from-apk.sh
#
# Env vars:
#   TARGET_DEVICE     cannoli | churro (default: cannoli)
#   PROFILE           base | full (default: base)
#   EXTRA_PACKAGES    additional apk packages to include (e.g. "techo5-echod techo5-airplay2")
#   ALPINE_BRANCH     default: v3.25
#   ALPINE_MIRROR     default: https://dl-cdn.alpinelinux.org/alpine
#   LOCAL_APK_REPO    local repo dir (default: /work/out/apk-repo/<branch>)
#   ECHO64_REPO_URL   runtime repo URL written to /etc/apk/repositories in the image
#                     (default: https://b0bs0n.github.io/echo64/apk/<branch>)
#   SQFS_OUT          output SquashFS path
set -eu

TARGET_DEVICE="${TARGET_DEVICE:-cannoli}"
PROFILE="${PROFILE:-base}"
EXTRA_PACKAGES="${EXTRA_PACKAGES:-}"
ALPINE_BRANCH="${ALPINE_BRANCH:-v3.25}"
ALPINE_MIRROR="${ALPINE_MIRROR:-https://dl-cdn.alpinelinux.org/alpine}"
WORK_ROOT="${WORK_ROOT:-/work}"
LOCAL_APK_REPO="${LOCAL_APK_REPO:-${WORK_ROOT}/out/apk-repo/${ALPINE_BRANCH}}"
ECHO64_REPO_URL="${ECHO64_REPO_URL:-https://b0bs0n.github.io/echo64/apk/${ALPINE_BRANCH}}"
SQFS_OUT="${SQFS_OUT:-${WORK_ROOT}/out/system-${TARGET_DEVICE}-${PROFILE}.sqfs}"
ROOTFS_DIR="${ROOTFS_DIR:-${WORK_ROOT}/work/apk-rootfs-${TARGET_DEVICE}-${PROFILE}}"

case "${TARGET_DEVICE}" in
	cannoli|churro) ;;
	*) echo "ERROR: TARGET_DEVICE must be 'cannoli' or 'churro'" >&2; exit 1 ;;
esac

if [ "$(uname -m)" != "aarch64" ]; then
	echo "ERROR: build-image-from-apk.sh expects an aarch64 container (--platform linux/arm64)" >&2
	exit 1
fi

[ -f "${LOCAL_APK_REPO}/aarch64/APKINDEX.tar.gz" ] || {
	echo "ERROR: local apk repo not found at ${LOCAL_APK_REPO}/aarch64/APKINDEX.tar.gz (run scripts/build-aports.sh first)" >&2
	exit 1
}

apk add --no-cache squashfs-tools >/dev/null

PKGS="echo64-board-${TARGET_DEVICE}"
case "${PROFILE}" in
	base) ;;
	techo5)
		PKGS="${PKGS} echo64-bluetooth techo5-airplay2 techo5-echod"
		;;
	full)
		PKGS="${PKGS} echo64-bluetooth echo64-debug techo5-airplay2 techo5-echod"
		;;
	*)
		echo "ERROR: unknown PROFILE '${PROFILE}' (expected: base | techo5 | full)" >&2
		exit 1
		;;
esac
[ -n "${EXTRA_PACKAGES}" ] && PKGS="${PKGS} ${EXTRA_PACKAGES}"

rm -rf "${ROOTFS_DIR}"
mkdir -p "${ROOTFS_DIR}/etc/apk/keys"

# Trust official Alpine aarch64 keys + echo64 signing key(s)
cp -a /etc/apk/keys/* "${ROOTFS_DIR}/etc/apk/keys/"
for kdir in "${WORK_ROOT}/keys" "${WORK_ROOT}/out/apk-repo/keys"; do
	[ -d "${kdir}" ] || continue
	for k in "${kdir}"/*.pub; do
		[ -f "$k" ] && cp -a "$k" "${ROOTFS_DIR}/etc/apk/keys/"
	done
done

# Build-time repositories file points to the local signed apk repo
BUILD_REPOS="${ROOTFS_DIR}/etc/apk/repositories.build"
cat > "${BUILD_REPOS}" << EOF
${ALPINE_MIRROR}/${ALPINE_BRANCH}/main
${ALPINE_MIRROR}/${ALPINE_BRANCH}/community
${LOCAL_APK_REPO}
EOF

# Runtime repositories file inside the SquashFS points to the published repo URL
cat > "${ROOTFS_DIR}/etc/apk/repositories" << EOF
${ALPINE_MIRROR}/${ALPINE_BRANCH}/main
${ALPINE_MIRROR}/${ALPINE_BRANCH}/community
${ECHO64_REPO_URL}
EOF

echo "[image] Installing packages natively for ${TARGET_DEVICE} (${PROFILE}): ${PKGS}"
# shellcheck disable=SC2086
apk --root "${ROOTFS_DIR}" --initdb --no-cache \
	--keys-dir "${ROOTFS_DIR}/etc/apk/keys" \
	--repositories-file "${BUILD_REPOS}" \
	add ${PKGS}

rm -f "${BUILD_REPOS}"

# Verify init exists and zero secrets leaked
[ -x "${ROOTFS_DIR}/sbin/echo64-init" ] || {
	echo "ERROR: /sbin/echo64-init missing from rootfs!" >&2
	exit 1
}
rm -f "${ROOTFS_DIR}/root/.ssh/authorized_keys" \
      "${ROOTFS_DIR}/etc/wpa_supplicant/wpa_supplicant.conf" \
      "${ROOTFS_DIR}/etc/dropbear/dropbear_"*_host_key
rm -rf "${ROOTFS_DIR}/usr/share/doc" "${ROOTFS_DIR}/usr/share/man" \
       "${ROOTFS_DIR}/usr/share/info" "${ROOTFS_DIR}/usr/share/gtk-doc"

UNCOMP_MB="$(du -sm "${ROOTFS_DIR}" | awk '{print $1}')"
echo "[image] Installed package inventory (uncompressed=${UNCOMP_MB} MiB):"
apk --root "${ROOTFS_DIR}" info -vv | sort

mkdir -p "$(dirname "${SQFS_OUT}")"
rm -f "${SQFS_OUT}"
mksquashfs "${ROOTFS_DIR}" "${SQFS_OUT}" \
	-comp zstd -Xcompression-level 19 -b 262144 -no-exports -all-root -noappend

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
