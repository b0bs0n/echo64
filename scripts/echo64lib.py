# SPDX-License-Identifier: GPL-2.0-only
"""Canonical echo64 board table and shared host-side helpers.

BOARDS must stay byte-identical to the C table in aports/echo64-base/echo64-slot-ctl.c;
scripts/tests/test_slot_ctl.py compiles that file and asserts parity.

Offsets into the 8349 shadowed uboot_a FIT: `*_off` fields are file offsets, `*_poff`
fields are relative to the U-Boot payload at PAYLOAD_OFF.
"""
from __future__ import annotations

import hashlib
import re
from dataclasses import dataclass
from pathlib import Path

UBOOT_SIZE = 1032192
PAYLOAD_OFF = 0xCC
UBOOT_LEB_SIZE = 258048  # 0x3F000
UBOOT_SLOT_LEB = 3  # every slot-switch byte lies in this LEB
BOOT_LIMIT = 0xD0B000

UNLOCK_POFF = 0x14960
UNLOCK_NEW = bytes.fromhex("20008052c0035fd6")  # mov w0, #1; ret

# Default-slot branch pairs in the boot-slot selector
SLOT_A_BRANCHES = (bytes.fromhex("01020054"), bytes.fromhex("81010054"))
SLOT_B_BRANCHES = (bytes.fromhex("a1000054"), bytes.fromhex("80010054"))

FASTBOOT_VID = 0x1949


@dataclass(frozen=True)
class Board:
    name: str
    model: str
    compatible: str
    fastboot_pid: int
    payload_len: int
    hash_off: int  # /images/kernel-1/hash-1 value (SHA-256 of the payload)
    branch_offs: tuple[int, int]  # the two slot-select branch instructions
    unlock_old: bytes  # stock bytes at UNLOCK_POFF
    bootdelay_poff: int  # "bootdelay=-2" in default_environment
    mtk_boot_poff: int  # "mtk_boot=..." in default_environment
    tee_size: int
    tee_sha256: str  # 8349 tee1/tee2 (BL31) required for AArch64 SMP boot


BOARDS: dict[str, Board] = {
    "cannoli": Board(
        name="cannoli",
        model="Echo Dot 5th Gen",
        compatible="amazon,cannoli",
        fastboot_pid=0x0660,
        payload_len=988520,
        hash_off=0xF16BC,
        branch_offs=(PAYLOAD_OFF + 0xD5634, PAYLOAD_OFF + 0xD5644),
        unlock_old=bytes.fromhex("fd7bbfa9a00700f0"),
        bootdelay_poff=0xA691E,
        mtk_boot_poff=0xA692B,
        tee_size=647168,
        tee_sha256="b3be918bb0e3dd74e5e7b436809bfd83b9667e9ce58c0081e29aa8d78e7199d6",
    ),
    "churro": Board(
        name="churro",
        model="Echo Pop 1st Gen",
        compatible="amazon,churro",
        fastboot_pid=0x0690,
        payload_len=982128,
        hash_off=0xEFDC4,
        branch_offs=(PAYLOAD_OFF + 0xD5254, PAYLOAD_OFF + 0xD5264),
        unlock_old=bytes.fromhex("fd7bbfa9a00700b0"),
        bootdelay_poff=0xA644D,
        mtk_boot_poff=0xA645A,
        tee_size=647168,
        tee_sha256="064d2aa419f807e3b242e97be63cdd76fb0beeca4f104aa9c19db8e6777047f4",
    ),
}

SHA256_RE = re.compile(r"^[0-9a-f]{64}$")
UBI_NODE_RE = re.compile(r"^ubi0_\d+$")


def sha256_bytes(data: bytes | bytearray) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def require_sha256(val: str, what: str) -> str:
    s = val.strip().split()[0] if val.strip() else ""
    if not SHA256_RE.fullmatch(s):
        raise SystemExit(f"error: invalid SHA-256 response for {what}: {val!r}")
    return s


@dataclass(frozen=True)
class UBIVolume:
    node: str
    dev: str
    name: str
    used: int
    capacity: int
    updating: bool


def parse_volumes(raw: str) -> dict[str, UBIVolume]:
    """Parse `node name data_bytes reserved_ebs usable_eb_size upd_marker` lines from ubi0 sysfs."""
    vols: dict[str, UBIVolume] = {}
    for line in raw.splitlines():
        parts = line.split()
        if len(parts) != 6:
            continue
        node, name, used_s, rebs_s, ueb_s, upd_s = parts
        if not UBI_NODE_RE.fullmatch(node):
            raise ValueError(f"unexpected UBI node name: {node!r}")
        vols[name] = UBIVolume(
            node=node,
            dev=f"/dev/{node}",
            name=name,
            used=int(used_s),
            capacity=int(rebs_s) * int(ueb_s),
            updating=int(upd_s) != 0,
        )
    return vols
