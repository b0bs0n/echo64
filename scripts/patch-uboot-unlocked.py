#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Patch 8349 AArch64 uboot_a.img (cannoli or churro) to unlock unsigned kernel FIT boot.

Applies minimal, byte-verified patches to the U-Boot payload inside the shadowed 8349 FIT and
updates hash-1 (see echo64lib.unlock_patches):

  1. Always: amzn_target_is_unlocked() -> `mov w0, #1; ret` (8 bytes at payload+0x14960). Skips
     fit_config_verify(), unlocks fastboot flash/erase, and sets androidboot.unlocked_kernel=true.
  2. --interactive: default_environment "bootdelay=-2" -> "bootdelay=03" (3 s UART prompt).
  3. --fastboot: default_environment mtk_boot -> "fastboot usb 0;fastboot usb 0;" (RAM U-Boot
     for echo64-install.py; never flash this build to NAND).

SAFETY: writes only an output file, or uploads it to RAM via BL2 with --ram-boot. Never NAND.
"""
from __future__ import annotations

import argparse
from pathlib import Path

import echo64lib as lib
from echo64lib import BOARDS, PAYLOAD_OFF, UBOOT_SIZE, UNLOCK_POFF

UBOOT_VA = 0x44E00000


def select_board(raw: bytes, device: str | None) -> lib.Board:
    if device:
        return BOARDS[device]
    unlock = raw[PAYLOAD_OFF + UNLOCK_POFF : PAYLOAD_OFF + UNLOCK_POFF + 8]
    matches = [b for b in BOARDS.values() if len(raw) == UBOOT_SIZE and unlock == b.unlock_old]
    if len(matches) == 1:
        return matches[0]
    raise SystemExit(f"error: could not detect the board for a {len(raw)} B input (expected {UBOOT_SIZE} B); pass --device")


def main() -> int:
    ap = argparse.ArgumentParser(description="Patch 8349 cannoli/churro uboot_a.img to unlock unsigned arm64 FIT boot.")
    ap.add_argument("--in", dest="inp", type=Path, required=True, help="Input 8349 uboot.img / uboot_a.img")
    ap.add_argument("--out", type=Path, default=None, help="Output patched U-Boot FIT image path")
    ap.add_argument("--device", choices=sorted(BOARDS), default=None,
                    help="Target board (detected from the stock unlock bytes if omitted)")
    ap.add_argument("--interactive", action="store_true", help="Also set bootdelay=03 for a 3-second UART shell")
    ap.add_argument("--fastboot", action="store_true", help="Also set mtk_boot='fastboot usb 0;' for USB fastboot")
    ap.add_argument("--verify-only", action="store_true", help="Verify input & dry-run patch without writing")
    ap.add_argument("--allow-unknown-sha", action="store_true", help="Allow unknown input SHA-256 (still checks bytes)")
    ap.add_argument("--ram-boot", action="store_true", help="Upload the patched image to RAM via firebreak BL2 (no NAND writes)")
    ap.add_argument("--firebreak", type=Path, default=None, help="Path to local firebreak checkout (required with --ram-boot)")
    ap.add_argument("--wait", type=float, default=30.0, help="Seconds to wait for BL2 USB window (default: 30)")
    args = ap.parse_args()
    if args.ram_boot and args.firebreak is None:
        raise SystemExit("error: --firebreak <path/to/firebreak> is required with --ram-boot")

    raw = args.inp.read_bytes()
    board = select_board(raw, args.device)
    in_sha = lib.sha256_bytes(raw)
    label = lib.KNOWN_UBOOT.get(in_sha)
    if label:
        print(f"Input image [{board.name}]: {label} (sha256={in_sha[:16]}...)")
    elif args.allow_unknown_sha:
        print(f"Warning [{board.name}]: unrecognized input sha256={in_sha} (--allow-unknown-sha set)")
    else:
        raise SystemExit(
            f"error: unrecognized uboot_a sha256 {in_sha}\n"
            f"(Pass --allow-unknown-sha only if you verified this is a supported 8349 {board.name} FIT.)"
        )

    patches = lib.unlock_patches(board, interactive=args.interactive, fastboot=args.fastboot)
    out = lib.apply_uboot_patches(raw, board, patches)
    for p in patches:
        poff = p.off - PAYLOAD_OFF
        print(f"  [patch] payload+0x{poff:05x} (VA 0x{UBOOT_VA + poff:08x}): {p.desc}")
    print(f"  [hash-1] 0x{board.hash_off:x} updated -> {out[board.hash_off : board.hash_off + 32].hex()[:16]}...")
    print(f"  [output] sha256={lib.sha256_bytes(out)}")

    if args.verify_only:
        print("Verify-only passed (no file written).")
        return 0
    if args.out is None:
        raise SystemExit("error: --out <path> is required unless --verify-only is set")
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_bytes(out)
    print(f"Wrote {args.out} ({len(out)} bytes).")
    if args.ram_boot:
        lib.bl2_upload(args.firebreak, args.out, args.wait)
    return 0


if __name__ == "__main__":
    raise SystemExit(lib.run_main(main))
