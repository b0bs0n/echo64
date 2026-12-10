#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Verify flasher/echo64.c and flasher/test_echo64.c against echo64lib.py,
echo64-migrate-ssh.py, echo64-install.py, keys/echo64-2026.rsa.pub, and
reproducible assembly of scripts/uboot-buttons.S.

Usage:
  python3 scripts/export-flasher-boards.py --check
  python3 scripts/export-flasher-boards.py --check --check-hooks
"""
from __future__ import annotations

import argparse
import base64
import hashlib
import importlib.util
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
SCRIPTS_DIR = REPO_ROOT / "scripts"
FLASHER_C = REPO_ROOT / "flasher" / "echo64.c"
TEST_C = REPO_ROOT / "flasher" / "test_echo64.c"
PUBKEY_PEM = REPO_ROOT / "keys" / "echo64-2026.rsa.pub"
UBOOT_HOOK_ASM = SCRIPTS_DIR / "uboot-buttons.S"
UBOOT_EL3_ASM = SCRIPTS_DIR / "uboot-el3-handoff.S"

sys.path.insert(0, str(SCRIPTS_DIR))
import echo64lib as lib  # noqa: E402


def _load_script(name: str):
    path = SCRIPTS_DIR / name
    spec = importlib.util.spec_from_file_location(name.replace("-", "_").removesuffix(".py"), str(path))
    assert spec is not None and spec.loader is not None
    mod = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = mod
    spec.loader.exec_module(mod)
    return mod


mig = _load_script("echo64-migrate-ssh.py")
inst = _load_script("echo64-install.py")

HOOK_TARGETS = {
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


def _c_hex_bytes(b: bytes) -> str:
    return "{" + ",".join(f"0x{x:02x}" for x in b) + "}"


def _make_synthetic_uboot(board: lib.Board, *, variant: str) -> bytes:
    buf = bytearray(lib.UBOOT_SIZE)
    buf[:4] = lib.FIT_MAGIC
    marker = lib.SHADOW_MARKER + b"\0"
    buf[-1024 : -1024 + len(marker)] = marker
    bd_at = lib.PAYLOAD_OFF + board.bootdelay_poff
    buf[bd_at : bd_at + len(lib.ENV_BOOTDELAY[0])] = lib.ENV_BOOTDELAY[0]
    mb_at = lib.PAYLOAD_OFF + board.mtk_boot_poff
    buf[mb_at : mb_at + len(lib.ENV_MTK_BOOT[0])] = lib.ENV_MTK_BOOT[0]
    if board.name == "cannoli":
        for p in mig.REVERT_ONLY:
            buf[p.off : p.off + len(p.new)] = p.new
    if variant == "slot_a_locked":
        for off, insn in zip(board.branch_offs, lib.SLOT_A_BRANCHES):
            buf[off : off + 4] = insn
        unlock = board.unlock_old
    elif variant == "slot_b_locked":
        for off, insn in zip(board.branch_offs, lib.SLOT_B_BRANCHES):
            buf[off : off + 4] = insn
        unlock = board.unlock_old
    elif variant == "techo5_only_locked":
        for p in mig.REVERT_ONLY:
            buf[p.off : p.off + len(p.old)] = p.old
        unlock = board.unlock_old
    elif variant == "slot_a_unlocked":
        for off, insn in zip(board.branch_offs, lib.SLOT_A_BRANCHES):
            buf[off : off + 4] = insn
        unlock = lib.UNLOCK_NEW
    else:
        raise ValueError(variant)
    u_at = lib.PAYLOAD_OFF + lib.UNLOCK_POFF
    buf[u_at : u_at + 8] = unlock
    payload = bytes(buf[lib.PAYLOAD_OFF : lib.PAYLOAD_OFF + board.payload_len])
    buf[board.hash_off : board.hash_off + 32] = hashlib.sha256(payload).digest()
    return bytes(buf)


def _build_minimal_fdt(nodes: list) -> bytes:
    strings = bytearray()
    str_offs: dict[str, int] = {}

    def str_off(s: str) -> int:
        if s not in str_offs:
            str_offs[s] = len(strings)
            strings.extend(s.encode("ascii") + b"\0")
        return str_offs[s]

    body = bytearray()

    def emit_node(name: str, props: list, children: list) -> None:
        body.extend(struct.pack(">I", 1))
        nb = name.encode("ascii") + b"\0"
        body.extend(nb)
        body.extend(b"\0" * (-len(nb) % 4))
        for pname, pval in props:
            body.extend(struct.pack(">III", 3, len(pval), str_off(pname)))
            body.extend(pval)
            body.extend(b"\0" * (-len(pval) % 4))
        for ch in children:
            emit_node(*ch)
        body.extend(struct.pack(">I", 2))

    for n in nodes:
        emit_node(*n)
    body.extend(struct.pack(">I", 9))
    rsvmap = b"\0" * 16
    so = 40 + len(rsvmap)
    st = so + len(body)
    hdr = struct.pack(">10I", 0xD00DFEED, st + len(strings), so, st, 40, 17, 16, 0, len(strings), len(body))
    return hdr + rsvmap + bytes(body) + bytes(strings)


def assemble_hook(name: str, cfg: dict) -> tuple[bytes, bytes]:
    with tempfile.TemporaryDirectory() as td:
        tmp = Path(td)
        obj, elf, raw, lds = tmp / f"{name}.o", tmp / f"{name}.elf", tmp / f"{name}.bin", tmp / f"{name}.ld"
        lines = [f"SECTIONS {{ . = 0x{cfg['code_off']:x}; .text : {{ *(.text) }} }}"]
        lines.extend(f"{sym} = 0x{addr:x};" for sym, addr in cfg["syms"].items())
        lds.write_text("\n".join(lines) + "\n", encoding="utf-8")
        defs = [f"-DI2C_BUS={cfg['i2c_bus']}", f'-DMARKER_STR="{cfg["marker"]}"', "-DPROBE=0"]
        if shutil.which("zig"):
            subprocess.check_call(["zig", "cc", "-target", "aarch64-freestanding", "-c", *defs, str(UBOOT_HOOK_ASM), "-o", str(obj)])
            subprocess.check_call(["zig", "ld.lld", "-T", str(lds), "--oformat=binary", str(obj), "-o", str(raw)])
            code = raw.read_bytes()
        elif shutil.which("aarch64-linux-gnu-gcc") and shutil.which("aarch64-linux-gnu-ld") and shutil.which("aarch64-linux-gnu-objcopy"):
            subprocess.check_call(["aarch64-linux-gnu-gcc", "-c", *defs, str(UBOOT_HOOK_ASM), "-o", str(obj)])
            subprocess.check_call(["aarch64-linux-gnu-ld", "-T", str(lds), str(obj), "-o", str(elf)])
            subprocess.check_call(["aarch64-linux-gnu-objcopy", "-O", "binary", "-j", ".text", str(elf), str(raw)])
            code = raw.read_bytes()
        else:
            raise SystemExit("error: install zig or aarch64-linux-gnu-gcc to run --check-hooks")
        blob = cfg["prefix"].ljust(cfg["code_off"] - cfg["hook_off"], b"\x00") + code
        assert len(blob) <= cfg["slot_len"], f"{name} hook exceeds slot"
        b1, b2 = cfg["expected_branch_offs"]
        assert blob[b1 - cfg["hook_off"] : b1 - cfg["hook_off"] + 4] == lib.SLOT_A_BRANCHES[0]
        assert blob[b2 - cfg["hook_off"] : b2 - cfg["hook_off"] + 4] == lib.SLOT_A_BRANCHES[1]
        bl_insn = struct.pack("<I", 0x94000000 | (((cfg["code_off"] - cfg["call_off"]) >> 2) & 0x03FFFFFF))
        return bl_insn, blob


def verify_all(check_hooks: bool) -> list[str]:
    errs: list[str] = []
    c_src = FLASHER_C.read_text(encoding="utf-8")
    t_src = TEST_C.read_text(encoding="utf-8")
    c_flat = re.sub(r'"\s+"', "", c_src)
    t_flat = re.sub(r'"\s+"', "", t_src)

    def req(hay: str, needle: str, desc: str) -> None:
        if needle not in hay:
            errs.append(f"MISMATCH ({desc}): expected `{needle}`")

    req(c_src, f"E64_UBOOT_SIZE = {lib.UBOOT_SIZE}u", "UBOOT_SIZE")
    req(c_src, f"E64_PAYLOAD_OFF = {lib.PAYLOAD_OFF}u", "PAYLOAD_OFF")
    req(c_src, f"E64_BOOT_LIMIT = {lib.BOOT_LIMIT}u", "BOOT_LIMIT")
    req(c_src, f"E64_UNLOCK_POFF = {lib.UNLOCK_POFF}u", "UNLOCK_POFF")
    req(c_src, f"E64_FASTBOOT_VID = 0x{lib.FASTBOOT_VID:04x}u", "FASTBOOT_VID")
    req(c_src, f"E64_BL2_VID = 0x{lib.BL2_USB_ID[0]:04x}u", "BL2_VID")
    req(c_src, f"E64_BL2_PID = 0x{lib.BL2_USB_ID[1]:04x}u", "BL2_PID")
    req(c_src, f"UNLOCK_NEW[8] = {_c_hex_bytes(lib.UNLOCK_NEW)}", "UNLOCK_NEW")
    req(c_src, f"SA0[4] = {_c_hex_bytes(lib.SLOT_A_BRANCHES[0])}", "SA0")
    req(c_src, f"SA1[4] = {_c_hex_bytes(lib.SLOT_A_BRANCHES[1])}", "SA1")
    req(c_src, f"SB0[4] = {_c_hex_bytes(lib.SLOT_B_BRANCHES[0])}", "SB0")
    req(c_src, f"SB1[4] = {_c_hex_bytes(lib.SLOT_B_BRANCHES[1])}", "SB1")
    req(c_src, f"ONLY1[4] = {_c_hex_bytes(mig.ONLY_PAIR[1])}", "ONLY1")
    for p in mig.REVERT_ONLY:
        req(c_src, f"{{{p.off},{_c_hex_bytes(p.old)},{_c_hex_bytes(p.new)}}}", f"REVERT_ONLY@{p.off}")

    for name, b in sorted(lib.BOARDS.items()):
        req(c_src, f'"{b.name}", "{b.model}", "{b.compatible}", 0x{b.fastboot_pid:04x}, {b.payload_len}, 0x{b.hash_off:X}', f"{name} header")
        req(c_src, f"{{{b.branch_offs[0]}, {b.branch_offs[1]}}}, {_c_hex_bytes(b.unlock_old)}, {b.bootdelay_poff}, {b.mtk_boot_poff}, {b.tee_size}", f"{name} offsets")
        req(c_src, f'"{b.tee_sha256}"', f"{name} tee_sha256")

    pem_lines = [ln.strip() for ln in PUBKEY_PEM.read_text(encoding="utf-8").splitlines() if ln.strip() and not ln.startswith("-----")]
    der = base64.b64decode("".join(pem_lines))
    if not der.endswith(b"\x02\x03\x01\x00\x01"):
        errs.append("keys/echo64-2026.rsa.pub does not end with RSA exponent 65537")
    m_mod = re.search(r"E64_RSA4096_MOD\[512\]\s*=\s*\{([^}]+)\}", c_src)
    if not m_mod:
        errs.append("E64_RSA4096_MOD[512] missing in flasher/echo64.c")
    else:
        c_mod = bytes(int(x, 16) for x in re.findall(r"0x[0-9a-fA-F]{2}", m_mod.group(1)))
        if len(c_mod) != 512 or c_mod not in der:
            errs.append("E64_RSA4096_MOD[512] does not match keys/echo64-2026.rsa.pub")

    for bname, variants in (("cannoli", ("slot_a_locked", "slot_b_locked", "techo5_only_locked", "slot_a_unlocked")), ("churro", ("slot_a_locked", "slot_a_unlocked"))):
        b = lib.BOARDS[bname]
        for var in variants:
            raw = _make_synthetic_uboot(b, variant=var)
            nand = mig.prepare_migrated_uboot_a(raw, allow_unknown_sha=True)[0] if bname == "cannoli" else (raw if var == "slot_a_unlocked" else lib.patch_uboot(raw, b))
            ram = lib.apply_uboot_patches(nand, b, [lib.Patch(lib.PAYLOAD_OFF + b.mtk_boot_poff, *lib.ENV_MTK_BOOT, "fastboot env")])
            req(t_src, f'"{lib.sha256_bytes(nand)}"', f"{bname}/{var} nand golden sha256")
            req(t_src, f'"{lib.sha256_bytes(ram)}"', f"{bname}/{var} ram golden sha256")

    for bname, b in sorted(lib.BOARDS.items()):
        dtb = _build_minimal_fdt([("", [("compatible", (b.compatible + "\0mediatek,mt8519\0").encode("ascii"))], [("chosen", [("echo64,install-mode", struct.pack(">I", 0))], [])])])
        fit = _build_minimal_fdt([("", [], [("images", [], [("fdt-1", [("data", dtb)], [("hash-1", [("algo", b"sha256\0"), ("value", hashlib.sha256(dtb).digest())], [])])])])])
        ram_fit = inst.enable_fit_install_mode(fit)
        req(t_flat, f'"{fit.hex()}"', f"{bname} golden FIT input hex")
        req(t_src, f'"{lib.sha256_bytes(ram_fit)}"', f"{bname} golden RAM FIT sha256")

    if check_hooks:
        for name, cfg in HOOK_TARGETS.items():
            bl_insn, blob = assemble_hook(name, cfg)
            req(c_src, f"0x{cfg['call_off']:x}, 0x{cfg['hook_off']:x}, {cfg['slot_len']}", f"{name} hook offsets")
            req(c_src, _c_hex_bytes(bl_insn), f"{name} hook bl encoding")
            req(c_flat, f'"{blob.hex()}"', f"{name} assembled hook_blob_hex")
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            obj, elf, raw, lds = tmp / "el3.o", tmp / "el3.elf", tmp / "el3.bin", tmp / "el3.ld"
            lds.write_text("SECTIONS { . = 0x0; .text : { *(.text) } }\n", encoding="utf-8")
            if shutil.which("zig"):
                subprocess.check_call(["zig", "cc", "-target", "aarch64-freestanding", "-c", str(UBOOT_EL3_ASM), "-o", str(obj)])
                subprocess.check_call(["zig", "ld.lld", "-T", str(lds), "--oformat=binary", str(obj), "-o", str(raw)])
            else:
                subprocess.check_call(["aarch64-linux-gnu-gcc", "-c", str(UBOOT_EL3_ASM), "-o", str(obj)])
                subprocess.check_call(["aarch64-linux-gnu-ld", "-T", str(lds), str(obj), "-o", str(elf)])
                subprocess.check_call(["aarch64-linux-gnu-objcopy", "-O", "binary", "-j", ".text", str(elf), str(raw)])
            el3_words = [f"0x{w:08x}u" for (w,) in struct.iter_unpack("<I", raw.read_bytes())]
            for w in el3_words:
                req(c_src, w, f"EL3 handoff word {w}")

    return errs


def main() -> int:
    ap = argparse.ArgumentParser(description="Verify C11 flasher constants, key, golden vectors, and Vol+ hooks.")
    ap.add_argument("--check", action="store_true", help="Verify flasher/echo64.c and test_echo64.c match echo64lib.py")
    ap.add_argument("--check-hooks", action="store_true", help="Also reproducibly assemble scripts/uboot-buttons.S and verify hook_blob_hex")
    args = ap.parse_args()
    errs = verify_all(args.check_hooks)
    if errs:
        for e in errs:
            print(f"ERROR: {e}", file=sys.stderr)
        return 1
    msg = "OK: flasher/echo64.c & test_echo64.c match echo64lib.py, key, and golden vectors"
    if args.check_hooks:
        msg += " (+ reproducible scripts/uboot-buttons.S assembly)"
    print(msg)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
