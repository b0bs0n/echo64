#!/bin/sh
# First-boot web-installer hook: if /data/techo5-linux/firstboot-world exists,
# wait for Wi-Fi + clock sync, rebuild the inactive slot with the user's selected
# apk packages, remove the marker before rebooting, and cap retries to avoid loops.

MARKER="/data/techo5-linux/firstboot-world"
ATTEMPTS_FILE="/data/techo5-linux/firstboot-attempts"
MAX_ATTEMPTS=3

[ -r "$MARKER" ] || exit 0
[ -x /usr/bin/echo64-ota ] || exit 0

(
	LOG="/data/techo5-linux/firstboot-ota.log"
	mkdir -p /data/techo5-linux 2>/dev/null || LOG="/var/log/firstboot-ota.log"
	if [ -f "$LOG" ] && [ "$(stat -c %s "$LOG" 2>/dev/null || echo 0)" -gt 262144 ]; then
		mv -f "$LOG" "${LOG}.1" 2>/dev/null || true
	fi

	attempts="$(cat "$ATTEMPTS_FILE" 2>/dev/null || echo 0)"
	case "$attempts" in
		''|*[!0-9]*) attempts=0 ;;
	esac
	if [ "$attempts" -ge "$MAX_ATTEMPTS" ]; then
		echo "[firstboot-ota] Exceeded ${MAX_ATTEMPTS} attempts; disabling $MARKER." >> "$LOG"
		mv -f "$MARKER" "${MARKER}.failed" 2>/dev/null || true
		sync
		exit 0
	fi

	echo "[firstboot-ota] Attempt $((attempts + 1))/${MAX_ATTEMPTS}: waiting for default route..." >> "$LOG"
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

	echo "$((attempts + 1))" > "$ATTEMPTS_FILE" 2>/dev/null || true
	sync

	echo "[firstboot-ota] Rebuilding inactive slot from $MARKER..." >> "$LOG"
	if /usr/bin/echo64-ota rebuild --force --world-file "$MARKER" >> "$LOG" 2>&1; then
		mv -f "$MARKER" "${MARKER}.done" 2>/dev/null || rm -f "$MARKER" 2>/dev/null || true
		rm -f "$ATTEMPTS_FILE" 2>/dev/null || true
		sync
		if [ -e "$MARKER" ]; then
			echo "[firstboot-ota] ERROR: could not clear $MARKER; refusing to reboot to prevent boot loop." >> "$LOG"
			exit 1
		fi
		echo "[firstboot-ota] Success! Rebooting into customized slot." >> "$LOG"
		reboot
	else
		echo "[firstboot-ota] Rebuild failed (attempt $((attempts + 1))/${MAX_ATTEMPTS}); keeping base slot active." >> "$LOG"
		if [ $((attempts + 1)) -ge "$MAX_ATTEMPTS" ]; then
			mv -f "$MARKER" "${MARKER}.failed" 2>/dev/null || true
			sync
		fi
	fi
) &
