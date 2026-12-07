#!/bin/sh
# Configure persistent /data BlueZ state & loudspeaker class on overlayfs, then
# start BlueZ (with factory BDADDR from BT_MAC) and bluez-alsa.
# System D-Bus is started centrally by echo64-init.

if [ -f /etc/bluetooth/main.conf ]; then
	sed -i 's/^#Class = .*/Class = 0x000414/' /etc/bluetooth/main.conf 2>/dev/null || true
fi

mkdir -p /var/lib /usr/var/lib
rm -rf /var/lib/bluetooth /var/lib/bluealsa /usr/var/lib/bluealsa
ln -sfn /data/techo5-linux/bluetooth/bluez /var/lib/bluetooth
ln -sfn /data/techo5-linux/bluetooth/bluealsa /var/lib/bluealsa
ln -sfn /data/techo5-linux/bluetooth/bluealsa /usr/var/lib/bluealsa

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
