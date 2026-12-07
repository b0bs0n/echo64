#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# build-mic.sh — Cross-compile echo64 unified mic stack (echo-micd, static
# echo-mic-ctl, and libasound_module_pcm_echo_mic.so ALSA ioplug plugin) for
# aarch64-linux-musl (Cortex-A55) against Alpine 3.25 aarch64 alsa-lib.
#
# Run inside an Alpine 3.22 container (zig 0.14.1) with /work mounted:
#   podman run --rm -v "$PWD":/work docker.io/library/alpine:3.22 \
#     /work/scripts/build-mic.sh
set -eu

ALPINE_MIRROR="${ALPINE_MIRROR:-https://dl-cdn.alpinelinux.org/alpine}"
ALPINE_BRANCH="${ALPINE_BRANCH:-v3.25}"
MIC_DIR="${MIC_DIR:-/work/mic}"
OUT_DIR="${OUT_DIR:-/work/out/mic}"
WORK_DIR="${WORK_DIR:-/work/work/dsp-build}"

echo "[mic] Installing host build tools..."
apk add --no-cache alpine-keys binutils zig >/dev/null

SYS="${WORK_DIR}/sysroot"
mkdir -p "${SYS}/etc/apk/keys" "${OUT_DIR}"

if [ ! -e "${SYS}/usr/include/alsa/pcm_ioplug.h" ] || \
   [ ! -e "${SYS}/usr/include/linux/input.h" ]; then
  echo "[mic] Creating Alpine ${ALPINE_BRANCH} aarch64 sysroot at ${SYS}..."
  rm -rf "${SYS}"
  mkdir -p "${SYS}/etc/apk/keys"
  cp -L /usr/share/apk/keys/aarch64/* "${SYS}/etc/apk/keys/"
  cat > "${SYS}/etc/apk/repositories" << REPOS
${ALPINE_MIRROR}/${ALPINE_BRANCH}/main
${ALPINE_MIRROR}/${ALPINE_BRANCH}/community
REPOS
  apk --arch aarch64 --root "${SYS}" --initdb --no-scripts --no-cache \
    --keys-dir "${SYS}/etc/apk/keys" \
    --repositories-file "${SYS}/etc/apk/repositories" \
    add musl-dev linux-headers alsa-lib-dev alsa-plugins >/dev/null
fi

export ZIG_GLOBAL_CACHE_DIR="${WORK_DIR}/zig-cache"
export ZIG_LOCAL_CACHE_DIR="${WORK_DIR}/zig-cache"

COMMON_FLAGS="-target aarch64-linux-musl -mcpu=cortex_a55 -std=c11 -Wall -Wextra -Werror -O3 -ffunction-sections -fdata-sections -isystem ${SYS}/usr/include -L${SYS}/usr/lib"

check_needed() {
  bin="$1"
  needed="$(readelf -d "${bin}" | sed -n 's/.*Shared library: \[\([^]]*\)\].*/\1/p')"
  echo "${needed}"
  if [ -z "${needed}" ]; then
    echo "ERROR: failed to read NEEDED entries from ${bin}" >&2
    exit 1
  fi
  for lib in ${needed}; do
    case "${lib}" in
      libasound.so.2|libc.musl-aarch64.so.1|libc.so) ;;
      *)
        echo "ERROR: unexpected dependency in ${bin}: ${lib}" >&2
        exit 1
        ;;
    esac
  done
}

echo "[mic] Building echo-mic-ctl (static)..."
# shellcheck disable=SC2086
zig cc ${COMMON_FLAGS} -static \
  -Wl,--gc-sections -Wl,-s \
  "${MIC_DIR}/echo_mic_ctl.c" \
  -lm \
  -o "${OUT_DIR}/echo-mic-ctl"

echo "[mic] Building echo-micd (ALSA UL9 + evdev + in-process NEON FlushLock v2)..."
# shellcheck disable=SC2086
zig cc ${COMMON_FLAGS} \
  -fno-math-errno -fno-trapping-math -ffp-contract=fast -fassociative-math -freciprocal-math \
  -DECHO_MIC_USE_ALSA -DMAX_MICS=3 \
  -Wl,--gc-sections -Wl,-s \
  "${MIC_DIR}/echo_micd.c" \
  "${MIC_DIR}/echo_mic_hw.c" \
  "${MIC_DIR}/echo_mic_dsp.c" \
  "${MIC_DIR}/echo_mic_flushlock.c" \
  -lasound -lm -lpthread \
  -o "${OUT_DIR}/echo-micd"
check_needed "${OUT_DIR}/echo-micd"

SO="${OUT_DIR}/libasound_module_pcm_echo_mic.so"
echo "[mic] Building libasound_module_pcm_echo_mic.so (ALSA ioplug)..."
# shellcheck disable=SC2086
zig cc ${COMMON_FLAGS} -fPIC -DPIC -fvisibility=hidden -shared \
  -Wl,--gc-sections -Wl,-s \
  "${MIC_DIR}/alsa_ioplug_echo_mic.c" \
  -lasound \
  -o "${SO}"

echo "[mic] Verifying exported ALSA ioplug symbols and deps..."
nm -D --defined-only "${SO}"
nm -D --defined-only "${SO}" | grep -q "_snd_pcm_echo_mic_open"
nm -D --defined-only "${SO}" | grep -q "__snd_pcm_echo_mic_open_dlsym_pcm_001"
if nm -D --undefined-only "${SO}" | grep -q "snd_dlsym_start"; then
  echo "ERROR: echo_mic plugin references snd_dlsym_start (missing -DPIC)" >&2
  exit 1
fi
check_needed "${SO}"

cp "${MIC_DIR}/asound.cannoli.mic.conf" "${OUT_DIR}/asound.cannoli.mic.conf"
cp "${MIC_DIR}/asound.churro.mic.conf" "${OUT_DIR}/asound.churro.mic.conf"

ls -lh "${OUT_DIR}/"
echo "[mic] Done."
