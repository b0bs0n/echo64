#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""USB RAM-boot installer for 64-bit echo64 on Echo Dot 5th Gen (cannoli) and Echo Pop 1st Gen (churro).

Installs echo64 directly from a RAM-booted Linux 6.12 installer environment over USB — no TWRP,
no Android NDK, no stock root bundle, and no 30 MiB fastboot download limit for system_a:

  1. Optionally upload a user-supplied unlocked fastboot U-Boot (--uboot-ram) into RAM via an
     external firebreak checkout (--firebreak), or attach directly to an already-running unlocked
     fastboot (--skip-bl2) or rescue USB console (--tty).
  2. Set `/chosen/echo64,install-mode = <1>` inside the in-memory copy of `<board>-612-boot-a.itb`'s
     embedded DTB (untouched by U-Boot fdt_chosen and CONFIG_CMDLINE_FORCE) and update fdt-1 hash-1,
     then RAM-boot via `fastboot-boot-fit.py` (zero flash written yet!).
  3. Connect to the Linux USB CDC-ACM gadget console (/dev/ttyGS0, VID 0x0525), verify the live
     board compatible string and ubi0 RW state, and stream pre-flash UBI backups to --backup.
  4. Flash in strict safety order using `ubiupdatevol` with full SHA-256 readback on every volume:
       boot_a -> system_a -> (optional tee1/tee2) -> (optional Wi-Fi/SSH seed on userdata) -> uboot_a LAST
     with automatic rollback to original uboot_a on any readback mismatch.
"""
from __future__ import annotations

import argparse
import base64
import hashlib
import importlib.util
import os
import re
import shlex
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import time
from dataclasses import dataclass
from pathlib import Path

SCRIPTS_DIR = Path(__file__).resolve().parent
BOOT_LIMIT = 0xD0B000
UBOOT_SIZE = 1032192
PAYLOAD_AT = 0xCC
UNLOCK_OFF = 0x14960
UNLOCK_NEW = bytes.fromhex("20008052c0035fd6")  # mov w0, #1; ret

FDT_MAGIC = 0xD00DFEED
FDT_BEGIN_NODE = 1
FDT_END_NODE = 2
FDT_PROP = 3
FDT_NOP = 4
FDT_END = 9

GADGET_USB_IDS = {(0x0525, 0xA4A7), (0x0525, 0xA4A6)}
SHA256_RE = re.compile(r"^[0-9a-f]{64}$")
UBI_NODE_RE = re.compile(r"^ubi0_\d+$")


@dataclass(frozen=True)
class BoardSpec:
    name: str
    compatible: str
    fastboot_pid: int
    uboot_payload_len: int
    uboot_hash_at: int
    tee_size: int
    tee_sha256: str


@dataclass(frozen=True)
class UBIVolume:
    node: str
    dev: str
    name: str
    used: int
    capacity: int
    updating: bool


BOARDS = {
    "cannoli": BoardSpec(
        name="cannoli",
        compatible="amazon,cannoli",
        fastboot_pid=0x0660,
        uboot_payload_len=988520,
        uboot_hash_at=0xF16BC,
        tee_size=647168,
        tee_sha256="b3be918bb0e3dd74e5e7b436809bfd83b9667e9ce58c0081e29aa8d78e7199d6",
    ),
    "churro": BoardSpec(
        name="churro",
        compatible="amazon,churro",
        fastboot_pid=0x0690,
        uboot_payload_len=982128,
        uboot_hash_at=0xEFDC4,
        tee_size=647168,
        tee_sha256="064d2aa419f807e3b242e97be63cdd76fb0beeca4f104aa9c19db8e6777047f4",
    ),
}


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


class SimpleFDT:
    """Minimal pure-stdlib Flattened Device Tree (FDT/FIT) property reader & editor."""

    def __init__(self, data: bytes) -> None:
        if len(data) < 40:
            raise ValueError("FDT truncated")
        hdr = struct.unpack_from(">10I", data)
        if hdr[0] != FDT_MAGIC or hdr[1] > len(data):
            raise ValueError("invalid FDT magic or totalsize")
        self.data = data
        self.total, self.so, self.st, self.ss, self.sz = hdr[1], hdr[2], hdr[3], hdr[8], hdr[9]
        if self.so < 40 or self.so + self.sz > self.st or self.st + self.ss > self.total:
            raise ValueError("invalid FDT section layout")
        self.struct = data[self.so : self.so + self.sz]
        self.strings = data[self.st : self.st + self.ss]
        self.props: dict[tuple[str, str], tuple[int, int, int, int]] = {}
        self._parse()

    def _parse(self) -> None:
        i = 0
        s = self.struct
        names: list[str] = []
        while i < len(s):
            start = i
            tag = struct.unpack_from(">I", s, i)[0]
            i += 4
            if tag == FDT_BEGIN_NODE:
                end = s.index(0, i)
                names.append(s[i:end].decode("ascii", errors="replace"))
                i = (end + 4) & ~3
            elif tag == FDT_END_NODE:
                if names:
                    names.pop()
            elif tag == FDT_PROP:
                size, nameoff = struct.unpack_from(">II", s, i)
                i += 8
                end = self.strings.index(0, nameoff)
                pname = self.strings[nameoff:end].decode("ascii", errors="replace")
                vstart = i
                i = (i + size + 3) & ~3
                path = "/" + "/".join(names[1:])
                self.props[(path, pname)] = (start, i, vstart, size)
            elif tag == FDT_NOP:
                continue
            elif tag == FDT_END:
                break
            else:
                raise ValueError(f"invalid FDT token {tag} at 0x{start:x}")

    def prop(self, path: str, name: str) -> bytes:
        _, _, vstart, size = self.props[(path, name)]
        return self.struct[vstart : vstart + size]

    def replace_props(self, updates: dict[tuple[str, str], bytes]) -> bytes:
        edits: list[tuple[int, int, bytes]] = []
        for (path, name), value in updates.items():
            start, end, _, _ = self.props[(path, name)]
            nameoff = struct.unpack_from(">I", self.struct, start + 8)[0]
            raw = struct.pack(">III", FDT_PROP, len(value), nameoff) + value
            raw += b"\0" * (-len(raw) % 4)
            edits.append((start, end, raw))
        new_struct = bytearray(self.struct)
        for start, end, raw in sorted(edits, key=lambda e: e[0], reverse=True):
            new_struct[start:end] = raw
        hdr = bytearray(self.data[: self.so])
        off_strings = self.so + len(new_struct)
        tail = self.data[self.st : self.total]
        new_total = off_strings + len(tail)
        struct.pack_into(">I", hdr, 4, new_total)
        struct.pack_into(">I", hdr, 12, off_strings)
        struct.pack_into(">I", hdr, 36, len(new_struct))
        return bytes(hdr) + bytes(new_struct) + tail


def enable_fit_install_mode(fit_bytes: bytes) -> bytes:
    """Set /chosen/echo64,install-mode = <1> inside the FIT's embedded fdt-1 and update its hash-1."""
    fit = SimpleFDT(fit_bytes)
    fdt_node = "/images/fdt-1"
    if (fdt_node, "data-offset") in fit.props or (fdt_node, "data-position") in fit.props:
        raise ValueError("external-data FIT images are not supported by enable_fit_install_mode")
    if fit.total < len(fit_bytes):
        trailing = fit_bytes[fit.total :]
        if any(b != 0 for b in trailing):
            raise ValueError("unexpected non-zero trailing data after FIT totalsize (external-data FIT?)")
    if (fdt_node, "data") not in fit.props:
        raise ValueError("FIT missing /images/fdt-1 data property")

    dtb_bytes = fit.prop(fdt_node, "data")
    dtb = SimpleFDT(dtb_bytes)
    if ("/chosen", "echo64,install-mode") not in dtb.props:
        raise ValueError(
            "embedded DTB missing /chosen/echo64,install-mode (rebuild boot_a FIT from current echo64 DTS)"
        )
    new_dtb = dtb.replace_props({("/chosen", "echo64,install-mode"): struct.pack(">I", 1)})

    updates: dict[tuple[str, str], bytes] = {(fdt_node, "data"): new_dtb}
    hash_node = f"{fdt_node}/hash-1"
    if (hash_node, "value") in fit.props:
        algo = fit.prop(hash_node, "algo").rstrip(b"\0").decode("ascii") if (hash_node, "algo") in fit.props else "sha256"
        if algo == "sha256":
            updates[(hash_node, "value")] = hashlib.sha256(new_dtb).digest()
        elif algo == "sha1":
            updates[(hash_node, "value")] = hashlib.sha1(new_dtb).digest()
        else:
            raise ValueError(f"unsupported fdt-1 hash algo: {algo!r}")
    return fit.replace_props(updates)


def validate_unlocked_uboot(path: Path, spec: BoardSpec, *, require_fastboot_env: bool = False) -> bytes:
    raw = path.read_bytes()
    if len(raw) != UBOOT_SIZE:
        raise SystemExit(f"error: {path} size is {len(raw)} B, expected {UBOOT_SIZE} B for {spec.name}")
    if raw[:4] != b"\xd0\x0d\xfe\xed":
        raise SystemExit(f"error: {path} does not start with FIT magic 0xd00dfeed")
    if b"/images/archive/kernel-1" not in raw:
        raise SystemExit(f"error: {path} is not a shadowed U-Boot FIT (/images/archive/kernel-1 missing)")
    payload = raw[PAYLOAD_AT : PAYLOAD_AT + spec.uboot_payload_len]
    if hashlib.sha256(payload).digest() != raw[spec.uboot_hash_at : spec.uboot_hash_at + 32]:
        raise SystemExit(f"error: {path} hash-1 mismatch at 0x{spec.uboot_hash_at:x}")
    if raw[PAYLOAD_AT + UNLOCK_OFF : PAYLOAD_AT + UNLOCK_OFF + 8] != UNLOCK_NEW:
        raise SystemExit(
            f"error: {path} is not unlocked (run scripts/patch-uboot-unlocked.py --device {spec.name} first)"
        )
    has_fb = b"mtk_boot=fastboot usb 0;" in payload
    if require_fastboot_env and not has_fb:
        raise SystemExit(
            f"error: {path} does not have fastboot mtk_boot env (build with patch-uboot-unlocked.py --fastboot)"
        )
    if not require_fastboot_env and has_fb:
        raise SystemExit(
            f"error: {path} has fastboot-only mtk_boot env! Refusing to flash --uboot-ram onto NAND uboot_a."
        )
    return raw


def discover_cdc_ports() -> list[str]:
    """Return USB CDC-ACM serial ports matching Linux g_serial gadget VID/PID (0x0525:0xa4a6/0xa4a7)."""
    try:
        import serial.tools.list_ports
    except ImportError as exc:
        raise SystemExit("error: install pyserial (`pip install pyserial`) to talk to /dev/ttyGS0") from exc
    ports: list[str] = []
    for p in serial.tools.list_ports.comports():
        if (p.vid, p.pid) not in GADGET_USB_IDS:
            continue
        dev = p.device
        if sys.platform == "darwin" and not dev.startswith("/dev/cu."):
            continue
        ports.append(dev)
    return sorted(ports)


def safe_backup_path(backup_dir: Path, filename: str, data_path_or_none: Path | None = None) -> Path:
    backup_dir.mkdir(parents=True, exist_ok=True)
    target = backup_dir / filename
    if target.exists():
        stamp = time.strftime("%Y%m%d-%H%M%S")
        return backup_dir / f"{target.stem}.{stamp}{target.suffix}"
    return target


def preserve_rollback_copy(src: Path, dest_root: Path) -> Path:
    """Copy the only uboot_a rollback image out of a temp dir into a persistent, verified location."""
    stamp = time.strftime("%Y%m%dT%H%M%SZ", time.gmtime())
    dest = safe_backup_path(dest_root / f"echo64-uboot-rollback-{stamp}", "uboot_a.bin").resolve()
    shutil.copyfile(src, dest)
    if sha256_file(dest) != sha256_file(src):
        raise OSError(f"copy of {src} to {dest} does not match")
    return dest


class GadgetConsole:
    """Framed shell & fixed-length chunked base64 transfer over Linux USB CDC-ACM (/dev/ttyGS0)."""

    def __init__(self, port_path: str, timeout_s: float = 2.0, *, serial_obj=None) -> None:
        self.port_path = port_path
        if serial_obj is not None:
            self.ser = serial_obj
        else:
            import serial

            self.ser = serial.Serial(
                port_path,
                baudrate=115200,
                timeout=timeout_s,
                write_timeout=30,
                rtscts=False,
                dsrdtr=False,
                xonxoff=False,
            )
        self._seq = 0
        try:
            self._sync_prompt()
        except Exception:
            self.close()
            raise

    def close(self) -> None:
        try:
            self.ser.close()
        except Exception:
            pass

    def _drain(self, settle_s: float = 0.2) -> None:
        deadline = time.monotonic() + settle_s
        while time.monotonic() < deadline:
            n = self.ser.in_waiting
            if n:
                self.ser.read(n)
                deadline = time.monotonic() + settle_s
            else:
                time.sleep(0.02)

    def _sync_prompt(self) -> None:
        self.ser.write(b"\n")
        self.ser.flush()
        self._drain(0.3)
        self.run("PS1='' PS2=''; stty -echo -onlcr 2>/dev/null || true", timeout_s=10.0)

    def _read_until(self, marker: bytes, timeout_s: float) -> bytes:
        buf = bytearray()
        deadline = time.monotonic() + timeout_s
        scan_from = 0
        while time.monotonic() < deadline:
            chunk = self.ser.read(max(1, self.ser.in_waiting))
            if chunk:
                buf.extend(chunk)
                pos = buf.find(marker, scan_from)
                if pos != -1:
                    return bytes(buf[: pos + len(marker)])
                scan_from = max(0, len(buf) - len(marker))
            else:
                time.sleep(0.01)
        raise TimeoutError(f"timed out ({timeout_s}s) waiting for {marker!r} on {self.port_path}")

    def run(self, cmd: str, timeout_s: float = 60.0) -> tuple[int, str]:
        self._seq += 1
        tag = f"E64_{self._seq}_{os.getpid()}"
        start_tok = f"__S_{tag}__".encode("ascii")
        end_prefix = f"__E_{tag}__".encode("ascii")
        end_re = re.compile(rf"__E_{re.escape(tag)}__(\d+)__")
        line = f"printf '\\n__S_{tag}__\\n'; ({cmd}); printf '\\n__E_{tag}__%d__\\n' $?\n"
        self.ser.write(line.encode("utf-8"))
        self.ser.flush()

        buf = bytearray()
        deadline = time.monotonic() + timeout_s
        saw_end_prefix = False
        scan_from = 0
        while time.monotonic() < deadline:
            chunk = self.ser.read(max(1, self.ser.in_waiting))
            if chunk:
                buf.extend(chunk)
                if not saw_end_prefix:
                    pos = buf.find(end_prefix, scan_from)
                    if pos != -1:
                        saw_end_prefix = True
                    else:
                        scan_from = max(0, len(buf) - len(end_prefix))
                if saw_end_prefix:
                    s_pos = buf.find(start_tok)
                    if s_pos != -1:
                        tail = buf[s_pos + len(start_tok) :].decode("utf-8", errors="replace")
                        m = end_re.search(tail)
                        if m:
                            rc = int(m.group(1))
                            body = tail[: m.start()].replace("\r\n", "\n").strip()
                            return rc, body
            else:
                time.sleep(0.01)
        raise TimeoutError(f"timed out ({timeout_s}s) running over {self.port_path}: {cmd[:80]!r}")

    def checked(self, cmd: str, what: str, timeout_s: float = 60.0) -> str:
        rc, out = self.run(cmd, timeout_s=timeout_s)
        if rc != 0:
            raise SystemExit(f"error: device command failed ({what}, rc={rc}): {out}")
        return out

    def push_file(self, local: Path, remote: str, chunk_bytes: int = 192 * 1024) -> str:
        """Stream local file via wrapped 76-col base64 directly into `head -c <N> | base64 -d`.

        Avoids shell heredoc PS2 deadlocks and respects Linux N_TTY 4095-byte ICANON line limits.
        """
        total = local.stat().st_size
        full_sha = sha256_file(local)
        self.checked(f": > {shlex.quote(remote)}", f"init {remote}")
        sent = 0
        with local.open("rb") as f:
            while True:
                raw = f.read(chunk_bytes)
                if not raw:
                    break
                c_sha = sha256_bytes(raw)
                # 76-char lines ending in '\n' (always << 4095-byte N_TTY canonical limit)
                b64_payload = base64.encodebytes(raw)
                b64_len = len(b64_payload)
                ok = False
                for attempt in range(3):
                    self._seq += 1
                    tag = f"PUT_{self._seq}_{os.getpid()}"
                    ready_tok = f"__R_{tag}__".encode("ascii")
                    end_prefix = f"__D_{tag}__".encode("ascii")
                    end_re = re.compile(rf"__D_{re.escape(tag)}__([0-9a-f]{{64}})__(\d+)__")
                    tmp_c = f"{remote}.chk"
                    cmd = (
                        f"printf '__R_{tag}__\\n'; "
                        f"head -c {b64_len} | base64 -d > {shlex.quote(tmp_c)}; rc=$?; "
                        f"sh=$(sha256sum {shlex.quote(tmp_c)} 2>/dev/null | awk '{{print $1}}'); "
                        f"printf '\\n__D_{tag}__%s__%d__\\n' \"${{sh:-0}}\" \"$rc\"\n"
                    )
                    self.ser.write(cmd.encode("ascii"))
                    self.ser.flush()
                    self._read_until(ready_tok, timeout_s=15.0)
                    # Stream in 4 KiB writes so USB gadget buffer stays smooth
                    mv = memoryview(b64_payload)
                    for off in range(0, b64_len, 4096):
                        self.ser.write(mv[off : off + 4096])
                    self.ser.flush()
                    # Wait for completion digest
                    buf = bytearray()
                    deadline = time.monotonic() + 60.0
                    matched = None
                    scan_from = 0
                    while time.monotonic() < deadline:
                        ch = self.ser.read(max(1, self.ser.in_waiting))
                        if ch:
                            buf.extend(ch)
                            pos = buf.find(end_prefix, scan_from)
                            if pos != -1:
                                m = end_re.search(buf[pos:].decode("ascii", errors="replace"))
                                if m:
                                    matched = (m.group(1), int(m.group(2)))
                                    break
                            scan_from = max(0, len(buf) - len(end_prefix))
                        else:
                            time.sleep(0.01)
                    if matched and matched[1] == 0 and matched[0] == c_sha:
                        self.checked(
                            f"cat {shlex.quote(tmp_c)} >> {shlex.quote(remote)} && rm -f {shlex.quote(tmp_c)}",
                            "append verified chunk",
                        )
                        ok = True
                        break
                    self.run(f"rm -f {shlex.quote(tmp_c)}", timeout_s=10.0)
                    if attempt == 2:
                        raise SystemExit(f"error: chunk transfer failed at offset {sent} for {local.name}")
                if ok:
                    sent += len(raw)
                    pct = 100.0 * sent / max(1, total)
                    print(f"\r  Uploading {local.name}: {sent // 1024:,}/{total // 1024:,} KiB ({pct:5.1f}%)", end="", flush=True)
        print("", flush=True)
        got_full = require_sha256(
            self.checked(f"sha256sum {shlex.quote(remote)}", f"verify {remote}", timeout_s=120.0),
            remote,
        )
        if got_full != full_sha:
            self.run(f"rm -f {shlex.quote(remote)}", timeout_s=10.0)
            raise SystemExit(f"error: full SHA-256 mismatch on {remote} (exp={full_sha}, got={got_full})")
        return full_sha

    def pull_volume(self, dev_node: str, size_bytes: int, dest: Path, chunk_bytes: int = 192 * 1024) -> str:
        """Stream size_bytes from dev_node to dest using chunked base64 + full SHA-256 verification."""
        exp_sha = require_sha256(
            self.checked(
                f"head -c {size_bytes} {shlex.quote(dev_node)} | sha256sum",
                f"hash {dev_node}",
                timeout_s=180.0,
            ),
            dev_node,
        )
        bs = 4096
        if chunk_bytes % bs != 0:
            raise ValueError("chunk_bytes must be a multiple of 4096")
        blocks_per_chunk = chunk_bytes // bs
        dest.parent.mkdir(parents=True, exist_ok=True)
        got = 0
        with dest.open("wb") as out_f:
            block_off = 0
            while got < size_bytes:
                want = min(chunk_bytes, size_bytes - got)
                nblocks = (want + bs - 1) // bs
                ok = False
                for attempt in range(3):
                    cmd = (
                        f"dd if={shlex.quote(dev_node)} bs={bs} skip={block_off} count={nblocks} 2>/dev/null "
                        f"| head -c {want} | base64"
                    )
                    rc, b64_txt = self.run(cmd, timeout_s=60.0)
                    if rc == 0:
                        try:
                            raw = base64.b64decode("".join(b64_txt.split()), validate=True)
                        except Exception:
                            raw = b""
                        if len(raw) == want:
                            out_f.write(raw)
                            ok = True
                            break
                    if attempt == 2:
                        raise SystemExit(f"error: backup read failed at offset {got} of {dev_node}")
                if ok:
                    got += want
                    block_off += blocks_per_chunk
                    pct = 100.0 * got / max(1, size_bytes)
                    print(f"\r  Backing up {dest.name}: {got // 1024:,}/{size_bytes // 1024:,} KiB ({pct:5.1f}%)", end="", flush=True)
        print("", flush=True)
        got_sha = sha256_file(dest)
        if got_sha != exp_sha:
            raise SystemExit(f"error: backup SHA-256 mismatch for {dest.name} (exp={exp_sha}, got={got_sha})")
        return got_sha


def bl2_ram_upload(firebreak_dir: Path, uboot_ram_path: Path, wait_s: float) -> None:
    if not firebreak_dir.is_dir():
        raise SystemExit(f"error: --firebreak directory not found: {firebreak_dir}")
    snippet = (
        "import sys; from firebreak.mediatek import bl2; "
        "data = open(sys.argv[1], 'rb').read(); "
        "print('Listening for MT8519 BL2 (0e8d:2000) — power on Echo now...', flush=True); "
        "port = bl2.listen(float(sys.argv[2])); "
        "with port: bl2.upload(port, data); "
        "print('BL2 RAM upload complete.', flush=True)"
    )
    cmd = ["uv", "run", "--project", str(firebreak_dir), "python", "-c", snippet, str(uboot_ram_path), str(wait_s)]
    rc = subprocess.run(cmd).returncode
    if rc != 0:
        raise SystemExit(f"error: BL2 upload failed (rc={rc})")


def fastboot_ram_boot(fit_bytes: bytes, spec: BoardSpec, wait_s: float) -> None:
    fb_path = SCRIPTS_DIR / "fastboot-boot-fit.py"
    fb_spec = importlib.util.spec_from_file_location("echo64_fb", str(fb_path))
    assert fb_spec is not None and fb_spec.loader is not None
    fb = importlib.util.module_from_spec(fb_spec)
    fb_spec.loader.exec_module(fb)

    tr, found_pid = fb.open_fastboot(fb.DEFAULT_VID, (spec.fastboot_pid,), wait_s)
    try:
        code, prod = fb.fb_cmd(tr, "getvar:product")
        print(f"  Fastboot connected ({fb.DEFAULT_VID:04x}:{found_pid:04x}) product={prod!r} [{code}]", flush=True)
        if code == "OKAY" and prod and prod != spec.name:
            raise SystemExit(f"error: connected fastboot product is {prod!r}, expected {spec.name!r}")
        code, maxsz = fb.fb_cmd(tr, "getvar:max-download-size")
        if code == "OKAY" and maxsz:
            limit = int(maxsz, 16) if maxsz.startswith("0x") else int(maxsz, 0)
            if len(fit_bytes) > limit:
                raise SystemExit(f"error: RAM FIT ({len(fit_bytes):,} B) exceeds max-download-size ({limit:,} B)")
        code, msg = fb.fb_cmd(tr, f"download:{len(fit_bytes):08x}")
        if code != "DATA":
            raise SystemExit(f"error: fastboot download rejected: {code}{msg}")
        print(f"  Uploading RAM installer FIT ({len(fit_bytes):,} B)...", flush=True)
        tr.write(fit_bytes)
        code, msg = fb.fb_read_status(tr)
        if code != "OKAY":
            raise SystemExit(f"error: fastboot download failed: {code}{msg}")
        code, msg = fb.fb_cmd(tr, "boot")
        if code != "OKAY":
            raise SystemExit(f"error: fastboot boot failed: {code}{msg}")
        print("  RAM installer Linux booting...", flush=True)
    finally:
        tr.close()


def wait_for_gadget_console(explicit_port: str | None, wait_s: float) -> GadgetConsole:
    if explicit_port:
        return GadgetConsole(explicit_port)
    deadline = time.monotonic() + wait_s
    printed = False
    while time.monotonic() < deadline:
        ports = discover_cdc_ports()
        if len(ports) == 1:
            try:
                return GadgetConsole(ports[0])
            except Exception:
                pass
        elif len(ports) > 1:
            raise SystemExit(f"error: multiple USB gadget serial ports found ({ports}); pass --tty <port>")
        if not printed:
            print("  Waiting for Linux USB CDC-ACM installer console (0525:a4a7)...", flush=True)
            printed = True
        time.sleep(0.5)
    raise SystemExit("error: timed out waiting for Linux USB CDC-ACM console; pass --tty if already up")


def flash_volume_usb(
    con: GadgetConsole,
    dev_node: str,
    vol_name: str,
    local_file: Path,
    stage_path: str,
    *,
    rollback_file: Path | None = None,
) -> str:
    sz = local_file.stat().st_size
    exp_sha = con.push_file(local_file, stage_path)
    rc, out = con.run(f"ubiupdatevol {shlex.quote(dev_node)} {shlex.quote(stage_path)} && sync", timeout_s=180.0)
    con.run(f"rm -f {shlex.quote(stage_path)}", timeout_s=10.0)
    got_sha = require_sha256(
        con.checked(
            f"head -c {sz} {shlex.quote(dev_node)} | sha256sum",
            f"readback {vol_name}",
            timeout_s=180.0,
        ),
        f"readback {vol_name}",
    )
    if rc == 0 and got_sha == exp_sha:
        print(f"  Verified {vol_name} ({dev_node}): sha256={got_sha[:16]}... OK", flush=True)
        return got_sha

    print(f"ERROR: {vol_name} write/readback mismatch (rc={rc}, exp={exp_sha}, got={got_sha}, out={out!r})", file=sys.stderr)
    if rollback_file is not None:
        print(f"  Rolling back {vol_name} from {rollback_file}...", file=sys.stderr, flush=True)
        flash_volume_usb(con, dev_node, vol_name, rollback_file, stage_path, rollback_file=None)
        raise SystemExit(f"error: {vol_name} write failed; original {vol_name} restored and verified.")
    raise SystemExit(f"CRITICAL: {vol_name} write/readback failed! Do NOT reboot before restoring {vol_name}!")


def main() -> int:
    ap = argparse.ArgumentParser(
        description="USB RAM-boot installer for 64-bit echo64 on Echo Dot 5 (cannoli) and Echo Pop (churro)."
    )
    ap.add_argument("--device", choices=sorted(BOARDS.keys()), required=True, help="Target Echo board")
    ap.add_argument("--boot", type=Path, required=True, help="Path to <board>-612-boot-a.itb")
    ap.add_argument("--system", type=Path, required=True, help="Path to system-alpine-3.25.sqfs")
    ap.add_argument("--uboot-a", type=Path, required=True, help="Path to unlocked uboot_a.img (from patch-uboot-unlocked.py)")
    ap.add_argument("--uboot-ram", type=Path, default=None, help="Path to unlocked --fastboot U-Boot image for BL2 RAM load")
    ap.add_argument("--firebreak", type=Path, default=None, help="Path to local firebreak checkout (for BL2 RAM upload)")
    ap.add_argument("--skip-bl2", action="store_true", help="Unit is already in unlocked fastboot; skip BL2 RAM upload")
    ap.add_argument("--tty", default=None, help="Attach directly to an already-booted USB rescue console")
    ap.add_argument("--backup", type=Path, default=None, help="Directory to store pre-flash UBI backup (required unless --no-backup)")
    ap.add_argument("--no-backup", action="store_true", help="Skip pre-flash UBI volume backup (still saves a uboot_a rollback copy, kept in "
        "./echo64-uboot-rollback-<UTC time>/ if flashing fails)")
    ap.add_argument("--backup-system", action="store_true", help="Also back up stock system_a (~100+ MiB, slower)")
    ap.add_argument("--tee", type=Path, default=None, help="Optional 8349 tee1/tee2 image to upgrade old BL31 if mismatched")
    ap.add_argument("--allow-old-tee", action="store_true", help="Proceed even if tee1/tee2 do not match 8349")
    ap.add_argument("--wifi", type=Path, default=None, help="Optional wpa_supplicant.conf to seed onto /data/techo5-linux/")
    ap.add_argument("--ssh-key", type=Path, default=None, help="Optional SSH authorized_keys to seed onto /data/techo5-linux/")
    ap.add_argument("--wait", type=float, default=60.0, help="Wait timeout in seconds for BL2 / fastboot / USB console")
    ap.add_argument("--dry-run", action="store_true", help="Validate all local artifacts and exit without touching USB")
    ap.add_argument("--yes", action="store_true", help="Skip interactive WRITE confirmation prompt")
    ap.add_argument("--reboot", action="store_true", help="Reboot into 64-bit echo64 after verified install")
    args = ap.parse_args()

    spec = BOARDS[args.device]
    if not args.no_backup and args.backup is None:
        raise SystemExit("error: pass --backup <dir> (or --no-backup explicitly)")

    for label, p, magic in (
        ("boot_a FIT", args.boot, b"\xd0\x0d\xfe\xed"),
        ("system_a SquashFS", args.system, b"hsqs"),
    ):
        if not p.is_file():
            raise SystemExit(f"error: {label} not found: {p}")
        if p.read_bytes()[:4] != magic:
            raise SystemExit(f"error: {p} has wrong magic for {label}")
    if args.wifi is not None and not args.wifi.is_file():
        raise SystemExit(f"error: --wifi file not found: {args.wifi}")
    if args.ssh_key is not None and not args.ssh_key.is_file():
        raise SystemExit(f"error: --ssh-key file not found: {args.ssh_key}")

    boot_bytes = args.boot.read_bytes()
    if len(boot_bytes) > BOOT_LIMIT:
        raise SystemExit(f"error: {args.boot} ({len(boot_bytes):,} B) exceeds boot_a limit ({BOOT_LIMIT:,} B)")
    validate_unlocked_uboot(args.uboot_a, spec, require_fastboot_env=False)
    if not args.tty and not args.skip_bl2:
        if args.uboot_ram is None or args.firebreak is None:
            raise SystemExit("error: --uboot-ram and --firebreak are required unless --skip-bl2 or --tty is set")
        validate_unlocked_uboot(args.uboot_ram, spec, require_fastboot_env=True)
    if args.tee is not None:
        if not args.tee.is_file() or args.tee.stat().st_size != spec.tee_size:
            raise SystemExit(f"error: --tee must be {spec.tee_size} B")
        if sha256_file(args.tee) != spec.tee_sha256:
            raise SystemExit(f"error: --tee SHA-256 does not match 8349 {spec.name} tee ({spec.tee_sha256})")

    ram_fit = enable_fit_install_mode(boot_bytes)
    print(f"[1/6] Local artifacts verified for {spec.name} (RAM FIT={len(ram_fit):,} B, system_a={args.system.stat().st_size:,} B).", flush=True)
    if args.dry_run:
        print("Dry-run passed cleanly (no USB/flash actions performed).")
        return 0

    if not args.tty:
        if not args.skip_bl2:
            print(f"[2/6] Uploading {args.uboot_ram.name} to RAM via BL2...", flush=True)
            bl2_ram_upload(args.firebreak, args.uboot_ram, args.wait)
        else:
            print("[2/6] Skipping BL2 upload (--skip-bl2).", flush=True)
        print("[3/6] RAM-booting Linux 6.12 installer FIT over fastboot (zero flash touched)...", flush=True)
        fastboot_ram_boot(ram_fit, spec, args.wait)
    else:
        print(f"[2-3/6] Attaching directly to rescue console {args.tty}...", flush=True)

    temp_backup_dir: Path | None = None
    orig_uboot_path: Path | None = None
    flash_started = False
    install_ok = False
    con = wait_for_gadget_console(args.tty, args.wait)
    try:
        print(f"[4/6] Connected to USB installer console ({con.port_path}); verifying hardware & UBI...", flush=True)
        compat = con.checked("tr '\\0' '\\n' < /proc/device-tree/compatible", "read DT compatible")
        if spec.compatible not in compat.splitlines():
            raise SystemExit(f"error: live board compatible {compat.splitlines()} does not match {spec.compatible!r}")
        ro_mode = con.checked("cat /sys/class/ubi/ubi0/ro_mode", "check ubi0 ro_mode")
        if ro_mode != "0":
            raise SystemExit(f"error: ubi0 is read-only (ro_mode={ro_mode})")
        con.checked("command -v ubiupdatevol", "verify ubiupdatevol in stage-1 initramfs")

        vol_out = con.checked(
            "for d in /sys/class/ubi/ubi0/ubi0_*; do "
            "[ -f \"$d/name\" ] && echo \"${d##*/} $(cat $d/name) $(cat $d/data_bytes) "
            "$(cat $d/reserved_ebs) $(cat $d/usable_eb_size) $(cat $d/upd_marker)\"; done",
            "enumerate ubi0 volumes",
        )
        vols = parse_volumes(vol_out)

        for req in ("uboot_a", "boot_a", "system_a"):
            if req not in vols:
                raise SystemExit(f"error: UBI volume {req!r} missing on ubi0")
        if len(boot_bytes) > vols["boot_a"].capacity:
            raise SystemExit(f"error: boot_a FIT exceeds volume capacity ({vols['boot_a'].capacity:,} B)")
        if args.system.stat().st_size > vols["system_a"].capacity:
            raise SystemExit(f"error: system_a SquashFS exceeds volume capacity ({vols['system_a'].capacity:,} B)")
        if UBOOT_SIZE > vols["uboot_a"].capacity:
            raise SystemExit(f"error: uboot_a capacity is {vols['uboot_a'].capacity}, need >= {UBOOT_SIZE}")

        need_tee_update: list[str] = []
        for tname in ("tee1", "tee2"):
            if tname not in vols:
                if not args.allow_old_tee:
                    raise SystemExit(f"error: UBI volume {tname!r} missing on ubi0 (pass --allow-old-tee to skip)")
                continue
            tv = vols[tname]
            if tv.updating or tv.used < spec.tee_size:
                need_tee_update.append(tname)
                continue
            tsha = require_sha256(
                con.checked(f"head -c {spec.tee_size} {shlex.quote(tv.dev)} | sha256sum", f"hash {tname}"),
                tname,
            )
            if tsha != spec.tee_sha256:
                need_tee_update.append(tname)
        if need_tee_update and args.tee is None and not args.allow_old_tee:
            raise SystemExit(
                f"error: {need_tee_update} do not match 8349 BL31 ({spec.tee_sha256}); "
                "pass --tee <8349-tee.img> to update them safely or --allow-old-tee"
            )

        if args.no_backup:
            temp_backup_dir = Path(tempfile.mkdtemp(prefix="echo64-uboot-rollback-"))
            backup_dir = temp_backup_dir
        else:
            backup_dir = args.backup
            backup_dir.mkdir(parents=True, exist_ok=True)

        uboot_vol = vols["uboot_a"]
        if not uboot_vol.updating and uboot_vol.used > 0:
            orig_uboot_path = safe_backup_path(backup_dir, "uboot_a.orig.img")
            if args.no_backup:
                print(f"  Saving uboot_a rollback copy ({uboot_vol.used:,} B)...", flush=True)
                con.pull_volume(uboot_vol.dev, uboot_vol.used, orig_uboot_path)

        if not args.no_backup:
            print(f"  Streaming pre-flash UBI backup to {backup_dir}...", flush=True)
            backup_list = ["uboot_a", "boot_a", "tee1", "tee2", "mcupm_a", "scp_a"]
            if args.backup_system:
                backup_list.append("system_a")
            for vname in backup_list:
                if vname in vols:
                    v = vols[vname]
                    if v.updating or v.used == 0:
                        print(f"  Skipping backup of {vname} (used={v.used}, updating={v.updating})", flush=True)
                        continue
                    out_p = orig_uboot_path if (vname == "uboot_a" and orig_uboot_path is not None) else safe_backup_path(backup_dir, f"{vname}.orig.img")
                    con.pull_volume(v.dev, v.used, out_p)

        if not args.yes:
            print(f"\nReady to flash 64-bit echo64 onto {spec.name}:")
            print(f"  - boot_a   ({vols['boot_a'].dev}): {args.boot} ({len(boot_bytes):,} B / {vols['boot_a'].capacity:,} B)")
            print(f"  - system_a ({vols['system_a'].dev}): {args.system} ({args.system.stat().st_size:,} B / {vols['system_a'].capacity:,} B)")
            if need_tee_update and args.tee is not None:
                print(f"  - {'/'.join(need_tee_update)}: {args.tee}  [WARNING: ONE-WAY MT8519 anti-rollback eFuse update!]")
            print(f"  - uboot_a  ({vols['uboot_a'].dev}): {args.uboot_a} ({UBOOT_SIZE:,} B / {vols['uboot_a'].capacity:,} B)")
            if input("Type WRITE to begin flashing: ").strip() != "WRITE":
                print("Aborted (no flash writes performed).")
                return 1

        old_sigint = signal.signal(signal.SIGINT, signal.SIG_IGN)
        try:
            print("[5/6] Flashing echo64 to slot A (boot_a -> system_a -> uboot_a LAST)...", flush=True)
            con.checked("mkdir -p /tmp/e64", "create tmp dir")
            flash_started = True
            flash_volume_usb(con, vols["boot_a"].dev, "boot_a", args.boot, "/tmp/e64/boot_a.itb")
            flash_volume_usb(con, vols["system_a"].dev, "system_a", args.system, "/tmp/e64/system_a.sqfs")

            if need_tee_update and args.tee is not None:
                for tname in need_tee_update:
                    flash_volume_usb(con, vols[tname].dev, tname, args.tee, f"/tmp/e64/{tname}.img")

            if args.wifi is not None or args.ssh_key is not None:
                print("  Seeding Wi-Fi / SSH credentials onto ubi0:userdata...", flush=True)
                con.checked("mkdir -p /mnt/data && mount -t ubifs -o rw,noatime ubi0:userdata /mnt/data", "mount userdata")
                seed_ok = False
                try:
                    con.checked("mkdir -p -m 0700 /mnt/data/techo5-linux", "mkdir /mnt/data/techo5-linux")
                    if args.wifi is not None:
                        con.push_file(args.wifi, "/mnt/data/techo5-linux/wpa_supplicant.conf")
                        con.checked("chmod 0600 /mnt/data/techo5-linux/wpa_supplicant.conf", "chmod wpa_supplicant.conf")
                    if args.ssh_key is not None:
                        con.push_file(args.ssh_key, "/mnt/data/techo5-linux/authorized_keys")
                        con.checked("chmod 0600 /mnt/data/techo5-linux/authorized_keys", "chmod authorized_keys")
                    seed_ok = True
                finally:
                    rc_um, out_um = con.run("sync && umount /mnt/data", timeout_s=30.0)
                    if seed_ok and rc_um != 0:
                        raise SystemExit(f"error: failed unmounting /mnt/data (rc={rc_um}): {out_um}")

            flash_volume_usb(
                con,
                vols["uboot_a"].dev,
                "uboot_a",
                args.uboot_a,
                "/tmp/e64/uboot_a.img",
                rollback_file=orig_uboot_path,
            )
            install_ok = True
        finally:
            signal.signal(signal.SIGINT, old_sigint)

        print("[6/6] Installation verified OK!", flush=True)
        if args.reboot:
            print("Rebooting unit into 64-bit echo64...", flush=True)
            con.run("sync && reboot -f", timeout_s=5.0)
        else:
            print("Power-cycle or run `reboot -f` on the console to boot into echo64.")
        return 0
    finally:
        con.close()
        if temp_backup_dir is not None:
            keep_temp = False
            # Flash state is unknown after a failed write: the temp copy may be the only original uboot_a.
            if flash_started and not install_ok and orig_uboot_path is not None and orig_uboot_path.is_file():
                try:
                    kept = preserve_rollback_copy(orig_uboot_path, Path.cwd())
                    print(f"IMPORTANT: original uboot_a saved to {kept}", file=sys.stderr, flush=True)
                except OSError as exc:
                    keep_temp = True
                    print(
                        f"IMPORTANT: could not copy original uboot_a ({exc}); it remains at {orig_uboot_path}",
                        file=sys.stderr,
                        flush=True,
                    )
            if not keep_temp:
                shutil.rmtree(temp_backup_dir, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
