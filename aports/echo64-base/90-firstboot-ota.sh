#!/bin/sh
# First-boot web-installer hook: if /data/techo5-linux/firstboot-world exists,
# wait for Wi-Fi + clock sync, rebuild the inactive slot with the user's selected
# apk packages, remove the marker on verified success, and reboot.

MARKER="/data/techo5-linux/firstboot-world"
[ -r "$MARKER" ] || exit 0
[ -x /usr/bin/echo64-ota ] || exit 0

(
	LOG="/data/techo5-linux/firstboot-ota.log"
	mkdir -p /data/techo5-linux 2>/dev/null || LOG="/var/log/firstboot-ota.log"

	echo "[firstboot-ota] Waiting for default route..." >> "$LOG"
	for _ in $(seq 1 120); do
		ip route | grep -q '^default' && break
		sleep 1
	done
	if ! ip route | grep -q '^default'; then
		echo "[firstboot-ota] No network after 120s; will retry on next boot." >> "$LOG"
		exit 0
	fi

	# Wait briefly for NTP so HTTPS certificate validation succeeds
	for _ in $(seq 1 30); do
		[ "$(date +%Y)" -ge 2026 ] && break
		sleep 1
	done

	echo "[firstboot-ota] Rebuilding inactive slot from $MARKER..." >> "$LOG"
	if /usr/bin/echo64-ota rebuild --world-file "$MARKER" >> "$LOG" 2>&1; then
		mv -f "$MARKER" "${MARKER}.done" 2>/dev/null || rm -f "$MARKER"
		sync
		echo "[firstboot-ota] Success! Rebooting into customized slot." >> "$LOG"
		reboot
	else
		echo "[firstboot-ota] Rebuild failed; keeping base slot active. See $LOG." >> "$LOG"
	fi
) &
