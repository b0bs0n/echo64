#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Boot a raw U-Boot FIT (.itb) over USB fastboot without Android header wrapping.

`fastboot boot <file>` wraps non-ANDROID! files in a boot.img header, which U-Boot's do_bootm
rejects for a raw FIT. This speaks the minimal fastboot bulk protocol instead (see
echo64lib.fastboot_boot): getvar:max-download-size, download:<len>, boot.

Uses pyusb when installed, else Linux usbfs ioctls (no dependencies).

Example:
  python3 scripts/fastboot-boot-fit.py out/cannoli-612-arm64.itb --wait 20
"""
from __future__ import annotations

import argparse
from pathlib import Path

import echo64lib as lib

DEFAULT_PIDS = tuple(b.fastboot_pid for b in lib.BOARDS.values())


def main() -> int:
    pid_desc = "/".join(f"{p:04x}" for p in DEFAULT_PIDS)
    ap = argparse.ArgumentParser(description="Upload and boot a raw FIT (.itb) over USB fastboot.")
    ap.add_argument("fit", type=Path, help="Path to raw FIT image (.itb)")
    ap.add_argument("--vid", type=lambda x: int(x, 16), default=lib.FASTBOOT_VID,
                    help=f"USB VID hex (default: {lib.FASTBOOT_VID:04x})")
    ap.add_argument("--pid", type=lambda x: int(x, 16), default=None, help=f"USB PID hex (default: probe {pid_desc})")
    ap.add_argument("--wait", type=float, default=20.0, help="Seconds to wait for fastboot device (default: 20)")
    ap.add_argument("--stage-only", action="store_true", help="Upload FIT to RAM (0x47000000) without sending boot")
    args = ap.parse_args()

    fit = args.fit.read_bytes()
    if fit[:4] != lib.FIT_MAGIC:
        raise SystemExit(f"error: {args.fit} does not start with FDT/FIT magic 0xd00dfeed")
    pids = (args.pid,) if args.pid is not None else DEFAULT_PIDS
    lib.fastboot_boot(fit, pids, args.wait, stage_only=args.stage_only, vid=args.vid)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
