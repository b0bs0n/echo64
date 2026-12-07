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
    streams: list[tuple[bytes, bytes]] = []
    buf = data
    while buf:
        decomp = zlib.decompressobj(16 + zlib.MAX_WBITS)
        raw = decomp.decompress(buf)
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


def main() -> int:
    ap = argparse.ArgumentParser(description="Re-sign .apk packages and APKINDEX.tar.gz.")
    ap.add_argument("--repo-dir", required=True, help="Path to <repo>/<arch> directory containing *.apk")
    ap.add_argument("--privkey", required=True, help="Path to RSA private signing key")
    ap.add_argument("--pubkey-name", required=True, help="Public key basename under /etc/apk/keys/ (e.g. echo64-2026.rsa.pub)")
    ap.add_argument("--arch", default="aarch64", help="Target Alpine arch (default: aarch64)")
    args = ap.parse_args()

    repo_dir = Path(args.repo_dir)
    apks = sorted(Path(p) for p in glob.glob(str(repo_dir / "*.apk")))
    if not apks:
        raise SystemExit(f"ERROR: no .apk files found in {repo_dir}")

    for apk in apks:
        resign_apk(apk, args.privkey, args.pubkey_name)
        print(f"[sign] Signed {apk.name}")

    index_path = repo_dir / "APKINDEX.tar.gz"
    subprocess.check_call(
        ["apk", "index", "--rewrite-arch", args.arch, "-o", str(index_path), *(str(p) for p in apks)]
    )
    subprocess.check_call(
        ["abuild-sign", "-k", args.privkey, "-p", args.pubkey_name, str(index_path)]
    )
    print(f"[sign] Indexed and signed {index_path} ({len(apks)} packages, key={args.pubkey_name})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
