#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""
End-to-end integration test for echo-micd (with in-process FlushLock v2) + echo-mic-ctl
+ SCM_RIGHTS dual-ring subscriptions + privacy mute/hush + model hot-swap/err.
"""
from __future__ import annotations

import array
import json
import mmap
import os
import queue
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

MIC_DIR = Path(__file__).resolve().parent
MICD = MIC_DIR / "echo-micd"
MICCTL = MIC_DIR / "echo-mic-ctl"

ABI_VERSION = 2

MSG_MAGIC = 0x47534D45
MSG_REPLY = 1
MSG_SUB_RING = 2
MSG_SET_CTL = 3
MSG_FORCE_LOCK = 4
MSG_LOAD_MODEL = 5
MSG_UNLOAD_MODEL = 6
MSG_SET_SLOT_CTL = 7
ERR_INVAL = 1
RING_RAW = 1
RING_CLEAN = 2

STATE_MAGIC = 0x54534D45
RING_MAGIC = 0x47524D45
ST_RUNNING = 1 << 0
ST_HW_MUTED = 1 << 1
ST_SOFT_MUTED = 1 << 2
ST_HUSHED = 1 << 3
CLN_FIRED = 1 << 2
CLN_LOCKED = 1 << 3
CLN_HAS_DOA = 1 << 6
STATE_FMT = "<IIIIQQiIIIIIffQfIffIII3I4I4I4f8I"
assert struct.calcsize(STATE_FMT) == 192
SLOT_FMT = "<QQQQIIIIfffI"
assert struct.calcsize(SLOT_FMT) == 64


def rpc(run_dir: Path, mtype: int, payload: bytes = b"") -> int:
    """One framed request on a fresh connection; returns the reply status."""
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as sock:
        sock.settimeout(2.0)
        sock.connect(str(run_dir / "ctl.sock"))
        sock.sendall(struct.pack("<IHHII", MSG_MAGIC, mtype, 0, len(payload), 1) + payload)
        rep = b""
        while len(rep) < 32:
            chunk = sock.recv(32 - len(rep))
            assert chunk, "daemon closed the connection"
            rep += chunk
    magic, rtype, _, plen, _ = struct.unpack("<IHHII", rep[:16])
    assert magic == MSG_MAGIC and rtype == MSG_REPLY and plen == 16, (magic, rtype, plen)
    return struct.unpack("<I", rep[16:20])[0]


class LineReader:
    """Collects a subprocess's stdout lines on a thread so reads can time out."""

    def __init__(self, proc: subprocess.Popen):
        self.q: queue.Queue = queue.Queue()
        threading.Thread(target=self._run, args=(proc,), daemon=True).start()

    def _run(self, proc: subprocess.Popen) -> None:
        for line in proc.stdout:
            self.q.put(line)

    def next_event(self, timeout: float = 3.0) -> dict:
        return json.loads(self.q.get(timeout=timeout))

    def wait_for(self, pred, timeout: float = 3.0) -> dict:
        deadline = time.monotonic() + timeout
        while True:
            ev = self.next_event(max(0.05, deadline - time.monotonic()))
            if pred(ev):
                return ev


def start_watch(run_dir: Path) -> tuple[subprocess.Popen, LineReader]:
    proc = subprocess.Popen(
        [str(MICCTL), "--run-dir", str(run_dir), "watch"],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
    )
    return proc, LineReader(proc)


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


def start_daemon(run_dir: Path, *extra: str) -> subprocess.Popen:
    daemon = subprocess.Popen(
        [
            str(MICD),
            "--run-dir", str(run_dir),
            "--board", "cannoli",
            "--mock-rate", "96000",
            "--allow-unprivileged-ctl",
            *extra,
        ],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    for _ in range(150):
        if (run_dir / "ctl.sock").exists():
            break
        time.sleep(0.02)
    if not (run_dir / "ctl.sock").exists():
        stop_daemon(daemon)
        raise AssertionError("ctl.sock did not appear")
    return daemon


def stop_daemon(daemon: subprocess.Popen) -> None:
    daemon.send_signal(signal.SIGTERM)
    try:
        daemon.wait(timeout=3)
    except subprocess.TimeoutExpired:
        daemon.kill()
        daemon.wait()


def status_field(st: str, key: str) -> str:
    for tok in st.split():
        if tok.startswith(key + "="):
            return tok.split("=", 1)[1]
    raise AssertionError(f"{key} missing from status: {st}")


def wait_status(run_dir: Path, pred, timeout: float = 5.0) -> str:
    deadline = time.monotonic() + timeout
    st = ""
    while True:
        st = ctl(run_dir, "status")
        if pred(st):
            return st
        if time.monotonic() >= deadline:
            raise AssertionError(f"status condition timed out after {timeout}s:\n{st}")
        time.sleep(0.03)


def test_hush_then_mute_scrubs_raw(tmp: Path) -> None:
    """Mute engaged while already hushed must still scrub pre-hush raw.ring history."""
    run_dir = tmp / "run_scrub"
    # Real-time 20 ms pacing: 32 raw slots hold 640 ms, so pre-hush blocks survive the hush.
    daemon = start_daemon(run_dir)
    try:
        rsock, rnot, rfd, _ = sub_ring(run_dir, RING_RAW)
        rmm = mmap.mmap(rfd, 0, access=mmap.ACCESS_READ)
        try:
            time.sleep(0.40)
            rh = read_ring_header(rmm)
            assert rh["latest_block"] >= 8, rh
            live = [read_slot(rmm, rh, b) for b in range(rh["latest_block"] - 4, rh["latest_block"])]
            assert any(s["pcm"] != b"\x00" * len(s["pcm"]) for s in live), "mock raw audio is silent"

            ctl(run_dir, "hush", "1")
            time.sleep(0.10)
            ctl(run_dir, "mute", "1")
            time.sleep(0.10)

            rh = read_ring_header(rmm)
            for idx in range(rh["slot_count"]):
                off = 128 + idx * rh["slot_stride"]
                seq_begin = struct.unpack_from("<Q", rmm, off)[0]
                if seq_begin in (0, 0xFFFFFFFFFFFFFFFF):
                    continue
                pcm_bytes = rh["block_frames"] * rh["frame_bytes"]
                pcm = rmm[off + 64 : off + 64 + pcm_bytes]
                assert pcm == b"\x00" * pcm_bytes, (
                    f"raw.ring slot {idx} (seq_begin={seq_begin}) still holds pre-hush audio after mute")
        finally:
            rmm.close()
            for fd in (rnot, rfd):
                os.close(fd)
            rsock.close()
    finally:
        stop_daemon(daemon)


def test_gain_threshold_clamp(tmp: Path) -> None:
    """CLI and control RPC gain/threshold are clamped so hw, state, and FlushLock agree."""
    cases = [
        (["--gain", "-5", "--threshold", "5.0"], "0dB", "0.990,0.000,0.000,0.000"),
        (["--gain", "99", "--threshold", "0.001"], "59dB", "0.010,0.000,0.000,0.000"),
    ]
    for i, (args, want_gain, want_ths) in enumerate(cases):
        run_dir = tmp / f"run_clamp{i}"
        daemon = start_daemon(run_dir, "--mock-fast", *args)
        try:
            st = ctl(run_dir, "status")
            assert status_field(st, "gain_hw") == want_gain, st
            assert status_field(st, "slot_ths") == want_ths, st
        finally:
            stop_daemon(daemon)

    run_dir = tmp / "run_clamp_ctl"
    daemon = start_daemon(run_dir, "--mock-fast")
    try:
        st = ctl(run_dir, "status")
        assert status_field(st, "gain_hw") == "20dB", st
        assert status_field(st, "slot_ths") == "0.000,0.000,0.000,0.000", st
        ctl(run_dir, "gain", "99")
        ctl(run_dir, "threshold", "5.0")
        time.sleep(0.05)
        st = ctl(run_dir, "status")
        assert status_field(st, "gain_hw") == "59dB", st
        assert status_field(st, "slot_ths") == "0.990,0.000,0.000,0.000", st
        ctl(run_dir, "gain", "-7")
        ctl(run_dir, "threshold", "nan")
        time.sleep(0.05)
        st = ctl(run_dir, "status")
        assert status_field(st, "gain_hw") == "0dB", st
        assert status_field(st, "slot_ths") == "0.000,0.000,0.000,0.000", st
    finally:
        stop_daemon(daemon)


def test_set_ctl_cannot_forge_hw_mute(tmp: Path) -> None:
    """SET_CTL with every mask/value bit set applies client controls but never hardware mute."""
    run_dir = tmp / "run_forge"
    daemon = start_daemon(run_dir, "--mock-fast")
    try:
        req = struct.pack("<IIiI", 0xFFFFFFFF, 0xFFFFFFFF, 30, 0)
        assert rpc(run_dir, MSG_SET_CTL, req) == 0
        time.sleep(0.05)
        st = ctl(run_dir, "status")
        assert status_field(st, "hw_muted") == "0", st
        assert status_field(st, "soft_muted") == "1" and status_field(st, "hushed") == "1", st
        assert status_field(st, "gain_hw") == "30dB", st

        # Non-zero reserved word must be rejected explicitly.
        assert rpc(run_dir, MSG_SET_CTL, struct.pack("<IIiI", 0, 0, 20, 1)) == ERR_INVAL

        # Clearing every bit must not report (or latch) hardware mute either.
        assert rpc(run_dir, MSG_SET_CTL, struct.pack("<IIiI", 0xFFFFFFFF, 0, 20, 0)) == 0
        time.sleep(0.05)
        st = ctl(run_dir, "status")
        assert status_field(st, "hw_muted") == "0" and status_field(st, "soft_muted") == "0", st

        # Unknown message type returns ERR_INVAL.
        assert rpc(run_dir, 99) == ERR_INVAL
    finally:
        stop_daemon(daemon)


def test_watch_daemon_state(tmp: Path) -> None:
    """echo-mic-ctl watch reports state flag transitions from a live daemon and exits with it."""
    run_dir = tmp / "run_watch"
    daemon = start_daemon(run_dir, "--mock-fast")
    watch, lines = start_watch(run_dir)
    try:
        first = lines.wait_for(lambda e: e["event"] == "state")
        assert int(first["flags"], 16) & ST_RUNNING, first
        assert not int(first["flags"], 16) & ST_HUSHED, first

        ctl(run_dir, "hush", "1")
        lines.wait_for(lambda e: e["event"] == "state" and int(e["flags"], 16) & ST_HUSHED)
        ctl(run_dir, "mute", "1")
        lines.wait_for(lambda e: e["event"] == "state" and int(e["flags"], 16) & ST_SOFT_MUTED)
        ctl(run_dir, "hush", "0")
        ctl(run_dir, "mute", "0")
        ev = lines.wait_for(lambda e: e["event"] == "state" and
                            not int(e["flags"], 16) & (ST_HUSHED | ST_SOFT_MUTED))
        assert not int(ev["flags"], 16) & ST_HW_MUTED, ev
    finally:
        stop_daemon(daemon)
    try:
        assert watch.wait(timeout=3) == 0, "watch did not exit cleanly after the daemon stopped"
    except subprocess.TimeoutExpired:
        watch.kill()
        raise AssertionError("watch kept running after the daemon stopped")


class FakeDaemon:
    """Minimal ctl.sock + state page + clean.ring so watch sees scripted wake/heading blocks."""

    SLOTS = 8
    BLOCK = 320
    STRIDE = 704  # align64(64 + 320 * 2)

    def __init__(self, run_dir: Path):
        run_dir.mkdir()
        self.state_vals = [
            # Cache line 0 (13 fields)
            STATE_MAGIC, ABI_VERSION, 2, ST_RUNNING, 1, 0, 20, 0, 1, 96000, 5, 16000, 0.0, 0.0,
            # Cache line 1 (15 fields)
            0, 0.0, 0, 0.0, 0.0, 0, 0, 0x0F00, 0, 0, 0, 0, 0, 0, 0,
            # Cache line 2 (16 fields)
            0, 0, 0, 0, 0.0, 0.0, 0.0, 0.0, 0, 0, 0, 0, 0, 0, 0, 0,
        ]
        (run_dir / "state").write_bytes(struct.pack(STATE_FMT, *self.state_vals))
        self.state_f = open(run_dir / "state", "r+b")
        self.state = mmap.mmap(self.state_f.fileno(), 192)

        ring_path = run_dir / "clean.ring"
        ring_path.write_bytes(b"\0" * (128 + self.STRIDE * self.SLOTS))
        self.ring_f = open(ring_path, "r+b")
        self.ring = mmap.mmap(self.ring_f.fileno(), 0)
        struct.pack_into("<IIIIIIIIIIQ", self.ring, 0, RING_MAGIC, ABI_VERSION, RING_CLEAN, 1,
                         16000, 1, 2, self.BLOCK, self.SLOTS, self.STRIDE, 1)

        self.notify_r, self.notify_w = os.pipe()
        os.set_blocking(self.notify_r, False)
        self.listener = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.listener.bind(str(run_dir / "ctl.sock"))
        self.listener.listen(1)
        self.conn = None
        self.thread = threading.Thread(target=self._serve, daemon=True)
        self.thread.start()

    def _serve(self) -> None:
        conn, _ = self.listener.accept()
        req = b""
        while len(req) < 24:
            req += conn.recv(24 - len(req))
        magic, mtype, _, plen, seq, kind = struct.unpack("<IHHIII", req[:20])
        assert (magic, mtype, plen, kind) == (MSG_MAGIC, MSG_SUB_RING, 8, RING_CLEAN)
        rep = struct.pack("<IHHIIIIQ", MSG_MAGIC, MSG_REPLY, 0, 16, seq, 0, 0, 1)
        socket.send_fds(conn, [rep], [self.notify_r, self.ring_f.fileno()])
        self.conn = conn

    def write_block(self, block_id: int, flags: int, wake_seq: int = 0, score: float = 0.0,
                    doa: float = 0.0, gain: float = 0.0, wake_slot: int = 0) -> None:
        off = 128 + (block_id % self.SLOTS) * self.STRIDE
        struct.pack_into(SLOT_FMT, self.ring, off, 2 * block_id + 1, 2 * block_id + 2, block_id,
                         block_id * self.BLOCK, self.BLOCK, flags, wake_seq, 0, score, doa, gain,
                         wake_slot)
        struct.pack_into("<Q", self.ring, 64, block_id + 1)

    def notify(self) -> None:
        os.write(self.notify_w, b"\x01")

    def set_state_flags(self, flags: int) -> None:
        seq = self.state_vals[2]
        struct.pack_into("<I", self.state, 8, seq + 1)
        struct.pack_into("<I", self.state, 12, flags)
        struct.pack_into("<I", self.state, 8, seq + 2)
        self.state_vals[2] = seq + 2

    def close(self) -> None:
        if self.conn:
            self.conn.close()
        self.listener.close()
        self.state.close()
        self.ring.close()
        self.state_f.close()
        self.ring_f.close()
        os.close(self.notify_r)
        os.close(self.notify_w)


def test_watch_wake_and_doa(tmp: Path) -> None:
    """watch emits wakes from FIRED clean.ring slots and rate-limits heading updates."""
    fake = FakeDaemon(tmp / "run_fake")
    watch, lines = start_watch(tmp / "run_fake")
    try:
        first = lines.next_event()
        assert first["event"] == "state" and first["flags"] == "0x1", first

        # Same heading within 100 ms collapses; a wake block reports itself and the 5 degree move.
        fake.write_block(0, CLN_HAS_DOA, doa=90.0, gain=3.0, score=0.1)
        fake.write_block(1, CLN_HAS_DOA, doa=90.5, gain=3.0, score=0.2)
        fake.write_block(2, CLN_FIRED | CLN_HAS_DOA | CLN_LOCKED, wake_seq=1, score=0.93,
                         doa=95.0, gain=4.0, wake_slot=0)
        fake.notify()
        assert lines.next_event() == {"event": "doa", "doa": 90.0, "locked": 0, "canceling": 0,
                                      "gain_db": 3.0, "score": 0.1}
        assert lines.next_event() == {"event": "wake", "seq": 1, "slot": 0, "frame": 960,
                                      "score": 0.93, "doa": 95.0, "locked": 1, "locked_beam": 0}
        ev = lines.next_event()
        assert ev["event"] == "doa" and ev["doa"] == 95.0 and ev["locked"] == 1, ev

        # A second wake on slot 1 several blocks later; blocks without DOA stay silent.
        fake.write_block(3, 0)
        fake.write_block(4, CLN_FIRED, wake_seq=2, score=0.8, doa=95.0, wake_slot=1)
        fake.notify()
        ev = lines.next_event()
        assert ev["event"] == "wake" and ev["seq"] == 2 and ev["slot"] == 1 and ev["frame"] == 5 * 320, ev

        fake.set_state_flags(ST_RUNNING | ST_HUSHED)
        ev = lines.next_event()
        assert ev["event"] == "state" and int(ev["flags"], 16) == ST_RUNNING | ST_HUSHED, ev
        assert lines.q.empty(), lines.q.get_nowait()
    finally:
        fake.close()
    try:
        assert watch.wait(timeout=3) == 0, "watch did not exit after ctl.sock hangup"
    except subprocess.TimeoutExpired:
        watch.kill()
        raise AssertionError("watch kept running after ctl.sock hangup")


def test_crown_board(tmp: Path) -> None:
    """crown (4-mic 16 kHz / 6-ch raw.ring) runs end-to-end with 6-ch raw + clean FlushLock output."""
    run_dir = tmp / "run_crown"
    daemon = subprocess.Popen(
        [
            str(MICD),
            "--run-dir", str(run_dir),
            "--board", "crown",
            "--mock-rate", "16000",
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
        assert (run_dir / "ctl.sock").exists(), "crown ctl.sock did not appear"

        st = ctl(run_dir, "status")
        assert "board=crown" in st and "raw=16000Hz/6ch clean=16000Hz" in st, st

        rsock, rnot, rfd, _ = sub_ring(run_dir, RING_RAW)
        csock, cnot, cfd, _ = sub_ring(run_dir, RING_CLEAN)
        rmm = mmap.mmap(rfd, 0, access=mmap.ACCESS_READ)
        cmm = mmap.mmap(cfd, 0, access=mmap.ACCESS_READ)
        try:
            time.sleep(0.06)
            rh = read_ring_header(rmm)
            ch = read_ring_header(cmm)
            assert rh["rate"] == 16000 and rh["channels"] == 6 and rh["frame_bytes"] == 24, rh
            assert rh["block_frames"] == 320 and rh["latest_block"] >= 2, rh
            assert ch["latest_block"] >= 2, ch
            rslot = read_slot(rmm, rh, rh["latest_block"] - 1)
            assert (rslot["flags"] & 1) != 0 and rslot["pcm"] == b"\x00" * (320 * 24)

            # Unmute and verify 6-ch raw (4 active mics + 2 zero refs) and clean FlushLock output.
            unmute_blk = ch["latest_block"]
            ctl(run_dir, "mute", "0")
            time.sleep(0.10)
            rh = read_ring_header(rmm)
            ch = read_ring_header(cmm)

            rslot = read_slot(rmm, rh, rh["latest_block"] - 1)
            raw_samples = struct.unpack(f"<{320 * 6}i", rslot["pcm"])
            mic_peaks = [max(abs(raw_samples[i * 6 + m]) for i in range(320)) for m in range(4)]
            ref_peaks = [max(abs(raw_samples[i * 6 + r]) for i in range(320)) for r in (4, 5)]
            assert all(p > 100000 for p in mic_peaks), mic_peaks
            assert ref_peaks == [0, 0], ref_peaks

            peak = 0
            start_b = max(unmute_blk, ch["latest_block"] - (ch["slot_count"] - 4))
            for b in range(start_b, ch["latest_block"]):
                sl = read_slot(cmm, ch, b)
                if (sl["flags"] & 1) == 0:
                    s = struct.unpack("<320h", sl["pcm"])
                    peak = max(peak, max(abs(x) for x in s))
            assert peak > 100, f"expected non-zero crown FlushLock output, got peak={peak}"

            # Re-mute scrubs 6-ch raw.ring and silences clean.ring.
            ctl(run_dir, "mute", "1")
            time.sleep(0.06)
            rh = read_ring_header(rmm)
            rslot = read_slot(rmm, rh, rh["latest_block"] - 1)
            assert (rslot["flags"] & 1) != 0 and rslot["pcm"] == b"\x00" * (320 * 24)
        finally:
            rmm.close()
            cmm.close()
            for fd in (rnot, rfd, cnot, cfd):
                os.close(fd)
            rsock.close()
            csock.close()
    finally:
        stop_daemon(daemon)


def main() -> int:
    with tempfile.TemporaryDirectory(prefix="echo_mic_e2e_") as td:
        test_hush_then_mute_scrubs_raw(Path(td))
        test_gain_threshold_clamp(Path(td))
        test_set_ctl_cannot_forge_hw_mute(Path(td))
        test_watch_daemon_state(Path(td))
        test_watch_wake_and_doa(Path(td))
        test_crown_board(Path(td))
    with tempfile.TemporaryDirectory(prefix="echo_mic_e2e_") as td:
        tmp = Path(td)
        run_dir = tmp / "run"
        bad_model = tmp / "invalid.lkww"
        bad_model.write_bytes(b"NOT_A_VALID_LKWW_MODEL_PAYLOAD")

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

            # 4. Verify invalid .lkww cleanly tracks per-slot err_gen, strict ABI v2 validation, and slot control
            load_bad1 = ctl(run_dir, "load", str(bad_model), "--slot", "0", "--threshold", "0.45")
            assert "slot=0 model_gen=1" in load_bad1, load_bad1
            st_bad1 = wait_status(
                run_dir,
                lambda s: status_field(s, "slot_gens") == "1,0,0,0" and status_field(s, "slot_errs") == "1,0,0,0",
                timeout=3.0,
            )
            assert int(status_field(st_bad1, "slots"), 16) == 0x10F00, st_bad1
            assert status_field(st_bad1, "slot_ths") == "0.000,0.000,0.000,0.000", st_bad1

            # Second invalid load into slot 2 tracks slot_errs[2] independently of slot 0
            load_bad2 = ctl(run_dir, "load", str(bad_model), "--slot", "2", "--threshold", "0.45")
            assert "slot=2 model_gen=2" in load_bad2, load_bad2
            st_bad2 = wait_status(
                run_dir,
                lambda s: status_field(s, "slot_gens") == "1,0,2,0" and status_field(s, "slot_errs") == "1,0,2,0",
                timeout=3.0,
            )
            assert int(status_field(st_bad2, "slots"), 16) == 0x50F00, st_bad2

            # Strict ABI v2 validation: non-zero reserved, empty UNLOAD_MODEL, empty SET_SLOT_CTL mask
            bad_bytes = bad_model.read_bytes()
            assert rpc(run_dir, MSG_LOAD_MODEL, struct.pack("<IfII", 0, 0.45, len(bad_bytes), 1) + bad_bytes) == ERR_INVAL
            assert rpc(run_dir, MSG_UNLOAD_MODEL, b"") == ERR_INVAL
            assert rpc(run_dir, MSG_UNLOAD_MODEL, struct.pack("<I", 4)) == ERR_INVAL
            assert rpc(run_dir, MSG_SET_SLOT_CTL, struct.pack("<IIIf", 1, 0, 0, 0.0)) == ERR_INVAL
            assert rpc(run_dir, MSG_SET_SLOT_CTL, struct.pack("<IIIf", 4, 1, 1, 0.0)) == ERR_INVAL
            assert rpc(run_dir, MSG_SET_SLOT_CTL, struct.pack("<IIIf", 1, 0x10, 1, 0.0)) == ERR_INVAL
            assert rpc(run_dir, MSG_SET_SLOT_CTL, struct.pack("<IIIf", 1, 1, 2, 0.0)) == ERR_INVAL
            assert rpc(run_dir, MSG_FORCE_LOCK, b"\x00") == ERR_INVAL

            # Toggle slot 1 enable off/on and verify slot_mask + slot_ths reflect it
            ctl(run_dir, "slot", "1", "--enable", "0", "--threshold", "0.35")
            st_s1_off = wait_status(
                run_dir, lambda s: int(status_field(s, "slots"), 16) == 0x50D00, timeout=3.0
            )
            assert status_field(st_s1_off, "slot_ths") == "0.000,0.350,0.000,0.000", st_s1_off
            ctl(run_dir, "slot", "1", "--enable", "1")
            wait_status(run_dir, lambda s: int(status_field(s, "slots"), 16) == 0x50F00, timeout=3.0)

            # Unload slot 0 clears slot 0 error/threshold while keeping slot 2 error intact
            ctl(run_dir, "threshold", "0.33")
            wait_status(run_dir, lambda s: status_field(s, "slot_ths") == "0.330,0.350,0.000,0.000", timeout=3.0)
            ctl(run_dir, "unload")
            st_u0 = wait_status(
                run_dir,
                lambda s: status_field(s, "slot_gens") == "0,0,2,0"
                and status_field(s, "slot_errs") == "0,0,2,0"
                and int(status_field(s, "slots"), 16) == 0x40F00,
                timeout=3.0,
            )
            assert status_field(st_u0, "slot_ths") == "0.000,0.350,0.000,0.000", st_u0
            ctl(run_dir, "unload", "--slot", "all")
            wait_status(
                run_dir,
                lambda s: status_field(s, "slot_gens") == "0,0,0,0"
                and status_field(s, "slot_errs") == "0,0,0,0"
                and status_field(s, "slot_ths") == "0.000,0.000,0.000,0.000"
                and int(status_field(s, "slots"), 16) == 0x00F00,
                timeout=3.0,
            )

            # 5. Optional real .lkww rapid consecutive & multi-slot hot-loads (incl. slot_gens & slot_ths)
            real_model = os.environ.get("ECHO_WAKE_MODEL", "")
            if real_model and Path(real_model).is_file():
                load_ok1 = ctl(run_dir, "load", real_model, "--slot", "0", "--threshold", "0.40")
                assert "slot=0 model_gen=3" in load_ok1, load_ok1
                load_ok2 = ctl(run_dir, "load", real_model, "--slot", "1", "--threshold", "0.35")
                assert "slot=1 model_gen=4" in load_ok2, load_ok2
                load_ok3 = ctl(run_dir, "load", real_model, "--slot", "0", "--threshold", "0.42")
                assert "slot=0 model_gen=5" in load_ok3, load_ok3
                st_ok = wait_status(
                    run_dir,
                    lambda s: status_field(s, "slot_gens") == "5,4,0,0"
                    and status_field(s, "slot_errs") == "0,0,0,0"
                    and int(status_field(s, "slots"), 16) == 0x00F03,
                    timeout=10.0,
                )
                assert "wake_en=1" in st_ok, st_ok
                assert status_field(st_ok, "slot_ths") == "0.420,0.350,0.000,0.000", st_ok
                ctl(run_dir, "unload", "--slot", "1")
                st_ok2 = wait_status(
                    run_dir, lambda s: int(status_field(s, "slots"), 16) == 0x00F01, timeout=3.0
                )
                assert status_field(st_ok2, "slot_gens") == "5,0,0,0", st_ok2
                assert status_field(st_ok2, "slot_ths") == "0.420,0.000,0.000,0.000", st_ok2
                ctl(run_dir, "unload", "--slot", "all")
                st_ok3 = wait_status(
                    run_dir, lambda s: int(status_field(s, "slots"), 16) == 0x00F00, timeout=3.0
                )
                assert status_field(st_ok3, "slot_gens") == "0,0,0,0", st_ok3
                assert status_field(st_ok3, "slot_errs") == "0,0,0,0", st_ok3
                assert status_field(st_ok3, "slot_ths") == "0.000,0.000,0.000,0.000", st_ok3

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
