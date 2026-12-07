#!/bin/sh
mkdir -p /run/techo5 2>/dev/null || true
: > /run/techo5/hold 2>/dev/null || true
killall -TERM echod 2>/dev/null || true
for _ in $(seq 1 20); do
	pidof echod >/dev/null 2>&1 || break
	usleep 100000
done
