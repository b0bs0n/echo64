#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Populate /run/udev for input and DRM devices so libinput (and KMS UI clients)
# discover touchscreens, buttons, and graphics cards cleanly.
set -u

[ -x /sbin/udevd ] || exit 0
if ! pgrep -x udevd >/dev/null 2>&1; then
	/sbin/udevd --daemon || exit 0
fi
udevadm trigger --type=subsystems --action=add --subsystem-match=input --subsystem-match=drm 2>/dev/null || true
udevadm trigger --type=devices --action=add --subsystem-match=input --subsystem-match=drm 2>/dev/null || true
udevadm settle --timeout=5 2>/dev/null || true
exit 0
