#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# build-airplay2.sh — Cross-compile AirPlay 2 (shairport-sync 5.6.3 + nqptp 1.2.9)
# for aarch64-linux-musl (Cortex-A55) against Alpine 3.25 aarch64 libraries.
#
# Run inside an Alpine 3.22 container (zig 0.14.1; Alpine 3.25 zig 0.17 segfaults) with /work mounted:
#   podman run --rm -v "$PWD":/work docker.io/library/alpine:3.22 \
#     /work/scripts/build-airplay2.sh
#
# Outputs:
#   /work/out/airplay2/techo5-shairport-sync  (AirPlay 2, static minimal FFmpeg ALAC/AAC/swresample)
#   /work/out/airplay2/techo5-nqptp           (PTP clock daemon with -u <user> privilege drop)
set -eu

ALPINE_MIRROR="${ALPINE_MIRROR:-https://dl-cdn.alpinelinux.org/alpine}"
ALPINE_BRANCH="${ALPINE_BRANCH:-v3.25}"
PATCH_DIR="${PATCH_DIR:-/work/patches/airplay2}"
OUT_DIR="${OUT_DIR:-/work/out/airplay2}"
WORK_DIR="${WORK_DIR:-/work/work/airplay2-build}"
JOBS="${JOBS:-4}"

SPS_VERSION="5.6.3"
SPS_SHA256="670f9cefdb9c2d70f7df71890e63ab0a31d08a815dd0734245d935bfd01e766e"
NQPTP_VERSION="1.2.9"
NQPTP_SHA256="6aa1d73b8ee760bf19378c319db0d0537a867ff961764b150e19f87d96a02210"
FF_VERSION="8.1.2"
FF_SHA256="464beb5e7bf0c311e68b45ae2f04e9cc2af88851abb4082231742a74d97b524c"

DEV_PACKAGES="musl-dev libplist-dev libsodium-dev libgcrypt-dev util-linux-dev libconfig-dev popt-dev openssl-dev avahi-dev soxr-dev"

echo "[airplay2] Installing host build tools..."
apk add --no-cache \
  autoconf automake libtool pkgconf xxd libplist-util curl xz make patch zig >/dev/null

SYS="${WORK_DIR}/sysroot"
DL="${WORK_DIR}/dl"
BIN="${WORK_DIR}/bin"
mkdir -p "${SYS}/etc/apk/keys" "${DL}" "${BIN}" "${OUT_DIR}"

if [ ! -e "${SYS}/usr/include/plist/plist.h" ]; then
  echo "[airplay2] Creating Alpine ${ALPINE_BRANCH} aarch64 sysroot at ${SYS}..."
  rm -rf "${SYS}"
  mkdir -p "${SYS}/etc/apk/keys"
  # Use the container's trusted alpine-keys package (carries official aarch64 signing keys)
  cp -a /usr/share/apk/keys/aarch64/* "${SYS}/etc/apk/keys/"
  cat > "${SYS}/etc/apk/repositories" << REPOS
${ALPINE_MIRROR}/${ALPINE_BRANCH}/main
${ALPINE_MIRROR}/${ALPINE_BRANCH}/community
REPOS
  # shellcheck disable=SC2086
  apk --arch aarch64 --root "${SYS}" --initdb --no-scripts --no-cache \
    --keys-dir "${SYS}/etc/apk/keys" \
    --repositories-file "${SYS}/etc/apk/repositories" \
    add ${DEV_PACKAGES} >/dev/null
fi

fetch() {
  name="$1"
  url="$2"
  want="$3"
  f="${DL}/${name}"
  if [ ! -f "${f}" ]; then
    echo "[airplay2] Downloading ${name}..."
    curl -fsSL -o "${f}.part" "${url}"
    mv "${f}.part" "${f}"
  fi
  echo "${want}  ${f}" | sha256sum -c -
}

fetch "shairport-sync-${SPS_VERSION}.tar.gz" \
  "https://github.com/mikebrady/shairport-sync/archive/refs/tags/${SPS_VERSION}.tar.gz" \
  "${SPS_SHA256}"
fetch "nqptp-${NQPTP_VERSION}.tar.gz" \
  "https://github.com/mikebrady/nqptp/archive/refs/tags/${NQPTP_VERSION}.tar.gz" \
  "${NQPTP_SHA256}"
fetch "ffmpeg-${FF_VERSION}.tar.xz" \
  "https://ffmpeg.org/releases/ffmpeg-${FF_VERSION}.tar.xz" \
  "${FF_SHA256}"

# Zig cross-compiler wrappers targeting aarch64-linux-musl (Cortex-A55) against Alpine 3.25 sysroot
cat > "${BIN}/a64cc" << EOF
#!/bin/sh
exec zig cc -target aarch64-linux-musl -mcpu=cortex_a55 -isystem "${SYS}/usr/include" -L"${SYS}/usr/lib" "\$@"
EOF
cat > "${BIN}/a64cxx" << EOF
#!/bin/sh
exec zig c++ -target aarch64-linux-musl -mcpu=cortex_a55 -isystem "${SYS}/usr/include" -L"${SYS}/usr/lib" "\$@"
EOF
cat > "${BIN}/hostcc" << 'EOF'
#!/bin/sh
exec zig cc "$@"
EOF
cat > "${BIN}/a64ar" << 'EOF'
#!/bin/sh
exec zig ar "$@"
EOF
cat > "${BIN}/a64ranlib" << 'EOF'
#!/bin/sh
exec zig ranlib "$@"
EOF
chmod 0755 "${BIN}/a64cc" "${BIN}/a64cxx" "${BIN}/hostcc" "${BIN}/a64ar" "${BIN}/a64ranlib"

export PATH="${BIN}:${PATH}"
export CC="a64cc" CXX="a64cxx" AR="a64ar" RANLIB="a64ranlib"
export LDFLAGS="-s"
export ZIG_GLOBAL_CACHE_DIR="${WORK_DIR}/zig-cache"
export ZIG_LOCAL_CACHE_DIR="${WORK_DIR}/zig-cache"
export ac_cv_func_malloc_0_nonnull="yes"
export ac_cv_func_realloc_0_nonnull="yes"

BUILD_TRIPLET="$(uname -m)-unknown-linux-musl"
HOSTS="--host=aarch64-linux-musl --build=${BUILD_TRIPLET}"

unpack() {
  tarball="$1"
  dir="$2"
  rm -rf "${WORK_DIR}/${dir}"
  mkdir -p "${WORK_DIR}/${dir}"
  tar -xf "${DL}/${tarball}" -C "${WORK_DIR}/${dir}" --strip-components=1
}

echo "[airplay2] Building minimal static FFmpeg ${FF_VERSION} (ALAC/AAC/swresample)..."
unpack "ffmpeg-${FF_VERSION}.tar.xz" ffmpeg
FF_OUT="${WORK_DIR}/ffmpeg-out"
rm -rf "${FF_OUT}"
(
  cd "${WORK_DIR}/ffmpeg"
  ./configure --prefix="${FF_OUT}" \
    --enable-cross-compile --target-os=linux --arch=aarch64 --enable-neon \
    --cc=a64cc --host-cc=hostcc --ar=a64ar --ranlib=a64ranlib --strip=true --pkg-config=pkg-config \
    --disable-autodetect --disable-everything --disable-doc --disable-debug --disable-programs \
    --disable-avdevice --disable-avfilter --disable-swscale --disable-network \
    --enable-static --disable-shared --enable-pthreads \
    --enable-avcodec --enable-avformat --enable-avutil --enable-swresample \
    --enable-decoder=alac,aac >/dev/null
  make -j"${JOBS}" >/dev/null
  make install >/dev/null
)

echo "[airplay2] Building nqptp ${NQPTP_VERSION}..."
unpack "nqptp-${NQPTP_VERSION}.tar.gz" nqptp
(
  cd "${WORK_DIR}/nqptp"
  patch -p1 --forward --no-backup-if-mismatch < "${PATCH_DIR}/nqptp-run-as-user.patch"
  autoreconf -fi >/dev/null 2>&1
  # shellcheck disable=SC2086
  ./configure ${HOSTS} --prefix=/usr >/dev/null
  make -j"${JOBS}" >/dev/null
)

echo "[airplay2] Building shairport-sync ${SPS_VERSION} with AirPlay 2..."
unpack "shairport-sync-${SPS_VERSION}.tar.gz" shairport-sync
(
  cd "${WORK_DIR}/shairport-sync"
  for p in shairport-sync-stdout-delay shairport-sync-ssrc0-fallback shairport-sync-ma-format; do
    patch -p1 --forward --no-backup-if-mismatch < "${PATCH_DIR}/${p}.patch"
  done
  export PKG_CONFIG_SYSROOT_DIR=""
  export PKG_CONFIG_LIBDIR="${FF_OUT}/lib/pkgconfig:${SYS}/usr/lib/pkgconfig:${SYS}/usr/share/pkgconfig"
  autoreconf -fi >/dev/null 2>&1
  # shellcheck disable=SC2086
  ./configure ${HOSTS} --prefix=/usr --sysconfdir=/etc \
    --with-airplay-2 --with-avahi --with-ssl=openssl --with-soxr --with-stdout --with-metadata >/dev/null
  make -j"${JOBS}" >/dev/null
)

# Verify AirPlay 2 was enabled and nqptp/shairport-sync share the same SHM layout version
smi() {
  grep -o 'NQPTP_SHM_STRUCTURES_VERSION [0-9]*' "$1/nqptp-shm-structures.h" | cut -d' ' -f2
}
SV="$(smi "${WORK_DIR}/shairport-sync")"
NV="$(smi "${WORK_DIR}/nqptp")"
grep -q '^#define CONFIG_AIRPLAY_2 1' "${WORK_DIR}/shairport-sync/config.h" || {
  echo "ERROR: shairport-sync was built without CONFIG_AIRPLAY_2!" >&2
  exit 1
}
[ -n "${SV}" ] && [ "${SV}" = "${NV}" ] || {
  echo "ERROR: nqptp SHM mismatch: shairport-sync=${SV}, nqptp=${NV}" >&2
  exit 1
}

install -m 0755 "${WORK_DIR}/shairport-sync/shairport-sync" "${OUT_DIR}/techo5-shairport-sync"
install -m 0755 "${WORK_DIR}/nqptp/nqptp" "${OUT_DIR}/techo5-nqptp"

echo "[airplay2] Built AirPlay 2 (shairport-sync ${SPS_VERSION}, nqptp ${NQPTP_VERSION}, smi${NV}):"
ls -lh "${OUT_DIR}/techo5-shairport-sync" "${OUT_DIR}/techo5-nqptp"
sha256sum "${OUT_DIR}/techo5-shairport-sync" "${OUT_DIR}/techo5-nqptp"
