#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Build reproducible Linux 6.18 LTS boot images natively inside an aarch64 alpine:3.25
# container for all echo64 boards:
#   - MT8519 (cannoli, churro): U-Boot FIT images (*-618-boot-a.itb, <= 0xD0B000)
#   - MT8163 (crown):           Android boot image v0 (crown-618-boot.img, <= 16 MiB)
#                               + wireless module tarball (crown-618-modules.tar.gz)
#
# Safety & reproducibility invariants:
#   - Verifies exact SHA-256 of upstream linux-6.18.56.tar.xz and pinned
#     linux-firmware binaries (tag 20250917) before use.
#   - Verifies stage-1 initramfs ELF binaries depend ONLY on musl.
#   - Verifies required Kconfigs on both SoCs (SQUASHFS_ZSTD, OVERLAY_FS, USB_G_SERIAL,
#     UBI_BLOCK on MT8519; DRM_MEDIATEK, DRM_PANFROST, SND_SOC_MT8163_AMZN_SHOW on MT8163).
#   - Verifies MT8519 DTBs keep ubi0 at <0x340000 0x1fac0000> and every other
#     MTD partition strictly read-only.
#   - Verifies output magic (0xd00dfeed for FIT, ANDROID! for crown) and partition limits.
#   - Pins a constant SOURCE_DATE_EPOCH and KBUILD_BUILD_TIMESTAMP so unchanged
#     boots keep identical SHA-256 across userspace-only commits and rebases.
#
# Usage:
#   scripts/build-boot-fit.sh [all | cannoli | churro | crown]
#
# Optional env for crown out-of-tree MT7668 Wi-Fi module:
#   MT7668_AMZSRC=/path/to/unpacked/gpl-tree  (builds mt76x8_wlan.ko into crown-618-modules.tar.gz)
#
# Dev override (one board): package a locally built arm64 Image/Image.gz and/or DTB:
#   KERNEL_IMAGE=/work/out/kbuild/arch/arm64/boot/Image DTB=/work/out/my.dtb \
#     scripts/build-boot-fit.sh cannoli
set -euo pipefail

LINUX_VER="6.18.56"
LINUX_URL="https://cdn.kernel.org/pub/linux/kernel/v6.x/linux-${LINUX_VER}.tar.xz"
LINUX_SHA256="4633bbda2ab95eaf2a7af4041236451d6759c72e6946265531af4b3aacefbf89"

FW_TAG="20250917"
FW_BASE="https://git.kernel.org/pub/scm/linux/kernel/git/firmware/linux-firmware.git/plain/mediatek"
FW_PR2H_SHA256="534f2152f9b0f48dfcec9c1727b0bab9a3727a655d76d5ec818cc39a55602336"
FW_N9_SHA256="d8b8488f37f65e41ded9a911950afb000d236b36e5aa94ad9650ad0c3a86fd45"

# Pinned release epoch for deterministic kernel/initramfs/boot builds
DEFAULT_BOOT_EPOCH="1766600000"

WORK_ROOT="${ECHO64_SRC:-/work}"
OUT_DIR="${OUT_DIR:-${WORK_ROOT}/out}"
CACHE_DIR="${CACHE_DIR:-${WORK_ROOT}/work/boot-cache}"
BUILD_DIR="${BUILD_DIR:-/tmp/echo64-boot-build}"
JOBS="${JOBS:-$(nproc)}"

if [ $# -gt 0 ] && [ "$1" != "all" ]; then
	BOARDS="$*"
else
	BOARDS="cannoli churro crown"
fi

WANT_MT8519=0
WANT_MT8163=0
for b in ${BOARDS}; do
	case "$b" in
		cannoli|churro) WANT_MT8519=1 ;;
		crown)          WANT_MT8163=1 ;;
		*) echo "ERROR: unsupported board '$b' (expected: cannoli | churro | crown | all)" >&2; exit 1 ;;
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

echo "[boot] Installing kernel & boot build toolchain..."
apk add --cache-dir "${CACHE_DIR}/apk" \
	bash bc binutils bison cpio curl dtc e2fsprogs elfutils-dev findutils flex gcc \
	gzip linux-headers make mtd-utils-ubi musl-dev openssl-dev patch perl \
	python3 tar u-boot-tools wireless-regdb xz zstd >/dev/null
echo "[boot] Toolchain: $(apk info -v gcc binutils e2fsprogs mtd-utils-ubi u-boot-tools wireless-regdb | tr '\n' ' ')"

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
			printf "\t\t\tdescription = \"%s Linux 6.18 + Alpine 3.25 (%s)\";\n", board, what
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

assemble_initramfs() {
	mode="$1" # ubi | emmc
	out_file="$2"
	idir="${BUILD_DIR}/initramfs-${mode}"
	rm -rf "${idir}"
	mkdir -p \
		"${idir}/bin" "${idir}/sbin" "${idir}/etc" "${idir}/lib/firmware/mediatek" \
		"${idir}/usr/sbin" "${idir}/usr/lib" "${idir}/proc" "${idir}/sys" \
		"${idir}/dev" "${idir}/run" "${idir}/tmp" \
		"${idir}/mnt/lower" "${idir}/mnt/overlay" "${idir}/mnt/data" \
		"${idir}/mnt/store" "${idir}/newroot"
	chmod 1777 "${idir}/tmp"

	cp -a /lib/ld-musl-aarch64.so.1 "${idir}/lib/"
	[ -e /lib/libc.musl-aarch64.so.1 ] && cp -a /lib/libc.musl-aarch64.so.1 "${idir}/lib/"
	cp -a /bin/busybox "${idir}/bin/busybox"

	check_bins="${idir}/bin/busybox"
	if [ "${mode}" = "ubi" ]; then
		cp -a /usr/sbin/ubiattach "${idir}/usr/sbin/ubiattach"
		cp -a /usr/sbin/ubiblock "${idir}/usr/sbin/ubiblock"
		cp -a /usr/sbin/ubiupdatevol "${idir}/usr/sbin/ubiupdatevol"
		check_bins="${check_bins} ${idir}/usr/sbin/ubiattach ${idir}/usr/sbin/ubiblock ${idir}/usr/sbin/ubiupdatevol"
		install -m 0644 "${FW_PR2H}" "${idir}/lib/firmware/mediatek/mt7663pr2h.bin"
		install -m 0644 "${FW_N9}" "${idir}/lib/firmware/mediatek/mt7663_n9_v3.bin"
	else
		MKE2FS_BIN="$(command -v mke2fs || echo /sbin/mke2fs)"
		[ -x "${MKE2FS_BIN}" ] || { echo "ERROR: mke2fs not found for emmc initramfs" >&2; exit 1; }
		cp -L "${MKE2FS_BIN}" "${idir}/sbin/mke2fs"
		chmod 0755 "${idir}/sbin/mke2fs"
		ln -s mke2fs "${idir}/sbin/mkfs.ext4"
		[ -f /etc/mke2fs.conf ] && install -m 0644 /etc/mke2fs.conf "${idir}/etc/mke2fs.conf"
		ldd "${MKE2FS_BIN}" | awk '/=> \//{print $3}' | sort -u | while IFS= read -r _lib; do
			[ -f "${_lib}" ] || continue
			_ldir="${_lib%/*}"
			mkdir -p "${idir}${_ldir}"
			cp -L "${_lib}" "${idir}${_lib}"
		done
	fi

	cc -nostdlib -static -s \
		-o "${idir}/sbin/reboot-bootloader" \
		"${WORK_ROOT}/scripts/reboot-bootloader-arm64.S"

	for reg in regulatory.db regulatory.db.p7s; do
		[ -f "/lib/firmware/${reg}" ] || { echo "ERROR: /lib/firmware/${reg} missing" >&2; exit 1; }
		install -m 0644 "/lib/firmware/${reg}" "${idir}/lib/firmware/${reg}"
	done

	for bin in ${check_bins}; do
		BAD_LIBS="$(readelf -d "$bin" | awk '/NEEDED/{print $5}' | grep -v 'libc\.musl-aarch64\.so\.1' || true)"
		if [ -n "$BAD_LIBS" ]; then
			echo "ERROR: $bin requires extra shared libraries not in initramfs: $BAD_LIBS" >&2
			exit 1
		fi
	done
	if [ "${mode}" = "emmc" ]; then
		for bin in "${idir}/sbin/mke2fs" "${idir}"/lib/*.so* "${idir}"/usr/lib/*.so*; do
			[ -f "$bin" ] || continue
			for need in $(readelf -d "$bin" 2>/dev/null | awk '/NEEDED/{print $5}' | tr -d '[]'); do
				if [ ! -e "${idir}/lib/${need}" ] && [ ! -e "${idir}/usr/lib/${need}" ]; then
					echo "ERROR: $bin requires missing shared library '${need}' in emmc initramfs" >&2
					exit 1
				fi
			done
		done
	fi

	for app in sh ash mount umount mkdir cp cat grep awk sed tr cut head tail ls sleep usleep chmod chown rm mv ln echo dd base64 sha256sum stat sync stty wc mktemp printf losetup df id uname od gzip find setsid; do
		ln -s /bin/busybox "${idir}/bin/${app}"
	done
	for app in switch_root watchdog reboot; do
		ln -s /bin/busybox "${idir}/sbin/${app}"
	done

	install -m 0755 "${WORK_ROOT}/scripts/stage1-init.sh" "${idir}/init"

	find "${idir}" -exec touch -h -d "@${SOURCE_DATE_EPOCH}" {} +
	if [ "${mode}" = "ubi" ]; then
		(
			cd "${idir}"
			find . | LC_ALL=C sort | cpio --create --format=newc --owner=0:0 --reproducible --quiet \
				| zstd -f -19 -T1 -o "${out_file}"
		)
		INITRD_LIST="$(zstd -dc "${out_file}" | cpio -it --quiet | sed 's|^\./||')"
		for req in init bin/busybox bin/df bin/find bin/gzip bin/id bin/od bin/tail bin/uname usr/sbin/ubiattach usr/sbin/ubiblock lib/ld-musl-aarch64.so.1; do
			printf '%s\n' "${INITRD_LIST}" | grep -qx "${req}" || {
				echo "ERROR: stage-1 initramfs ${out_file} missing '${req}'!" >&2
				exit 1
			}
		done
	else
		(
			cd "${idir}"
			find . | LC_ALL=C sort | cpio --create --format=newc --owner=0:0 --reproducible --quiet \
				| gzip -n -9 > "${out_file}"
		)
		INITRD_LIST="$(gzip -dc "${out_file}" | cpio -it --quiet | sed 's|^\./||')"
		for req in init bin/busybox bin/df bin/find bin/gzip bin/id bin/od bin/tail bin/uname bin/losetup sbin/mke2fs sbin/mkfs.ext4 lib/ld-musl-aarch64.so.1; do
			printf '%s\n' "${INITRD_LIST}" | grep -qx "${req}" || {
				echo "ERROR: stage-1 initramfs ${out_file} missing '${req}'!" >&2
				exit 1
			}
		done
	fi
	echo "[boot] Stage-1 initramfs (${mode}) verified: $(ls -lh "${out_file}" | awk '{print $5}')"
}

# 1. Fetch & verify upstream Linux 6.18.56 tarball (and MT7663 firmware if building MT8519)
KERNEL_TAR="${CACHE_DIR}/linux-${LINUX_VER}.tar.xz"
[ -n "${KERNEL_IMAGE}" ] || fetch_verified "${LINUX_URL}" "${KERNEL_TAR}" "${LINUX_SHA256}"

FW_PR2H="${CACHE_DIR}/mt7663pr2h-${FW_TAG}.bin"
FW_N9="${CACHE_DIR}/mt7663_n9_v3-${FW_TAG}.bin"
if [ "${WANT_MT8519}" = "1" ]; then
	fetch_verified "${FW_BASE}/mt7663pr2h.bin?h=${FW_TAG}" "${FW_PR2H}" "${FW_PR2H_SHA256}"
	fetch_verified "${FW_BASE}/mt7663_n9_v3.bin?h=${FW_TAG}" "${FW_N9}" "${FW_N9_SHA256}"
fi

rm -rf "${BUILD_DIR}"
mkdir -p "${BUILD_DIR}/fit/configs" "${BUILD_DIR}/fit/out"

# =========================================================================
# 2. MT8519 (cannoli, churro) — Linux 6.18.56 + U-Boot FIT (.itb)
# =========================================================================
if [ "${WANT_MT8519}" = "1" ]; then
	LINUX_SRC_8519="${BUILD_DIR}/linux-${LINUX_VER}-mt8519"
	IMAGE_OUT="${BUILD_DIR}/fit/out/Image-alpine"
	INITRD_OUT="${BUILD_DIR}/fit/out/initramfs-boot-a.cpio.zst"

	assemble_initramfs ubi "${INITRD_OUT}"

	if [ -n "${KERNEL_IMAGE}" ]; then
		IMG_MAGIC="$(dd if="${KERNEL_IMAGE}" bs=1 skip=56 count=4 2>/dev/null | hexdump -v -e '4/1 "%02x"')"
		[ "${IMG_MAGIC}" = "41524d64" ] || { echo "ERROR: ${KERNEL_IMAGE} is not an arm64 Image" >&2; exit 1; }
		cp "${KERNEL_IMAGE}" "${IMAGE_OUT}"
	else
		echo "[boot] Extracting linux-${LINUX_VER} for MT8519..."
		mkdir -p "${LINUX_SRC_8519}"
		tar -xJf "${KERNEL_TAR}" --strip-components=1 -C "${LINUX_SRC_8519}"
		for sub in drivers include sound; do
			if [ -d "${WORK_ROOT}/patches/mt8519-618/${sub}" ]; then
				cp -a "${WORK_ROOT}/patches/mt8519-618/${sub}"/. "${LINUX_SRC_8519}/${sub}/"
			fi
		done
		for p in "${WORK_ROOT}/patches/mt8519-618"/[0-9][0-9][0-9][0-9]-*.patch; do
			[ -f "$p" ] || continue
			patch -d "${LINUX_SRC_8519}" -p1 --batch --forward < "$p" >/dev/null
		done

		echo "[boot] === Building unified MT8519 Linux ${LINUX_VER} Image ==="
		KBUILD="${BUILD_DIR}/kbuild-mt8519"
		mkdir -p "${KBUILD}"
		cp "${WORK_ROOT}/configs/mt8519-618-base.config" "${KBUILD}/.config"
		make -C "${LINUX_SRC_8519}" O="${KBUILD}" ARCH=arm64 olddefconfig >/dev/null
		make -C "${LINUX_SRC_8519}" O="${KBUILD}" ARCH=arm64 -j"${JOBS}" Image

		for cfg in CONFIG_MTD_UBI_BLOCK=y CONFIG_SQUASHFS_ZSTD=y CONFIG_OVERLAY_FS=y \
		           CONFIG_USB_G_SERIAL=y CONFIG_ARM_MEDIATEK_CPUFREQ_HW=y CONFIG_MTK_SOC_THERMAL=y \
		           CONFIG_TSL2540=y CONFIG_PWM_MEDIATEK=y CONFIG_LEDS_AW210XX=y; do
			grep -q "^${cfg}$" "${KBUILD}/.config" || {
				echo "ERROR: ${cfg} missing in unified MT8519 kernel .config!" >&2
				exit 1
			}
		done
		cp "${KBUILD}/arch/arm64/boot/Image" "${IMAGE_OUT}"
	fi

	MAX_FIT_BYTES=$((0xD0B000))
	for board in ${BOARDS}; do
		case "${board}" in
			cannoli|churro) ;;
			*) continue ;;
		esac
		echo "[boot] === Packaging DTB + FIT for ${board} ==="
		DTB_OUT="${BUILD_DIR}/fit/out/mt8519-amazon-${board}-flash.dtb"
		if [ -n "${DTB}" ]; then
			cp "${DTB}" "${DTB_OUT}"
		else
			dtc -I dts -O dtb -i "${WORK_ROOT}/dts" \
				-o "${DTB_OUT}" \
				"${WORK_ROOT}/dts/mt8519-amazon-${board}.dts"
		fi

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

		render_its "${board}" > "${BUILD_DIR}/fit/configs/${board}-618-boot-a.its"
		FIT_OUT="${OUT_DIR}/${board}-618-boot-a.itb"
		mkimage -f "${BUILD_DIR}/fit/configs/${board}-618-boot-a.its" "${FIT_OUT}" >/dev/null

		MAGIC="$(dd if="${FIT_OUT}" bs=1 count=4 2>/dev/null | hexdump -v -e '4/1 "%02x"')"
		[ "${MAGIC}" = "d00dfeed" ] || { echo "ERROR: ${FIT_OUT} bad magic 0x${MAGIC}" >&2; exit 1; }
		FIT_BYTES="$(stat -c '%s' "${FIT_OUT}")"
		if [ "${FIT_BYTES}" -le 0 ] || [ "${FIT_BYTES}" -gt "${MAX_FIT_BYTES}" ]; then
			echo "ERROR: ${FIT_OUT} (${FIT_BYTES} B) exceeds boot_a/boot_b limit (${MAX_FIT_BYTES} B)!" >&2
			exit 1
		fi
		echo "[boot] Built ${FIT_OUT}: ${FIT_BYTES} bytes (limit ${MAX_FIT_BYTES}), sha256=$(sha256sum "${FIT_OUT}" | awk '{print $1}')"
	done
fi

# =========================================================================
# 3. MT8163 (crown) — Linux 6.18.56 + Android boot.img v0 + Modules
# =========================================================================
if [ "${WANT_MT8163}" = "1" ]; then
	LINUX_SRC_8163="${BUILD_DIR}/linux-${LINUX_VER}-mt8163"
	KBUILD_8163="${BUILD_DIR}/kbuild-mt8163"
	INITRD_8163="${BUILD_DIR}/initramfs-crown.cpio.gz"
	CROWN_DTB_CONCAT="${BUILD_DIR}/mt8163-amazon-crown-all.dtb"

	assemble_initramfs emmc "${INITRD_8163}"

	if [ -n "${KERNEL_IMAGE}" ]; then
		[ -n "${DTB}" ] || { echo "ERROR: KERNEL_IMAGE override for crown also requires DTB=<concat.dtb>" >&2; exit 1; }
		IMAGE_GZ_8163="${KERNEL_IMAGE}"
	else
		echo "[boot] Extracting linux-${LINUX_VER} for MT8163 (crown)..."
		mkdir -p "${LINUX_SRC_8163}" "${KBUILD_8163}"
		tar -xJf "${KERNEL_TAR}" --strip-components=1 -C "${LINUX_SRC_8163}"
		cp -a "${WORK_ROOT}/dts/mt8163"/*.dts* "${LINUX_SRC_8163}/arch/arm64/boot/dts/mediatek/"
		for p in "${WORK_ROOT}/patches/mt8163-618"/[0-9][0-9][0-9][0-9]-*.patch; do
			[ -f "$p" ] || continue
			if ! patch -d "${LINUX_SRC_8163}" -p1 --batch --forward --fuzz=0 < "$p"; then
				echo "ERROR: patch failed: $(basename "$p")" >&2
				exit 1
			fi
		done

		echo "[boot] === Building MT8163 (crown) Linux ${LINUX_VER} Image.gz + modules + DTBs ==="
		make -C "${LINUX_SRC_8163}" O="${KBUILD_8163}" ARCH=arm64 defconfig >/dev/null
		sed -i 's/=m$/=n/' "${KBUILD_8163}/.config"
		"${LINUX_SRC_8163}/scripts/kconfig/merge_config.sh" -m -O "${KBUILD_8163}" \
			"${KBUILD_8163}/.config" \
			"${LINUX_SRC_8163}/kernel/configs/hardening.config" \
			"${WORK_ROOT}/configs/mt8163-618-base.config" \
			"${WORK_ROOT}/configs/mt8163-618-show.config" \
			"${WORK_ROOT}/configs/mt8163-618-echo64.config" >/dev/null
		make -C "${LINUX_SRC_8163}" O="${KBUILD_8163}" ARCH=arm64 olddefconfig >/dev/null
		make -C "${LINUX_SRC_8163}" O="${KBUILD_8163}" ARCH=arm64 -j"${JOBS}" Image.gz modules \
			mediatek/mt8163-amazon-crown-proto.dtb \
			mediatek/mt8163-amazon-crown-evt.dtb \
			mediatek/mt8163-amazon-crown-evt-1.1.dtb \
			mediatek/mt8163-amazon-crown-dvt.dtb \
			mediatek/mt8163-amazon-crown.dtb

		for cfg in CONFIG_SQUASHFS_ZSTD=y CONFIG_OVERLAY_FS=y CONFIG_BLK_DEV_LOOP=y \
		           CONFIG_USB_G_SERIAL=y CONFIG_DRM_MEDIATEK=y CONFIG_DRM_PANFROST=y \
		           CONFIG_SND_SOC_MT8163_AMZN_SHOW=y CONFIG_BT_MTKSDIO=m; do
			grep -q "^${cfg}$" "${KBUILD_8163}/.config" || {
				echo "ERROR: ${cfg} missing in MT8163 crown kernel .config!" >&2
				exit 1
			}
		done

		grep -q '^# CONFIG_SERIAL_8250_CONSOLE is not set$' "${KBUILD_8163}/.config" || {
			echo "ERROR: CONFIG_SERIAL_8250_CONSOLE must stay disabled (crown LK prepends broken earlycon)" >&2
			exit 1
		}
		IMG_SZ="$(stat -c %s "${KBUILD_8163}/arch/arm64/boot/Image")"
		[ "${IMG_SZ}" -le 27262976 ] || {
			echo "ERROR: uncompressed Image (${IMG_SZ} B) exceeds 26 MiB safety cap for stock MT8163 LK" >&2
			exit 1
		}

		IMAGE_GZ_8163="${KBUILD_8163}/arch/arm64/boot/Image.gz"

		# Stage btmtk.ko + btmtksdio.ko (and optional out-of-tree mt76x8_wlan.ko)
		KREL="$(cat "${KBUILD_8163}/include/config/kernel.release")"
		MOD_STAGE="${BUILD_DIR}/crown-mods"
		mkdir -p "${MOD_STAGE}/lib/modules/${KREL}/extra"
		for m in btmtk btmtksdio; do
			strip --strip-debug -o "${MOD_STAGE}/lib/modules/${KREL}/extra/${m}.ko" \
				"${KBUILD_8163}/drivers/bluetooth/${m}.ko"
		done
		if [ -n "${MT7668_AMZSRC:-}" ] && [ -x "${WORK_ROOT}/patches/mt7668-618/build-modules.sh" ]; then
			echo "[boot] Building out-of-tree MT7668 Wi-Fi module (mt76x8_wlan.ko)..."
			MT7668_TMP="${BUILD_DIR}/mt7668-out"
			rm -rf "${MT7668_TMP}"
			BOARD=crown ARCH=arm64 KOUT="${KBUILD_8163}" AMZSRC="${MT7668_AMZSRC}" \
				JOBS="${JOBS}" "${WORK_ROOT}/patches/mt7668-618/build-modules.sh" -o "${MT7668_TMP}"
			WLAN_KO="$(find "${MT7668_TMP}" -name 'mt76x8_wlan.ko' | head -n 1)"
			[ -f "${WLAN_KO}" ] || { echo "ERROR: mt76x8_wlan.ko not produced by build-modules.sh" >&2; exit 1; }
			strip --strip-debug -o "${MOD_STAGE}/lib/modules/${KREL}/extra/mt76x8_wlan.ko" "${WLAN_KO}"
		fi
		find "${MOD_STAGE}" -exec touch -h -d "@${SOURCE_DATE_EPOCH}" {} +
		tar -C "${MOD_STAGE}" --sort=name --owner=0 --group=0 --numeric-owner \
			-cf - . | gzip -n -9 > "${OUT_DIR}/crown-618-modules.tar.gz"
		echo "[boot] Staged ${OUT_DIR}/crown-618-modules.tar.gz"
	fi

	if [ -n "${DTB}" ]; then
		cp "${DTB}" "${CROWN_DTB_CONCAT}"
	else
		cat \
			"${KBUILD_8163}/arch/arm64/boot/dts/mediatek/mt8163-amazon-crown-proto.dtb" \
			"${KBUILD_8163}/arch/arm64/boot/dts/mediatek/mt8163-amazon-crown-evt.dtb" \
			"${KBUILD_8163}/arch/arm64/boot/dts/mediatek/mt8163-amazon-crown-evt-1.1.dtb" \
			"${KBUILD_8163}/arch/arm64/boot/dts/mediatek/mt8163-amazon-crown-dvt.dtb" \
			"${KBUILD_8163}/arch/arm64/boot/dts/mediatek/mt8163-amazon-crown.dtb" \
			> "${CROWN_DTB_CONCAT}"
	fi

	BOOT_OUT="${OUT_DIR}/crown-618-boot.img"
	# Keep release header cmdline <= 130 chars so stock Show LK's 150-char
	# buffer limit still has headroom for the flasher's " echo64.install=1".
	python3 "${WORK_ROOT}/scripts/pack-android-boot.py" \
		--board crown \
		--trial-cmdline \
		--cmdline-append "panic=5" \
		"${IMAGE_GZ_8163}" "${CROWN_DTB_CONCAT}" "${INITRD_8163}" "${BOOT_OUT}"

	MAGIC="$(dd if="${BOOT_OUT}" bs=1 count=8 2>/dev/null)"
	[ "${MAGIC}" = "ANDROID!" ] || { echo "ERROR: ${BOOT_OUT} bad Android boot magic" >&2; exit 1; }
	BOOT_BYTES="$(stat -c '%s' "${BOOT_OUT}")"
	echo "[boot] Built ${BOOT_OUT}: ${BOOT_BYTES} bytes (limit 16777216), sha256=$(sha256sum "${BOOT_OUT}" | awk '{print $1}')"
fi
