#!/bin/sh
# Program factory BDADDR on hci0 when BT_MAC is exported by echo64-init,
# then signal /run/bt-ready so supervised bluealsad binds clean state.
[ -x /usr/lib/bluetooth/bluetoothd ] || exit 0
rm -f /run/bt-ready

(
	if [ -n "${BT_MAC:-}" ] && [ -x /usr/bin/btmgmt ]; then
		for _ in $(seq 1 50); do
			btmgmt info 2>/dev/null | grep -q 'current settings:.*powered' && break
			usleep 200000
		done
		if btmgmt info 2>/dev/null | grep -q 'hci0:'; then
			{
				btmgmt --index 0 power off || true
				btmgmt --index 0 public-addr "$BT_MAC" || true
				for _ in $(seq 1 30); do
					btmgmt info 2>/dev/null | grep -q 'hci0:' && break
					usleep 200000
				done
				btmgmt --index 0 power on || true
				btmgmt --index 0 info || true
			} >>/var/log/bluetoothd.log 2>&1
		fi
	else
		sleep 2
	fi
	: > /run/bt-ready
) &
