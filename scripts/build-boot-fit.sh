#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Build reproducible Linux 6.12 boot FIT images (cannoli-612-boot-a.itb and
# churro-612-boot-a.itb) natively inside an aarch64 alpine:3.25 container.
#
# Safety & reproducibility invariants:
#   - Verifies exact SHA-256 of upstream linux-6.12.120.tar.xz and pinned
#     linux-firmware MT7663 binaries (tag 20250917) before use.
#   - Verifies stage-1 initramfs ELF binaries depend ONLY on musl.
#   - Verifies required Kconfigs (UBI_BLOCK, SQUASHFS_ZSTD, CPUFREQ_HW, THERMAL).
#   - Verifies compiled DTBs keep ubi0 at <0x340000 0x1fac0000> and every other
#     MTD partition strictly read-only.
#   - Verifies output FIT magic (0xd00dfeed) and size <= 0xD0B000 (13.04 MiB).
#   - Pins a constant SOURCE_DATE_EPOCH and KBUILD_BUILD_TIMESTAMP so unchanged
#     boots keep identical SHA-256 across userspace-only commits and rebases
#     (avoiding redundant NAND writes).
#
# Usage:
#   scripts/build-boot-fit.sh [all | cannoli | churro]
#
# Dev override (one board): package a locally built arm64 Image and/or DTB
# instead of building them. The DTB safety pre-flight still runs.
#   KERNEL_IMAGE=/work/out/kbuild/arch/arm64/boot/Image DTB=/work/out/my.dtb \
#     scripts/build-boot-fit.sh cannoli
set -euo pipefail

LINUX_VER="6.12.120"
LINUX_URL="https://cdn.kernel.org/pub/linux/kernel/v6.x/linux-${LINUX_VER}.tar.xz"
LINUX_SHA256="00cef364529fbbb19aa0b69b28292af615d60d395caff411c76c753e3292ac24"

FW_TAG="20250917"
FW_BASE="https://git.kernel.org/pub/scm/linux/kernel/git/firmware/linux-firmware.git/plain/mediatek"
FW_PR2H_SHA256="534f2152f9b0f48dfcec9c1727b0bab9a3727a655d76d5ec818cc39a55602336"
FW_N9_SHA256="d8b8488f37f65e41ded9a911950afb000d236b36e5aa94ad9650ad0c3a86fd45"

# Pinned release epoch for deterministic kernel/initramfs/FIT builds (bump deliberately on kernel releases)
DEFAULT_BOOT_EPOCH="1765000000"

WORK_ROOT="${ECHO64_SRC:-/work}"
OUT_DIR="${OUT_DIR:-${WORK_ROOT}/out}"
CACHE_DIR="${CACHE_DIR:-${WORK_ROOT}/work/boot-cache}"
BUILD_DIR="${BUILD_DIR:-/tmp/echo64-boot-build}"
JOBS="${JOBS:-$(nproc)}"

if [ $# -gt 0 ] && [ "$1" != "all" ]; then
	BOARDS="$*"
else
	BOARDS="cannoli churro"
fi
for b in ${BOARDS}; do
	case "$b" in
		cannoli|churro) ;;
		*) echo "ERROR: unsupported board '$b' (expected: cannoli | churro | all)" >&2; exit 1 ;;
	esac
done

KERNEL_IMAGE="${KERNEL_IMAGE:-}"
DTB="${DTB:-}"
if [ -n "${KERNEL_IMAGE}${DTB}" ]; then
	set -- ${BOARDS}
	[ $# -eq 1 ] || { echo "ERROR: KERNEL_IMAGE/DTB overrides need exactly one board" >&2; exit 1; }
	for f in "${KERNEL_IMAGE}" "${DTB}"; do
		[ -z "$f" ] || [ -f "$f" ] || { echo "ERROR: override file '$f' not found" >&2; exit 1; }
	done
	echo "[boot] Dev override: KERNEL_IMAGE=${KERNEL_IMAGE:-<build>} DTB=${DTB:-<build>}"
fi

echo "[boot] Host arch: $(uname -m), Alpine $(cat /etc/alpine-release), boards: ${BOARDS}, jobs: ${JOBS}"
if [ "$(uname -m)" != "aarch64" ]; then
	echo "ERROR: build-boot-fit.sh expects an aarch64 container (--platform linux/arm64)" >&2
	exit 1
fi

mkdir -p "${CACHE_DIR}/apk" "${OUT_DIR}"

echo "[boot] Installing kernel & FIT build toolchain..."
apk add --cache-dir "${CACHE_DIR}/apk" \
	bc binutils bison cpio curl dtc elfutils-dev findutils flex gcc \
	linux-headers make mtd-utils-ubi musl-dev openssl-dev patch perl tar \
	u-boot-tools wireless-regdb xz zstd >/dev/null
echo "[boot] Toolchain: $(apk info -v gcc binutils mtd-utils-ubi u-boot-tools wireless-regdb | tr '\n' ' ')"

SOURCE_DATE_EPOCH="${SOURCE_DATE_EPOCH:-${DEFAULT_BOOT_EPOCH}}"
KBUILD_BUILD_TIMESTAMP="$(date -u -d "@${SOURCE_DATE_EPOCH}" '+%a %b %d %H:%M:%S UTC %Y')"
KBUILD_BUILD_USER="echo64"
KBUILD_BUILD_HOST="echo64"
KBUILD_BUILD_VERSION="1"
export SOURCE_DATE_EPOCH KBUILD_BUILD_TIMESTAMP KBUILD_BUILD_USER KBUILD_BUILD_HOST KBUILD_BUILD_VERSION
echo "[boot] Deterministic build epoch=${SOURCE_DATE_EPOCH} (${KBUILD_BUILD_TIMESTAMP})"

fetch_verified() {
	url="$1"
	dest="$2"
	expected_sha="$3"
	if [ ! -f "${dest}" ]; then
		echo "[boot] Downloading $(basename "${dest}")..."
		curl -fsSL --retry 3 --retry-delay 2 -o "${dest}.tmp" "${url}"
		if ! printf '%s  %s\n' "${expected_sha}" "${dest}.tmp" | sha256sum -c -; then
			rm -f "${dest}.tmp"
			return 1
		fi
		mv -f "${dest}.tmp" "${dest}"
	else
		if ! printf '%s  %s\n' "${expected_sha}" "${dest}" | sha256sum -c -; then
			rm -f "${dest}"
			return 1
		fi
	fi
}

# Render configs/boot-a.its.in for one board. Lines tagged @<board>@ are kept
# (tag stripped) only for that board; @CONFIGS@ expands to conf-1 plus every
# bootloader #loadcfg name and its -recovery twin.
render_its() {
	case "$1" in
		cannoli)
			its_default="pvt-aluminum"
			its_loadcfgs="hvt evt-aluminum evt-plastic dvt-aluminum dvt-plastic pvt-aluminum pvt-plastic"
			;;
		churro)
			its_default="pvt"
			its_loadcfgs="proto hvt hvt-doe1 hvt-doe2 evt evt-1.1 dvt dvt-doe pvt pvt-doe"
			;;
	esac
	awk -v board="$1" -v def="${its_default}" -v loadcfgs="${its_loadcfgs}" '
		function conf(name, what) {
			printf "\t\t%s {\n", name
			printf "\t\t\tdescription = \"%s Linux 6.12 + Alpine 3.25 (%s)\";\n", board, what
			printf "\t\t\tkernel = \"kernel-1\"; fdt = \"fdt-1\"; ramdisk = \"ramdisk-1\";\n"
			printf "\t\t};\n"
		}
		match($0, /^@[a-z]+@/) {
			tag = substr($0, 2, RLENGTH - 2)
			if (tag != "cannoli" && tag != "churro") {
				printf "ERROR: unknown board tag @%s@ in boot-a.its.in\n", tag > "/dev/stderr"
				exit 1
			}
			if (tag != board)
				next
			$0 = substr($0, RLENGTH + 1)
		}
		$0 == "@CONFIGS@" {
			conf("conf-1", "conf-1")
			n = split(loadcfgs, v, " ")
			for (i = 1; i <= n; i++) {
				conf(board "-" v[i], v[i])
				conf(board "-" v[i] "-recovery", v[i] "-recovery")
			}
			next
		}
		{
			gsub(/@BOARD@/, board)
			gsub(/@DEFAULT@/, def)
			print
		}
	' "${WORK_ROOT}/configs/boot-a.its.in"
}

# 1. Fetch & SHA-256 verify upstream Linux 6.12 tarball and MT7663 firmware
KERNEL_TAR="${CACHE_DIR}/linux-${LINUX_VER}.tar.xz"
FW_PR2H="${CACHE_DIR}/mt7663pr2h-${FW_TAG}.bin"
FW_N9="${CACHE_DIR}/mt7663_n9_v3-${FW_TAG}.bin"
[ -n "${KERNEL_IMAGE}" ] || fetch_verified "${LINUX_URL}" "${KERNEL_TAR}" "${LINUX_SHA256}"
fetch_verified "${FW_BASE}/mt7663pr2h.bin?h=${FW_TAG}" "${FW_PR2H}" "${FW_PR2H_SHA256}"
fetch_verified "${FW_BASE}/mt7663_n9_v3.bin?h=${FW_TAG}" "${FW_N9}" "${FW_N9_SHA256}"

# 2. Extract kernel source & apply MT8519 drop-in drivers + unified patches in container-local /tmp
rm -rf "${BUILD_DIR}"
mkdir -p "${BUILD_DIR}/fit/configs" "${BUILD_DIR}/fit/out"
LINUX_SRC="${BUILD_DIR}/linux-${LINUX_VER}"
if [ -z "${KERNEL_IMAGE}" ]; then
	echo "[boot] Extracting linux-${LINUX_VER}..."
	tar -xJf "${KERNEL_TAR}" -C "${BUILD_DIR}"

	echo "[boot] Applying MT8519 drop-in drivers and patch series..."
	for sub in drivers include sound; do
		if [ -d "${WORK_ROOT}/patches/mt8519-612/${sub}" ]; then
			cp -a "${WORK_ROOT}/patches/mt8519-612/${sub}"/. "${LINUX_SRC}/${sub}/"
		fi
	done
	for p in "${WORK_ROOT}/patches/mt8519-612"/[0-9][0-9][0-9][0-9]-*.patch; do
		[ -f "$p" ] || continue
		echo "  patch $(basename "$p")"
		patch -d "${LINUX_SRC}" -p1 --batch --forward < "$p" >/dev/null
	done
fi

# 3. Assemble board-agnostic stage-1 switch_root initramfs
echo "[boot] Assembling deterministic stage-1 initramfs..."
INITRD_DIR="${BUILD_DIR}/initramfs"
INITRD_OUT="${BUILD_DIR}/fit/out/initramfs-boot-a.cpio.zst"
mkdir -p \
	"${INITRD_DIR}/bin" "${INITRD_DIR}/sbin" "${INITRD_DIR}/lib/firmware/mediatek" \
	"${INITRD_DIR}/usr/sbin" "${INITRD_DIR}/proc" "${INITRD_DIR}/sys" \
	"${INITRD_DIR}/dev" "${INITRD_DIR}/run" "${INITRD_DIR}/tmp" \
	"${INITRD_DIR}/mnt/lower" "${INITRD_DIR}/mnt/overlay" "${INITRD_DIR}/mnt/data" \
	"${INITRD_DIR}/newroot"
chmod 1777 "${INITRD_DIR}/tmp"

cp -a /lib/ld-musl-aarch64.so.1 "${INITRD_DIR}/lib/"
[ -e /lib/libc.musl-aarch64.so.1 ] && cp -a /lib/libc.musl-aarch64.so.1 "${INITRD_DIR}/lib/"
cp -a /bin/busybox "${INITRD_DIR}/bin/busybox"
cp -a /usr/sbin/ubiattach "${INITRD_DIR}/usr/sbin/ubiattach"
cp -a /usr/sbin/ubiblock "${INITRD_DIR}/usr/sbin/ubiblock"
cp -a /usr/sbin/ubiupdatevol "${INITRD_DIR}/usr/sbin/ubiupdatevol"

cc -nostdlib -static -s \
	-o "${INITRD_DIR}/sbin/reboot-bootloader" \
	"${WORK_ROOT}/scripts/reboot-bootloader-arm64.S"

install -m 0644 "${FW_PR2H}" "${INITRD_DIR}/lib/firmware/mediatek/mt7663pr2h.bin"
install -m 0644 "${FW_N9}" "${INITRD_DIR}/lib/firmware/mediatek/mt7663_n9_v3.bin"
for reg in regulatory.db regulatory.db.p7s; do
	[ -f "/lib/firmware/${reg}" ] || { echo "ERROR: /lib/firmware/${reg} missing" >&2; exit 1; }
	install -m 0644 "/lib/firmware/${reg}" "${INITRD_DIR}/lib/firmware/${reg}"
done

# Verify stage-1 ELF binaries depend ONLY on musl
for bin in \
	"${INITRD_DIR}/bin/busybox" \
	"${INITRD_DIR}/usr/sbin/ubiattach" \
	"${INITRD_DIR}/usr/sbin/ubiblock" \
	"${INITRD_DIR}/usr/sbin/ubiupdatevol"; do
	BAD_LIBS="$(readelf -d "$bin" | awk '/NEEDED/{print $5}' | grep -v 'libc\.musl-aarch64\.so\.1' || true)"
	if [ -n "$BAD_LIBS" ]; then
		echo "ERROR: $bin requires extra shared libraries not in initramfs: $BAD_LIBS" >&2
		exit 1
	fi
done
echo "[boot] Stage-1 ELF NEEDED check passed (musl only)."

for app in sh ash mount umount mkdir cp cat grep awk sed tr cut head ls sleep usleep chmod chown rm mv ln echo dd base64 sha256sum stat sync stty wc mktemp printf; do
	ln -s /bin/busybox "${INITRD_DIR}/bin/${app}"
done
for app in switch_root watchdog reboot; do
	ln -s /bin/busybox "${INITRD_DIR}/sbin/${app}"
done

install -m 0755 "${WORK_ROOT}/scripts/stage1-init.sh" "${INITRD_DIR}/init"

# Normalize mtimes and sort paths for deterministic initramfs archive
find "${INITRD_DIR}" -exec touch -h -d "@${SOURCE_DATE_EPOCH}" {} +
(
	cd "${INITRD_DIR}"
	find . | LC_ALL=C sort | cpio --create --format=newc --owner=0:0 --reproducible --quiet \
		| zstd -f -19 -T0 -o "${INITRD_OUT}"
)
# Verify packed initramfs is non-truncated and contains critical stage-1 entrypoints
INITRD_LIST="$(zstd -dc "${INITRD_OUT}" | cpio -it --quiet | sed 's|^\./||')"
for req in init bin/busybox usr/sbin/ubiattach usr/sbin/ubiblock lib/ld-musl-aarch64.so.1; do
	printf '%s\n' "${INITRD_LIST}" | grep -qx "${req}" || {
		echo "ERROR: stage-1 initramfs ${INITRD_OUT} is missing required entry '${req}'!" >&2
		exit 1
	}
done
echo "[boot] Stage-1 initramfs verified: $(ls -lh "${INITRD_OUT}" | awk '{print $5}')"

# 4. Build unified MT8519 Kernel Image once, then package per-board DTB + FIT .itb
IMAGE_OUT="${BUILD_DIR}/fit/out/Image-alpine"
if [ -n "${KERNEL_IMAGE}" ]; then
	# arm64 Image header magic "ARM\x64" at offset 0x38
	IMG_MAGIC="$(dd if="${KERNEL_IMAGE}" bs=1 skip=56 count=4 2>/dev/null | hexdump -v -e '4/1 "%02x"')"
	[ "${IMG_MAGIC}" = "41524d64" ] || { echo "ERROR: ${KERNEL_IMAGE} is not an arm64 Image" >&2; exit 1; }
	echo "[boot] Using prebuilt kernel ${KERNEL_IMAGE} (Kconfig checks skipped)"
	cp "${KERNEL_IMAGE}" "${IMAGE_OUT}"
else
	echo "[boot] === Building unified MT8519 Linux ${LINUX_VER} Image ==="
	KBUILD="${BUILD_DIR}/kbuild"
	mkdir -p "${KBUILD}"
	cp "${WORK_ROOT}/configs/mt8519-612-base.config" "${KBUILD}/.config"
	make -C "${LINUX_SRC}" O="${KBUILD}" ARCH=arm64 olddefconfig >/dev/null
	make -C "${LINUX_SRC}" O="${KBUILD}" ARCH=arm64 -j"${JOBS}" Image

	for cfg in CONFIG_MTD_UBI_BLOCK=y CONFIG_SQUASHFS_ZSTD=y CONFIG_ARM_MEDIATEK_CPUFREQ_HW=y \
	           CONFIG_MTK_SOC_THERMAL=y CONFIG_TSL2540=y CONFIG_PWM_MEDIATEK=y CONFIG_LEDS_AW210XX=y; do
		grep -q "^${cfg}$" "${KBUILD}/.config" || {
			echo "ERROR: ${cfg} missing in unified MT8519 kernel .config!" >&2
			exit 1
		}
	done
	cp "${KBUILD}/arch/arm64/boot/Image" "${IMAGE_OUT}"
fi

MAX_FIT_BYTES=$((0xD0B000))
for board in ${BOARDS}; do
	echo "[boot] === Packaging DTB + FIT for ${board} ==="

	DTB_OUT="${BUILD_DIR}/fit/out/mt8519-amazon-${board}-flash.dtb"
	if [ -n "${DTB}" ]; then
		cp "${DTB}" "${DTB_OUT}"
	else
		dtc -I dts -O dtb -i "${WORK_ROOT}/dts" \
			-o "${DTB_OUT}" \
			"${WORK_ROOT}/dts/mt8519-amazon-${board}.dts"
	fi

	# Safety invariant: ubi0 at <0x340000 0x1fac0000> and every non-ubi0 MTD partition strictly read-only
	DTB_DTS="$(dtc -I dtb -O dts "${DTB_OUT}" 2>/dev/null)"
	printf '%s\n' "${DTB_DTS}" | grep -q 'label = "ubi0";' || {
		echo "ERROR: ${DTB_OUT} does not contain fixed-partition 'ubi0'!" >&2
		exit 1
	}
	printf '%s\n' "${DTB_DTS}" | grep -q 'reg = <0x340000 0x1fac0000>;' || {
		echo "ERROR: ${DTB_OUT} ubi0 reg != <0x340000 0x1fac0000>!" >&2
		exit 1
	}
	RW_PARTS="$(printf '%s\n' "${DTB_DTS}" | awk '
		/partition@/ { in_part=1; has_ro=0; is_ubi=0; name=$1 }
		in_part && /read-only;/ { has_ro=1 }
		in_part && /label = "ubi0";/ { is_ubi=1 }
		in_part && /\};/ { if (!has_ro && !is_ubi) print name; in_part=0 }
	')"
	if [ -n "${RW_PARTS}" ]; then
		echo "ERROR: ${DTB_OUT} has writable non-ubi0 MTD partition(s): ${RW_PARTS}" >&2
		exit 1
	fi
	echo "[boot] ${board} DTB pre-flight passed (ubi0 verified, all BL2/reserve partitions read-only)."

	render_its "${board}" > "${BUILD_DIR}/fit/configs/${board}-612-boot-a.its"

	FIT_OUT="${OUT_DIR}/${board}-612-boot-a.itb"
	mkimage -f "${BUILD_DIR}/fit/configs/${board}-612-boot-a.its" "${FIT_OUT}" >/dev/null

	MAGIC="$(dd if="${FIT_OUT}" bs=1 count=4 2>/dev/null | hexdump -v -e '4/1 "%02x"')"
	[ "${MAGIC}" = "d00dfeed" ] || { echo "ERROR: ${FIT_OUT} bad magic 0x${MAGIC}" >&2; exit 1; }
	FIT_BYTES="$(stat -c '%s' "${FIT_OUT}")"
	if [ "${FIT_BYTES}" -le 0 ] || [ "${FIT_BYTES}" -gt "${MAX_FIT_BYTES}" ]; then
		echo "ERROR: ${FIT_OUT} (${FIT_BYTES} B) exceeds boot_a/boot_b limit (${MAX_FIT_BYTES} B)!" >&2
		exit 1
	fi
	echo "[boot] Built ${FIT_OUT}: ${FIT_BYTES} bytes (limit ${MAX_FIT_BYTES}), sha256=$(sha256sum "${FIT_OUT}" | awk '{print $1}')"
done
