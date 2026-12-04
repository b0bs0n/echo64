#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""USB-only RAM boot helper for Echo Dot 5 (cannoli): BL2 -> unlocked U-Boot -> fastboot FIT -> watch boot."""
from __future__ import annotations

import argparse
import importlib.util
import subprocess
import sys
import threading
import time
import urllib.request
from pathlib import Path
import usb.core

REPO_ROOT = Path(__file__).resolve().parent.parent
SCRIPTS_DIR = Path(__file__).resolve().parent
FB_SCRIPT = SCRIPTS_DIR / "fastboot-boot-fit.py"


def probe_fastboot() -> str | None:
    spec = importlib.util.spec_from_file_location("fb", str(FB_SCRIPT))
    assert spec is not None and spec.loader is not None
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    try:
        tr = mod.PyUSBTransport(0x1949, 0x0660, timeout_ms=1500)
        try:
            code, prod = mod.fb_cmd(tr, "getvar:product")
            return f"{code}:{prod}"
        finally:
            tr.close()
    except Exception:
        return None


def main() -> int:
    ap = argparse.ArgumentParser(
        description="RAM-boot an unsigned arm64 FIT image over USB via BL2 + unlocked U-Boot."
    )
    ap.add_argument("fit", type=Path, help="Path to FIT image (e.g. out/cannoli-612-boot-a.itb)")
    ap.add_argument(
        "--uboot",
        type=Path,
        default=REPO_ROOT / "out" / "uboot-unlocked-fastboot.img",
        help="Path to patched unlocked fastboot U-Boot image (default: out/uboot-unlocked-fastboot.img)",
    )
    ap.add_argument(
        "--firebreak",
        type=Path,
        required=True,
        help="Path to local firebreak checkout providing firebreak.mediatek.bl2",
    )
    ap.add_argument(
        "--shelly",
        metavar="IP",
        default=None,
        help="Optional Gen1 smart plug IP to trigger a 4s power cycle automatically",
    )
    ap.add_argument("--wait", type=float, default=300.0, help="Seconds to wait for BL2 USB window (default: 300)")
    args = ap.parse_args()

    if not args.uboot.is_file():
        raise SystemExit(f"error: missing U-Boot image {args.uboot}")
    if not args.fit.is_file():
        raise SystemExit(f"error: missing FIT image {args.fit}")
    if not args.firebreak.is_dir():
        raise SystemExit(f"error: missing firebreak directory {args.firebreak}")

    sys.path.insert(0, str(args.firebreak))
    sys.path.insert(0, str(SCRIPTS_DIR))
    from firebreak.mediatek import bl2

    uboot_data = args.uboot.read_bytes()
    print(f"FIT image: {args.fit.name} ({args.fit.stat().st_size:,} bytes)", flush=True)
    ready = threading.Event()
    if args.shelly:
        def _cycle() -> None:
            ready.wait(5)
            time.sleep(0.3)
            print(f"  Triggering smart plug {args.shelly} power cycle (4s off)...", flush=True)
            with urllib.request.urlopen(f"http://{args.shelly}/relay/0?turn=off&timer=4", timeout=5) as r:
                print(f"  Plug response: {r.read().decode().strip()}", flush=True)

        threading.Thread(target=_cycle, daemon=True).start()
        print("STEP 1: Listening for MT8519 BL2 (0e8d:2000) (auto power-cycling)...", flush=True)
    else:
        print("STEP 1: Listening for MT8519 BL2 (0e8d:2000) -- unplug & replug 15V power now!", flush=True)

    with bl2.listen(args.wait, ready=ready) as dev:
        print("  BL2 detected! Uploading unlocked U-Boot to RAM...", flush=True)
        bl2.upload(dev, uboot_data)
    print("  U-Boot uploaded & jumped! Waiting for fastboot (1949:0660)...", flush=True)

    res = subprocess.run([sys.executable, str(FB_SCRIPT), str(args.fit), "--wait", "20"])
    if res.returncode != 0:
        print(f"fastboot-boot-fit exited with {res.returncode}", flush=True)
        return res.returncode

    print("STEP 2: Watching USB for 25s (0e8d:2000 = reboot; 0525:a4a7 = CDC-ACM console; 1949:0660 = bootm error)...", flush=True)
    t0 = time.monotonic()
    probed_fb = False
    while time.monotonic() - t0 < 25.0:
        dt = time.monotonic() - t0
        if usb.core.find(idVendor=0x0E8D, idProduct=0x2000) is not None:
            print(f"  [+{dt:.2f}s] BL2 detected (0e8d:2000) -- warm reboot.", flush=True)
            return 0
        if usb.core.find(idVendor=0x0525, idProduct=0xA4A7) is not None or usb.core.find(idVendor=0x0525, idProduct=0xA4A6) is not None:
            print(f"  [+{dt:.2f}s] USB gadget serial detected (0525:a4a7/a4a6) -- Linux 6.12 shell up!", flush=True)
            return 0
        if not probed_fb and dt >= 2.5:
            probed_fb = True
            fb_res = probe_fastboot()
            if fb_res is not None:
                print(f"  [+{dt:.2f}s] Fastboot re-entered ({fb_res}) -- do_bootm() returned an error.", flush=True)
                return 2
            print(f"  [+{dt:.2f}s] Fastboot exited -- U-Boot jumped into Linux 6.12 arm64.", flush=True)
        time.sleep(0.03)

    print("  [+25.0s] No USB gadget serial or reboot seen within 25s.", flush=True)
    return 3


if __name__ == "__main__":
    raise SystemExit(main())
