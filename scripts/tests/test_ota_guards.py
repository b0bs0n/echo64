#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Guard tests for echo64-ota flash-slot / set-default against a fake ubi0 sysfs and stub tools."""
from __future__ import annotations

import os
import shutil
import struct
import subprocess
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
OTA = REPO / "aports" / "echo64-base" / "echo64-ota"
SHELL = os.environ.get("ECHO64_TEST_SH", "sh")  # e.g. dash or "busybox sh" to mimic the unit
EB = 4096
FIT_MAGIC = b"\xd0\x0d\xfe\xed"

STUBS = {
    # Prints the uboot_a default slot like echo64-slot-ctl status; records `set` calls.
    "echo64-slot-ctl": (
        '#!/bin/sh\n'
        'case "$1" in\n'
        '  status) printf "%s (stub)\\n" "$FAKE_DEFAULT" ;;\n'
        '  set) shift; echo "set $*" >> "$FAKE_LOG" ;;\n'
        '  *) exit 2 ;;\n'
        'esac\n'
    ),
    "ubiupdatevol": '#!/bin/sh\necho "ubiupdatevol $*" >> "$FAKE_LOG"\ncp "$2" "$1"\n',
    # GNU `stat -c %s FILE` for hosts with BSD stat.
    "stat": '#!/bin/sh\n[ "$1" = "-c" ] && [ "$2" = "%s" ] || exit 2\nwc -c < "$3" | tr -d " "\n',
}


def fit(total: int, length: int | None = None) -> bytes:
    hdr = FIT_MAGIC + struct.pack(">I", total)
    n = total if length is None else length
    return hdr + b"\0" * max(0, n - len(hdr))


def sqfs(length: int = 2 * EB) -> bytes:
    return b"hsqs" + b"\0" * (length - 4)


@unittest.skipUnless(shutil.which("hexdump") and shutil.which("sha256sum"), "needs hexdump and sha256sum")
class OtaGuardTest(unittest.TestCase):
    def setUp(self) -> None:
        self._td = tempfile.TemporaryDirectory()
        root = Path(self._td.name)
        self.bin = root / "bin"
        self.ubi = root / "sys" / "ubi0"
        self.dev = root / "dev"
        self.log = root / "calls.log"
        self.slot_file = root / "echo64-slot"
        for d in (self.bin, self.ubi, self.dev):
            d.mkdir(parents=True)
        (self.ubi / "ro_mode").write_text("0\n")
        for name, body in STUBS.items():
            p = self.bin / name
            p.write_text(body)
            p.chmod(0o755)
        self.log.write_text("")
        self.env = {
            "PATH": f"{self.bin}{os.pathsep}{os.environ.get('PATH', '/usr/bin:/bin')}",
            "ECHO64_OTA_SYS_UBI": str(root / "sys"),
            "ECHO64_OTA_DEV_DIR": str(self.dev),
            "ECHO64_OTA_LOG": str(root / "ota.log"),
            "ECHO64_OTA_SLOT_FILE": str(self.slot_file),
            "FAKE_LOG": str(self.log),
        }
        self._nodes: dict[str, str] = {}
        self.set_state(active="a", default="a")
        # Slot b holds a valid FIT + SquashFS by default; tests overwrite as needed.
        for slot in ("a", "b"):
            self.add_vol(f"boot_{slot}", fit(3 * EB), ebs=8)
            self.add_vol(f"system_{slot}", sqfs(), ebs=8)

    def tearDown(self) -> None:
        self._td.cleanup()

    def set_state(self, *, active: str, default: str) -> None:
        self.slot_file.write_text(f"_{active}\n")
        self.env["FAKE_DEFAULT"] = default

    def add_vol(self, name: str, content: bytes, *, ebs: int, data_bytes: int | None = None, upd_marker: int = 0) -> Path:
        node = self._nodes.get(name)
        if node is None:
            node = self._nodes[name] = f"ubi0_{len(self._nodes)}"
        d = self.ubi / node
        d.mkdir(exist_ok=True)
        (d / "name").write_text(name + "\n")
        (d / "reserved_ebs").write_text(f"{ebs}\n")
        (d / "usable_eb_size").write_text(f"{EB}\n")
        (d / "data_bytes").write_text(f"{ebs * EB if data_bytes is None else data_bytes}\n")
        (d / "upd_marker").write_text(f"{upd_marker}\n")
        dev = self.dev / node
        dev.write_bytes(content)
        return dev

    def remove_vol(self, name: str) -> None:
        node = self._nodes.pop(name)
        shutil.rmtree(self.ubi / node)
        (self.dev / node).unlink()

    def run_ota(self, *args: str) -> subprocess.CompletedProcess:
        return subprocess.run(
            [*SHELL.split(), str(OTA), *args], env=self.env, capture_output=True, text=True, timeout=60
        )

    def calls(self) -> list[str]:
        return self.log.read_text().splitlines()

    def image(self, name: str, data: bytes) -> Path:
        p = Path(self._td.name) / name
        p.write_bytes(data)
        return p


class TestFlashSlotGuards(OtaGuardTest):
    def test_refuses_default_slot_without_force(self) -> None:
        # Booted slot a via Vol+ while uboot_a still defaults to slot b.
        self.set_state(active="a", default="b")
        before = (self.dev / self._nodes["boot_b"]).read_bytes()
        r = self.run_ota("flash-slot", "b", str(self.image("new.itb", fit(2 * EB))))
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("default", r.stderr)
        self.assertEqual(self.calls(), [])
        self.assertEqual((self.dev / self._nodes["boot_b"]).read_bytes(), before)

    def test_refuses_unknown_default_without_force(self) -> None:
        self.set_state(active="a", default="custom")
        r = self.run_ota("flash-slot", "b", str(self.image("new.itb", fit(2 * EB))))
        self.assertNotEqual(r.returncode, 0)
        self.assertEqual(self.calls(), [])

    def test_refuses_active_slot(self) -> None:
        self.set_state(active="b", default="a")
        r = self.run_ota("flash-slot", "b", str(self.image("new.itb", fit(2 * EB))))
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("active", r.stderr)
        self.assertEqual(self.calls(), [])

    def test_flashes_inactive_non_default_slot(self) -> None:
        new_boot = fit(2 * EB) + b"\x01"
        new_sys = sqfs(3 * EB)
        r = self.run_ota(
            "flash-slot", "b", str(self.image("new.itb", new_boot)), str(self.image("new.sqfs", new_sys))
        )
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertEqual((self.dev / self._nodes["boot_b"]).read_bytes(), new_boot)
        self.assertEqual((self.dev / self._nodes["system_b"]).read_bytes(), new_sys)
        self.assertEqual(len([c for c in self.calls() if c.startswith("ubiupdatevol")]), 2)

    def test_force_overrides_default_guard(self) -> None:
        self.set_state(active="a", default="b")
        new_boot = fit(2 * EB) + b"\x02"
        r = self.run_ota("flash-slot", "b", str(self.image("new.itb", new_boot)), "--force")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertEqual((self.dev / self._nodes["boot_b"]).read_bytes(), new_boot)


class TestSetDefaultGuards(OtaGuardTest):
    def assert_refused(self, *extra: str) -> subprocess.CompletedProcess:
        r = self.run_ota("set-default", "b", *extra)
        self.assertNotEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertNotIn("set b", "\n".join(self.calls()))
        return r

    def test_accepts_valid_slot(self) -> None:
        r = self.run_ota("set-default", "b")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertEqual(self.calls(), ["set b"])

    def test_passes_allow_nonatomic_through(self) -> None:
        r = self.run_ota("set-default", "b", "--allow-nonatomic")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertEqual(self.calls(), ["set b --allow-nonatomic"])

    def test_refuses_bad_boot_magic(self) -> None:
        self.add_vol("boot_b", b"\xff" * (3 * EB), ebs=8)
        r = self.assert_refused()
        self.assertIn("boot_b", r.stderr)

    def test_refuses_oversized_fit(self) -> None:
        self.add_vol("boot_b", fit(8 * EB + 1, length=3 * EB), ebs=8)
        self.assertIn("totalsize", self.assert_refused().stderr)

    def test_refuses_fit_larger_than_static_data_bytes(self) -> None:
        # Static volume: data_bytes is the written size, smaller than the reserved capacity.
        self.add_vol("boot_b", fit(3 * EB), ebs=8, data_bytes=2 * EB)
        self.assertIn("totalsize", self.assert_refused().stderr)

    def test_refuses_zero_totalsize(self) -> None:
        self.add_vol("boot_b", FIT_MAGIC + b"\0" * (3 * EB - 4), ebs=8)
        self.assertIn("totalsize", self.assert_refused().stderr)

    def test_refuses_bad_squashfs_magic(self) -> None:
        self.add_vol("system_b", b"\0" * (2 * EB), ebs=8)
        r = self.assert_refused()
        self.assertIn("system_b", r.stderr)

    def test_refuses_missing_system_volume(self) -> None:
        self.remove_vol("system_b")
        self.assertIn("'system_b' not found", self.assert_refused().stderr)

    def test_refuses_interrupted_update(self) -> None:
        self.add_vol("boot_b", fit(3 * EB), ebs=8, upd_marker=1)
        self.assertIn("upd_marker", self.assert_refused().stderr)

    def test_refuses_invalid_slot_name(self) -> None:
        r = self.run_ota("set-default", "c")
        self.assertNotEqual(r.returncode, 0)
        self.assertEqual(self.calls(), [])

    def test_force_overrides_image_checks(self) -> None:
        self.add_vol("boot_b", b"\xff" * (3 * EB), ebs=8)
        r = self.run_ota("set-default", "b", "--force")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertEqual(self.calls(), ["set b"])


if __name__ == "__main__":
    unittest.main()
