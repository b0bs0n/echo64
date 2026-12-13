#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Build echo64 Alpine apk packages natively inside an aarch64 alpine:3.25 container
# and generate a signed static apk repository under /work/out/apk-repo/<branch>/aarch64.
#
# Uses container-local /tmp for abuild staging (avoids APFS/virtiofs chown issues on macOS),
# installs the union of build dependencies once, and runs `abuild -d` so runtime packages
# (and their post-install hooks) never execute inside the build container.
#
# Optional env vars:
#   ALPINE_BRANCH        (default: v3.25)
#   APK_SIGN_KEY         (path to RSA private key; ephemeral dev key generated if omitted)
#   APK_KEY_NAME         (public key basename, default: echo64-2026.rsa.pub)
#   ECHO64_DEV_KEYS      (set to 1 for local/PR dev builds without APK_SIGN_KEY to embed ephemeral key)
#   ECHO64_PKGREL        (override the per-package pkgrel derived from git history of its inputs)
#   ECHO64_REPO_URL      (override repo URL written into echo64-keys/echo64.list)
#   TECHO5_SRC           (path to techo5 checkout when building techo5-echod)
#   ECHO64_BOOT_DIR      (dir containing <board>-612-boot-a.itb when building echo64-boot)
set -eu

ALPINE_BRANCH="${ALPINE_BRANCH:-v3.25}"
WORK_ROOT="${ECHO64_SRC:-/work}"
APORTS_DIR="${WORK_ROOT}/aports"
REPO_ROOT="${REPO_ROOT:-${WORK_ROOT}/out/apk-repo/${ALPINE_BRANCH}}"
CACHE_DIR="${WORK_ROOT}/work/aports-cache"
WORK_DIR="${WORK_DIR:-/tmp/aports-build}"
KEY_DIR="${WORK_DIR}/keys"
APK_KEY_NAME="${APK_KEY_NAME:-echo64-2026.rsa.pub}"

CORE_PKGS="echo64-keys echo64-firmware-mt7663 echo64-base echo64-dsp echo64-mic echo64-board echo64-bluetooth echo64-debug"

if [ $# -gt 0 ]; then
	if [ "$1" = "all" ]; then
		PKGS="${CORE_PKGS} techo5-models techo5-airplay2 techo5-librespot techo5-tailscale"
		[ -n "${TECHO5_SRC:-}" ] && PKGS="${PKGS} techo5-echod techo5-aec"
		if [ -f "${ECHO64_BOOT_DIR:-${WORK_ROOT}/out}/cannoli-612-boot-a.itb" ] && \
		   [ -f "${ECHO64_BOOT_DIR:-${WORK_ROOT}/out}/churro-612-boot-a.itb" ]; then
			PKGS="${PKGS} echo64-boot"
		fi
	else
		PKGS="$*"
	fi
else
	PKGS="${CORE_PKGS}"
fi

echo "[aports] Host arch: $(uname -m), Alpine $(cat /etc/alpine-release)"
if [ "$(uname -m)" != "aarch64" ]; then
	echo "ERROR: build-aports.sh expects an aarch64 container (--platform linux/arm64)" >&2
	exit 1
fi

mkdir -p "${CACHE_DIR}/apk" "${CACHE_DIR}/distfiles" "${CACHE_DIR}/go-cache" "${CACHE_DIR}/gomod-cache" "${CACHE_DIR}/cargo-home"

# Compute build-time makedepends union for requested packages so abuild -d runs cleanly once
BUILD_TOOLS="alpine-sdk sudo python3 linux-headers alsa-lib-dev alsa-plugins"
for pkg in ${PKGS}; do
	case "$pkg" in
		techo5-airplay2)
			BUILD_TOOLS="${BUILD_TOOLS} autoconf automake avahi-dev libconfig-dev libgcrypt-dev libplist-dev libplist-util libsodium-dev libtool openssl-dev pkgconf popt-dev soxr-dev util-linux-dev xxd"
			;;
		techo5-librespot)
			BUILD_TOOLS="${BUILD_TOOLS} cargo patch rust"
			;;
		techo5-aec)
			BUILD_TOOLS="${BUILD_TOOLS} pkgconf webrtc-audio-processing-1-dev"
			;;
		techo5-echod|techo5-tailscale)
			BUILD_TOOLS="${BUILD_TOOLS} go"
			;;
	esac
done

echo "[aports] Installing build toolchain..."
# shellcheck disable=SC2086
apk add --cache-dir "${CACHE_DIR}/apk" ${BUILD_TOOLS} >/dev/null

# Repo paths that feed each package. pkgrel counts only commits touching these, so an
# unrelated change never republishes an identical package under a new version.
pkg_inputs() {
	case "$1" in
		echo64-keys) echo "aports/echo64-keys keys" ;;
		echo64-firmware-mt7663) echo "aports/echo64-firmware-mt7663" ;;
		echo64-base) echo "aports/echo64-base flasher/echo64_boards.h scripts/reboot-bootloader-arm64.S" ;;
		echo64-bluetooth) echo "aports/echo64-bluetooth" ;;
		echo64-debug) echo "aports/echo64-debug" ;;
		echo64-dsp) echo "aports/echo64-dsp dsp" ;;
		echo64-mic) echo "aports/echo64-mic mic" ;;
		echo64-board) echo "aports/echo64-board" ;;
		echo64-boot) echo "aports/echo64-boot configs dts patches/mt8519-612 scripts/build-boot-fit.sh scripts/stage1-init.sh scripts/reboot-bootloader-arm64.S" ;;
		techo5-models) echo "aports/techo5-models" ;;
		techo5-airplay2) echo "aports/techo5-airplay2 patches/airplay2" ;;
		techo5-librespot) echo "aports/techo5-librespot patches/librespot" ;;
		techo5-aec) echo "aports/techo5-aec" ;;
		techo5-tailscale) echo "aports/techo5-tailscale" ;;
		# _techo5_commit lives in the APKBUILD, so bumping the pin bumps pkgrel
		techo5-echod) echo "aports/techo5-echod" ;;
		*) return 1 ;;
	esac
}

PKGREL_FROM_GIT=1
if [ -n "${ECHO64_PKGREL:-}" ]; then
	case "${ECHO64_PKGREL}" in
		*[!0-9]*) echo "ERROR: ECHO64_PKGREL must be numeric ('${ECHO64_PKGREL}')" >&2; exit 1 ;;
	esac
	PKGREL_FROM_GIT=0
	echo "[aports] Using pkgrel=${ECHO64_PKGREL} for all packages (ECHO64_PKGREL)"
elif [ ! -e "${WORK_ROOT}/.git" ] || ! command -v git >/dev/null 2>&1; then
	if [ "${ECHO64_DEV_KEYS:-0}" = "1" ]; then
		PKGREL_FROM_GIT=0
		ECHO64_PKGREL=0
		echo "[aports] WARNING: ${WORK_ROOT} has no usable git history; using pkgrel=0 (dev build)" >&2
	else
		echo "ERROR: ${WORK_ROOT} has no usable git history; pass ECHO64_PKGREL=<n> or ECHO64_DEV_KEYS=1" >&2
		exit 1
	fi
elif [ "$(git -c safe.directory="${WORK_ROOT}" -C "${WORK_ROOT}" rev-parse --is-shallow-repository)" = "true" ]; then
	echo "[aports] WARNING: shallow checkout; per-package pkgrel will be too low (fetch full history)" >&2
fi

pkgrel_for() {
	if [ "${PKGREL_FROM_GIT}" = "0" ]; then
		echo "${ECHO64_PKGREL}"
		return 0
	fi
	inputs="$(pkg_inputs "$1")" || { echo "ERROR: no pkgrel input paths mapped for package '$1'" >&2; return 1; }
	for path in ${inputs}; do
		[ -e "${WORK_ROOT}/${path}" ] || { echo "ERROR: pkgrel input '${path}' for $1 does not exist" >&2; return 1; }
	done
	# shellcheck disable=SC2086
	rel="$(git -c safe.directory="${WORK_ROOT}" -C "${WORK_ROOT}" rev-list --full-history --count HEAD -- ${inputs})" || return 1
	case "${rel}" in
		''|*[!0-9]*) echo "ERROR: failed to derive numeric pkgrel for $1 ('${rel}')" >&2; return 1 ;;
	esac
	echo "${rel}"
}

if ! id builder >/dev/null 2>&1; then
	adduser -D -G abuild builder
	echo "builder ALL=(ALL) NOPASSWD: ALL" > /etc/sudoers.d/builder
	chmod 440 /etc/sudoers.d/builder
fi

rm -rf "${WORK_DIR}"
mkdir -p "${REPO_ROOT}/aarch64" "${WORK_DIR}/stage/echo64" "${WORK_DIR}/packages/echo64/aarch64" "${KEY_DIR}"

# Configure signing key (supplied real key or ephemeral dev key)
KEY_STEM="${APK_KEY_NAME%.pub}"
if [ -n "${APK_SIGN_KEY:-}" ]; then
	[ -r "${APK_SIGN_KEY}" ] || { echo "ERROR: APK_SIGN_KEY not readable: ${APK_SIGN_KEY}" >&2; exit 1; }
	cp "${APK_SIGN_KEY}" "${KEY_DIR}/${KEY_STEM}"
	openssl rsa -in "${KEY_DIR}/${KEY_STEM}" -pubout -out "${KEY_DIR}/${APK_KEY_NAME}" 2>/dev/null
	if [ -f "${WORK_ROOT}/keys/${APK_KEY_NAME}" ]; then
		cmp -s "${WORK_ROOT}/keys/${APK_KEY_NAME}" "${KEY_DIR}/${APK_KEY_NAME}" || {
			echo "ERROR: ${WORK_ROOT}/keys/${APK_KEY_NAME} does not match APK_SIGN_KEY!" >&2
			exit 1
		}
	fi
else
	if [ ! -f "${CACHE_DIR}/${KEY_STEM}" ]; then
		echo "[aports] Generating ephemeral 4096-bit dev key (${APK_KEY_NAME})..."
		openssl genrsa -out "${CACHE_DIR}/${KEY_STEM}" 4096 2>/dev/null
		openssl rsa -in "${CACHE_DIR}/${KEY_STEM}" -pubout -out "${CACHE_DIR}/${APK_KEY_NAME}" 2>/dev/null
	fi
	cp "${CACHE_DIR}/${KEY_STEM}" "${KEY_DIR}/${KEY_STEM}"
	cp "${CACHE_DIR}/${APK_KEY_NAME}" "${KEY_DIR}/${APK_KEY_NAME}"
fi
chmod 600 "${KEY_DIR}/${KEY_STEM}"
chmod 644 "${KEY_DIR}/${APK_KEY_NAME}"
cp "${KEY_DIR}/${APK_KEY_NAME}" "/etc/apk/keys/${APK_KEY_NAME}"

# Determine which public keys echo64-keys packages into /etc/apk/keys/.
# By default, ONLY committed keys/*.pub are packaged (failing closed if absent) so an
# unprivileged build job's ephemeral key can never leak into a release echo64-keys package.
# Pass ECHO64_DEV_KEYS=1 explicitly for PR smoke-tests or local builds without APK_SIGN_KEY.
mkdir -p "${WORK_DIR}/stage/keys"
if [ "${ECHO64_DEV_KEYS:-0}" = "1" ]; then
	if [ -n "${APK_SIGN_KEY:-}" ]; then
		echo "ERROR: ECHO64_DEV_KEYS=1 must not be combined with APK_SIGN_KEY" >&2
		exit 1
	fi
	echo "[aports] ECHO64_DEV_KEYS=1: packaging ephemeral dev key (${APK_KEY_NAME}) into echo64-keys."
	cp "${KEY_DIR}/${APK_KEY_NAME}" "${WORK_DIR}/stage/keys/${APK_KEY_NAME}"
else
	if [ ! -d "${WORK_ROOT}/keys" ] || ! ls "${WORK_ROOT}/keys"/*.pub >/dev/null 2>&1; then
		echo "ERROR: no committed public keys in ${WORK_ROOT}/keys/*.pub (commit keys/${APK_KEY_NAME} or set ECHO64_DEV_KEYS=1 for local dev)" >&2
		exit 1
	fi
	cp "${WORK_ROOT}/keys"/*.pub "${WORK_DIR}/stage/keys/"
fi

mkdir -p "${WORK_ROOT}/out/apk-repo/keys"
cp "${KEY_DIR}/${APK_KEY_NAME}" "${WORK_ROOT}/out/apk-repo/keys/${APK_KEY_NAME}"

mkdir -p /home/builder/.abuild
cp "${KEY_DIR}/${KEY_STEM}" "/home/builder/.abuild/${KEY_STEM}"
cp "${KEY_DIR}/${APK_KEY_NAME}" "/home/builder/.abuild/${APK_KEY_NAME}"
cat > /home/builder/.abuild/abuild.conf << EOF
PACKAGER="Louis <louis@dnge.de>"
PACKAGER_PRIVKEY="/home/builder/.abuild/${KEY_STEM}"
REPODEST="${WORK_DIR}/packages"
SRCDEST="${CACHE_DIR}/distfiles"
JOBS="$(nproc)"
EOF

# Stage aports into container-local /tmp so abuild never mutates /work
cp -a "${APORTS_DIR}"/. "${WORK_DIR}/stage/echo64/"
if [ -n "${ECHO64_REPO_URL:-}" ]; then
	printf '%s\n' "${ECHO64_REPO_URL}" > "${WORK_DIR}/stage/echo64/echo64-keys/echo64.list"
fi

# Inject per-package monotonic pkgrel into staged APKBUILDs
for p in ${PKGS}; do
	if [ -f "${WORK_DIR}/stage/echo64/${p}/APKBUILD" ]; then
		rel="$(pkgrel_for "${p}")" || exit 1
		sed -i "s/^pkgrel=.*/pkgrel=${rel}/" "${WORK_DIR}/stage/echo64/${p}/APKBUILD"
	fi
done

chown -R builder:abuild /home/builder/.abuild "${WORK_DIR}" "${CACHE_DIR}"

for pkg in ${PKGS}; do
	pdir="${WORK_DIR}/stage/echo64/${pkg}"
	if [ ! -f "${pdir}/APKBUILD" ]; then
		echo "ERROR: APKBUILD not found for package '${pkg}' (${pdir})" >&2
		exit 1
	fi
	echo "[aports] === Building ${pkg} (pkgrel=$(sed -n 's/^pkgrel=//p' "${pdir}/APKBUILD")) ==="
	su -s /bin/sh builder -c "
		set -eu
		export ECHO64_SRC='${WORK_ROOT}'
		export ECHO64_KEY_DIR='${WORK_DIR}/stage/keys'
		export TECHO5_SRC='${TECHO5_SRC:-}'
		export ECHO64_BOOT_DIR='${ECHO64_BOOT_DIR:-${WORK_ROOT}/out}'
		export GOCACHE='${CACHE_DIR}/go-cache'
		export GOMODCACHE='${CACHE_DIR}/gomod-cache'
		export CARGO_HOME='${CACHE_DIR}/cargo-home'
		cd '${pdir}'
		abuild checksum
		abuild -d -f
	"
done

# Publish flat standard Alpine repo structure: out/apk-repo/<branch>/aarch64/
if [ "${1:-}" = "all" ]; then
	rm -f "${REPO_ROOT}/aarch64"/*.apk "${REPO_ROOT}/aarch64/APKINDEX.tar.gz"
fi
cp -a "${WORK_DIR}/packages/echo64/aarch64"/*.apk "${REPO_ROOT}/aarch64/"
python3 "${WORK_ROOT}/scripts/sign-apk-repo.py" \
	--repo-dir "${REPO_ROOT}/aarch64" \
	--privkey "${KEY_DIR}/${KEY_STEM}" \
	--pubkey-name "${APK_KEY_NAME}"

echo "[aports] Built signed apk repo at ${REPO_ROOT}/aarch64:"
ls -lh "${REPO_ROOT}/aarch64/"
