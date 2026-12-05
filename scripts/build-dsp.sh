#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# build-dsp.sh — Cross-compile echo64 ARMv8 NEON ALSA extplug playback DSPs
# (cannoli and/or churro), static echo-dsp-ctl, and echo-dsp-play for
# aarch64-linux-musl (Cortex-A55) against Alpine 3.25 aarch64 alsa-lib, plus
# extract speexrate rate-converter plugin for 96 kHz resampling on cannoli.
#
# Run inside an Alpine 3.22 container (zig 0.14.1) with /work mounted:
#   podman run --rm -v "$PWD":/work docker.io/library/alpine:3.22 \
#     /work/scripts/build-dsp.sh [cannoli|churro|all]
set -eu

TARGET="${1:-all}"
case "${TARGET}" in
  cannoli|churro|all) ;;
  *)
    echo "Usage: $0 [cannoli|churro|all]" >&2
    exit 1
    ;;
esac

ALPINE_MIRROR="${ALPINE_MIRROR:-https://dl-cdn.alpinelinux.org/alpine}"
ALPINE_BRANCH="${ALPINE_BRANCH:-v3.25}"
DSP_DIR="${DSP_DIR:-/work/dsp}"
OUT_DIR="${OUT_DIR:-/work/out/dsp}"
WORK_DIR="${WORK_DIR:-/work/work/dsp-build}"

echo "[dsp] Installing host build tools..."
apk add --no-cache alpine-keys binutils zig >/dev/null

SYS="${WORK_DIR}/sysroot"
mkdir -p "${SYS}/etc/apk/keys" "${OUT_DIR}"

if [ ! -e "${SYS}/usr/include/alsa/pcm_extplug.h" ] || \
   [ ! -e "${SYS}/usr/lib/alsa-lib/libasound_module_rate_speexrate.so" ]; then
  echo "[dsp] Creating Alpine ${ALPINE_BRANCH} aarch64 sysroot at ${SYS}..."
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
    add musl-dev alsa-lib-dev alsa-plugins >/dev/null
fi

export ZIG_GLOBAL_CACHE_DIR="${WORK_DIR}/zig-cache"
export ZIG_LOCAL_CACHE_DIR="${WORK_DIR}/zig-cache"

COMMON_FLAGS="-target aarch64-linux-musl -mcpu=cortex_a55 -std=c11 -Wall -Wextra -Werror -O3 -ffunction-sections -fdata-sections -isystem ${SYS}/usr/include -L${SYS}/usr/lib"

echo "[dsp] Building echo-dsp-ctl (static)..."
# shellcheck disable=SC2086
zig cc ${COMMON_FLAGS} -static \
  -Wl,--gc-sections -Wl,-s \
  "${DSP_DIR}/echo_dsp_ctl.c" \
  -o "${OUT_DIR}/echo-dsp-ctl"

echo "[dsp] Building echo-dsp-play..."
# shellcheck disable=SC2086
zig cc ${COMMON_FLAGS} \
  -Wl,--gc-sections -Wl,-s \
  "${DSP_DIR}/echo_dsp_play.c" \
  -lasound \
  -o "${OUT_DIR}/echo-dsp-play"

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

build_board() {
  board="$1"
  so="${OUT_DIR}/libasound_module_pcm_${board}_dsp.so"

  echo "[dsp] Building libasound_module_pcm_${board}_dsp.so..."
  # shellcheck disable=SC2086
  zig cc ${COMMON_FLAGS} -fPIC -DPIC -fvisibility=hidden -shared \
    -Wl,--gc-sections -Wl,-s \
    "${DSP_DIR}/${board}_dsp.c" "${DSP_DIR}/alsa_extplug_${board}.c" \
    -lasound -lm \
    -o "${so}"

  cp "${DSP_DIR}/asound.${board}.conf" "${OUT_DIR}/asound.${board}.conf"

  echo "[dsp] Verifying exported plugin symbols and deps for ${board}..."
  nm -D --defined-only "${so}"
  nm -D --defined-only "${so}" | grep -q "_snd_pcm_${board}_dsp_open"
  nm -D --defined-only "${so}" | grep -q "__snd_pcm_${board}_dsp_open_dlsym_pcm_001"
  if nm -D --undefined-only "${so}" | grep -q "snd_dlsym_start"; then
    echo "ERROR: ${board} plugin references snd_dlsym_start (missing -DPIC)" >&2
    exit 1
  fi
  check_needed "${so}"

  echo "[dsp] Cross-compiling aarch64 NEON test_${board}_dsp (compile check)..."
  # shellcheck disable=SC2086
  zig cc ${COMMON_FLAGS} -static \
    "${DSP_DIR}/${board}_dsp.c" "${DSP_DIR}/test_${board}_dsp.c" \
    -lm \
    -o "${WORK_DIR}/test_${board}_dsp_aarch64"
  rm -f "${WORK_DIR}/test_${board}_dsp_aarch64"
}

echo "[dsp] Extracting speexrate rate-converter plugin..."
cp -L "${SYS}/usr/lib/alsa-lib/libasound_module_rate_speexrate.so" \
  "${OUT_DIR}/libasound_module_rate_speexrate.so"
ln -sf libasound_module_rate_speexrate.so \
  "${OUT_DIR}/libasound_module_rate_speexrate_medium.so"
ln -sf libasound_module_rate_speexrate.so \
  "${OUT_DIR}/libasound_module_rate_speexrate_best.so"
check_needed "${OUT_DIR}/libasound_module_rate_speexrate.so"

if [ "${TARGET}" = "cannoli" ] || [ "${TARGET}" = "all" ]; then
  build_board cannoli
fi

if [ "${TARGET}" = "churro" ] || [ "${TARGET}" = "all" ]; then
  build_board churro
fi

ls -lh "${OUT_DIR}/"
echo "[dsp] Done (target=${TARGET})."
