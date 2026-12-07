#!/bin/sh
# Wire runtime /data symlinks on overlayfs and supervise 64-bit echod.
# Touch /run/techo5/hold to pause auto-respawn.

mkdir -p /vendor/etc /usr/local/bin
ln -sfn /data/techo5-store /store
ln -sfn /data/techo5-store/techo5/audio-algorithms /vendor/etc/audio-algorithms
for _b in echod echo-dsp-play echo-dsp-ctl echo-micd echo-mic-ctl; do
	[ -x "/usr/bin/${_b}" ] && ln -sfn "/usr/bin/${_b}" "/usr/local/bin/${_b}"
done

ECHOD_BIN=""
for b in /usr/bin/echod /usr/local/bin/echod; do
	[ -x "$b" ] && ECHOD_BIN="$b" && break
done
[ -n "$ECHOD_BIN" ] || exit 0

(
	if [ -x /usr/bin/echo-micd ] && [ ! -e /run/echo-mic/hold ]; then
		for _ in $(seq 1 30); do
			[ -S /run/echo-mic/ctl.sock ] && break
			usleep 100000
		done
	fi
	if [ -f /etc/wpa_supplicant/wpa_supplicant.conf ]; then
		for _ in $(seq 1 30); do
			ip -4 addr show wlan0 2>/dev/null | grep -q 'inet ' && break
			sleep 1
		done
	fi
	if [ -x /usr/bin/bluealsad ]; then
		for _ in $(seq 1 35); do
			pidof bluealsad >/dev/null 2>&1 && break
			usleep 200000
		done
	fi
	while true; do
		while [ -e /run/techo5/hold ]; do sleep 2; done
		if [ -w /data ] && mkdir -p /data/techo5-linux 2>/dev/null; then
			LOG=/data/techo5-linux/echod.log
		else
			LOG=/var/log/echod.log
		fi
		if [ -f "$LOG" ] && [ "$(stat -c %s "$LOG" 2>/dev/null || echo 0)" -gt 5000000 ]; then
			mv -f "$LOG" "${LOG}.1" 2>/dev/null || true
		fi
		[ -e "$LOG" ] || (umask 077; : > "$LOG")
		chmod 600 "$LOG" "${LOG}.1" 2>/dev/null || true
		echo "echo64-init: starting echod at $(date)" >> "$LOG"
		"$ECHOD_BIN" run >> "$LOG" 2>&1 || true
		[ -e /run/techo5/hold ] || sleep 2
	done
) &
