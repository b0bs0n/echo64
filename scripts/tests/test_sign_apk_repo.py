#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""sign-apk-repo.py stream splitting, .SIGN stripping, and pre-sign package verification."""
from __future__ import annotations

import contextlib
import gzip
import importlib.util
import io
import tarfile
import tempfile
import unittest
from pathlib import Path
from unittest import mock

SCRIPTS = Path(__file__).resolve().parents[1]
_spec = importlib.util.spec_from_file_location("sign_apk_repo", SCRIPTS / "sign-apk-repo.py")
assert _spec is not None and _spec.loader is not None
sign = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(sign)


def tar_gz(files: dict[str, bytes]) -> bytes:
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode="w") as tf:
        for name, data in files.items():
            info = tarfile.TarInfo(name)
            info.size = len(data)
            tf.addfile(info, io.BytesIO(data))
    return gzip.compress(buf.getvalue(), mtime=0)


SIG = tar_gz({".SIGN.RSA.old.rsa.pub": b"sig"})
CTRL = tar_gz({".PKGINFO": b"pkgname = x\n"})


class TestApkStreams(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.dir = Path(self.tmp.name)
        quiet = contextlib.redirect_stdout(io.StringIO())
        quiet.__enter__()
        self.addCleanup(quiet.__exit__, None, None, None)

    def apk(self, name: str, *streams: bytes) -> Path:
        p = self.dir / name
        p.write_bytes(b"".join(streams))
        return p

    def test_with_and_without_sign_stream(self) -> None:
        data = tar_gz({"usr/bin/x": b"x"})
        for streams in ((CTRL, data), (SIG, CTRL, data)):
            (cg, ct), (dg, _) = sign.apk_streams(self.apk("a.apk", *streams))
            self.assertEqual((cg, dg), (CTRL, data))
            with tarfile.open(fileobj=io.BytesIO(ct)) as tf:
                self.assertEqual(tf.getnames(), [".PKGINFO"])

    def test_rejects_malformed(self) -> None:
        data = tar_gz({"x": b"x"})
        for streams in ((CTRL,), (SIG, CTRL), (CTRL, data, data), (CTRL, data, b"junk"), (b"ADB.",)):
            with self.subTest(n=len(streams)), self.assertRaises(ValueError):
                sign.apk_streams(self.apk("bad.apk", *streams))

    def test_resign_replaces_old_signature(self) -> None:
        data = tar_gz({"usr/bin/x": b"x"})
        apk = self.apk("x-1.0-r0.apk", SIG, CTRL, data)
        new_sig = tar_gz({".SIGN.RSA.new.rsa.pub": b"new"})

        def fake_abuild_sign(cmd: list[str]) -> None:
            ctrl = Path(cmd[-1])
            ctrl.write_bytes(new_sig + ctrl.read_bytes())

        with mock.patch.object(sign.subprocess, "check_call", side_effect=fake_abuild_sign):
            sign.resign_apk(apk, "key", "new.rsa.pub")
        self.assertEqual(apk.read_bytes(), new_sig + CTRL + data)

    def test_verify_keys_apk(self) -> None:
        keys = self.dir / "keys"
        keys.mkdir()
        (keys / "k.rsa.pub").write_bytes(b"PUB")
        good = self.apk(
            "echo64-keys-1-r0.apk",
            SIG,
            CTRL,
            tar_gz({"etc/apk/keys/k.rsa.pub": b"PUB", "etc/apk/repositories.d/echo64.list": b"https://example/apk\n"}),
        )
        sign.verify_echo64_keys_apk([good], keys)

        good.write_bytes(
            SIG + CTRL + tar_gz({"etc/apk/keys/k.rsa.pub": b"PUB", "usr/sbin/backdoor": b"x"})
        )
        with self.assertRaisesRegex(ValueError, "unexpected entry"):
            sign.verify_echo64_keys_apk([good], keys)

        good.write_bytes(SIG + CTRL + tar_gz({"etc/apk/keys/k.rsa.pub": b"EVIL"}))
        with self.assertRaises(ValueError):
            sign.verify_echo64_keys_apk([good], keys)

        good.write_bytes(tar_gz({".post-install": b"#!/bin/sh"}) + tar_gz({"etc/apk/keys/k.rsa.pub": b"PUB"}))
        with self.assertRaisesRegex(ValueError, "install script"):
            sign.verify_echo64_keys_apk([good], keys)

    def test_verify_boot_apks(self) -> None:
        apks = []
        for board in ("cannoli", "churro"):
            (self.dir / f"{board}-618-boot-a.itb").write_bytes(board.encode())
            apks.append(self.apk(f"echo64-boot-{board}-1-r0.apk", CTRL, tar_gz({"usr/share/echo64/boot.itb": board.encode()})))
        (self.dir / "crown-618-boot.img").write_bytes(b"crown")
        (self.dir / "crown-618-modules.tar.gz").write_bytes(
            tar_gz({"lib/modules/6.18.56/extra/btmtksdio.ko": b"kmod"})
        )
        apks.append(self.apk("echo64-boot-crown-1-r0.apk", CTRL, tar_gz({"usr/share/echo64/boot.img": b"crown"})))
        apks.append(
            self.apk(
                "echo64-modules-crown-1-r0.apk",
                CTRL,
                tar_gz({"lib/modules/6.18.56/extra/btmtksdio.ko": b"kmod"}),
            )
        )
        sign.verify_echo64_boot_apks(apks, self.dir)

        apks[1].write_bytes(CTRL + tar_gz({"usr/share/echo64/boot.itb": b"churro", "etc/x": b""}))
        with self.assertRaisesRegex(ValueError, "unexpected entry"):
            sign.verify_echo64_boot_apks(apks, self.dir)

        apks[1].write_bytes(CTRL + tar_gz({"usr/share/echo64/boot.itb": b"churro"}))
        apks[3].write_bytes(CTRL + tar_gz({"lib/modules/6.18.56/extra/btmtksdio.ko": b"tampered"}))
        with self.assertRaisesRegex(ValueError, "do not match"):
            sign.verify_echo64_boot_apks(apks, self.dir)

        apks[3].write_bytes(CTRL + tar_gz({"lib/modules/../../etc/evil.ko": b"kmod"}))
        with self.assertRaisesRegex(ValueError, "unsafe tar path"):
            sign.verify_echo64_boot_apks(apks, self.dir)


if __name__ == "__main__":
    unittest.main()
