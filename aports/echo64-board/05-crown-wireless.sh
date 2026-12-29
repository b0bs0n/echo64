#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Strict MT7668S SDIO wireless startup sequencing for crown (Echo Show 8 1st Gen).
#
# The MT7668S Bluetooth function shares the SDIO card with Wi-Fi. Loading
# btmtksdio before mt76x8_wlan initializes the Wi-Fi core stalls Wi-Fi TX.
# Load mt76x8_wlan first, wait for wlan0 (only when loaded), then load btmtk + btmtksdio.
set -u

KREL="$(uname -r)"
MOD_DIR="/lib/modules/${KREL}/extra"

# Stage unit-extracted firmware into /lib/firmware (and /vendor/firmware for LK's firmware_class.path).
if [ -d /store/fw ]; then
	mkdir -p /lib/firmware /lib/firmware/mediatek /vendor
	[ -e /vendor/firmware ] || ln -s /lib/firmware /vendor/firmware
	for f in /store/fw/*; do
		[ -f "$f" ] || continue
		base="$(basename "$f")"
		[ -e "/lib/firmware/${base}" ] || ln -sf "$f" "/lib/firmware/${base}"
		[ -e "/lib/firmware/mediatek/${base}" ] || ln -sf "$f" "/lib/firmware/mediatek/${base}"
	done
fi

WLAN_KO=""
if [ -f "${MOD_DIR}/mt76x8_wlan.ko" ]; then
	WLAN_KO="${MOD_DIR}/mt76x8_wlan.ko"
elif [ -f "${MOD_DIR}/crown/mt76x8_wlan.ko" ]; then
	WLAN_KO="${MOD_DIR}/crown/mt76x8_wlan.ko"
fi
if [ -n "${WLAN_KO}" ]; then
	if ! grep -q '^mt76x8_wlan ' /proc/modules 2>/dev/null; then
		insmod "${WLAN_KO}" || echo "05-crown-wireless: insmod ${WLAN_KO} failed" >&2
	fi
fi

# Wait up to 8 seconds for wlan0 only if mt76x8_wlan actually loaded.
if grep -q '^mt76x8_wlan ' /proc/modules 2>/dev/null; then
	i=0
	while [ "$i" -lt 40 ]; do
		[ -d /sys/class/net/wlan0 ] && break
		usleep 200000
		i=$((i + 1))
	done
fi

if [ -f "${MOD_DIR}/btmtk.ko" ] && ! grep -q '^btmtk ' /proc/modules 2>/dev/null; then
	insmod "${MOD_DIR}/btmtk.ko" || echo "05-crown-wireless: insmod btmtk.ko failed" >&2
fi
if [ -f "${MOD_DIR}/btmtksdio.ko" ] && ! grep -q '^btmtksdio ' /proc/modules 2>/dev/null; then
	insmod "${MOD_DIR}/btmtksdio.ko" || echo "05-crown-wireless: insmod btmtksdio.ko failed" >&2
fi
exit 0
