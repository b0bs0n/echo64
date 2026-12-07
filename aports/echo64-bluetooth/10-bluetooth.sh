#!/bin/sh
# Start D-Bus, BlueZ (with factory BDADDR from BT_MAC), and bluez-alsa.

mkdir -p /run/dbus
if [ -x /usr/bin/dbus-daemon ]; then
	dbus-uuidgen --ensure=/etc/machine-id 2>/dev/null || true
	dbus-daemon --system --fork >/var/log/dbus.log 2>&1 || true
fi

if [ -x /usr/lib/bluetooth/bluetoothd ]; then
	/usr/lib/bluetooth/bluetoothd -E >/var/log/bluetoothd.log 2>&1 &
	if [ -n "${BT_MAC:-}" ] && [ -x /usr/bin/btmgmt ]; then
		(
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
			if [ -x /usr/bin/bluealsad ] && ! pidof bluealsad >/dev/null 2>&1; then
				/usr/bin/bluealsad -p a2dp-source -p a2dp-sink >/var/log/bluealsa.log 2>&1 &
			fi
		) &
	elif [ -x /usr/bin/bluealsad ]; then
		(
			sleep 2
			/usr/bin/bluealsad -p a2dp-source -p a2dp-sink >/var/log/bluealsa.log 2>&1 &
		) &
	fi
fi
