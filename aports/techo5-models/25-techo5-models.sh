#!/bin/sh
# Seed built-in TECHO5 wake word models into /data/misc/echolocal/models on first boot
# without overwriting existing user or Home Assistant models.
[ -d /usr/share/techo5/models ] || exit 0
[ -w /data ] || exit 0

mkdir -p /data/misc/echolocal/models 2>/dev/null || exit 0
chmod 700 /data/misc/echolocal 2>/dev/null || true

for f in /usr/share/techo5/models/*; do
	[ -f "$f" ] || continue
	dst="/data/misc/echolocal/models/${f##*/}"
	[ -e "$dst" ] || cp "$f" "$dst" 2>/dev/null || true
done
