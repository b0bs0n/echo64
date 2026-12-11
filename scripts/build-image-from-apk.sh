#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Assemble a flashable zstd-19 SquashFS rootfs natively on aarch64 Alpine 3.25
# via `echo64-ota build-rootfs` (sharing the exact rootfs staging & scrubbing engine).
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

if [ -z "${SOURCE_DATE_EPOCH:-}" ]; then
	SOURCE_DATE_EPOCH="$(git -c safe.directory="${WORK_ROOT}" -C "${WORK_ROOT}" log -1 --format=%ct 2>/dev/null || true)"
	SOURCE_DATE_EPOCH="${SOURCE_DATE_EPOCH:-0}"
fi
case "${SOURCE_DATE_EPOCH}" in
	*[!0-9]*|'') echo "ERROR: SOURCE_DATE_EPOCH must be a numeric Unix time ('${SOURCE_DATE_EPOCH}')" >&2; exit 1 ;;
esac

if [ "$(uname -m)" != "aarch64" ]; then
	echo "ERROR: build-image-from-apk.sh expects an aarch64 container (--platform linux/arm64)" >&2
	exit 1
fi
[ -f "${LOCAL_APK_REPO}/aarch64/APKINDEX.tar.gz" ] || {
	echo "ERROR: local apk repo not found at ${LOCAL_APK_REPO}/aarch64/APKINDEX.tar.gz" >&2
	exit 1
}

if [ ! -x /tmp/echo64-ota-host ]; then
	mkdir -p "${WORK_ROOT}/work/aports-cache/apk"
	apk add --cache-dir "${WORK_ROOT}/work/aports-cache/apk" gcc linux-headers musl-dev squashfs-tools >/dev/null
	cc -std=c11 -Wall -Wextra -Werror -O2 \
		-I"${WORK_ROOT}/flasher" \
		-o /tmp/echo64-ota-host \
		"${WORK_ROOT}/aports/echo64-base/echo64-ota.c"
fi

echo "[image] Building ${SQFS_OUT} (${TARGET_DEVICE} / ${PROFILE}, SOURCE_DATE_EPOCH=${SOURCE_DATE_EPOCH})..."
/tmp/echo64-ota-host build-rootfs \
	--board "${TARGET_DEVICE}" \
	--profile "${PROFILE}" \
	--repo "${LOCAL_APK_REPO}" \
	--keys-dir "${TRUST_KEYS_DIR}" \
	--mirror "${ALPINE_MIRROR}" \
	--branch "${ALPINE_BRANCH}" \
	--extra "${EXTRA_PACKAGES}" \
	--epoch "${SOURCE_DATE_EPOCH}" \
	--out "${SQFS_OUT}"

if unsquashfs -l "${SQFS_OUT}" | grep -Eq '(/authorized_keys|/etc/wpa_supplicant/wpa_supplicant\.conf|/dropbear_.*_host_key)$'; then
	echo "ERROR: ${SQFS_OUT} contains baked-in credentials or host keys!" >&2
	exit 1
fi
echo "[image] Built ${SQFS_OUT}: $(ls -lh "${SQFS_OUT}" | awk '{print $5}') (limit 125.02 MiB)."
