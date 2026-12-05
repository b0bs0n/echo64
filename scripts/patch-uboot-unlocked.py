#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Patch 8349 AArch64 uboot_a.img (cannoli or churro) to unlock unsigned kernel FIT boot.

Applies a minimal, byte-verified patch to the AArch64 U-Boot payload inside the
vendor 8349 FIT container and updates hash-1:

  1. Unlock patch (always applied, 8 bytes at payload offset 0x14960 / VA 0x44e14960):
       amzn_target_is_unlocked():
         stp x29, x30, [sp, #-16]! ; adrp x0, ...  ->  mov w0, #1 ; ret
     Effect: skips fit_config_verify(), unlocks fastboot flash/erase/restricted
     commands, and sets androidboot.unlocked_kernel=true.

  2. Optional interactive UART prompt (--interactive):
       default_environment: "bootdelay=-2\\0" -> "bootdelay=03\\0"
     Uses 2-char "03" so no double-NUL terminates default_environment[] before mtk_boot.

  3. Optional USB fastboot override (--fastboot):
       default_environment: "mtk_boot=run boot_rd_img;bootm ${loadaddr}#${loadcfg};reset\\0"
       -> "mtk_boot=fastboot usb 0;fastboot usb 0;                    \\0"

SAFETY:
  This script ONLY writes an output image file (or uploads to RAM via firebreak's
  BL2 USB listener if --ram-boot is explicitly requested). It NEVER writes to NAND.
"""
from __future__ import annotations

import argparse
import hashlib
import os
import subprocess
import sys
from dataclasses import dataclass
from pathlib import Path

PAYLOAD_AT = 0xCC


@dataclass(frozen=True)
class BoardProfile:
    name: str
    image_size: int
    payload_len: int
    hash_at: int
    unlock_old: bytes
    bootdelay_at: int
    mtk_boot_at: int


PROFILES = {
    "cannoli": BoardProfile(
        name="cannoli",
        image_size=1032192,
        payload_len=988520,
        hash_at=0xF16BC,
        unlock_old=bytes.fromhex("fd7bbfa9a00700f0"),
        bootdelay_at=0xA691E,
        mtk_boot_at=0xA692B,
    ),
    "churro": BoardProfile(
        name="churro",
        image_size=1032192,
        payload_len=982128,
        hash_at=0xEFDC4,
        unlock_old=bytes.fromhex("fd7bbfa9a00700b0"),
        bootdelay_at=0xA644D,
        mtk_boot_at=0xA645A,
    ),
}

UNLOCK_NEW = bytes.fromhex("20008052c0035fd6")  # mov w0, #1; ret

# Known 8349 shadowed uboot_a images sharing the verified U-Boot binary layouts
KNOWN_INPUTS = {
    "05881ce6e338b1726c62c5665a4dfcb35a6c63bd513883acb190bc28cb0a2631": "cannoli 8349 root-a (stock default)",
    "f6103b5d95a6c885762795593411d77497c9e67a2823e79d426128644a03a246": "cannoli techo5-dot 8349 uboot_a (default)",
    "e46093154a55433f10a93ad6ec45ffa4def019bc679cd0cc8e2a445efe3eed9a": "cannoli techo5-dot 8349 uboot_a (TECHO5-only)",
    "9c7bb0afefbc5cd1c6d6b6fd043fb58f4fce75054aff577e87aa6ae569acc42d": "churro 8349 root-a (shadowed, i2c3 Vol+ hook)",
}

RAM_BOOT_SNIPPET = r"""
import sys
from firebreak.mediatek import bl2
data = open(sys.argv[1], "rb").read()
print("Listening for MT8519 BL2 (0e8d:2000) — plug in power now...", flush=True)
with bl2.listen(float(sys.argv[2])) as port:
    bl2.upload(port, data)
print("Uploaded to RAM and executed! Check UART (921600 8N1).", flush=True)
"""


def sha256_hex(buf: bytes | bytearray) -> str:
    return hashlib.sha256(buf).hexdigest()


def select_profile(raw: bytes, device: str | None) -> BoardProfile:
    raw_len = len(raw)
    if device:
        prof = PROFILES[device]
        if raw_len != prof.image_size:
            raise SystemExit(
                f"error: input size is {raw_len} bytes, expected {prof.image_size} for {prof.name}"
            )
        return prof

    unlock_bytes = raw[PAYLOAD_AT + 0x14960 : PAYLOAD_AT + 0x14968]
    matches = [
        p for p in PROFILES.values()
        if raw_len == p.image_size and unlock_bytes == p.unlock_old
    ]
    if len(matches) == 1:
        return matches[0]

    expected = ", ".join(f"{p.name}={p.image_size}" for p in PROFILES.values())
    raise SystemExit(
        f"error: could not auto-detect board for size {raw_len} bytes (expected {expected}); pass --device"
    )


def verify_and_patch(
    raw: bytes,
    interactive: bool,
    fastboot: bool = False,
    allow_unknown_sha: bool = False,
    device: str | None = None,
) -> bytes:
    prof = select_profile(raw, device)
    if b"/images/archive/kernel-1" not in raw:
        raise SystemExit(
            f"error: input {prof.name} FIT is not shadowed (/images/archive/kernel-1 missing); "
            "BL2 RSA-PSS verification will reject a patched un-shadowed stock uboot.img "
            "(use the shadowed root-a uboot_a.img from cannoli-os-builder / churro-os-builder)"
        )

    in_sha = sha256_hex(raw)
    label = KNOWN_INPUTS.get(in_sha)
    if label:
        print(f"Input image [{prof.name}]: {label} (sha256={in_sha[:16]}...)")
    elif allow_unknown_sha:
        print(f"Warning [{prof.name}]: unrecognized input sha256={in_sha} (--allow-unknown-sha set)")
    else:
        raise SystemExit(
            f"error: unrecognized uboot_a sha256 {in_sha}\n"
            f"Expected one of: {', '.join(k[:16] + '...' for k in KNOWN_INPUTS)}\n"
            f"(Pass --allow-unknown-sha only if you verified this is a supported 8349 {prof.name} FIT.)"
        )

    payload_orig = raw[PAYLOAD_AT : PAYLOAD_AT + prof.payload_len]
    stored_hash = raw[prof.hash_at : prof.hash_at + 32]
    calc_hash = hashlib.sha256(payload_orig).digest()
    if stored_hash != calc_hash:
        raise SystemExit(
            f"error: input hash-1 mismatch at 0x{prof.hash_at:x}: "
            f"stored={stored_hash.hex()[:16]}... calc={calc_hash.hex()[:16]}..."
        )

    patches: list[tuple[int, bytes, bytes, str]] = [
        (
            0x14960,
            prof.unlock_old,
            UNLOCK_NEW,
            "amzn_target_is_unlocked() -> 1 (skip FIT conf sig verify & unlock fastboot)",
        )
    ]
    if interactive:
        patches.append((
            prof.bootdelay_at,
            b"bootdelay=-2\x00",
            b"bootdelay=03\x00",
            "default_environment: bootdelay=-2 -> bootdelay=03 (3s interactive MT8519> prompt)",
        ))
    if fastboot:
        patches.append((
            prof.mtk_boot_at,
            b"mtk_boot=run boot_rd_img;bootm ${loadaddr}#${loadcfg};reset\x00",
            b"mtk_boot=fastboot usb 0;fastboot usb 0;                    \x00",
            "default_environment: mtk_boot -> fastboot usb 0 (x2: re-enters fastboot if bootm fails!)",
        ))

    data = bytearray(raw)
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

    new_payload = bytes(data[PAYLOAD_AT : PAYLOAD_AT + prof.payload_len])
    new_hash = hashlib.sha256(new_payload).digest()
    data[prof.hash_at : prof.hash_at + 32] = new_hash
    patched_ranges.append((prof.hash_at, prof.hash_at + 32))

    for i in range(prof.image_size):
        if data[i] != raw[i] and not any(lo <= i < hi for lo, hi in patched_ranges):
            raise SystemExit(f"INTERNAL ERROR: unexpected modification at file offset 0x{i:x}")

    print(f"  [hash-1] 0x{prof.hash_at:x} updated -> {new_hash.hex()[:16]}...")
    print(f"  [output] sha256={sha256_hex(data)}")
    return bytes(data)


def main() -> int:
    ap = argparse.ArgumentParser(description="Patch 8349 cannoli/churro uboot_a.img to unlock unsigned arm64 FIT boot.")
    ap.add_argument("--in", dest="inp", required=True, help="Input 8349 uboot.img / uboot_a.img")
    ap.add_argument("--out", dest="out", default=None, help="Output patched U-Boot FIT image path")
    ap.add_argument("--device", choices=sorted(PROFILES.keys()), default=None,
                    help="Target board profile (auto-detected from file size if omitted)")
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
        raw,
        interactive=args.interactive,
        fastboot=args.fastboot,
        allow_unknown_sha=args.allow_unknown_sha,
        device=args.device,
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
