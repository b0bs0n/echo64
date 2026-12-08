#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""echo64-slot-ctl behavior on synthetic uboot_a images, plus C <-> echo64lib board table parity.

Standalone: compiles aports/echo64-base/echo64-slot-ctl.c into a tempdir.
In abuild check(): set ECHO64_SLOT_CTL_BIN to the freshly built binary.
"""
from __future__ import annotations

import hashlib
import importlib.util
import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.dont_write_bytecode = True  # never write __pycache__ into the source tree from abuild

SCRIPTS = Path(__file__).resolve().parents[1]
SLOT_CTL_C = SCRIPTS.parent / "aports" / "echo64-base" / "echo64-slot-ctl.c"
sys.path.insert(0, str(SCRIPTS))

import echo64lib as lib  # noqa: E402

CC = os.environ.get("CC") or shutil.which("cc") or shutil.which("gcc")
CFLAGS = ["-std=c11", "-Wall", "-Wextra", "-Werror", "-O2"]
if not sys.platform.startswith("linux"):
    # The UBI ioctl paths (and their only read of backup_saved) are compiled on Linux only.
    CFLAGS.append("-Wno-unused-but-set-variable")

# Dumps the compiled C table; -Dmain renames slot-ctl's main so this one can exist.
HARNESS_C = r"""
#include "echo64-slot-ctl.c"
#undef main

static void hex4(const uint8_t *b)
{
	printf("\"%02x%02x%02x%02x\"", b[0], b[1], b[2], b[3]);
}

int main(void)
{
	printf("{\"uboot_size\": %u, \"payload_off\": %u, \"target_leb\": %u, \"leb_size\": %u, ",
	       UBOOT_SIZE, PAYLOAD_OFF, TARGET_LEB, EXPECTED_LEB);
	printf("\"slot_a\": ["); hex4(SLOT_A_I1); printf(", "); hex4(SLOT_A_I2); printf("], ");
	printf("\"slot_b\": ["); hex4(SLOT_B_I1); printf(", "); hex4(SLOT_B_I2); printf("], ");
	printf("\"boards\": [");
	for (size_t i = 0; i < sizeof(BOARDS) / sizeof(BOARDS[0]); i++) {
		const struct board_layout *b = &BOARDS[i];
		printf("%s{\"name\": \"%s\", \"compatible\": \"%s\", \"payload_len\": %" PRIu32
		       ", \"hash_off\": %" PRIu32 ", \"i1_off\": %" PRIu32 ", \"i2_off\": %" PRIu32 "}",
		       i ? ", " : "", b->name, b->compatible, b->payload_len, b->hash_off,
		       b->i1_off, b->i2_off);
	}
	printf("]}\n");
	return 0;
}
"""

_tmp: tempfile.TemporaryDirectory[str] | None = None


def _tmpdir() -> Path:
    global _tmp
    if _tmp is None:
        _tmp = tempfile.TemporaryDirectory(prefix="echo64-slot-ctl-test-")
    return Path(_tmp.name)


def tearDownModule() -> None:
    if _tmp is not None:
        _tmp.cleanup()


def _cc(out: Path, src: Path, *extra: str) -> Path:
    if CC is None:
        raise unittest.SkipTest("no C compiler (set CC or install cc)")
    r = subprocess.run([CC, *CFLAGS, *extra, "-o", str(out), str(src)], capture_output=True, text=True)
    if r.returncode != 0:
        raise AssertionError(f"compiling {src.name} failed:\n{r.stderr}")
    return out


def synth_image(board: lib.Board, pair: tuple[bytes, bytes] = lib.SLOT_A_BRANCHES) -> bytearray:
    """Zero-filled uboot_a with FIT magic, the given branch pair, and a valid hash-1."""
    img = bytearray(lib.UBOOT_SIZE)
    img[0:4] = b"\xd0\x0d\xfe\xed"
    for off, insn in zip(board.branch_offs, pair):
        img[off : off + 4] = insn
    return rehash(img, board)


def rehash(img: bytearray, board: lib.Board) -> bytearray:
    payload = img[lib.PAYLOAD_OFF : lib.PAYLOAD_OFF + board.payload_len]
    img[board.hash_off : board.hash_off + 32] = hashlib.sha256(payload).digest()
    return img


class TestSlotCtlBehavior(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        env_bin = os.environ.get("ECHO64_SLOT_CTL_BIN")
        cls.ctl = env_bin or str(_cc(_tmpdir() / "echo64-slot-ctl", SLOT_CTL_C))

    def setUp(self) -> None:
        # Short name: slot-ctl truncates paths to 127 bytes and macOS temp dirs are long.
        self.img_path = _tmpdir() / "uboot_a.img"

    def tearDown(self) -> None:
        self.img_path.unlink(missing_ok=True)

    def run_ctl(self, board: str, *args: str) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [self.ctl, *args, "--file", str(self.img_path), "--board", board],
            capture_output=True, text=True,
        )

    def ok(self, board: str, *args: str) -> str:
        r = self.run_ctl(board, *args)
        self.assertEqual(r.returncode, 0, f"{args}: {r.stdout}{r.stderr}")
        return r.stdout

    def test_status_check_and_set_roundtrip(self) -> None:
        for name, board in lib.BOARDS.items():
            with self.subTest(board=name):
                img = synth_image(board)
                self.img_path.write_bytes(img)
                self.assertTrue(self.ok(name, "status").startswith("a "))
                out = self.ok(name, "check")
                self.assertIn("Preflight OK", out)
                self.assertIn("default=slot a", out)

                self.ok(name, "set", "b")
                self.assertTrue(self.ok(name, "status").startswith("b "))
                # Only the branch pair and hash-1 change, exactly as modeled in Python.
                self.assertEqual(self.img_path.read_bytes(), bytes(synth_image(board, lib.SLOT_B_BRANCHES)))

                self.assertIn("already defaults to slot b", self.ok(name, "set", "b"))
                self.ok(name, "set", "a")
                self.assertEqual(self.img_path.read_bytes(), bytes(img), f"{name} roundtrip mismatch")

    def test_refuses_corrupt_hash(self) -> None:
        for name, board in lib.BOARDS.items():
            with self.subTest(board=name):
                bad = synth_image(board)
                bad[board.hash_off] ^= 0xFF
                self.img_path.write_bytes(bad)
                self.assertNotEqual(self.run_ctl(name, "check").returncode, 0)
                self.assertNotEqual(self.run_ctl(name, "set", "b").returncode, 0)
                self.assertEqual(self.img_path.read_bytes(), bytes(bad))

    def test_refuses_unknown_branch_pair(self) -> None:
        for name, board in lib.BOARDS.items():
            with self.subTest(board=name):
                bad = synth_image(board, (b"\0\0\0\0", lib.SLOT_A_BRANCHES[1]))
                self.img_path.write_bytes(bad)
                self.assertTrue(self.ok(name, "status").startswith("custom ("))
                self.assertNotEqual(self.run_ctl(name, "check").returncode, 0)
                self.assertNotEqual(self.run_ctl(name, "set", "b").returncode, 0)

    def test_refuses_unknown_board(self) -> None:
        self.img_path.write_bytes(synth_image(lib.BOARDS["cannoli"]))
        r = self.run_ctl("not-a-board", "status")
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("unsupported or unknown", r.stderr)


class TestBoardTableParity(unittest.TestCase):
    """echo64lib.BOARDS must match the table compiled into echo64-slot-ctl byte for byte."""

    @classmethod
    def setUpClass(cls) -> None:
        tmp = _tmpdir()
        src = tmp / "slot_ctl_dump.c"
        src.write_text(HARNESS_C)
        exe = _cc(tmp / "slot_ctl_dump", src, f"-I{SLOT_CTL_C.parent}", "-Dmain=slot_ctl_main")
        cls.c = json.loads(subprocess.run([str(exe)], capture_output=True, text=True, check=True).stdout)

    def test_constants(self) -> None:
        self.assertEqual(self.c["uboot_size"], lib.UBOOT_SIZE)
        self.assertEqual(self.c["payload_off"], lib.PAYLOAD_OFF)
        self.assertEqual(self.c["target_leb"], lib.UBOOT_SLOT_LEB)
        self.assertEqual(self.c["leb_size"], lib.UBOOT_LEB_SIZE)
        self.assertEqual(self.c["slot_a"], [b.hex() for b in lib.SLOT_A_BRANCHES])
        self.assertEqual(self.c["slot_b"], [b.hex() for b in lib.SLOT_B_BRANCHES])

    def test_boards(self) -> None:
        got = {b["name"]: b for b in self.c["boards"]}
        want = {
            b.name: {
                "name": b.name,
                "compatible": b.compatible,
                "payload_len": b.payload_len,
                "hash_off": b.hash_off,
                "i1_off": b.branch_offs[0],
                "i2_off": b.branch_offs[1],
            }
            for b in lib.BOARDS.values()
        }
        self.assertEqual(len(got), len(self.c["boards"]), "duplicate board names in C table")
        self.assertEqual(got, want)

    def test_patched_bytes_inside_slot_leb(self) -> None:
        lo = lib.UBOOT_SLOT_LEB * lib.UBOOT_LEB_SIZE
        hi = lo + lib.UBOOT_LEB_SIZE
        for b in lib.BOARDS.values():
            for off, size in ((b.branch_offs[0], 4), (b.branch_offs[1], 4), (b.hash_off, 32)):
                self.assertTrue(lo <= off and off + size <= hi, f"{b.name} 0x{off:x}")


def _load(script: str):
    spec = importlib.util.spec_from_file_location(script.replace("-", "_").removesuffix(".py"), SCRIPTS / script)
    assert spec is not None and spec.loader is not None
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


class TestInstallerTables(unittest.TestCase):
    """Host scripts still carry their own copies; keep them equal to echo64lib until they import it."""

    def test_echo64_install(self) -> None:
        m = _load("echo64-install.py")
        self.assertEqual((m.UBOOT_SIZE, m.PAYLOAD_AT, m.BOOT_LIMIT), (lib.UBOOT_SIZE, lib.PAYLOAD_OFF, lib.BOOT_LIMIT))
        self.assertEqual((m.UNLOCK_OFF, m.UNLOCK_NEW), (lib.UNLOCK_POFF, lib.UNLOCK_NEW))
        self.assertEqual(sorted(m.BOARDS), sorted(lib.BOARDS))
        for name, s in m.BOARDS.items():
            b = lib.BOARDS[name]
            self.assertEqual(
                (s.compatible, s.fastboot_pid, s.uboot_payload_len, s.uboot_hash_at, s.tee_size, s.tee_sha256),
                (b.compatible, b.fastboot_pid, b.payload_len, b.hash_off, b.tee_size, b.tee_sha256),
                name,
            )

    def test_patch_uboot_unlocked(self) -> None:
        m = _load("patch-uboot-unlocked.py")
        self.assertEqual((m.PAYLOAD_AT, m.UNLOCK_NEW), (lib.PAYLOAD_OFF, lib.UNLOCK_NEW))
        self.assertEqual(sorted(m.PROFILES), sorted(lib.BOARDS))
        for name, p in m.PROFILES.items():
            b = lib.BOARDS[name]
            self.assertEqual(
                (p.image_size, p.payload_len, p.hash_at, p.unlock_old, p.bootdelay_at, p.mtk_boot_at),
                (lib.UBOOT_SIZE, b.payload_len, b.hash_off, b.unlock_old, b.bootdelay_poff, b.mtk_boot_poff),
                name,
            )

    def test_migrate_ssh_cannoli(self) -> None:
        m = _load("echo64-migrate-ssh.py")
        b = lib.BOARDS["cannoli"]
        self.assertEqual(
            (m.IMAGE_SIZE, m.PAYLOAD_AT, m.PAYLOAD_LEN, m.HASH_AT, m.BOOT_LIMIT),
            (lib.UBOOT_SIZE, lib.PAYLOAD_OFF, b.payload_len, b.hash_off, lib.BOOT_LIMIT),
        )
        self.assertEqual((m.UNLOCK_OFF, m.UNLOCK_OLD, m.UNLOCK_NEW), (lib.UNLOCK_POFF, b.unlock_old, lib.UNLOCK_NEW))
        self.assertEqual((m.CANNOLI_TEE_SIZE, m.CANNOLI_TEE_SHA256), (b.tee_size, b.tee_sha256))
        self.assertEqual((m.SLOT_A_PAIR, m.SLOT_B_PAIR), (lib.SLOT_A_BRANCHES, lib.SLOT_B_BRANCHES))
        self.assertEqual(tuple(lib.PAYLOAD_OFF + off for off, _, _ in m.REVERT_TECHO5), b.branch_offs)

    def test_fastboot_boot_fit(self) -> None:
        m = _load("fastboot-boot-fit.py")
        self.assertEqual(m.DEFAULT_VID, lib.FASTBOOT_VID)
        self.assertEqual(m.DEFAULT_PIDS, tuple(b.fastboot_pid for b in lib.BOARDS.values()))


if __name__ == "__main__":
    unittest.main()
