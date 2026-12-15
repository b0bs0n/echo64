#!/bin/sh
# Sync built-in TECHO5 LiveKit (.lkww) wake word models into /data/misc/echolocal/models
# on boot without overwriting user-uploaded or Home Assistant adopted models.
[ -d /usr/share/techo5/models ] || exit 0
[ -w /data ] || exit 0

mkdir -p /data/misc/echolocal/models 2>/dev/null || exit 0
chmod 700 /data/misc/echolocal 2>/dev/null || true

for f in /usr/share/techo5/models/*.lkww; do
	[ -f "$f" ] || continue
	base="${f##*/}"
	id="${base%.lkww}"
	dst_model="/data/misc/echolocal/models/${base}"
	dst_json="/data/misc/echolocal/models/${id}.json"
	src_json="/usr/share/techo5/models/${id}.json"

	if [ -f "$dst_json" ] && grep -Eq '"techo5_(uploaded|home_assistant)"[[:space:]]*:[[:space:]]*true' "$dst_json"; then
		continue
	fi

	cmp -s "$f" "$dst_model" 2>/dev/null || cp -f "$f" "$dst_model" 2>/dev/null || true
	if [ -f "$src_json" ]; then
		cmp -s "$src_json" "$dst_json" 2>/dev/null || cp -f "$src_json" "$dst_json" 2>/dev/null || true
	fi
done
