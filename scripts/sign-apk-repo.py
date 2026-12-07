#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Re-sign Alpine v2 .apk packages and regenerate a signed APKINDEX.tar.gz.

Designed to run in an isolated signing step/job that executes zero third-party
build code. For each .apk in <repo_dir>/<arch>/:
  1. Splits concatenated gzip streams ([optional .SIGN.*][control.tar.gz][data.tar.gz]).
  2. Strips any ephemeral .SIGN.* header from the build step.
  3. Signs ONLY control.tar.gz with `abuild-sign -k <privkey> -p <pubkey_name>`.
  4. Writes signed_control + data_gz atomically.
  5. Rebuilds and signs APKINDEX.tar.gz with the same key.
"""
from __future__ import annotations

import argparse
import glob
import io
import os
import subprocess
import tarfile
import tempfile
import zlib
from pathlib import Path


def split_gzip_streams(data: bytes) -> list[tuple[bytes, bytes]]:
    if data.startswith(b"ADB"):
        raise ValueError("APK v3 ADB format is not supported; expected gzip-concatenated APK v2 archive")
    streams: list[tuple[bytes, bytes]] = []
    buf = data
    while buf:
        if len(buf) < 2 or buf[:2] != b"\x1f\x8b":
            raise ValueError(f"unexpected non-gzip trailing bytes ({len(buf)} B) in APK archive")
        decomp = zlib.decompressobj(16 + zlib.MAX_WBITS)
        raw = decomp.decompress(buf)
        raw += decomp.flush()
        if not decomp.eof:
            raise ValueError("truncated gzip member in APK archive")
        consumed = len(buf) - len(decomp.unused_data)
        if consumed <= 0:
            raise ValueError("failed to advance through gzip stream")
        streams.append((buf[:consumed], raw))
        buf = decomp.unused_data
    return streams


def resign_apk(apk_path: Path, privkey: str, pubkey_name: str) -> None:
    data = apk_path.read_bytes()
    streams = split_gzip_streams(data)
    if len(streams) < 2:
        raise ValueError(f"{apk_path}: expected at least 2 gzip streams, got {len(streams)}")

    with tarfile.open(fileobj=io.BytesIO(streams[0][1]), mode="r:") as tf:
        names = tf.getnames()
    if len(names) == 1 and names[0].startswith(".SIGN."):
        streams = streams[1:]

    if len(streams) != 2:
        raise ValueError(f"{apk_path}: expected control+data streams, got {len(streams)}")

    ctrl_gz, data_gz = streams[0][0], streams[1][0]
    fd, tmp_ctrl = tempfile.mkstemp(prefix="apk-ctrl-", suffix=".tar.gz")
    try:
        with os.fdopen(fd, "wb") as f:
            f.write(ctrl_gz)
        subprocess.check_call(
            ["abuild-sign", "-q", "-k", privkey, "-p", pubkey_name, tmp_ctrl]
        )
        signed_ctrl = Path(tmp_ctrl).read_bytes()
    finally:
        if os.path.exists(tmp_ctrl):
            os.unlink(tmp_ctrl)

    tmp_out = apk_path.with_suffix(".apk.tmp")
    tmp_out.write_bytes(signed_ctrl + data_gz)
    tmp_out.replace(apk_path)


def _reject_apk_scripts(apk_path: Path, ctrl_tar_bytes: bytes) -> None:
    forbidden = {
        ".pre-install", ".post-install", ".pre-upgrade",
        ".post-upgrade", ".pre-deinstall", ".post-deinstall", ".trigger",
    }
    with tarfile.open(fileobj=io.BytesIO(ctrl_tar_bytes), mode="r:") as tf:
        for name in tf.getnames():
            norm = name.removeprefix("./")
            if norm in forbidden:
                raise ValueError(f"{apk_path}: unexpected install script/trigger in control stream: {norm}")


def verify_echo64_keys_apk(apks: list[Path], expected_keys_dir: Path) -> None:
    expected: dict[str, bytes] = {}
    for p in sorted(expected_keys_dir.glob("*.pub")):
        if p.is_file():
            expected[p.name] = p.read_bytes()
    if not expected:
        raise ValueError(f"no *.pub keys found in {expected_keys_dir}")

    key_apks = [p for p in apks if p.name.startswith("echo64-keys-")]
    if len(key_apks) != 1:
        raise ValueError(f"expected exactly 1 echo64-keys-*.apk, found {len(key_apks)}: {key_apks}")

    streams = split_gzip_streams(key_apks[0].read_bytes())
    if len(streams) < 2:
        raise ValueError(f"{key_apks[0]}: expected at least 2 gzip streams")
    with tarfile.open(fileobj=io.BytesIO(streams[0][1]), mode="r:") as tf:
        names = tf.getnames()
    if len(names) == 1 and names[0].startswith(".SIGN."):
        streams = streams[1:]
    if len(streams) != 2:
        raise ValueError(f"{key_apks[0]}: expected control+data streams, got {len(streams)}")
    _reject_apk_scripts(key_apks[0], streams[0][1])

    packaged: dict[str, bytes] = {}
    with tarfile.open(fileobj=io.BytesIO(streams[1][1]), mode="r:") as tf:
        for member in tf.getmembers():
            norm = member.name.removeprefix("./")
            if not norm.startswith("etc/apk/keys/"):
                continue
            if member.isdir():
                continue
            if not member.isfile():
                raise ValueError(f"{key_apks[0]}: non-regular entry under etc/apk/keys/: {norm}")
            fname = norm[len("etc/apk/keys/"):]
            if "/" in fname or not fname:
                raise ValueError(f"{key_apks[0]}: unexpected path under etc/apk/keys/: {norm}")
            fobj = tf.extractfile(member)
            assert fobj is not None
            packaged[fname] = fobj.read()

    if packaged != expected:
        raise ValueError(
            f"{key_apks[0]}: packaged etc/apk/keys/ ({sorted(packaged)}) "
            f"does not match {expected_keys_dir} ({sorted(expected)}) byte-for-byte!"
        )
    print(f"[sign] Verified {key_apks[0].name} embeds exact keys: {', '.join(sorted(packaged))}")


def verify_echo64_boot_apks(apks: list[Path], expected_boot_dir: Path) -> None:
    for board in ("cannoli", "churro"):
        expected_fit = expected_boot_dir / f"{board}-612-boot-a.itb"
        if not expected_fit.is_file():
            raise ValueError(f"expected boot FIT missing: {expected_fit}")
        expected_bytes = expected_fit.read_bytes()

        prefix = f"echo64-boot-{board}-"
        boot_apks = [p for p in apks if p.name.startswith(prefix)]
        if len(boot_apks) != 1:
            raise ValueError(f"expected exactly 1 {prefix}*.apk, found {len(boot_apks)}: {boot_apks}")

        streams = split_gzip_streams(boot_apks[0].read_bytes())
        if len(streams) < 2:
            raise ValueError(f"{boot_apks[0]}: expected at least 2 gzip streams")
        with tarfile.open(fileobj=io.BytesIO(streams[0][1]), mode="r:") as tf:
            names = tf.getnames()
        if len(names) == 1 and names[0].startswith(".SIGN."):
            streams = streams[1:]
        if len(streams) != 2:
            raise ValueError(f"{boot_apks[0]}: expected control+data streams, got {len(streams)}")
        _reject_apk_scripts(boot_apks[0], streams[0][1])

        packaged_fit: bytes | None = None
        with tarfile.open(fileobj=io.BytesIO(streams[1][1]), mode="r:") as tf:
            for member in tf.getmembers():
                norm = member.name.removeprefix("./")
                if member.isdir():
                    continue
                if norm == "usr/share/echo64/boot.itb" and member.isfile():
                    fobj = tf.extractfile(member)
                    assert fobj is not None
                    packaged_fit = fobj.read()
                else:
                    raise ValueError(f"{boot_apks[0]}: unexpected entry in boot apk: {norm}")

        if packaged_fit != expected_bytes:
            raise ValueError(
                f"{boot_apks[0]}: usr/share/echo64/boot.itb does not match {expected_fit} byte-for-byte!"
            )
        print(f"[sign] Verified {boot_apks[0].name} matches {expected_fit.name} ({len(expected_bytes)} B)")


def main() -> int:
    ap = argparse.ArgumentParser(description="Re-sign .apk packages and APKINDEX.tar.gz.")
    ap.add_argument("--repo-dir", required=True, help="Path to <repo>/<arch> directory containing *.apk")
    ap.add_argument("--privkey", required=True, help="Path to RSA private signing key")
    ap.add_argument("--pubkey-name", required=True, help="Public key basename under /etc/apk/keys/ (e.g. echo64-2026.rsa.pub)")
    ap.add_argument("--arch", default="aarch64", help="Target Alpine arch (default: aarch64)")
    ap.add_argument("--verify-keys-dir", default="", help="Optional dir of committed *.pub keys that echo64-keys-*.apk must match byte-for-byte before signing")
    ap.add_argument("--verify-boot-dir", default="", help="Optional dir containing <board>-612-boot-a.itb that echo64-boot-<board>-*.apk must match byte-for-byte before signing")
    args = ap.parse_args()

    repo_dir = Path(args.repo_dir)
    apks = sorted(Path(p) for p in glob.glob(str(repo_dir / "*.apk")))
    if not apks:
        raise SystemExit(f"ERROR: no .apk files found in {repo_dir}")

    if args.verify_keys_dir:
        verify_echo64_keys_apk(apks, Path(args.verify_keys_dir))
    if args.verify_boot_dir:
        verify_echo64_boot_apks(apks, Path(args.verify_boot_dir))

    for apk in apks:
        resign_apk(apk, args.privkey, args.pubkey_name)
        print(f"[sign] Signed {apk.name}")

    index_path = repo_dir / "APKINDEX.tar.gz"
    with tempfile.TemporaryDirectory(prefix="apk-index-keys-") as tmp_keys:
        pubkey_path = Path(tmp_keys) / args.pubkey_name
        subprocess.check_call(
            ["openssl", "rsa", "-in", args.privkey, "-pubout", "-out", str(pubkey_path)],
            stderr=subprocess.DEVNULL,
        )
        subprocess.check_call(
            [
                "apk", "index",
                "--keys-dir", tmp_keys,
                "--rewrite-arch", args.arch,
                "-o", str(index_path),
                *(str(p) for p in apks),
            ]
        )
    subprocess.check_call(
        ["abuild-sign", "-k", args.privkey, "-p", args.pubkey_name, str(index_path)]
    )
    print(f"[sign] Indexed and signed {index_path} ({len(apks)} packages, key={args.pubkey_name})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
