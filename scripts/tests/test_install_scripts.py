#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Unit and remote command-transcript tests for the echo64 host installers."""
from __future__ import annotations

import base64
import contextlib
import hashlib
import importlib.util
import io
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import threading
import unittest
from pathlib import Path
from unittest import mock

SCRIPTS = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(SCRIPTS))

import echo64lib as lib  # noqa: E402


def load_script(name: str):
    path = SCRIPTS / name
    spec = importlib.util.spec_from_file_location(name.replace("-", "_").removesuffix(".py"), str(path))
    assert spec is not None and spec.loader is not None
    mod = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = mod
    spec.loader.exec_module(mod)
    return mod


mig = load_script("echo64-migrate-ssh.py")
inst = load_script("echo64-install.py")

CANNOLI = lib.BOARDS["cannoli"]


def build_minimal_fdt(nodes: list[tuple[str, list[tuple[str, bytes]], list]], *, gap_bytes: int = 0) -> bytes:
    """Build a valid binary FDT (DTB / FIT) with optional struct->strings padding gap."""
    strings = bytearray()
    str_offs: dict[str, int] = {}

    def str_off(s: str) -> int:
        if s not in str_offs:
            str_offs[s] = len(strings)
            strings.extend(s.encode("ascii") + b"\0")
        return str_offs[s]

    body = bytearray()

    def emit_node(name: str, props: list[tuple[str, bytes]], children: list) -> None:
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
    st = so + len(body) + gap_bytes
    total = st + len(strings)
    hdr = struct.pack(">10I", 0xD00DFEED, total, so, st, 40, 17, 16, 0, len(strings), len(body))
    return hdr + rsvmap + bytes(body) + (b"\0" * gap_bytes) + bytes(strings)


def make_install_fit() -> bytes:
    dtb = build_minimal_fdt([("", [], [("chosen", [("echo64,install-mode", struct.pack(">I", 0))], [])])])
    return build_minimal_fdt([("", [], [("images", [], [("fdt-1", [("data", dtb)], [])])])])


def make_synthetic_uboot(
    board: lib.Board = CANNOLI,
    *,
    unlocked: bool = False,
    current: list[lib.Patch] | tuple[lib.Patch, ...] = (),
    shadowed: bool = True,
    fastboot_env: bool = False,
) -> bytes:
    """Stock-layout uboot_a: slot A default, `current` patches in their pre-patch state, valid hash-1."""
    buf = bytearray(lib.UBOOT_SIZE)
    buf[:4] = lib.FIT_MAGIC
    if shadowed:
        marker = lib.SHADOW_MARKER + b"\0"
        buf[-1024 : -1024 + len(marker)] = marker
    if board is CANNOLI:
        for p in mig.REVERT_ONLY:
            buf[p.off : p.off + 4] = p.new
    for off, insn in zip(board.branch_offs, lib.SLOT_A_BRANCHES):
        buf[off : off + 4] = insn
    at = lib.PAYLOAD_OFF + lib.UNLOCK_POFF
    buf[at : at + 8] = lib.UNLOCK_NEW if unlocked else board.unlock_old
    for p in current:
        buf[p.off : p.off + len(p.old)] = p.old
    if fastboot_env:
        at = lib.PAYLOAD_OFF + board.mtk_boot_poff
        buf[at : at + len(lib.ENV_MTK_BOOT[1])] = lib.ENV_MTK_BOOT[1]
    payload = bytes(buf[lib.PAYLOAD_OFF : lib.PAYLOAD_OFF + board.payload_len])
    buf[board.hash_off : board.hash_off + 32] = hashlib.sha256(payload).digest()
    return bytes(buf)


def flash_seq(dev: str, stage: str, size: int) -> list[str]:
    """Remote commands lib.flash_verified issues for one successful volume write."""
    return [f"push {stage}", f"sha256sum {stage}", f"update {dev} {stage}", f"rm -f {stage}",
            f"head -c {size} {dev} | sha256sum"]


def contains_run(log: list[str], seq: list[str]) -> bool:
    return any(log[i : i + len(seq)] == seq for i in range(len(log) - len(seq) + 1))


class MockCanonicalSerial:
    """Mock /dev/ttyGS0 serial port enforcing Linux N_TTY 4095-byte ICANON line length."""

    def __init__(self) -> None:
        self._rx = bytearray()
        self._line = bytearray()
        self._expect_b64_len = 0
        self._expect_b64_tag = ""
        self._expect_b64_buf = bytearray()
        self._remote_files: dict[str, bytearray] = {}
        self._current_tmp = ""
        self.cmds: list[str] = []
        self.closed = False

    @property
    def in_waiting(self) -> int:
        return len(self._rx)

    def read(self, n: int = 1) -> bytes:
        out = bytes(self._rx[:n])
        del self._rx[:n]
        return out

    def flush(self) -> None:
        pass

    def close(self) -> None:
        self.closed = True

    def write(self, data: bytes | memoryview) -> int:
        raw = bytes(data)
        for b in raw:
            if b == 0x0A:  # newline
                assert len(self._line) < 4096, f"line exceeded 4095-byte ICANON limit: {len(self._line)}"
                line_bytes = bytes(self._line) + b"\n"
                self._line.clear()
                self._handle_line(line_bytes)
            else:
                self._line.append(b)
                assert len(self._line) < 4096, f"line exceeded 4095-byte ICANON limit: {len(self._line)}"
        return len(raw)

    def _handle_line(self, line_bytes: bytes) -> None:
        if self._expect_b64_len > 0:
            self._expect_b64_buf.extend(line_bytes)
            if len(self._expect_b64_buf) >= self._expect_b64_len:
                decoded = base64.b64decode(bytes(self._expect_b64_buf[: self._expect_b64_len]))
                self._remote_files[self._current_tmp] = bytearray(decoded)
                h = hashlib.sha256(decoded).hexdigest()
                self._rx.extend(f"\n__D_{self._expect_b64_tag}__{h}__0__\n".encode("ascii"))
                self._expect_b64_len = 0
                self._expect_b64_buf.clear()
            return

        s = line_bytes.decode("utf-8", errors="replace").strip()
        if not s:
            return
        m_put = re.search(r"printf '__R_(PUT_\d+_\d+)__\\n'; head -c (\d+) \| base64 -d > (\S+);", s)
        if m_put:
            self._expect_b64_tag = m_put.group(1)
            self._expect_b64_len = int(m_put.group(2))
            self._current_tmp = m_put.group(3).strip("'")
            self._expect_b64_buf.clear()
            self._rx.extend(f"__R_{self._expect_b64_tag}__\n".encode("ascii"))
            return

        m_run = re.match(r"printf '\\n(__S_E64_\d+_\d+__)\\n'; \((.+)\); printf '\\n(__E_E64_\d+_\d+__)%d__\\n' \$\?", s)
        if m_run:
            stok, cmd, etok = m_run.group(1), m_run.group(2), m_run.group(3)
            self.cmds.append(cmd)
            files = self._remote_files
            out = ""
            if cmd.startswith(": > "):
                files[cmd[4:].strip("'")] = bytearray()
            elif cmd.startswith("cat ") and " >> " in cmd:
                src, rest = cmd[4:].split(" >> ", 1)
                files[rest.split(" && ")[0].strip("'")].extend(files.pop(src.strip("'")))
            elif cmd.startswith("sha256sum "):
                path = cmd.split()[1].strip("'")
                out = hashlib.sha256(files[path]).hexdigest() + "  " + path
            elif m := re.fullmatch(r"ubiupdatevol (\S+) (\S+) && sync", cmd):
                files[m.group(1)] = bytearray(files[m.group(2)])
            elif m := re.fullmatch(r"head -c (\d+) (\S+) \| sha256sum", cmd):
                out = hashlib.sha256(files[m.group(2)][: int(m.group(1))]).hexdigest() + "  -"
            elif cmd.startswith("rm -f "):
                for p in cmd.split()[2:]:
                    files.pop(p.strip("'"), None)
            self._rx.extend(f"\n{stok}\n{out}\n{etok}0__\n".encode("ascii"))


class FakeUnit:
    """Simulated unit behind echo64lib.Remote (stands in for GadgetConsole and SshClient).

    Holds a ubi0 with named volumes and a tmpfs, answers the preflight probes, and logs every
    remote command in order. Volumes named in `corrupt` get a flipped byte on their first write.
    """

    port_path = "/dev/fake-gadget"
    LEBS = {"uboot_a": 4, "boot_a": 53, "system_a": 508}

    def __init__(self, board: lib.Board, volumes: dict[str, bytes], *, corrupt: tuple[str, ...] = ()) -> None:
        self.board = board
        self.vols = {name: (f"ubi0_{i}", bytearray(data)) for i, (name, data) in enumerate(volumes.items())}
        self.files: dict[str, bytes] = {}
        self.log: list[str] = []
        self.corrupt = set(corrupt)
        self.closed = False
        self.writer = "ubiupdatevol"

    def dev(self, name: str) -> str:
        return f"/dev/{self.vols[name][0]}"

    def data(self, name: str) -> bytes:
        return bytes(self.vols[name][1])

    def _vol(self, dev: str) -> tuple[str, bytearray]:
        return next((name, data) for name, (node, data) in self.vols.items() if f"/dev/{node}" == dev)

    def run(self, cmd: str, timeout: float = 60.0) -> tuple[int, str]:
        self.log.append(cmd)
        return 0, self._answer(cmd)

    def checked(self, cmd: str, what: str, timeout: float = 60.0) -> str:
        return self.run(cmd, timeout)[1]

    def push(self, local: Path, remote: str) -> None:
        self.log.append(f"push {remote}")
        self.files[remote] = local.read_bytes()

    def update_volume(self, dev: str, stage: str) -> tuple[int | None, str]:
        self.log.append(f"update {dev} {stage}")
        name, data = self._vol(dev)
        new = bytearray(self.files[stage])
        if name in self.corrupt:
            self.corrupt.discard(name)
            new[0] ^= 0xFF
        data[:] = new
        return 0, ""

    def pull_volume(self, dev: str, size: int, dest: Path | None = None, chunk_bytes: int = 0):
        self.log.append(f"pull {dev}")
        blob = bytes(self._vol(dev)[1][:size])
        if dest is None:
            return blob
        dest.parent.mkdir(parents=True, exist_ok=True)
        dest.write_bytes(blob)
        return lib.sha256_bytes(blob)

    def close(self) -> None:
        self.closed = True

    def _answer(self, cmd: str) -> str:
        if cmd == lib.UBI_LIST_CMD:
            return "\n".join(f"{node} {name} {len(data)} {self.LEBS.get(name, 4)} 258048 0"
                             for name, (node, data) in self.vols.items())
        if m := re.fullmatch(r"head -c (\d+) (\S+) \| sha256sum", cmd):
            return lib.sha256_bytes(self._vol(m.group(2))[1][: int(m.group(1))]) + "  -"
        if m := re.fullmatch(r"sha256sum (\S+)", cmd):
            return lib.sha256_bytes(self.files[m.group(1)]) + "  " + m.group(1)
        if cmd.startswith("rm -f "):
            for p in cmd.split()[2:]:
                self.files.pop(p, None)
            return ""
        probes = {
            "/proc/device-tree/compatible": self.board.compatible, "ro_mode": "0", "id -u": "0",
            "uname -m": "armv7l", "/etc/cannoli-slot": "_b", "df -Pk": "999999",
            "command -v ubiupdatevol": "/usr/sbin/ubiupdatevol", "MemAvailable": "999999",
        }
        return next((v for k, v in probes.items() if k in cmd), "")


class TestMigrateSsh(unittest.TestCase):
    def test_root_a_to_unlocked_slot_a(self) -> None:
        raw = make_synthetic_uboot()
        patched, _label, changed = mig.prepare_migrated_uboot_a(raw, allow_unknown_sha=True)
        self.assertTrue(changed)
        self.assertEqual(len(patched), lib.UBOOT_SIZE)
        self.assertTrue(lib.is_unlocked(patched))
        self.assertEqual(lib.branch_pair(patched, CANNOLI), lib.SLOT_A_BRANCHES)
        patched2, _label2, changed2 = mig.prepare_migrated_uboot_a(patched)
        self.assertFalse(changed2)
        self.assertEqual(patched2, patched)

    def test_techo5_slot_b_default_reverted_to_slot_a(self) -> None:
        raw = make_synthetic_uboot(current=lib.slot_a_patches(CANNOLI, lib.SLOT_B_BRANCHES))
        patched, _label, changed = mig.prepare_migrated_uboot_a(raw, allow_unknown_sha=True)
        self.assertTrue(changed)
        self.assertEqual(lib.branch_pair(patched, CANNOLI), lib.SLOT_A_BRANCHES)
        self.assertTrue(lib.is_unlocked(patched))

    def test_only_patch_reverted_all_six_instructions(self) -> None:
        raw = make_synthetic_uboot(current=mig.REVERT_ONLY)
        with mock.patch.dict(mig.KNOWN_UBOOT, {lib.sha256_bytes(raw): "cannoli test TECHO5-only"}):
            patched, _label, changed = mig.prepare_migrated_uboot_a(raw, allow_unknown_sha=False)
        self.assertTrue(changed)
        for p in mig.REVERT_ONLY:
            self.assertEqual(patched[p.off : p.off + 4], p.new)

    def test_unlocked_only_pair_reverted_to_slot_a(self) -> None:
        raw = make_synthetic_uboot(unlocked=True, current=mig.REVERT_ONLY)
        patched, _label, changed = mig.prepare_migrated_uboot_a(raw)
        self.assertTrue(changed)
        for p in mig.REVERT_ONLY:
            self.assertEqual(patched[p.off : p.off + 4], p.new)

    def test_unlocked_slot_b_switches_back_to_slot_a(self) -> None:
        raw = make_synthetic_uboot(unlocked=True, current=lib.slot_a_patches(CANNOLI, lib.SLOT_B_BRANCHES))
        patched, _label, changed = mig.prepare_migrated_uboot_a(raw)
        self.assertTrue(changed)
        self.assertEqual(lib.branch_pair(patched, CANNOLI), lib.SLOT_A_BRANCHES)

    def test_rejects_unshadowed_or_corrupt_hash(self) -> None:
        with self.assertRaises(ValueError):
            mig.prepare_migrated_uboot_a(make_synthetic_uboot(shadowed=False), allow_unknown_sha=True)
        bad_hash = bytearray(make_synthetic_uboot())
        bad_hash[CANNOLI.hash_off] ^= 0xFF
        with self.assertRaises(ValueError):
            mig.prepare_migrated_uboot_a(bytes(bad_hash), allow_unknown_sha=True)
        with self.assertRaises(ValueError):
            mig.prepare_migrated_uboot_a(make_synthetic_uboot(), allow_unknown_sha=False)

    def test_parse_volumes_capacity_vs_used_and_mounts(self) -> None:
        vols = lib.parse_volumes(
            "ubi0_0 uboot_a 987136 4 258048 0\n"
            "ubi0_7 boot_a 12000000 53 258048 0\n"
            "ubi0_9 system_a 23500000 508 258048 0\n"
            "ubi0_10 broken 0 4 258048 1\n"
        )
        self.assertEqual(vols["uboot_a"].used, 987136)
        self.assertEqual(vols["uboot_a"].capacity, 1032192)
        self.assertEqual(vols["system_a"].used, 23500000)
        self.assertEqual(vols["system_a"].capacity, 508 * 258048)
        self.assertTrue(vols["broken"].updating)
        mounts = "ubi0:userdata /data ubifs rw 0 0\n/dev/ubiblock0_9 /mnt/lower squashfs ro 0 0\n"
        hits = mig.find_mounted_targets(mounts, vols, ("uboot_a", "boot_a", "system_a"))
        self.assertEqual(len(hits), 1)
        self.assertIn("ubiblock0_9", hits[0])

    def test_safe_backup_path_never_clobbers_different_file(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            d = Path(td)
            p1 = mig.safe_backup_path(d, "uboot_a.orig.img", b"original-bytes")
            self.assertEqual(p1.name, "uboot_a.orig.img")
            # Same content reuses path
            p2 = mig.safe_backup_path(d, "uboot_a.orig.img", b"original-bytes")
            self.assertEqual(p2, p1)
            # Different content writes timestamped copy, preserving original
            p3 = mig.safe_backup_path(d, "uboot_a.orig.img", b"newer-bytes")
            self.assertNotEqual(p3, p1)
            self.assertEqual(p1.read_bytes(), b"original-bytes")
            self.assertEqual(p3.read_bytes(), b"newer-bytes")


class TestInstallUsb(unittest.TestCase):
    def test_enable_fit_install_mode_with_padding_gap(self) -> None:
        dtb = build_minimal_fdt(
            [
                ("", [], [
                    ("chosen", [("bootargs", b"rdinit=/init\0"), ("echo64,install-mode", struct.pack(">I", 0))], []),
                ])
            ],
            gap_bytes=64,
        )
        fit = build_minimal_fdt(
            [
                ("", [("description", b"test\0")], [
                    ("images", [], [
                        ("fdt-1", [("data", dtb)], [
                            ("hash-1", [("algo", b"sha256\0"), ("value", hashlib.sha256(dtb).digest())], []),
                        ]),
                    ]),
                ])
            ],
            gap_bytes=128,
        )
        out = inst.enable_fit_install_mode(fit)
        parsed = inst.SimpleFDT(out)
        self.assertEqual(parsed.total, len(out))
        new_dtb = parsed.prop("/images/fdt-1", "data")
        new_hash = parsed.prop("/images/fdt-1/hash-1", "value")
        self.assertEqual(new_hash, hashlib.sha256(new_dtb).digest())
        val = struct.unpack(">I", inst.SimpleFDT(new_dtb).prop("/chosen", "echo64,install-mode"))[0]
        self.assertEqual(val, 1)

    def test_rejects_external_data_fit(self) -> None:
        fit = build_minimal_fdt([
            ("", [], [
                ("images", [], [
                    ("fdt-1", [("data-offset", struct.pack(">I", 0x1000))], []),
                ]),
            ])
        ])
        with self.assertRaises(ValueError):
            inst.enable_fit_install_mode(fit)

    def test_validate_unlocked_uboot_blocks_swapped_ram_uboot(self) -> None:
        for name, board in lib.BOARDS.items():
            with self.subTest(board=name):
                ram = make_synthetic_uboot(board, unlocked=True, fastboot_env=True)
                lib.validate_unlocked_uboot(ram, board, fastboot_env=True)
                # Flashing --uboot-ram as --uboot-a must be rejected!
                with self.assertRaises(ValueError):
                    lib.validate_unlocked_uboot(ram, board, fastboot_env=False)

                nand = make_synthetic_uboot(board, unlocked=True)
                lib.validate_unlocked_uboot(nand, board, fastboot_env=False)
                with self.assertRaises(ValueError):
                    lib.validate_unlocked_uboot(nand, board, fastboot_env=True)
                with self.assertRaises(ValueError):
                    lib.validate_unlocked_uboot(make_synthetic_uboot(board), board, fastboot_env=False)
                other = next(b for b in lib.BOARDS.values() if b is not board)
                with self.assertRaises(ValueError):
                    lib.validate_unlocked_uboot(nand, other, fastboot_env=False)

    def test_patch_uboot_only_touches_patched_ranges(self) -> None:
        for name, board in lib.BOARDS.items():
            with self.subTest(board=name):
                raw = make_synthetic_uboot(board)
                out = lib.patch_uboot(raw, board, interactive=False, fastboot=False)
                lib.validate_unlocked_uboot(out, board, fastboot_env=False)
                diff = [i for i in range(len(raw)) if raw[i] != out[i]]
                at = lib.PAYLOAD_OFF + lib.UNLOCK_POFF
                self.assertTrue(all(at <= i < at + 8 or board.hash_off <= i < board.hash_off + 32 for i in diff))
                with self.assertRaises(ValueError):  # already unlocked: the stock bytes are gone
                    lib.patch_uboot(out, board)

    def test_push_file_respects_canonical_4095_line_limit(self) -> None:
        ser = MockCanonicalSerial()
        con = inst.GadgetConsole("/dev/mock", serial_obj=ser)
        with tempfile.TemporaryDirectory() as td:
            src = Path(td) / "payload.bin"
            # 100 KiB random-ish binary (> 25x the 4095-byte ICANON line buffer!)
            payload = bytes((i * 73 + 19) & 0xFF for i in range(100 * 1024))
            src.write_bytes(payload)
            with contextlib.redirect_stdout(io.StringIO()):
                got_sha = lib.push_verified(con, src, "/tmp/e64/payload.bin")
            self.assertEqual(got_sha, hashlib.sha256(payload).hexdigest())
            self.assertEqual(bytes(ser._remote_files["/tmp/e64/payload.bin"]), payload)
        con.close()
        self.assertTrue(ser.closed)


class TestRemoteTranscripts(unittest.TestCase):
    """Exact remote command sequences for staging, writing, readback, and rollback."""

    def setUp(self) -> None:
        self._td = tempfile.TemporaryDirectory()
        self.root = Path(self._td.name)
        self.out = io.StringIO()
        self.err = io.StringIO()
        stack = contextlib.ExitStack()
        stack.enter_context(contextlib.redirect_stdout(self.out))
        stack.enter_context(contextlib.redirect_stderr(self.err))
        self.addCleanup(stack.close)
        self.addCleanup(self._td.cleanup)

    def write(self, name: str, data: bytes) -> Path:
        p = self.root / name
        p.write_bytes(data)
        return p

    def test_gadget_console_flash_transcript(self) -> None:
        ser = MockCanonicalSerial()
        con = inst.GadgetConsole("/dev/mock", serial_obj=ser)
        ser._remote_files["/dev/ubi0_7"] = bytearray(b"old")
        img = self.write("boot.itb", lib.FIT_MAGIC + bytes(range(256)) * 64)
        ser.cmds.clear()
        lib.flash_verified(con, "/dev/ubi0_7", "boot_a", img, "/tmp/e64/boot_a.itb")
        stage = "/tmp/e64/boot_a.itb"
        self.assertEqual(ser.cmds, [
            f": > {stage}",
            f"cat {stage}.chk >> {stage} && rm -f {stage}.chk",
            f"sha256sum {stage}",
            f"ubiupdatevol /dev/ubi0_7 {stage} && sync",
            f"rm -f {stage}",
            f"head -c {img.stat().st_size} /dev/ubi0_7 | sha256sum",
        ])
        self.assertEqual(bytes(ser._remote_files["/dev/ubi0_7"]), img.read_bytes())

    def test_ssh_client_detached_write_transcript(self) -> None:
        sent: list[str] = []

        def fake_run(argv, **_kw):
            cmd = argv[-1].split("; ", 1)[1]  # drop the PATH export
            sent.append(cmd)
            out = "rc=0\n" + mig.END_MARKER if cmd.startswith("cat ") and "echo " + mig.END_MARKER in cmd else ""
            if cmd.endswith(f"printf '\\n{mig.END_MARKER}%d\\n' $?"):
                out = f"\n{mig.END_MARKER}0\n"
            return subprocess.CompletedProcess(argv, 0, out.encode(), b"")

        ssh = mig.SshClient("root@unit.invalid")
        ssh.writer = "/usr/sbin/ubiupdatevol"
        stage, done = "/run/echo64-migrate/boot_a.itb", "/run/echo64-migrate/boot_a.itb.rc"
        with mock.patch.object(mig.subprocess, "run", fake_run):
            self.assertEqual(ssh.update_volume("/dev/ubi0_7", stage), (0, ""))
        self.assertEqual(len(sent), 3)
        self.assertIn(f"$S sh -c '(/usr/sbin/ubiupdatevol /dev/ubi0_7 {stage} && sync) </dev/null >{done}.log 2>&1;", sent[0])
        self.assertIn("trap '' HUP INT TERM PIPE", sent[0])
        self.assertEqual(sent[1], f"cat {done} 2>/dev/null; echo {mig.END_MARKER}")
        self.assertEqual(sent[2], f"cat {done}.log 2>/dev/null; rm -f {done} {done}.log")

    def test_flash_verified_success_and_rollback(self) -> None:
        new = self.write("uboot_a.img", b"N" * 4096)
        old = self.write("uboot_a.orig.img", b"O" * 4096)
        for corrupt in ((), ("uboot_a",)):
            with self.subTest(corrupt=corrupt):
                unit = FakeUnit(CANNOLI, {"uboot_a": b"O" * 4096}, corrupt=corrupt)
                dev, stage = unit.dev("uboot_a"), "/tmp/e64/uboot_a.img"
                if not corrupt:
                    lib.flash_verified(unit, dev, "uboot_a", new, stage, rollback=old)
                    self.assertEqual(unit.log, flash_seq(dev, stage, 4096))
                    self.assertEqual(unit.data("uboot_a"), b"N" * 4096)
                    continue
                with self.assertRaisesRegex(SystemExit, "original uboot_a restored"):
                    lib.flash_verified(unit, dev, "uboot_a", new, stage, rollback=old)
                self.assertEqual(unit.log, flash_seq(dev, stage, 4096) * 2)
                self.assertEqual(unit.data("uboot_a"), b"O" * 4096)

    def test_flash_verified_mismatch_without_rollback_is_critical(self) -> None:
        unit = FakeUnit(CANNOLI, {"boot_a": b""}, corrupt=("boot_a",))
        img = self.write("boot.itb", b"B" * 100)
        with self.assertRaisesRegex(SystemExit, "CRITICAL"):
            lib.flash_verified(unit, unit.dev("boot_a"), "boot_a", img, "/tmp/e64/boot_a.itb")
        self.assertEqual(unit.log, flash_seq(unit.dev("boot_a"), "/tmp/e64/boot_a.itb", 100))

    def install_inputs(self, board: lib.Board) -> tuple[Path, Path, Path]:
        return (self.write("boot.itb", make_install_fit()), self.write("system.sqfs", b"hsqs" + b"\0" * 8188),
                self.write(f"{board.name}-uboot_a.img", make_synthetic_uboot(board, unlocked=True)))

    def run_install(self, unit: FakeUnit | None, *extra: str) -> BaseException | None:
        board = unit.board if unit else CANNOLI
        boot, system, uboot = self.install_inputs(board)
        argv = ["--device", board.name, "--boot", str(boot), "--system", str(system), "--uboot-a", str(uboot),
                "--tty", FakeUnit.port_path, "--allow-old-tee", "--yes", *extra]
        if unit is None:
            console = mock.Mock(side_effect=AssertionError("dry-run opened the USB console"))
        else:
            console = mock.Mock(return_value=unit)
        with mock.patch.object(inst, "wait_for_gadget_console", console):
            try:
                self.assertEqual(inst.main(argv), 0)
            except SystemExit as exc:
                return exc
        return None

    def test_install_transcript_both_boards(self) -> None:
        for board in lib.BOARDS.values():
            with self.subTest(board=board.name):
                orig_uboot = bytes((i * 31 + 7) & 0xFF for i in range(lib.UBOOT_SIZE))
                unit = FakeUnit(board, {"uboot_a": orig_uboot, "boot_a": b"oldboot", "system_a": b"oldsys"})
                backup = self.root / f"backup-{board.name}"
                self.assertIsNone(self.run_install(unit, "--backup", str(backup)))
                boot, system, uboot = self.install_inputs(board)

                log = unit.log
                flash_at = log.index("mkdir -p /tmp/e64")
                self.assertEqual(log[:flash_at], [
                    "tr '\\0' '\\n' < /proc/device-tree/compatible",
                    "cat /sys/class/ubi/ubi0/ro_mode",
                    "command -v ubiupdatevol",
                    lib.UBI_LIST_CMD,
                    f"pull {unit.dev('uboot_a')}",
                    f"pull {unit.dev('boot_a')}",
                ])
                self.assertEqual(log[flash_at + 1 :],
                                 flash_seq(unit.dev("boot_a"), "/tmp/e64/boot_a.itb", boot.stat().st_size)
                                 + flash_seq(unit.dev("system_a"), "/tmp/e64/system_a.sqfs", system.stat().st_size)
                                 + flash_seq(unit.dev("uboot_a"), "/tmp/e64/uboot_a.img", lib.UBOOT_SIZE))
                self.assertEqual(unit.data("boot_a"), boot.read_bytes())
                self.assertEqual(unit.data("system_a"), system.read_bytes())
                self.assertEqual(unit.data("uboot_a"), uboot.read_bytes())
                self.assertEqual((backup / "uboot_a.orig.img").read_bytes(), orig_uboot)
                self.assertEqual((backup / "boot_a.orig.img").read_bytes(), b"oldboot")
                self.assertTrue(unit.closed)

    def test_install_uboot_mismatch_rolls_back_both_boards(self) -> None:
        for board in lib.BOARDS.values():
            with self.subTest(board=board.name):
                orig_uboot = bytes((i * 13 + 5) & 0xFF for i in range(lib.UBOOT_SIZE))
                unit = FakeUnit(board, {"uboot_a": orig_uboot, "boot_a": b"b", "system_a": b"s"}, corrupt=("uboot_a",))
                exc = self.run_install(unit, "--backup", str(self.root / f"rb-{board.name}"))
                self.assertIn("original uboot_a restored", str(exc))
                uboot_dev = unit.dev("uboot_a")
                self.assertEqual(unit.log[-10:], flash_seq(uboot_dev, "/tmp/e64/uboot_a.img", lib.UBOOT_SIZE) * 2)
                self.assertEqual(unit.data("uboot_a"), orig_uboot)

    def test_install_dry_run_touches_nothing(self) -> None:
        with mock.patch.object(lib, "bl2_upload", side_effect=AssertionError), \
             mock.patch.object(lib, "fastboot_boot", side_effect=AssertionError):
            self.assertIsNone(self.run_install(None, "--no-backup", "--dry-run"))
        self.assertIn("Dry-run passed", self.out.getvalue())

    def run_migrate(self, unit: FakeUnit, *extra: str) -> BaseException | None:
        boot = self.write("cannoli-boot.itb", lib.FIT_MAGIC + b"\0" * 2044)
        system = self.write("cannoli-system.sqfs", b"hsqs" + b"\0" * 6140)
        argv = ["echo64-migrate-ssh.py", "root@unit.invalid", "--boot", str(boot), "--system", str(system),
                "--backup", str(self.root / "mig-backup"), "--allow-old-tee", "--allow-unknown-uboot-sha", "--yes", *extra]
        with mock.patch.object(sys, "argv", argv), mock.patch.object(mig, "SshClient", return_value=unit):
            try:
                self.assertEqual(mig.main(), 0)
            except SystemExit as exc:
                return exc
        return None

    def test_migrate_transcript(self) -> None:
        orig = make_synthetic_uboot(CANNOLI)
        unit = FakeUnit(CANNOLI, {"uboot_a": orig, "boot_a": b"b32", "system_a": b"s32"})
        self.assertIsNone(self.run_migrate(unit))
        patched = (self.root / "mig-backup" / "uboot_a.echo64.img").read_bytes()
        self.assertEqual(patched, lib.patch_uboot(orig, CANNOLI))
        self.assertEqual((self.root / "mig-backup" / "uboot_a.orig.img").read_bytes(), orig)

        log, stage = unit.log, "/run/echo64-migrate"
        self.assertLess(log.index(lib.UBI_LIST_CMD), log.index(f"pull {unit.dev('uboot_a')}"))
        self.assertEqual([e for e in log if e.startswith(("push ", "update "))], [
            f"push {stage}/boot_a.itb", f"update {unit.dev('boot_a')} {stage}/boot_a.itb",
            f"push {stage}/system_a.sqfs", f"update {unit.dev('system_a')} {stage}/system_a.sqfs",
            f"push {stage}/uboot_a.img", f"update {unit.dev('uboot_a')} {stage}/uboot_a.img",
        ])
        self.assertTrue(contains_run(log, flash_seq(unit.dev("boot_a"), f"{stage}/boot_a.itb", 2048)))
        self.assertTrue(contains_run(log, flash_seq(unit.dev("system_a"), f"{stage}/system_a.sqfs", 6144)))
        self.assertTrue(contains_run(log, flash_seq(unit.dev("uboot_a"), f"{stage}/uboot_a.img", lib.UBOOT_SIZE)))
        self.assertEqual(unit.data("uboot_a"), patched)

    def test_migrate_uboot_mismatch_rolls_back(self) -> None:
        orig = make_synthetic_uboot(CANNOLI)
        unit = FakeUnit(CANNOLI, {"uboot_a": orig, "boot_a": b"b32", "system_a": b"s32"}, corrupt=("uboot_a",))
        self.assertIn("original uboot_a restored", str(self.run_migrate(unit)))
        seq = flash_seq(unit.dev("uboot_a"), "/run/echo64-migrate/uboot_a.img", lib.UBOOT_SIZE)
        self.assertTrue(contains_run(unit.log, seq * 2))
        self.assertEqual(unit.data("uboot_a"), orig)

    def test_migrate_dry_run_zero_writes(self) -> None:
        orig = make_synthetic_uboot(CANNOLI)
        unit = FakeUnit(CANNOLI, {"uboot_a": orig, "boot_a": b"b32", "system_a": b"s32"})
        self.assertIsNone(self.run_migrate(unit, "--dry-run"))
        self.assertEqual([e for e in unit.log if e.startswith(("push ", "update ", "ubiupdatevol"))], [])
        self.assertEqual((unit.data("uboot_a"), unit.data("boot_a")), (orig, b"b32"))
        self.assertEqual((self.root / "mig-backup" / "uboot_a.orig.img").read_bytes(), orig)


class TestRamboot(unittest.TestCase):
    def test_ramboot_detects_board_from_uboot(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            fit = Path(td) / "boot.itb"
            fit.write_bytes(lib.FIT_MAGIC + b"\0" * 60)
            for board in lib.BOARDS.values():
                with self.subTest(board=board.name):
                    uboot = Path(td) / f"{board.name}.img"
                    uboot.write_bytes(make_synthetic_uboot(board, unlocked=True, fastboot_env=True))
                    argv = ["ramboot", str(fit), "--uboot", str(uboot), "--firebreak", td]
                    with mock.patch.object(lib, "bl2_upload") as bl2, \
                         mock.patch.object(lib, "fastboot_boot", return_value=board.fastboot_pid) as fb, \
                         mock.patch.object(inst, "watch_usb", return_value=2) as watch, \
                         contextlib.redirect_stdout(io.StringIO()):
                        self.assertEqual(inst.main(argv), 2)
                    bl2.assert_called_once_with(Path(td), uboot, 300.0, on_listen=None)
                    fb.assert_called_once_with(fit.read_bytes(), (board.fastboot_pid,), 20.0)
                    watch.assert_called_once_with(board)

    def test_ramboot_rejects_nand_uboot(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            fit, uboot = Path(td) / "boot.itb", Path(td) / "uboot.img"
            fit.write_bytes(lib.FIT_MAGIC)
            uboot.write_bytes(make_synthetic_uboot(CANNOLI, unlocked=True))
            with mock.patch.object(lib, "bl2_upload", side_effect=AssertionError), \
                 self.assertRaisesRegex(SystemExit, "not an unlocked fastboot U-Boot"):
                inst.main(["ramboot", str(fit), "--uboot", str(uboot), "--firebreak", td])

    def test_bl2_upload_signals_listen(self) -> None:
        heard = threading.Event()

        class FakePopen:
            returncode = 0

            def __init__(self, cmd, **_kw):
                self.cmd = cmd
                self.stdout = iter([f"{lib.BL2_LISTENING} (0e8d:2000)\n", "BL2 RAM upload complete.\n"])

            def __enter__(self):
                return self

            def __exit__(self, *_a):
                return False

        with tempfile.TemporaryDirectory() as td, mock.patch.object(lib.subprocess, "Popen", FakePopen), \
             contextlib.redirect_stdout(io.StringIO()):
            lib.bl2_upload(Path(td), Path(td) / "u.img", 5.0, on_listen=heard.set)
        self.assertTrue(heard.wait(2.0))


class TestCliHelp(unittest.TestCase):
    def test_help_exits_zero(self) -> None:
        for argv in (["echo64-install.py"], ["echo64-install.py", "ramboot"], ["echo64-migrate-ssh.py"],
                     ["patch-uboot-unlocked.py"], ["fastboot-boot-fit.py"]):
            with self.subTest(argv=argv):
                r = subprocess.run([sys.executable, str(SCRIPTS / argv[0]), *argv[1:], "--help"],
                                   capture_output=True, text=True)
                self.assertEqual(r.returncode, 0, r.stderr)


class TestInstallNoBackupRollback(unittest.TestCase):
    """--no-backup keeps the only uboot_a rollback copy when flashing fails partway."""

    def setUp(self) -> None:
        self._td = tempfile.TemporaryDirectory()
        self.root = Path(self._td.name)
        self.cwd = self.root / "cwd"
        self.tmp = self.root / "tmp"
        self.cwd.mkdir()
        self.tmp.mkdir()
        self.boot = self.root / "boot.itb"
        self.boot.write_bytes(make_install_fit())
        self.system = self.root / "system.sqfs"
        self.system.write_bytes(b"hsqs" + b"\0" * 4092)
        self.uboot = self.root / "uboot_a.img"
        self.uboot.write_bytes(make_synthetic_uboot(CANNOLI, unlocked=True))
        # Synthetic "original" uboot_a on the unit, distinct from the new image.
        self.orig_uboot = bytes((i * 31 + 7) & 0xFF for i in range(lib.UBOOT_SIZE))

    def tearDown(self) -> None:
        self._td.cleanup()

    def _run_main(self, fail_on: str | None) -> tuple[BaseException | None, str, list[str]]:
        con = FakeUnit(CANNOLI, {"uboot_a": self.orig_uboot, "boot_a": b"\0" * 4096, "system_a": b"\0" * 4096})
        flashed: list[str] = []

        def fake_flash(_remote, _dev, name, _local, _stage, *, rollback=None):
            flashed.append(name)
            if name == fail_on:
                raise SystemExit(f"CRITICAL: {name} write/readback failed!")
            return "0" * 64

        argv = [
            "--device", "cannoli",
            "--boot", str(self.boot), "--system", str(self.system), "--uboot-a", str(self.uboot),
            "--tty", con.port_path, "--no-backup", "--allow-old-tee", "--yes",
        ]
        real_mkdtemp = tempfile.mkdtemp
        err = io.StringIO()
        exc: BaseException | None = None
        old_cwd = os.getcwd()
        os.chdir(self.cwd)
        try:
            with mock.patch.object(inst, "wait_for_gadget_console", lambda *_a: con), \
                 mock.patch.object(lib, "flash_verified", fake_flash), \
                 mock.patch.object(inst.tempfile, "mkdtemp", lambda prefix="": real_mkdtemp(prefix=prefix, dir=self.tmp)), \
                 contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(err):
                try:
                    inst.main(argv)
                except SystemExit as e:
                    exc = e
        finally:
            os.chdir(old_cwd)
        self.assertTrue(con.closed)
        self.assertEqual(list(self.tmp.iterdir()), [], "temporary rollback dir must be removed")
        return exc, err.getvalue(), flashed

    def test_mid_flash_failure_preserves_original_uboot_a(self) -> None:
        for fail_on in ("boot_a", "system_a", "uboot_a"):
            with self.subTest(fail_on=fail_on):
                for d in self.cwd.iterdir():
                    for f in d.iterdir():
                        f.unlink()
                    d.rmdir()
                exc, err, flashed = self._run_main(fail_on)
                self.assertIsInstance(exc, SystemExit)
                self.assertEqual(flashed[-1], fail_on)
                kept = list(self.cwd.glob("echo64-uboot-rollback-*/uboot_a.bin"))
                self.assertEqual(len(kept), 1, f"expected one preserved rollback copy, got {kept}")
                self.assertEqual(kept[0].read_bytes(), self.orig_uboot)
                self.assertIn(str(kept[0].resolve()), err)

    def test_successful_install_leaves_no_rollback_dir(self) -> None:
        exc, _err, flashed = self._run_main(None)
        self.assertIsNone(exc)
        self.assertEqual(flashed, ["boot_a", "system_a", "uboot_a"])
        self.assertEqual(list(self.cwd.iterdir()), [])


class TestPackagingPins(unittest.TestCase):
    """Per-package pkgrel inputs in build-aports.sh and the single techo5 commit pin."""

    REPO = SCRIPTS.parent

    def _shell_func(self, name: str) -> str:
        src = (SCRIPTS / "build-aports.sh").read_text()
        m = re.search(rf"^{name}\(\) \{{\n.*?^\}}\n", src, re.S | re.M)
        assert m is not None, f"{name}() not found in build-aports.sh"
        return m.group(0)

    def _pkgs(self) -> list[str]:
        return sorted(p.parent.name for p in (self.REPO / "aports").glob("*/APKBUILD"))

    @unittest.skipUnless((SCRIPTS.parent / ".git").exists() and shutil.which("git"), "needs a git checkout")
    def test_every_package_has_existing_inputs_and_numeric_pkgrel(self) -> None:
        script = (
            self._shell_func("pkg_inputs") + self._shell_func("pkgrel_for")
            + 'set -eu\nPKGREL_FROM_GIT=1\nfor p in "$@"; do r="$(pkgrel_for "$p")" || exit 1; echo "$p $r"; done\n'
        )
        env = dict(os.environ, WORK_ROOT=str(self.REPO))
        r = subprocess.run(["sh", "-c", script, "sh", *self._pkgs()], env=env, capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        got = dict(line.split() for line in r.stdout.splitlines())
        self.assertEqual(sorted(got), self._pkgs())
        for pkg, rel in got.items():
            self.assertTrue(rel.isdigit() and int(rel) > 0, f"{pkg} pkgrel={rel!r}")

    def test_unknown_package_is_rejected(self) -> None:
        script = self._shell_func("pkg_inputs") + 'pkg_inputs not-a-package\n'
        self.assertNotEqual(subprocess.run(["sh", "-c", script], capture_output=True).returncode, 0)

    def test_techo5_commit_pinned_only_in_apkbuild(self) -> None:
        apkbuild = (self.REPO / "aports" / "techo5-echod" / "APKBUILD").read_text()
        m = re.search(r'^_techo5_commit="([0-9a-f]{40})"$', apkbuild, re.M)
        self.assertIsNotNone(m)
        workflow = (self.REPO / ".github" / "workflows" / "apk-repo.yml").read_text()
        self.assertNotIn(m.group(1), workflow)
        # The workflow's own extraction must yield exactly the pinned SHA.
        sed_m = re.search(r"""pin="\$\(sed -n '([^']+)' aports/techo5-echod/APKBUILD\)\"""", workflow)
        self.assertIsNotNone(sed_m, "pin extraction not found in apk-repo.yml")
        r = subprocess.run(
            ["sed", "-n", sed_m.group(1), str(self.REPO / "aports" / "techo5-echod" / "APKBUILD")],
            capture_output=True, text=True, check=True,
        )
        self.assertEqual(r.stdout.strip(), m.group(1))


if __name__ == "__main__":
    unittest.main()
