#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Patch firebreak's 8349 AArch64 uboot_a.img to unlock unsigned kernel FIT boot.

Applies two minimal, byte-verified patches to the 988,520-byte AArch64 U-Boot
payload inside firebreak's CVE-2026-46728 FIT container and updates hash-1:

  1. Unlock patch (always applied, 8 bytes at payload offset 0x14960 / VA 0x44e14960):
       amzn_target_is_unlocked():
         stp x29, x30, [sp, #-16]! ; adrp x0, ...  ->  mov w0, #1 ; ret
     Effect: skips fit_config_verify() ("Device is unlocked, kernel verification is
     skipped..."), unlocks fastboot flash/erase/restricted commands, and sets
     androidboot.unlocked_kernel=true. Because U-Boot's embedded DTB only marks
     signature/key-dev as required="conf" (not "image"), unsigned FIT images with
     plain SHA-256 hashes (including arch="arm64" Linux kernels!) boot natively.

  2. Optional interactive UART prompt (--interactive, 2 bytes at payload offset 0xa6928):
       default_environment: "bootdelay=-2\\0" -> "bootdelay=03\\0"
     Note: uses 2-char "03" (NOT "3\\0") so no double-NUL terminates default_environment[]
     before mtk_boot / bootcmd!

SAFETY:
  This script ONLY writes an output image file (or uploads to RAM via firebreak's
  BL2 USB listener if --ram-boot is explicitly requested). It NEVER writes to NAND.

Examples:
  # Generate a RAM-testable unlocked U-Boot with 3-second interactive MT8519> UART prompt:
  python3 scripts/patch-uboot-unlocked.py --in uboot_a.img --out build/uboot-unlocked-ram.img --interactive

  # Verify an existing image without writing:
  python3 scripts/patch-uboot-unlocked.py --in uboot_a.img --verify-only

  # Upload to RAM over USB BL2 window (0e8d:2000, zero NAND writes):
  python3 scripts/patch-uboot-unlocked.py --in uboot_a.img --out build/uboot-unlocked-ram.img \
      --interactive --ram-boot --firebreak /path/to/firebreak
"""
from __future__ import annotations

import argparse
import hashlib
import os
import subprocess
import sys
from pathlib import Path

IMAGE_SIZE = 1032192
PAYLOAD_AT = 0xCC
PAYLOAD_LEN = 988520
HASH_AT = 0xF16BC

# Known firebreak / techo5-dot 8349 uboot_a images sharing the exact 8349 U-Boot binary
KNOWN_INPUTS = {
    "05881ce6e338b1726c62c5665a4dfcb35a6c63bd513883acb190bc28cb0a2631": "firebreak 8349 root-a (stock default)",
    "f6103b5d95a6c885762795593411d77497c9e67a2823e79d426128644a03a246": "techo5-dot 8349 uboot_a (TECHO5 default)",
    "e46093154a55433f10a93ad6ec45ffa4def019bc679cd0cc8e2a445efe3eed9a": "techo5-dot 8349 uboot_a (TECHO5-only)",
}

# (payload_offset, expected_bytes, replacement_bytes, description)
UNLOCK_PATCH = (
    0x14960,
    bytes.fromhex("fd7bbfa9a00700f0"),  # stp x29, x30, [sp, #-16]!; adrp x0, 0x44f0b000
    bytes.fromhex("20008052c0035fd6"),  # mov w0, #1; ret
    "amzn_target_is_unlocked() -> 1 (skip FIT conf sig verify & unlock fastboot)",
)

# "bootdelay=-2\0" sits at payload offset 0xa691e; "-2" is at +10 = 0xa6928.
# Keeping exact 2-byte length ("03") prevents double-NUL truncation of mtk_boot/bootcmd!
INTERACTIVE_PATCH = (
    0xA691E,
    b"bootdelay=-2\x00",
    b"bootdelay=03\x00",
    "default_environment: bootdelay=-2 -> bootdelay=03 (3s interactive MT8519> prompt)",
)

# "mtk_boot=run boot_rd_img;bootm ${loadaddr}#${loadcfg};reset\0" (60 bytes) at 0xa692b.
# Space-padded to exact 60 bytes so no double-NUL truncates mtk_recovery/bootcmd.
FASTBOOT_PATCH = (
    0xA692B,
    b"mtk_boot=run boot_rd_img;bootm ${loadaddr}#${loadcfg};reset\x00",
    b"mtk_boot=fastboot usb 0;fastboot usb 0;                    \x00",
    "default_environment: mtk_boot -> fastboot usb 0 (x2: re-enters fastboot if bootm fails!)",
)

RAM_BOOT_SNIPPET = r"""
import sys
from firebreak.mediatek import bl2
data = open(sys.argv[1], "rb").read()
print("Listening for MT8519 BL2 (0e8d:2000) — plug in 15V power now...", flush=True)
with bl2.listen(float(sys.argv[2])) as port:
    bl2.upload(port, data)
print("Uploaded to RAM and executed! Check UART (921600 8N1).", flush=True)
"""


def sha256_hex(buf: bytes | bytearray) -> str:
    return hashlib.sha256(buf).hexdigest()


def verify_and_patch(raw: bytes, interactive: bool, fastboot: bool = False, allow_unknown_sha: bool = False) -> bytes:
    if len(raw) != IMAGE_SIZE:
        raise SystemExit(f"error: input size is {len(raw)} bytes, expected {IMAGE_SIZE}")

    in_sha = sha256_hex(raw)
    label = KNOWN_INPUTS.get(in_sha)
    if label:
        print(f"Input image: {label} (sha256={in_sha[:16]}...)")
    elif allow_unknown_sha:
        print(f"Warning: unrecognized input sha256={in_sha} (--allow-unknown-sha set)")
    else:
        raise SystemExit(
            f"error: unrecognized uboot_a sha256 {in_sha}\n"
            f"Expected one of: {', '.join(k[:16] + '...' for k in KNOWN_INPUTS)}\n"
            f"(Pass --allow-unknown-sha only if you verified this is an 8349 CVE-2026-46728 uboot_a FIT.)"
        )

    payload_orig = raw[PAYLOAD_AT : PAYLOAD_AT + PAYLOAD_LEN]
    stored_hash = raw[HASH_AT : HASH_AT + 32]
    calc_hash = hashlib.sha256(payload_orig).digest()
    if stored_hash != calc_hash:
        raise SystemExit(
            f"error: input hash-1 mismatch at 0x{HASH_AT:x}: "
            f"stored={stored_hash.hex()[:16]}... calc={calc_hash.hex()[:16]}..."
        )

    data = bytearray(raw)
    patches = [UNLOCK_PATCH]
    if interactive:
        patches.append(INTERACTIVE_PATCH)
    if fastboot:
        patches.append(FASTBOOT_PATCH)

    patched_ranges: list[tuple[int, int]] = []
    for off, old, new, desc in patches:
        assert len(old) == len(new), f"patch length mismatch at 0x{off:x}"
        at = PAYLOAD_AT + off
        cur = bytes(data[at : at + len(old)])
        if cur != old:
            raise SystemExit(
                f"error: unexpected bytes at payload+0x{off:x} (file 0x{at:x}):\n"
                f"  found:    {cur.hex()}\n"
                f"  expected: {old.hex()}"
            )
        data[at : at + len(new)] = new
        patched_ranges.append((at, at + len(new)))
        print(f"  [patch] payload+0x{off:05x} (VA 0x{0x44e00000 + off:08x}): {desc}")

    new_payload = bytes(data[PAYLOAD_AT : PAYLOAD_AT + PAYLOAD_LEN])
    new_hash = hashlib.sha256(new_payload).digest()
    data[HASH_AT : HASH_AT + 32] = new_hash
    patched_ranges.append((HASH_AT, HASH_AT + 32))

    # Paranoid integrity check: verify zero bytes changed outside patched_ranges
    for i in range(IMAGE_SIZE):
        if data[i] != raw[i] and not any(lo <= i < hi for lo, hi in patched_ranges):
            raise SystemExit(f"INTERNAL ERROR: unexpected modification at file offset 0x{i:x}")

    print(f"  [hash-1] 0x{HASH_AT:x} updated -> {new_hash.hex()[:16]}...")
    print(f"  [output] sha256={sha256_hex(data)}")
    return bytes(data)


def main() -> int:
    ap = argparse.ArgumentParser(description="Patch 8349 cannoli uboot_a.img to unlock unsigned arm64 FIT boot.")
    ap.add_argument("--in", dest="inp", required=True, help="Input firebreak/techo5-dot 8349 uboot_a.img")
    ap.add_argument("--out", dest="out", default=None, help="Output patched U-Boot FIT image path")
    ap.add_argument("--interactive", action="store_true",
                    help="Also set bootdelay=03 for 3-second interactive MT8519> UART shell")
    ap.add_argument("--fastboot", action="store_true",
                    help="Also set mtk_boot='fastboot usb 0;' for zero-button/zero-UART USB fastboot")
    ap.add_argument("--verify-only", action="store_true", help="Verify input & dry-run patch without writing")
    ap.add_argument("--allow-unknown-sha", action="store_true", help="Allow unknown input SHA-256 (still checks bytes)")
    ap.add_argument("--ram-boot", action="store_true",
                    help="Upload the patched image directly to RAM via firebreak BL2 (zero NAND writes)")
    ap.add_argument("--firebreak", default=None, help="Path to local firebreak checkout (required with --ram-boot)")
    ap.add_argument("--wait", type=float, default=30.0, help="Seconds to wait for BL2 USB window (default: 30)")
    args = ap.parse_args()

    raw = Path(args.inp).read_bytes()
    out_bytes = verify_and_patch(
        raw, interactive=args.interactive, fastboot=args.fastboot, allow_unknown_sha=args.allow_unknown_sha
    )

    if args.verify_only:
        print("Verify-only passed (no file written).")
        return 0

    if not args.out:
        raise SystemExit("error: --out <path> is required unless --verify-only is set")

    out_path = Path(args.out)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_bytes(out_bytes)
    print(f"Wrote {out_path} ({len(out_bytes)} bytes).")

    if args.ram_boot:
        if not args.firebreak or not os.path.isdir(args.firebreak):
            raise SystemExit("error: --firebreak <path/to/firebreak> is required with --ram-boot")
        cmd = ["uv", "run", "--project", args.firebreak, "python", "-c", RAM_BOOT_SNIPPET, str(out_path), str(args.wait)]
        return subprocess.run(cmd).returncode

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
