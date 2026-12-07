#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Build echo64 Alpine apk packages natively inside an aarch64 alpine:3.25 container
# and generate a signed static apk repository under /work/out/apk-repo/<branch>/aarch64.
#
# Example (on Apple Silicon Mac or ARM64 Linux / GitHub Actions ubuntu-24.04-arm):
#   podman run --rm --platform linux/arm64 -v "$PWD":/work docker.io/library/alpine:3.25 \
#     /work/scripts/build-aports.sh
#
# Optional arguments: package directory names under aports/ (default: core set).
# Optional env vars:
#   ALPINE_BRANCH    (default: v3.25)
#   APK_SIGN_KEY     (path to RSA private key; ephemeral dev key generated if omitted)
#   ECHO64_REPO_URL  (overrides default repo URL embedded in echo64-base/repo.conf)
#   TECHO5_SRC       (path to techo5 checkout when building techo5-echod)
#   ECHO64_BOOT_DIR  (directory containing <board>-612-boot-a.itb when building echo64-boot)
set -eu

ALPINE_BRANCH="${ALPINE_BRANCH:-v3.25}"
WORK_ROOT="${ECHO64_SRC:-/work}"
APORTS_DIR="${WORK_ROOT}/aports"
REPO_ROOT="${REPO_ROOT:-${WORK_ROOT}/out/apk-repo/${ALPINE_BRANCH}}"
WORK_DIR="${WORK_ROOT}/work/aports-build"
KEY_DIR="${WORK_DIR}/keys"

CORE_PKGS="echo64-keys echo64-firmware-mt7663 echo64-base echo64-dsp echo64-mic echo64-board echo64-bluetooth echo64-debug"

if [ $# -gt 0 ]; then
	if [ "$1" = "all" ]; then
		PKGS="${CORE_PKGS} techo5-airplay2"
		[ -n "${TECHO5_SRC:-}" ] && PKGS="${PKGS} techo5-echod"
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

echo "[aports] Installing abuild toolchain..."
mkdir -p "${WORK_ROOT}/work/apk-cache"
apk add --cache-dir "${WORK_ROOT}/work/apk-cache" alpine-sdk sudo >/dev/null

# Prepare unprivileged builder user required by abuild
if ! id builder >/dev/null 2>&1; then
	adduser -D -G abuild builder
	echo "builder ALL=(ALL) NOPASSWD: ALL" > /etc/sudoers.d/builder
	chmod 440 /etc/sudoers.d/builder
fi

mkdir -p "${REPO_ROOT}" "${WORK_DIR}/stage" "${KEY_DIR}"

# Configure signing key (supplied or ephemeral dev key)
if [ -n "${APK_SIGN_KEY:-}" ]; then
	[ -r "${APK_SIGN_KEY}" ] || { echo "ERROR: APK_SIGN_KEY not readable: ${APK_SIGN_KEY}" >&2; exit 1; }
	[ -r "${APK_SIGN_KEY}.pub" ] || { echo "ERROR: public key missing: ${APK_SIGN_KEY}.pub" >&2; exit 1; }
	cp "${APK_SIGN_KEY}" "${KEY_DIR}/echo64.rsa"
	cp "${APK_SIGN_KEY}.pub" "${KEY_DIR}/echo64.rsa.pub"
else
	if [ ! -f "${KEY_DIR}/echo64.rsa" ]; then
		echo "[aports] Generating ephemeral dev signing key in ${KEY_DIR}..."
		openssl genrsa -out "${KEY_DIR}/echo64.rsa" 2048 2>/dev/null
		openssl rsa -in "${KEY_DIR}/echo64.rsa" -pubout -out "${KEY_DIR}/echo64.rsa.pub" 2>/dev/null
	fi
fi
chmod 600 "${KEY_DIR}/echo64.rsa"
chmod 644 "${KEY_DIR}/echo64.rsa.pub"
cp "${KEY_DIR}/echo64.rsa.pub" /etc/apk/keys/echo64.rsa.pub

mkdir -p "${WORK_ROOT}/out/apk-repo/keys"
cp "${KEY_DIR}/echo64.rsa.pub" "${WORK_ROOT}/out/apk-repo/keys/echo64.rsa.pub"

# Configure abuild for builder user
mkdir -p /home/builder/.abuild
cp "${KEY_DIR}/echo64.rsa" /home/builder/.abuild/echo64.rsa
cp "${KEY_DIR}/echo64.rsa.pub" /home/builder/.abuild/echo64.rsa.pub
cat > /home/builder/.abuild/abuild.conf << EOF
PACKAGER="Louis <louis@dnge.de>"
PACKAGER_PRIVKEY="/home/builder/.abuild/echo64.rsa"
REPODEST="${WORK_DIR}/packages"
SRCDEST="${WORK_DIR}/distfiles"
JOBS="$(nproc)"
EOF

mkdir -p "${WORK_DIR}/packages/echo64/aarch64" "${WORK_DIR}/distfiles" \
	"${WORK_DIR}/go-cache" "${WORK_DIR}/gomod-cache"
chown -R builder:abuild /home/builder/.abuild "${WORK_DIR}"

# Stage aports into writable directory so abuild checksum never dirties the git working tree
rm -rf "${WORK_DIR}/stage/echo64"
mkdir -p "${WORK_DIR}/stage/echo64"
cp -a "${APORTS_DIR}"/. "${WORK_DIR}/stage/echo64/"

# Use repo keys/ if committed, otherwise embed the ephemeral dev pubkey into echo64-base
if [ -d "${WORK_ROOT}/keys" ] && ls "${WORK_ROOT}/keys"/*.pub >/dev/null 2>&1; then
	ECHO64_KEY_DIR="${WORK_ROOT}/keys"
else
	mkdir -p "${WORK_DIR}/stage/keys"
	cp "${KEY_DIR}/echo64.rsa.pub" "${WORK_DIR}/stage/keys/echo64.rsa.pub"
	ECHO64_KEY_DIR="${WORK_DIR}/stage/keys"
fi

if [ -n "${ECHO64_REPO_URL:-}" ]; then
	printf 'ECHO64_REPO_URL="%s"\n' "${ECHO64_REPO_URL}" \
		> "${WORK_DIR}/stage/echo64/echo64-keys/repo.conf"
fi
chown -R builder:abuild "${WORK_DIR}/stage"

LOCAL_REPO_LINE="${WORK_DIR}/packages/echo64"

# If running an incremental build against an existing local repo, register it and pin echo64-keys
if [ -f "${LOCAL_REPO_LINE}/aarch64/APKINDEX.tar.gz" ]; then
	grep -qxF "${LOCAL_REPO_LINE}" /etc/apk/repositories || \
		printf '%s\n' "${LOCAL_REPO_LINE}" >> /etc/apk/repositories
	if ls "${WORK_DIR}/packages/echo64/aarch64"/echo64-keys-*.apk >/dev/null 2>&1; then
		rm -f /etc/apk/keys/echo64.rsa.pub
		apk add --no-cache --allow-untrusted "${WORK_DIR}/packages/echo64/aarch64"/echo64-keys-*.apk >/dev/null
	fi
fi

for pkg in ${PKGS}; do
	pdir="${WORK_DIR}/stage/echo64/${pkg}"
	if [ ! -f "${pdir}/APKBUILD" ]; then
		echo "ERROR: APKBUILD not found for package '${pkg}' (${pdir})" >&2
		exit 1
	fi
	echo "[aports] === Building ${pkg} ==="
	su -s /bin/sh builder -c "
		set -eu
		export ECHO64_SRC='${WORK_ROOT}'
		export ECHO64_KEY_DIR='${ECHO64_KEY_DIR}'
		export TECHO5_SRC='${TECHO5_SRC:-}'
		export ECHO64_BOOT_DIR='${ECHO64_BOOT_DIR:-${WORK_ROOT}/out}'
		export GOCACHE='${WORK_DIR}/go-cache'
		export GOMODCACHE='${WORK_DIR}/gomod-cache'
		cd '${pdir}'
		abuild checksum
		abuild -r -f
	"
	# Register local repo as soon as the first package creates APKINDEX.tar.gz
	if [ -f "${LOCAL_REPO_LINE}/aarch64/APKINDEX.tar.gz" ]; then
		grep -qxF "${LOCAL_REPO_LINE}" /etc/apk/repositories || \
			printf '%s\n' "${LOCAL_REPO_LINE}" >> /etc/apk/repositories
	fi
	# Pin echo64-keys into container world so purging echo64-base never removes the signing pubkey
	if [ "${pkg}" = "echo64-keys" ]; then
		rm -f /etc/apk/keys/echo64.rsa.pub
		apk add --no-cache --allow-untrusted "${WORK_DIR}/packages/echo64/aarch64"/echo64-keys-*.apk >/dev/null
	fi
done

# Publish flat standard Alpine repo structure: out/apk-repo/<branch>/aarch64/
rm -rf "${REPO_ROOT}/aarch64"
mkdir -p "${REPO_ROOT}/aarch64"
cp -a "${WORK_DIR}/packages/echo64/aarch64"/*.apk "${REPO_ROOT}/aarch64/"
apk index --rewrite-arch aarch64 -o "${REPO_ROOT}/aarch64/APKINDEX.tar.gz" "${REPO_ROOT}/aarch64"/*.apk
abuild-sign -k "${KEY_DIR}/echo64.rsa" "${REPO_ROOT}/aarch64/APKINDEX.tar.gz"

echo "[aports] Built signed apk repo at ${REPO_ROOT}/aarch64:"
ls -lh "${REPO_ROOT}/aarch64/"
