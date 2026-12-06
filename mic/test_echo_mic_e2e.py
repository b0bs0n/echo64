#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""
End-to-end integration test for echo-micd (with in-process FlushLock v2) + echo-mic-ctl
+ SCM_RIGHTS dual-ring subscriptions + privacy mute/hush + model hot-swap/err.
"""
from __future__ import annotations

import array
import mmap
import os
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

MIC_DIR = Path(__file__).resolve().parent
MICD = MIC_DIR / "echo-micd"
MICCTL = MIC_DIR / "echo-mic-ctl"

MSG_MAGIC = 0x47534D45
MSG_REPLY = 1
MSG_SUB_RING = 2
RING_RAW = 1
RING_CLEAN = 2


def sub_ring(run_dir: Path, kind: int):
    sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    sock.connect(str(run_dir / "ctl.sock"))
    req = struct.pack("<IHHIIII", MSG_MAGIC, MSG_SUB_RING, 0, 8, 1, kind, 0)
    sock.sendall(req)
    msg, ancdata, flags, _ = sock.recvmsg(32, socket.CMSG_SPACE(8))
    assert len(msg) == 32, f"bad reply len {len(msg)}"
    magic, mtype, _, plen, _ = struct.unpack("<IHHII", msg[:16])
    status, mgen, dgen = struct.unpack("<IIQ", msg[16:32])
    assert magic == MSG_MAGIC and mtype == MSG_REPLY and status == 0, (magic, mtype, status)
    fds = array.array("i")
    for cmsg_level, cmsg_type, cmsg_data in ancdata:
        if cmsg_level == socket.SOL_SOCKET and cmsg_type == socket.SCM_RIGHTS:
            fds.frombytes(cmsg_data[: len(cmsg_data) - (len(cmsg_data) % fds.itemsize)])
    assert len(fds) == 2, f"expected 2 fds, got {len(fds)}"
    return sock, fds[0], fds[1], dgen


def read_ring_header(mm: mmap.mmap):
    vals = struct.unpack_from("<IIIIIIIIIIQ", mm, 0)
    latest = struct.unpack_from("<Q", mm, 64)[0]
    return {
        "magic": vals[0], "version": vals[1], "kind": vals[2], "format": vals[3],
        "rate": vals[4], "channels": vals[5], "frame_bytes": vals[6],
        "block_frames": vals[7], "slot_count": vals[8], "slot_stride": vals[9],
        "daemon_gen": vals[10], "latest_block": latest,
    }


def read_slot(mm: mmap.mmap, hdr: dict, block_id: int):
    idx = block_id & (hdr["slot_count"] - 1)
    off = 128 + idx * hdr["slot_stride"]
    sh = struct.unpack_from("<QQQQIIIIfffI", mm, off)
    pcm_bytes = hdr["block_frames"] * hdr["frame_bytes"]
    pcm = mm[off + 64 : off + 64 + pcm_bytes]
    return {
        "seq_begin": sh[0], "seq_end": sh[1], "block_id": sh[2], "frame_start": sh[3],
        "frames": sh[4], "flags": sh[5], "wake_seq": sh[6], "model_gen": sh[7],
        "score": sh[8], "doa_deg": sh[9], "gain_db": sh[10], "pcm": pcm,
    }


def ctl(run_dir: Path, *args: str) -> str:
    res = subprocess.run(
        [str(MICCTL), "--run-dir", str(run_dir), *args],
        check=True, capture_output=True, text=True,
    )
    return res.stdout


def main() -> int:
    with tempfile.TemporaryDirectory(prefix="echo_mic_e2e_") as td:
        tmp = Path(td)
        run_dir = tmp / "run"
        bad_model = tmp / "invalid.tflite"
        bad_model.write_bytes(b"NOT_A_VALID_TFLITE_MODEL_PAYLOAD")

        daemon = subprocess.Popen(
            [
                str(MICD),
                "--run-dir", str(run_dir),
                "--board", "cannoli",
                "--mock-rate", "96000",
                "--mock-fast",
                "--start-muted",
                "--allow-unprivileged-ctl",
            ],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        try:
            for _ in range(150):
                if (run_dir / "ctl.sock").exists():
                    break
                time.sleep(0.02)
            assert (run_dir / "ctl.sock").exists(), "ctl.sock did not appear"

            # 1. Verify --start-muted closes boot disclosure window
            st0 = ctl(run_dir, "status")
            assert "alive=1 running=1" in st0 and "soft_muted=1" in st0, st0
            assert "raw=96000Hz/5ch clean=16000Hz" in st0, st0

            # 2. Subscribe to raw and clean rings via SCM_RIGHTS
            rsock, rnot, rfd, rgen = sub_ring(run_dir, RING_RAW)
            csock, cnot, cfd, cgen = sub_ring(run_dir, RING_CLEAN)
            assert rgen == cgen and rgen >= 1
            rmm = mmap.mmap(rfd, 0, access=mmap.ACCESS_READ)
            cmm = mmap.mmap(cfd, 0, access=mmap.ACCESS_READ)

            time.sleep(0.06)
            rh = read_ring_header(rmm)
            ch = read_ring_header(cmm)
            assert rh["latest_block"] >= 2 and ch["latest_block"] >= 2
            rslot = read_slot(rmm, rh, rh["latest_block"] - 1)
            cslot = read_slot(cmm, ch, ch["latest_block"] - 1)
            assert (rslot["flags"] & 1) != 0 and (cslot["flags"] & 1) != 0
            assert rslot["pcm"] == b"\x00" * len(rslot["pcm"]), "raw leaked while muted"
            assert cslot["pcm"] == b"\x00" * len(cslot["pcm"]), "clean leaked while muted"

            # 3. Unmute, verify in-process FlushLock produces non-zero audio & telemetry
            unmute_blk = ch["latest_block"]
            ctl(run_dir, "mute", "0")
            ctl(run_dir, "gain", "24")
            time.sleep(0.15)
            st1 = ctl(run_dir, "status")
            assert "soft_muted=0" in st1 and "gain_hw=24dB" in st1, st1

            ch = read_ring_header(cmm)
            peak = 0
            start_b = max(unmute_blk, ch["latest_block"] - (ch["slot_count"] - 4))
            for b in range(start_b, ch["latest_block"]):
                sl = read_slot(cmm, ch, b)
                if (sl["flags"] & 1) == 0:
                    s = struct.unpack("<320h", sl["pcm"])
                    peak = max(peak, max(abs(x) for x in s))
            assert peak > 100, f"expected non-zero FlushLock output after unmute, got peak={peak}"

            # 4. Verify invalid .tflite cleanly tracks err_gen across consecutive loads (Bug 3)
            load_bad1 = ctl(run_dir, "load", str(bad_model), "--window", "8", "--threshold", "0.85")
            assert "model_gen=1" in load_bad1, load_bad1
            time.sleep(0.08)
            st_bad1 = ctl(run_dir, "status")
            assert "model_gen=1 err_gen=1" in st_bad1, st_bad1

            load_bad2 = ctl(run_dir, "load", str(bad_model), "--window", "8", "--threshold", "0.85")
            assert "model_gen=2" in load_bad2, load_bad2
            time.sleep(0.08)
            st_bad2 = ctl(run_dir, "status")
            assert "model_gen=2 err_gen=2" in st_bad2, st_bad2

            # 5. Optional real .tflite rapid consecutive hot-loads (Bug 2 owned buffer regression)
            real_model = os.environ.get("ECHO_WAKE_MODEL", "")
            if real_model and Path(real_model).is_file():
                load_ok1 = ctl(run_dir, "load", real_model, "--window", "8", "--threshold", "0.85")
                assert "model_gen=3" in load_ok1, load_ok1
                load_ok2 = ctl(run_dir, "load", real_model, "--window", "6", "--threshold", "0.80")
                assert "model_gen=4" in load_ok2, load_ok2
                load_ok3 = ctl(run_dir, "load", real_model, "--window", "8", "--threshold", "0.85")
                assert "model_gen=5" in load_ok3, load_ok3
                time.sleep(0.12)
                st_ok = ctl(run_dir, "status")
                assert "model_gen=5 err_gen=0" in st_ok and "wake_en=1" in st_ok, st_ok

            # 6. Verify hush is independent of persistent soft_muted
            ctl(run_dir, "hush", "1")
            time.sleep(0.06)
            st_h = ctl(run_dir, "status")
            assert "soft_muted=0 hushed=1" in st_h, st_h
            ch = read_ring_header(cmm)
            cslot = read_slot(cmm, ch, ch["latest_block"] - 1)
            assert cslot["pcm"] == b"\x00" * len(cslot["pcm"]), "clean leaked during hush"
            ctl(run_dir, "hush", "0")

            rmm.close()
            cmm.close()
            for fd in (rnot, rfd, cnot, cfd):
                os.close(fd)
            rsock.close()
            csock.close()
            print("test_echo_mic_e2e: ALL PASSED")
            return 0
        finally:
            daemon.send_signal(signal.SIGTERM)
            try:
                daemon.wait(timeout=3)
            except subprocess.TimeoutExpired:
                daemon.kill()
                daemon.wait()


if __name__ == "__main__":
    sys.exit(main())
