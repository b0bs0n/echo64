#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Reproducibly assemble web/scripts/uboot-buttons.S for cannoli & churro and export
web/src/core/uboot-hooks.generated.json (with --check mode for CI verification).

Uses `zig cc -target aarch64-freestanding` + `zig ld.lld` (or `aarch64-linux-gnu-gcc` / `ld`
on Linux) so zero opaque binary blobs exist without matching open-source assembly.
"""
from __future__ import annotations

import argparse
import json
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SRC_ASM = ROOT / "scripts" / "uboot-buttons.S"
OUT_JSON = ROOT / "crates" / "echo64-core" / "data" / "uboot-hooks.generated.json"

TARGETS = {
    "cannoli": {
        "hook_off": 0xD5530,
        "code_off": 0xD5580,
        "call_off": 0x17C74,
        "slot_len": 1834,
        "i2c_bus": 4,
        "prefix": b"fdt: help omitted in Cannoli button-test build",
        "marker": "cannoli-keys-",
        "syms": {
            "stock_get_active": 0x1558,
            "stock_i2c_get_chip_for_bus": 0x469B4,
            "stock_dm_i2c_read": 0x4652C,
            "stock_udelay": 0x932C8,
            "stock_env_set": 0x247FC,
            "stock_recovery_cache": 0x111450,
            "stock_fastboot_okay": 0x3F0E8,
        },
        "expected_branch_offs": (0xD5634, 0xD5644),
    },
    "churro": {
        "hook_off": 0xD5150,
        "code_off": 0xD51A0,
        "call_off": 0x17C74,
        "slot_len": 1834,
        "i2c_bus": 3,
        "prefix": b"fdt: help omitted in Churro button-test build",
        "marker": "churro-keys-",
        "syms": {
            "stock_get_active": 0x1558,
            "stock_i2c_get_chip_for_bus": 0x46520,
            "stock_dm_i2c_read": 0x46098,
            "stock_udelay": 0x92DBC,
            "stock_env_set": 0x245FC,
            "stock_recovery_cache": 0x10EBB0,
            "stock_fastboot_okay": 0x3EC54,
        },
        "expected_branch_offs": (0xD5254, 0xD5264),
    },
}


def assemble_board(name: str, cfg: dict) -> dict:
    with tempfile.TemporaryDirectory() as td:
        tmp = Path(td)
        obj = tmp / f"{name}.o"
        elf = tmp / f"{name}.elf"
        raw = tmp / f"{name}.bin"
        ld_script = tmp / f"{name}.ld"

        lines = [
            f"SECTIONS {{ . = 0x{cfg['code_off']:x}; .text : {{ *(.text) }} }}",
        ]
        for sym, addr in cfg["syms"].items():
            lines.append(f"{sym} = 0x{addr:x};")
        ld_script.write_text("\n".join(lines) + "\n")

        defines = [
            f"-DI2C_BUS={cfg['i2c_bus']}",
            f'-DMARKER_STR="{cfg["marker"]}"',
            "-DPROBE=0",
        ]

        if shutil.which("zig"):
            subprocess.check_call(
                ["zig", "cc", "-target", "aarch64-freestanding", "-c", *defines, str(SRC_ASM), "-o", str(obj)]
            )
            subprocess.check_call(
                ["zig", "ld.lld", "-T", str(ld_script), "--oformat=binary", str(obj), "-o", str(raw)]
            )
            code = raw.read_bytes()
        elif shutil.which("aarch64-linux-gnu-gcc") and shutil.which("aarch64-linux-gnu-ld") and shutil.which("aarch64-linux-gnu-objcopy"):
            subprocess.check_call(
                ["aarch64-linux-gnu-gcc", "-c", *defines, str(SRC_ASM), "-o", str(obj)]
            )
            subprocess.check_call(
                ["aarch64-linux-gnu-ld", "-T", str(ld_script), str(obj), "-o", str(elf)]
            )
            subprocess.check_call(
                ["aarch64-linux-gnu-objcopy", "-O", "binary", "-j", ".text", str(elf), str(raw)]
            )
            code = raw.read_bytes()
        elif shutil.which("gcc") and shutil.which("ld") and shutil.which("objcopy") and subprocess.check_output(["uname", "-m"]).strip() == b"aarch64":
            subprocess.check_call(["gcc", "-c", *defines, str(SRC_ASM), "-o", str(obj)])
            subprocess.check_call(["ld", "-T", str(ld_script), str(obj), "-o", str(elf)])
            subprocess.check_call(["objcopy", "-O", "binary", "-j", ".text", str(elf), str(raw)])
            code = raw.read_bytes()
        else:
            raise SystemExit("error: install zig or aarch64-linux-gnu-gcc to assemble uboot-buttons.S")

        prefix_pad = cfg["prefix"].ljust(cfg["code_off"] - cfg["hook_off"], b"\x00")
        # Preserve exact assembled code bytes without stripping trailing zero instructions
        blob = prefix_pad + code
        if len(blob) > cfg["slot_len"]:
            raise SystemExit(
                f"error: {name} assembled hook ({len(blob)} B) exceeds slot length ({cfg['slot_len']} B)"
            )

        # Verify exact slot-A branch instructions sit at echo64-slot-ctl's expected offsets!
        b1_off, b2_off = cfg["expected_branch_offs"]
        i1 = blob[b1_off - cfg["hook_off"] : b1_off - cfg["hook_off"] + 4]
        i2 = blob[b2_off - cfg["hook_off"] : b2_off - cfg["hook_off"] + 4]
        if i1 != bytes.fromhex("01020054") or i2 != bytes.fromhex("81010054"):
            raise SystemExit(
                f"error: {name} assembled branch instructions mismatch echo64-slot-ctl "
                f"(got {i1.hex()}, {i2.hex()})"
            )

        # Compute exact ARM64 `bl button_hook` encoding from call_off -> code_off
        delta = (cfg["code_off"] - cfg["call_off"]) >> 2
        bl_insn = struct.pack("<I", 0x94000000 | (delta & 0x03FFFFFF))

        return {
            "hookOff": cfg["hook_off"],
            "slotLen": cfg["slot_len"],
            "callOff": cfg["call_off"],
            "callNewHex": bl_insn.hex(),
            "blobHex": blob.hex(),
        }


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--check", action="store_true", help="Verify generated JSON matches current assembly")
    args = ap.parse_args()

    payload = {name: assemble_board(name, cfg) for name, cfg in TARGETS.items()}
    rendered = json.dumps(payload, indent=2) + "\n"

    if args.check:
        if not OUT_JSON.exists() or OUT_JSON.read_text() != rendered:
            print(f"ERROR: {OUT_JSON} is out of date with {SRC_ASM}", file=sys.stderr)
            return 1
        print(f"OK: {OUT_JSON} matches reproducible assembly of {SRC_ASM}")
        return 0

    OUT_JSON.write_text(rendered)
    print(f"Wrote {OUT_JSON}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
