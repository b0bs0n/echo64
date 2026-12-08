#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Unit tests for echo64-migrate-ssh.py and echo64-install.py."""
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
import unittest
from pathlib import Path
from unittest import mock

SCRIPTS = Path(__file__).resolve().parents[1]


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


def make_synthetic_uboot(
    *,
    payload_len: int = mig.PAYLOAD_LEN,
    hash_at: int = mig.HASH_AT,
    unlock_bytes: bytes = mig.UNLOCK_OLD,
    branch_patches: tuple[tuple[int, str, str], ...] = (),
    shadowed: bool = True,
    fastboot_env: bool = False,
) -> bytes:
    buf = bytearray(mig.IMAGE_SIZE)
    buf[:4] = b"\xd0\x0d\xfe\xed"
    if shadowed:
        marker = b"/images/archive/kernel-1\0"
        buf[mig.IMAGE_SIZE - 1024 : mig.IMAGE_SIZE - 1024 + len(marker)] = marker
    for off, _only_hex, stock_hex in mig.REVERT_ONLY:
        buf[mig.PAYLOAD_AT + off : mig.PAYLOAD_AT + off + 4] = bytes.fromhex(stock_hex)
    buf[mig.PAYLOAD_AT + mig.UNLOCK_OFF : mig.PAYLOAD_AT + mig.UNLOCK_OFF + 8] = unlock_bytes
    for off, cur_hex, _ in branch_patches:
        buf[mig.PAYLOAD_AT + off : mig.PAYLOAD_AT + off + 4] = bytes.fromhex(cur_hex)
    if fastboot_env:
        env = b"mtk_boot=fastboot usb 0;fastboot usb 0;                    \0"
        buf[mig.PAYLOAD_AT + 0xA692B : mig.PAYLOAD_AT + 0xA692B + len(env)] = env
    payload = bytes(buf[mig.PAYLOAD_AT : mig.PAYLOAD_AT + payload_len])
    buf[hash_at : hash_at + 32] = hashlib.sha256(payload).digest()
    return bytes(buf)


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
                b64 = bytes(self._expect_b64_buf[: self._expect_b64_len])
                decoded = base64.b64decode(b64)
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
            out = ""
            if cmd.startswith(": > "):
                self._remote_files[cmd[4:].strip("'")] = bytearray()
            elif cmd.startswith("cat ") and " >> " in cmd:
                src, rest = cmd[4:].split(" >> ", 1)
                dst = rest.split(" && ")[0].strip("'")
                src = src.strip("'")
                self._remote_files[dst].extend(self._remote_files.pop(src))
            elif cmd.startswith("sha256sum "):
                path = cmd.split()[1].strip("'")
                out = hashlib.sha256(self._remote_files[path]).hexdigest() + "  " + path
            self._rx.extend(f"\n{stok}\n{out}\n{etok}0__\n".encode("ascii"))


class TestMigrateSsh(unittest.TestCase):
    def test_root_a_to_unlocked_slot_a(self) -> None:
        raw = make_synthetic_uboot()
        patched, _label, changed = mig.prepare_migrated_uboot_a(raw, allow_unknown_sha=True)
        self.assertTrue(changed)
        self.assertEqual(len(patched), mig.IMAGE_SIZE)
        self.assertEqual(patched[mig.PAYLOAD_AT + mig.UNLOCK_OFF : mig.PAYLOAD_AT + mig.UNLOCK_OFF + 8], mig.UNLOCK_NEW)
        self.assertEqual(patched[mig.PAYLOAD_AT + 0xD5634 : mig.PAYLOAD_AT + 0xD5638], mig.SLOT_A_PAIR[0])
        self.assertEqual(patched[mig.PAYLOAD_AT + 0xD5644 : mig.PAYLOAD_AT + 0xD5648], mig.SLOT_A_PAIR[1])
        patched2, _label2, changed2 = mig.prepare_migrated_uboot_a(patched)
        self.assertFalse(changed2)
        self.assertEqual(patched2, patched)

    def test_techo5_slot_b_default_reverted_to_slot_a(self) -> None:
        raw = make_synthetic_uboot(branch_patches=mig.REVERT_TECHO5)
        patched, _label, changed = mig.prepare_migrated_uboot_a(raw, allow_unknown_sha=True)
        self.assertTrue(changed)
        self.assertEqual(patched[mig.PAYLOAD_AT + 0xD5634 : mig.PAYLOAD_AT + 0xD5638], mig.SLOT_A_PAIR[0])
        self.assertEqual(patched[mig.PAYLOAD_AT + 0xD5644 : mig.PAYLOAD_AT + 0xD5648], mig.SLOT_A_PAIR[1])
        self.assertEqual(patched[mig.PAYLOAD_AT + mig.UNLOCK_OFF : mig.PAYLOAD_AT + mig.UNLOCK_OFF + 8], mig.UNLOCK_NEW)

    def test_only_patch_reverted_all_six_instructions(self) -> None:
        raw = make_synthetic_uboot(branch_patches=mig.REVERT_ONLY)
        orig_sha = mig.ONLY_SHA256
        mig.ONLY_SHA256 = mig.sha256_bytes(raw)
        try:
            patched, _label, changed = mig.prepare_migrated_uboot_a(raw, allow_unknown_sha=False)
        finally:
            mig.ONLY_SHA256 = orig_sha
        self.assertTrue(changed)
        for off, _only_hex, stock_hex in mig.REVERT_ONLY:
            self.assertEqual(patched[mig.PAYLOAD_AT + off : mig.PAYLOAD_AT + off + 4], bytes.fromhex(stock_hex))

    def test_unlocked_only_pair_reverted_to_slot_a(self) -> None:
        raw = make_synthetic_uboot(unlock_bytes=mig.UNLOCK_NEW, branch_patches=mig.REVERT_ONLY)
        patched, _label, changed = mig.prepare_migrated_uboot_a(raw)
        self.assertTrue(changed)
        for off, _only_hex, stock_hex in mig.REVERT_ONLY:
            self.assertEqual(patched[mig.PAYLOAD_AT + off : mig.PAYLOAD_AT + off + 4], bytes.fromhex(stock_hex))

    def test_unlocked_slot_b_switches_back_to_slot_a(self) -> None:
        raw = make_synthetic_uboot(unlock_bytes=mig.UNLOCK_NEW, branch_patches=mig.REVERT_TECHO5)
        patched, _label, changed = mig.prepare_migrated_uboot_a(raw)
        self.assertTrue(changed)
        self.assertEqual(patched[mig.PAYLOAD_AT + 0xD5634 : mig.PAYLOAD_AT + 0xD5638], mig.SLOT_A_PAIR[0])
        self.assertEqual(patched[mig.PAYLOAD_AT + 0xD5644 : mig.PAYLOAD_AT + 0xD5648], mig.SLOT_A_PAIR[1])

    def test_rejects_unshadowed_or_corrupt_hash(self) -> None:
        with self.assertRaises(ValueError):
            mig.prepare_migrated_uboot_a(make_synthetic_uboot(shadowed=False), allow_unknown_sha=True)
        bad_hash = bytearray(make_synthetic_uboot())
        bad_hash[mig.HASH_AT] ^= 0xFF
        with self.assertRaises(ValueError):
            mig.prepare_migrated_uboot_a(bytes(bad_hash), allow_unknown_sha=True)
        with self.assertRaises(ValueError):
            mig.prepare_migrated_uboot_a(make_synthetic_uboot(), allow_unknown_sha=False)

    def test_parse_volumes_capacity_vs_used_and_mounts(self) -> None:
        vols = mig.parse_volumes(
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
        with tempfile.TemporaryDirectory() as td:
            for name, spec in inst.BOARDS.items():
                p_ram = Path(td) / f"{name}-ram.img"
                p_ram.write_bytes(
                    make_synthetic_uboot(
                        payload_len=spec.uboot_payload_len,
                        hash_at=spec.uboot_hash_at,
                        unlock_bytes=inst.UNLOCK_NEW,
                        fastboot_env=True,
                    )
                )
                inst.validate_unlocked_uboot(p_ram, spec, require_fastboot_env=True)
                # Flashing --uboot-ram as --uboot-a must be rejected!
                with self.assertRaises(SystemExit):
                    inst.validate_unlocked_uboot(p_ram, spec, require_fastboot_env=False)

                p_nand = Path(td) / f"{name}-nand.img"
                p_nand.write_bytes(
                    make_synthetic_uboot(
                        payload_len=spec.uboot_payload_len,
                        hash_at=spec.uboot_hash_at,
                        unlock_bytes=inst.UNLOCK_NEW,
                        fastboot_env=False,
                    )
                )
                inst.validate_unlocked_uboot(p_nand, spec, require_fastboot_env=False)
                with self.assertRaises(SystemExit):
                    inst.validate_unlocked_uboot(p_nand, spec, require_fastboot_env=True)

    def test_push_file_respects_canonical_4095_line_limit(self) -> None:
        mock = MockCanonicalSerial()
        con = inst.GadgetConsole("/dev/mock", serial_obj=mock)
        with tempfile.TemporaryDirectory() as td:
            src = Path(td) / "payload.bin"
            # 100 KiB random-ish binary (> 25x the 4095-byte ICANON line buffer!)
            payload = bytes((i * 73 + 19) & 0xFF for i in range(100 * 1024))
            src.write_bytes(payload)
            got_sha = con.push_file(src, "/tmp/e64/payload.bin", chunk_bytes=32 * 1024)
            self.assertEqual(got_sha, hashlib.sha256(payload).hexdigest())
            self.assertEqual(bytes(mock._remote_files["/tmp/e64/payload.bin"]), payload)
        con.close()
        self.assertTrue(mock.closed)


class FakeInstallConsole:
    """Scripted installer console: one cannoli ubi0 with uboot_a/boot_a/system_a and no tee volumes."""

    port_path = "/dev/fake-gadget"

    def __init__(self, orig_uboot: bytes) -> None:
        self.orig_uboot = orig_uboot
        self.closed = False

    def checked(self, cmd: str, what: str, timeout_s: float = 60.0) -> str:
        if "/proc/device-tree/compatible" in cmd:
            return "amazon,cannoli"
        if "ro_mode" in cmd:
            return "0"
        if cmd.startswith("command -v"):
            return "/usr/sbin/ubiupdatevol"
        if "/sys/class/ubi/ubi0/ubi0_*" in cmd:
            return (
                f"ubi0_0 uboot_a {len(self.orig_uboot)} 4 258048 0\n"
                "ubi0_7 boot_a 4096 53 258048 0\n"
                "ubi0_9 system_a 4096 508 258048 0\n"
            )
        return ""

    def run(self, cmd: str, timeout_s: float = 60.0) -> tuple[int, str]:
        return 0, ""

    def pull_volume(self, dev_node: str, size_bytes: int, dest: Path, chunk_bytes: int = 0) -> str:
        dest.parent.mkdir(parents=True, exist_ok=True)
        dest.write_bytes(self.orig_uboot[:size_bytes])
        return hashlib.sha256(self.orig_uboot[:size_bytes]).hexdigest()

    def close(self) -> None:
        self.closed = True


class TestInstallNoBackupRollback(unittest.TestCase):
    """--no-backup keeps the only uboot_a rollback copy when flashing fails partway."""

    def setUp(self) -> None:
        self._td = tempfile.TemporaryDirectory()
        self.root = Path(self._td.name)
        self.cwd = self.root / "cwd"
        self.tmp = self.root / "tmp"
        self.cwd.mkdir()
        self.tmp.mkdir()
        spec = inst.BOARDS["cannoli"]
        dtb = build_minimal_fdt(
            [("", [], [("chosen", [("echo64,install-mode", struct.pack(">I", 0))], [])])]
        )
        fit = build_minimal_fdt(
            [("", [], [("images", [], [("fdt-1", [("data", dtb)], [])])])]
        )
        self.boot = self.root / "boot.itb"
        self.boot.write_bytes(fit)
        self.system = self.root / "system.sqfs"
        self.system.write_bytes(b"hsqs" + b"\0" * 4092)
        self.uboot = self.root / "uboot_a.img"
        self.uboot.write_bytes(
            make_synthetic_uboot(
                payload_len=spec.uboot_payload_len, hash_at=spec.uboot_hash_at, unlock_bytes=inst.UNLOCK_NEW
            )
        )
        # Synthetic "original" uboot_a on the unit, distinct from the new image.
        self.orig_uboot = bytes((i * 31 + 7) & 0xFF for i in range(inst.UBOOT_SIZE))

    def tearDown(self) -> None:
        self._td.cleanup()

    def _run_main(self, fail_on: str | None) -> tuple[BaseException | None, str, list[str]]:
        con = FakeInstallConsole(self.orig_uboot)
        flashed: list[str] = []

        def fake_flash(_con, _dev, vol_name, _local, _stage, *, rollback_file=None):
            flashed.append(vol_name)
            if vol_name == fail_on:
                raise SystemExit(f"CRITICAL: {vol_name} write/readback failed!")
            return "0" * 64

        argv = [
            "echo64-install.py", "--device", "cannoli",
            "--boot", str(self.boot), "--system", str(self.system), "--uboot-a", str(self.uboot),
            "--tty", con.port_path, "--no-backup", "--allow-old-tee", "--yes",
        ]
        real_mkdtemp = tempfile.mkdtemp
        err = io.StringIO()
        exc: BaseException | None = None
        old_cwd = os.getcwd()
        os.chdir(self.cwd)
        try:
            with mock.patch.object(sys, "argv", argv), \
                 mock.patch.object(inst, "wait_for_gadget_console", lambda *_a: con), \
                 mock.patch.object(inst, "flash_volume_usb", fake_flash), \
                 mock.patch.object(inst.tempfile, "mkdtemp", lambda prefix="": real_mkdtemp(prefix=prefix, dir=self.tmp)), \
                 contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(err):
                try:
                    inst.main()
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
