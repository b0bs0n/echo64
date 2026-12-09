#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Generate canonical flasher/ board constants and synthetic golden vectors from echo64lib.py.

Keeps the Rust native flasher byte-identical to scripts/echo64lib.py and
scripts/echo64-migrate-ssh.py without duplicating magic offsets by hand.

Usage:
  python3 scripts/export-flasher-boards.py
  python3 scripts/export-flasher-boards.py --check
"""
from __future__ import annotations

import argparse
import hashlib
import importlib.util
import json
import struct
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
SCRIPTS_DIR = REPO_ROOT / "scripts"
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


def build_boards_json() -> dict:
    boards = {}
    for name, b in sorted(lib.BOARDS.items()):
        boards[name] = {
            "name": b.name,
            "model": b.model,
            "compatible": b.compatible,
            "fastbootPid": b.fastboot_pid,
            "payloadLen": b.payload_len,
            "hashOff": b.hash_off,
            "branchOffs": list(b.branch_offs),
            "unlockOldHex": b.unlock_old.hex(),
            "bootdelayPoff": b.bootdelay_poff,
            "mtkBootPoff": b.mtk_boot_poff,
            "teeSize": b.tee_size,
            "teeSha256": b.tee_sha256,
        }
    return {
        "schemaVersion": 1,
        "generatedFrom": ["scripts/echo64lib.py", "scripts/echo64-migrate-ssh.py"],
        "constants": {
            "ubootSize": lib.UBOOT_SIZE,
            "payloadOff": lib.PAYLOAD_OFF,
            "ubootLebSize": lib.UBOOT_LEB_SIZE,
            "ubootSlotLeb": lib.UBOOT_SLOT_LEB,
            "bootLimit": lib.BOOT_LIMIT,
            "unlockPoff": lib.UNLOCK_POFF,
            "unlockNewHex": lib.UNLOCK_NEW.hex(),
            "slotABranchesHex": [b.hex() for b in lib.SLOT_A_BRANCHES],
            "slotBBranchesHex": [b.hex() for b in lib.SLOT_B_BRANCHES],
            "onlyPairHex": [b.hex() for b in mig.ONLY_PAIR],
            "envBootdelayOldHex": lib.ENV_BOOTDELAY[0].hex(),
            "envBootdelayNewHex": lib.ENV_BOOTDELAY[1].hex(),
            "envMtkBootOldHex": lib.ENV_MTK_BOOT[0].hex(),
            "envMtkBootNewHex": lib.ENV_MTK_BOOT[1].hex(),
            "fitMagicHex": lib.FIT_MAGIC.hex(),
            "squashfsMagicHex": lib.SQUASHFS_MAGIC.hex(),
            "shadowMarker": lib.SHADOW_MARKER.decode("ascii"),
            "fastbootVid": lib.FASTBOOT_VID,
            "bl2UsbId": list(lib.BL2_USB_ID),
            "gadgetUsbIds": [list(x) for x in lib.GADGET_USB_IDS],
        },
        "cannoliRevertOnly": [
            {
                "off": p.off,
                "oldHex": p.old.hex(),
                "newHex": p.new.hex(),
                "desc": p.desc,
            }
            for p in mig.REVERT_ONLY
        ],
        "knownUboot": dict(lib.KNOWN_UBOOT),
        "boards": boards,
    }


def _make_synthetic_uboot(
    board: lib.Board,
    *,
    variant: str,
) -> bytes:
    """Deterministic synthetic shadowed uboot_a image (zero vendor data)."""
    buf = bytearray(lib.UBOOT_SIZE)
    buf[:4] = lib.FIT_MAGIC
    marker = lib.SHADOW_MARKER + b"\0"
    buf[-1024 : -1024 + len(marker)] = marker

    # Populate default_environment strings at exact board offsets
    bd_at = lib.PAYLOAD_OFF + board.bootdelay_poff
    buf[bd_at : bd_at + len(lib.ENV_BOOTDELAY[0])] = lib.ENV_BOOTDELAY[0]
    mb_at = lib.PAYLOAD_OFF + board.mtk_boot_poff
    buf[mb_at : mb_at + len(lib.ENV_MTK_BOOT[0])] = lib.ENV_MTK_BOOT[0]

    # Populate cannoli TECHO5-only pre-patch instructions in their slot-A baseline form
    if board.name == "cannoli":
        for p in mig.REVERT_ONLY:
            buf[p.off : p.off + len(p.new)] = p.new

    # Branch variant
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
        raise ValueError(f"unknown variant: {variant}")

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
    total = st + len(strings)
    hdr = struct.pack(">10I", 0xD00DFEED, total, so, st, 40, 17, 16, 0, len(strings), len(body))
    return hdr + rsvmap + bytes(body) + bytes(strings)


def build_golden_vectors() -> dict:
    uboot_cases = []
    for board_name, variants in (
        ("cannoli", ("slot_a_locked", "slot_b_locked", "techo5_only_locked", "slot_a_unlocked")),
        ("churro", ("slot_a_locked", "slot_a_unlocked")),
    ):
        board = lib.BOARDS[board_name]
        for variant in variants:
            raw = _make_synthetic_uboot(board, variant=variant)
            if board_name == "cannoli":
                nand, _, changed = mig.prepare_migrated_uboot_a(raw, allow_unknown_sha=True)
            else:
                if variant == "slot_a_unlocked":
                    nand = raw
                    changed = False
                else:
                    nand = lib.patch_uboot(raw, board)
                    changed = True
            ram = lib.apply_uboot_patches(
                nand,
                board,
                [lib.Patch(lib.PAYLOAD_OFF + board.mtk_boot_poff, *lib.ENV_MTK_BOOT, "fastboot env")],
            )
            uboot_cases.append({
                "board": board_name,
                "variant": variant,
                "inputSha256": lib.sha256_bytes(raw),
                "nandChanged": changed,
                "nandSha256": lib.sha256_bytes(nand),
                "nandHash1Hex": nand[board.hash_off : board.hash_off + 32].hex(),
                "ramSha256": lib.sha256_bytes(ram),
                "ramHash1Hex": ram[board.hash_off : board.hash_off + 32].hex(),
            })

    fit_cases = []
    for board_name, board in sorted(lib.BOARDS.items()):
        dtb = _build_minimal_fdt([
            ("", [("compatible", (board.compatible + "\0mediatek,mt8519\0").encode("ascii"))], [
                ("chosen", [("echo64,install-mode", struct.pack(">I", 0))], []),
            ])
        ])
        dtb_hash = hashlib.sha256(dtb).digest()
        fit = _build_minimal_fdt([
            ("", [], [
                ("images", [], [
                    ("fdt-1", [("data", dtb)], [
                        ("hash-1", [("algo", b"sha256\0"), ("value", dtb_hash)], []),
                    ]),
                ]),
            ])
        ])
        ram_fit = inst.enable_fit_install_mode(fit)
        fit_cases.append({
            "board": board_name,
            "inputHex": fit.hex(),
            "inputSha256": lib.sha256_bytes(fit),
            "ramFitSha256": lib.sha256_bytes(ram_fit),
            "ramFitHex": ram_fit.hex(),
        })

    return {
        "schemaVersion": 1,
        "generatedFrom": ["scripts/echo64lib.py", "scripts/echo64-migrate-ssh.py", "scripts/echo64-install.py"],
        "ubootCases": uboot_cases,
        "fitCases": fit_cases,
    }


def _write_or_check(path: Path, payload: dict, check: bool) -> bool:
    text = json.dumps(payload, indent=2) + "\n"
    if check:
        if not path.is_file() or path.read_text(encoding="utf-8") != text:
            print(f"OUT OF DATE: {path}", file=sys.stderr)
            return False
        return True
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="utf-8")
    print(f"Wrote {path}")
    return True


def main() -> int:
    ap = argparse.ArgumentParser(description="Export echo64lib board constants and golden vectors for flasher/.")
    ap.add_argument("--check", action="store_true", help="Verify generated files are up to date (exit non-zero if stale)")
    args = ap.parse_args()

    boards_path = REPO_ROOT / "flasher" / "crates" / "echo64-core" / "data" / "boards.generated.json"
    golden_path = REPO_ROOT / "flasher" / "crates" / "echo64-core" / "tests" / "fixtures" / "golden-vectors.json"

    ok1 = _write_or_check(boards_path, build_boards_json(), args.check)
    ok2 = _write_or_check(golden_path, build_golden_vectors(), args.check)
    return 0 if (ok1 and ok2) else 1


if __name__ == "__main__":
    raise SystemExit(main())
