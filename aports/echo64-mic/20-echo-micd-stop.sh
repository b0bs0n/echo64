#!/bin/sh
mkdir -p /run/echo-mic 2>/dev/null || true
: > /run/echo-mic/hold 2>/dev/null || true
killall -TERM echo-micd 2>/dev/null || true
for _ in $(seq 1 20); do
	pidof echo-micd >/dev/null 2>&1 || break
	usleep 100000
done
