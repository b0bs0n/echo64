#!/bin/sh
# Supervise echo-micd (unified UL9 capture + in-process FlushLock v2 + raw/clean rings).
# Touch /run/echo-mic/hold to pause auto-respawn during debugging or OTA rebuilds.

[ -x /usr/bin/echo-micd ] || exit 0
mkdir -p /run/echo-mic /usr/local/bin
ln -sfn /usr/bin/echo-micd /usr/local/bin/echo-micd
[ -x /usr/bin/echo-mic-ctl ] && ln -sfn /usr/bin/echo-mic-ctl /usr/local/bin/echo-mic-ctl

(
	while true; do
		while [ -e /run/echo-mic/hold ]; do sleep 2; done
		MIC_ARGS=""
		if [ -x /usr/bin/echod ] || [ -x /usr/local/bin/echod ]; then
			MIC_ARGS="--start-muted"
		fi
		# shellcheck disable=SC2086
		/usr/bin/echo-micd ${MIC_ARGS} >> /var/log/echo-micd.log 2>&1 || true
		[ -e /run/echo-mic/hold ] || sleep 2
	done
) &
