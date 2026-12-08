#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""USB RAM-boot installer for 64-bit echo64 on Echo Dot 5th Gen (cannoli) and Echo Pop 1st Gen (churro).

Installs echo64 from a RAM-booted Linux 6.12 installer over USB: no TWRP, no Android NDK, no stock
root bundle, and no 30 MiB fastboot download limit for system_a.

  1. Upload a user-supplied unlocked fastboot U-Boot (--uboot-ram) into RAM through an external
     firebreak checkout (--firebreak), or attach to an already-running unlocked fastboot
     (--skip-bl2) or rescue USB console (--tty).
  2. Set /chosen/echo64,install-mode = <1> in the in-memory copy of <board>-612-boot-a.itb's
     embedded DTB, update fdt-1 hash-1, and RAM-boot it over fastboot (no flash written yet).
  3. On the Linux CDC-ACM gadget console (/dev/ttyGS0), verify the board compatible and ubi0 RW
     state, and stream pre-flash UBI backups to --backup.
  4. Flash with SHA-256 readback on every volume, in this order:
       boot_a -> system_a -> (optional tee1/tee2) -> (optional Wi-Fi/SSH seed) -> uboot_a LAST
     rolling uboot_a back to the original on any readback mismatch.

`echo64-install.py ramboot FIT ...` only RAM-boots a FIT (BL2 -> fastboot U-Boot -> boot) and
watches USB for the result; it writes no flash.
"""
from __future__ import annotations

import argparse
import base64
import hashlib
import os
import re
import shlex
import shutil
import signal
import struct
import sys
import tempfile
import time
import urllib.request
from pathlib import Path

import echo64lib as lib
from echo64lib import BOARDS, UBOOT_SIZE, Board

REPO_ROOT = Path(__file__).resolve().parent.parent

FDT_MAGIC = 0xD00DFEED
FDT_BEGIN_NODE = 1
FDT_END_NODE = 2
FDT_PROP = 3
FDT_NOP = 4
FDT_END = 9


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
    if fit.total < len(fit_bytes) and any(fit_bytes[fit.total :]):
        raise ValueError("unexpected non-zero trailing data after FIT totalsize (external-data FIT?)")
    if (fdt_node, "data") not in fit.props:
        raise ValueError("FIT missing /images/fdt-1 data property")

    dtb = SimpleFDT(fit.prop(fdt_node, "data"))
    if ("/chosen", "echo64,install-mode") not in dtb.props:
        raise ValueError("embedded DTB missing /chosen/echo64,install-mode (rebuild boot_a FIT from current echo64 DTS)")
    new_dtb = dtb.replace_props({("/chosen", "echo64,install-mode"): struct.pack(">I", 1)})

    updates: dict[tuple[str, str], bytes] = {(fdt_node, "data"): new_dtb}
    hash_node = f"{fdt_node}/hash-1"
    if (hash_node, "value") in fit.props:
        algo = fit.prop(hash_node, "algo").rstrip(b"\0").decode("ascii") if (hash_node, "algo") in fit.props else "sha256"
        if algo not in ("sha256", "sha1"):
            raise ValueError(f"unsupported fdt-1 hash algo: {algo!r}")
        updates[(hash_node, "value")] = hashlib.new(algo, new_dtb).digest()
    return fit.replace_props(updates)


def load_unlocked_uboot(path: Path, board: Board, *, fastboot_env: bool) -> bytes:
    raw = path.read_bytes()
    try:
        lib.validate_unlocked_uboot(raw, board, fastboot_env=fastboot_env)
    except ValueError as exc:
        raise SystemExit(f"error: {path}: {exc}") from None
    return raw


def discover_cdc_ports() -> list[str]:
    """USB CDC-ACM serial ports of the Linux g_serial gadget."""
    try:
        import serial.tools.list_ports
    except ImportError as exc:
        raise SystemExit("error: install pyserial (`pip install pyserial`) to talk to /dev/ttyGS0") from exc
    return sorted(
        p.device for p in serial.tools.list_ports.comports()
        if (p.vid, p.pid) in lib.GADGET_USB_IDS and (sys.platform != "darwin" or p.device.startswith("/dev/cu."))
    )


def preserve_rollback_copy(src: Path, dest_root: Path) -> Path:
    """Copy the only uboot_a rollback image out of a temp dir into a persistent, verified location."""
    stamp = time.strftime("%Y%m%dT%H%M%SZ", time.gmtime())
    dest = lib.unique_path(dest_root / f"echo64-uboot-rollback-{stamp}", "uboot_a.bin").resolve()
    shutil.copyfile(src, dest)
    if lib.sha256_file(dest) != lib.sha256_file(src):
        raise OSError(f"copy of {src} to {dest} does not match")
    return dest


class GadgetConsole:
    """echo64lib.Remote over the Linux USB CDC-ACM console: framed shell and chunked base64 transfer."""

    def __init__(self, port_path: str, timeout_s: float = 2.0, *, serial_obj=None) -> None:
        self.port_path = port_path
        if serial_obj is not None:
            self.ser = serial_obj
        else:
            import serial

            self.ser = serial.Serial(port_path, baudrate=115200, timeout=timeout_s, write_timeout=30,
                                     rtscts=False, dsrdtr=False, xonxoff=False)
        self._seq = 0
        try:
            self.ser.write(b"\n")
            self.ser.flush()
            self._drain(0.3)
            self.run("PS1='' PS2=''; stty -echo -onlcr 2>/dev/null || true", timeout=10.0)
        except Exception:
            self.close()
            raise

    def close(self) -> None:
        try:
            self.ser.close()
        except Exception:
            pass

    def _drain(self, settle_s: float) -> None:
        deadline = time.monotonic() + settle_s
        while time.monotonic() < deadline:
            n = self.ser.in_waiting
            if n:
                self.ser.read(n)
                deadline = time.monotonic() + settle_s
            else:
                time.sleep(0.02)

    def _read_match(self, marker: bytes, pattern: re.Pattern[str] | None, timeout_s: float, what: str) -> re.Match[str] | None:
        """Read until marker arrives, then until pattern (if any) matches the whole buffer."""
        buf = bytearray()
        deadline = time.monotonic() + timeout_s
        scan_from = 0
        while time.monotonic() < deadline:
            chunk = self.ser.read(max(1, self.ser.in_waiting))
            if not chunk:
                time.sleep(0.01)
                continue
            buf.extend(chunk)
            pos = buf.find(marker, scan_from)
            if pos == -1:
                scan_from = max(0, len(buf) - len(marker))
                continue
            scan_from = pos
            if pattern is None:
                return None
            m = pattern.search(buf.decode("utf-8", errors="replace"))
            if m:
                return m
        raise TimeoutError(f"timed out ({timeout_s}s) on {self.port_path}: {what}")

    def run(self, cmd: str, timeout: float = 60.0) -> tuple[int, str]:
        self._seq += 1
        tag = f"E64_{self._seq}_{os.getpid()}"
        line = f"printf '\\n__S_{tag}__\\n'; ({cmd}); printf '\\n__E_{tag}__%d__\\n' $?\n"
        self.ser.write(line.encode("utf-8"))
        self.ser.flush()
        m = self._read_match(f"__E_{tag}__".encode("ascii"),
                             re.compile(rf"__S_{tag}__(.*?)__E_{tag}__(\d+)__", re.S), timeout, cmd[:80])
        assert m is not None
        return int(m.group(2)), m.group(1).replace("\r\n", "\n").strip()

    def checked(self, cmd: str, what: str, timeout: float = 60.0) -> str:
        rc, out = self.run(cmd, timeout)
        if rc != 0:
            raise SystemExit(f"error: device command failed ({what}, rc={rc}): {out}")
        return out

    def push(self, local: Path, remote: str, chunk_bytes: int = 192 * 1024) -> None:
        """Stream local as 76-column base64 into `head -c <N> | base64 -d`, verifying each chunk.

        Short lines stay under the N_TTY 4095-byte canonical limit and avoid heredoc PS2 deadlocks.
        """
        total = local.stat().st_size
        tmp = shlex.quote(f"{remote}.chk")
        self.checked(f": > {shlex.quote(remote)}", f"init {remote}")
        sent = 0
        with local.open("rb") as f:
            while raw := f.read(chunk_bytes):
                b64 = base64.encodebytes(raw)
                for attempt in range(3):
                    self._seq += 1
                    tag = f"PUT_{self._seq}_{os.getpid()}"
                    self.ser.write((
                        f"printf '__R_{tag}__\\n'; head -c {len(b64)} | base64 -d > {tmp}; rc=$?; "
                        f"sh=$(sha256sum {tmp} 2>/dev/null | awk '{{print $1}}'); "
                        f"printf '\\n__D_{tag}__%s__%d__\\n' \"${{sh:-0}}\" \"$rc\"\n"
                    ).encode("ascii"))
                    self.ser.flush()
                    self._read_match(f"__R_{tag}__".encode("ascii"), None, 15.0, "chunk ready")
                    for off in range(0, len(b64), 4096):  # 4 KiB writes keep the gadget buffer smooth
                        self.ser.write(b64[off : off + 4096])
                    self.ser.flush()
                    m = self._read_match(f"__D_{tag}__".encode("ascii"),
                                         re.compile(rf"__D_{tag}__([0-9a-f]{{64}})__(\d+)__"), 60.0, "chunk digest")
                    assert m is not None
                    if m.group(2) == "0" and m.group(1) == lib.sha256_bytes(raw):
                        self.checked(f"cat {tmp} >> {shlex.quote(remote)} && rm -f {tmp}", "append verified chunk")
                        break
                    self.run(f"rm -f {tmp}", 10.0)
                    if attempt == 2:
                        raise SystemExit(f"error: chunk transfer failed at offset {sent} for {local.name}")
                sent += len(raw)
                print(f"\r  Uploading {local.name}: {sent // 1024:,}/{total // 1024:,} KiB ({100.0 * sent / max(1, total):5.1f}%)",
                      end="", flush=True)
        print("", flush=True)

    def update_volume(self, dev: str, stage: str) -> tuple[int | None, str]:
        return self.run(f"ubiupdatevol {shlex.quote(dev)} {shlex.quote(stage)} && sync", 180.0)

    def pull_volume(self, dev: str, size: int, dest: Path, chunk_bytes: int = 192 * 1024) -> str:
        """Stream size bytes of dev into dest as chunked base64, then verify the full SHA-256."""
        exp_sha = lib.remote_sha256(self, dev, f"hash {dev}", size=size)
        bs = 4096
        if chunk_bytes % bs:
            raise ValueError("chunk_bytes must be a multiple of 4096")
        dest.parent.mkdir(parents=True, exist_ok=True)
        got = 0
        with dest.open("wb") as out_f:
            while got < size:
                want = min(chunk_bytes, size - got)
                cmd = (f"dd if={shlex.quote(dev)} bs={bs} skip={got // bs} count={(want + bs - 1) // bs} 2>/dev/null "
                       f"| head -c {want} | base64")
                for attempt in range(3):
                    rc, b64 = self.run(cmd, 60.0)
                    try:
                        raw = base64.b64decode("".join(b64.split()), validate=True) if rc == 0 else b""
                    except ValueError:
                        raw = b""
                    if len(raw) == want:
                        out_f.write(raw)
                        break
                    if attempt == 2:
                        raise SystemExit(f"error: backup read failed at offset {got} of {dev}")
                got += want
                print(f"\r  Backing up {dest.name}: {got // 1024:,}/{size // 1024:,} KiB ({100.0 * got / max(1, size):5.1f}%)",
                      end="", flush=True)
        print("", flush=True)
        got_sha = lib.sha256_file(dest)
        if got_sha != exp_sha:
            raise SystemExit(f"error: backup SHA-256 mismatch for {dest.name} (exp={exp_sha}, got={got_sha})")
        return got_sha


def wait_for_gadget_console(explicit_port: str | None, wait_s: float) -> GadgetConsole:
    if explicit_port:
        return GadgetConsole(explicit_port)
    deadline = time.monotonic() + wait_s
    printed = False
    while time.monotonic() < deadline:
        ports = discover_cdc_ports()
        if len(ports) > 1:
            raise SystemExit(f"error: multiple USB gadget serial ports found ({ports}); pass --tty <port>")
        if ports:
            try:
                return GadgetConsole(ports[0])
            except Exception:
                pass
        if not printed:
            print("  Waiting for Linux USB CDC-ACM installer console (0525:a4a7)...", flush=True)
            printed = True
        time.sleep(0.5)
    raise SystemExit("error: timed out waiting for Linux USB CDC-ACM console; pass --tty if already up")


def seed_userdata(con: GadgetConsole, files: dict[str, Path]) -> None:
    """Copy credentials to /data/techo5-linux/ on ubi0:userdata (mode 0600)."""
    print("  Seeding Wi-Fi / SSH credentials onto ubi0:userdata...", flush=True)
    con.checked("mkdir -p /mnt/data && mount -t ubifs -o rw,noatime ubi0:userdata /mnt/data", "mount userdata")
    ok = False
    try:
        con.checked("mkdir -p -m 0700 /mnt/data/techo5-linux", "mkdir /mnt/data/techo5-linux")
        for name, local in files.items():
            dest = f"/mnt/data/techo5-linux/{name}"
            lib.push_verified(con, local, dest)
            con.checked(f"chmod 0600 {dest}", f"chmod {name}")
        ok = True
    finally:
        rc, out = con.run("sync && umount /mnt/data", 30.0)
        if ok and rc != 0:
            raise SystemExit(f"error: failed unmounting /mnt/data (rc={rc}): {out}")


def install_main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser(
        prog="echo64-install.py",
        description="USB RAM-boot installer for 64-bit echo64 on Echo Dot 5 (cannoli) and Echo Pop (churro).",
        epilog="Zero-flash RAM boot of a test FIT: echo64-install.py ramboot --help",
    )
    ap.add_argument("--device", choices=sorted(BOARDS), required=True, help="Target Echo board")
    ap.add_argument("--boot", type=Path, required=True, help="Path to <board>-612-boot-a.itb")
    ap.add_argument("--system", type=Path, required=True, help="Path to system-alpine-3.25.sqfs")
    ap.add_argument("--uboot-a", type=Path, required=True, help="Path to unlocked uboot_a.img (from patch-uboot-unlocked.py)")
    ap.add_argument("--uboot-ram", type=Path, default=None, help="Path to unlocked --fastboot U-Boot image for BL2 RAM load")
    ap.add_argument("--firebreak", type=Path, default=None, help="Path to local firebreak checkout (for BL2 RAM upload)")
    ap.add_argument("--skip-bl2", action="store_true", help="Unit is already in unlocked fastboot; skip BL2 RAM upload")
    ap.add_argument("--tty", default=None, help="Attach directly to an already-booted USB rescue console")
    ap.add_argument("--backup", type=Path, default=None, help="Directory to store pre-flash UBI backup (required unless --no-backup)")
    ap.add_argument("--no-backup", action="store_true", help="Skip pre-flash UBI volume backup (still saves a uboot_a rollback copy, "
                    "kept in ./echo64-uboot-rollback-<UTC time>/ if flashing fails)")
    ap.add_argument("--backup-system", action="store_true", help="Also back up stock system_a (~100+ MiB, slower)")
    ap.add_argument("--tee", type=Path, default=None, help="Optional 8349 tee1/tee2 image to upgrade old BL31 if mismatched")
    ap.add_argument("--allow-old-tee", action="store_true", help="Proceed even if tee1/tee2 do not match 8349")
    ap.add_argument("--wifi", type=Path, default=None, help="Optional wpa_supplicant.conf to seed onto /data/techo5-linux/")
    ap.add_argument("--ssh-key", type=Path, default=None, help="Optional SSH authorized_keys to seed onto /data/techo5-linux/")
    ap.add_argument("--wait", type=float, default=60.0, help="Wait timeout in seconds for BL2 / fastboot / USB console")
    ap.add_argument("--dry-run", action="store_true", help="Validate all local artifacts and exit without touching USB")
    ap.add_argument("--yes", action="store_true", help="Skip interactive WRITE confirmation prompt")
    ap.add_argument("--reboot", action="store_true", help="Reboot into 64-bit echo64 after verified install")
    args = ap.parse_args(argv)

    board = BOARDS[args.device]
    if not args.no_backup and args.backup is None:
        raise SystemExit("error: pass --backup <dir> (or --no-backup explicitly)")
    boot_size, system_size = lib.check_images(args.boot, args.system)
    seeds = {name: p for name, p in (("wpa_supplicant.conf", args.wifi), ("authorized_keys", args.ssh_key)) if p is not None}
    for p in seeds.values():
        if not p.is_file():
            raise SystemExit(f"error: seed file not found: {p}")
    load_unlocked_uboot(args.uboot_a, board, fastboot_env=False)
    if not args.tty and not args.skip_bl2:
        if args.uboot_ram is None or args.firebreak is None:
            raise SystemExit("error: --uboot-ram and --firebreak are required unless --skip-bl2 or --tty is set")
        load_unlocked_uboot(args.uboot_ram, board, fastboot_env=True)
    if args.tee is not None:
        lib.check_tee_image(args.tee, board)

    ram_fit = enable_fit_install_mode(args.boot.read_bytes())
    print(f"[1/6] Local artifacts verified for {board.name} (RAM FIT={len(ram_fit):,} B, system_a={system_size:,} B).", flush=True)
    if args.dry_run:
        print("Dry-run passed cleanly (no USB/flash actions performed).")
        return 0

    if args.tty:
        print(f"[2-3/6] Attaching directly to rescue console {args.tty}...", flush=True)
    else:
        if args.skip_bl2:
            print("[2/6] Skipping BL2 upload (--skip-bl2).", flush=True)
        else:
            print(f"[2/6] Uploading {args.uboot_ram.name} to RAM via BL2...", flush=True)
            lib.bl2_upload(args.firebreak, args.uboot_ram, args.wait)
        print("[3/6] RAM-booting Linux 6.12 installer FIT over fastboot (zero flash touched)...", flush=True)
        lib.fastboot_boot(ram_fit, (board.fastboot_pid,), args.wait, product=board.name)

    temp_backup_dir: Path | None = None
    orig_uboot_path: Path | None = None
    flash_started = False
    install_ok = False
    con = wait_for_gadget_console(args.tty, args.wait)
    try:
        print(f"[4/6] Connected to USB installer console ({con.port_path}); verifying hardware & UBI...", flush=True)
        compat = con.checked("tr '\\0' '\\n' < /proc/device-tree/compatible", "read DT compatible")
        if board.compatible not in compat.splitlines():
            raise SystemExit(f"error: live board compatible {compat.splitlines()} does not match {board.compatible!r}")
        lib.check_ubi_writable(con)
        con.checked("command -v ubiupdatevol", "verify ubiupdatevol in stage-1 initramfs")
        vols = lib.list_volumes(con)
        lib.require_volumes(vols, {"boot_a": boot_size, "system_a": system_size, "uboot_a": UBOOT_SIZE})

        need_tee = lib.tee_mismatches(con, vols, board, allow_missing=args.allow_old_tee)
        if need_tee and args.tee is None and not args.allow_old_tee:
            raise SystemExit(f"error: {need_tee} do not match 8349 BL31 ({board.tee_sha256}); "
                             "pass --tee <8349-tee.img> to update them safely or --allow-old-tee")

        if args.no_backup:
            backup_dir = temp_backup_dir = Path(tempfile.mkdtemp(prefix="echo64-uboot-rollback-"))
        else:
            backup_dir = args.backup
            backup_dir.mkdir(parents=True, exist_ok=True)

        uboot_vol = vols["uboot_a"]
        if not uboot_vol.updating and uboot_vol.used > 0:
            orig_uboot_path = lib.unique_path(backup_dir, "uboot_a.orig.img")
            if args.no_backup:
                print(f"  Saving uboot_a rollback copy ({uboot_vol.used:,} B)...", flush=True)
                con.pull_volume(uboot_vol.dev, uboot_vol.used, orig_uboot_path)

        if not args.no_backup:
            print(f"  Streaming pre-flash UBI backup to {backup_dir}...", flush=True)
            backup_list = ["uboot_a", "boot_a", "tee1", "tee2", "mcupm_a", "scp_a"] + (["system_a"] if args.backup_system else [])
            for v in (vols[n] for n in backup_list if n in vols):
                if v.updating or v.used == 0:
                    print(f"  Skipping backup of {v.name} (used={v.used}, updating={v.updating})", flush=True)
                    continue
                out = orig_uboot_path if v.name == "uboot_a" else lib.unique_path(backup_dir, f"{v.name}.orig.img")
                con.pull_volume(v.dev, v.used, out)

        tee_writes = need_tee if args.tee is not None else []
        if not args.yes and not lib.confirm_write(
            [f"Ready to flash 64-bit echo64 onto {board.name}:",
             f"  - boot_a   ({vols['boot_a'].dev}): {args.boot} ({boot_size:,} B / {vols['boot_a'].capacity:,} B)",
             f"  - system_a ({vols['system_a'].dev}): {args.system} ({system_size:,} B / {vols['system_a'].capacity:,} B)"]
            + ([f"  - {'/'.join(tee_writes)}: {args.tee}  [WARNING: ONE-WAY MT8519 anti-rollback eFuse update!]"] if tee_writes else [])
            + [f"  - uboot_a  ({uboot_vol.dev}): {args.uboot_a} ({UBOOT_SIZE:,} B / {uboot_vol.capacity:,} B)"]
        ):
            return 1

        old_sigint = signal.signal(signal.SIGINT, signal.SIG_IGN)
        try:
            print("[5/6] Flashing echo64 to slot A (boot_a -> system_a -> uboot_a LAST)...", flush=True)
            con.checked("mkdir -p /tmp/e64", "create tmp dir")
            flash_started = True
            lib.flash_verified(con, vols["boot_a"].dev, "boot_a", args.boot, "/tmp/e64/boot_a.itb")
            lib.flash_verified(con, vols["system_a"].dev, "system_a", args.system, "/tmp/e64/system_a.sqfs")
            for tname in tee_writes:
                lib.flash_verified(con, vols[tname].dev, tname, args.tee, f"/tmp/e64/{tname}.img")
            if seeds:
                seed_userdata(con, seeds)
            lib.flash_verified(con, uboot_vol.dev, "uboot_a", args.uboot_a, "/tmp/e64/uboot_a.img", rollback=orig_uboot_path)
            install_ok = True
        finally:
            signal.signal(signal.SIGINT, old_sigint)

        print("[6/6] Installation verified OK!", flush=True)
        if args.reboot:
            print("Rebooting unit into 64-bit echo64...", flush=True)
            con.run("sync && reboot -f", 5.0)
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
                    print(f"IMPORTANT: could not copy original uboot_a ({exc}); it remains at {orig_uboot_path}",
                          file=sys.stderr, flush=True)
            if not keep_temp:
                shutil.rmtree(temp_backup_dir, ignore_errors=True)


# --- ramboot: zero-flash RAM boot of a test FIT ------------------------------------------------


def usb_present(vid: int, pid: int) -> bool:
    import usb.core

    return usb.core.find(idVendor=vid, idProduct=pid) is not None


def fastboot_probe(pid: int) -> str | None:
    try:
        tr = lib.PyUSBTransport(lib.FASTBOOT_VID, pid, timeout_ms=1500)
    except Exception:
        return None
    try:
        code, prod = lib.fb_cmd(tr, "getvar:product")
        return f"{code}:{prod}"
    except Exception:
        return None
    finally:
        tr.close()


def watch_usb(board: Board, secs: float = 25.0) -> int:
    """0 = Linux gadget console or warm reboot seen, 2 = fastboot came back (bootm failed), 3 = nothing."""
    fb = f"{lib.FASTBOOT_VID:04x}:{board.fastboot_pid:04x}"
    print(f"Watching USB for {secs:.0f}s (0e8d:2000 = reboot; 0525:a4a7 = Linux console; {fb} = bootm error)...", flush=True)
    t0 = time.monotonic()
    probed = False
    while (dt := time.monotonic() - t0) < secs:
        if usb_present(*lib.BL2_USB_ID):
            print(f"  [+{dt:.2f}s] BL2 detected (0e8d:2000): warm reboot.", flush=True)
            return 0
        if any(usb_present(*ids) for ids in lib.GADGET_USB_IDS):
            print(f"  [+{dt:.2f}s] USB gadget serial detected (0525:a4a7/a4a6): Linux 6.12 shell up!", flush=True)
            return 0
        if not probed and dt >= 2.5:
            probed = True
            res = fastboot_probe(board.fastboot_pid)
            if res is not None:
                print(f"  [+{dt:.2f}s] Fastboot re-entered ({res}): do_bootm() returned an error.", flush=True)
                return 2
            print(f"  [+{dt:.2f}s] Fastboot exited: U-Boot jumped into Linux 6.12 arm64.", flush=True)
        time.sleep(0.03)
    print(f"  [+{secs:.1f}s] No USB gadget serial or reboot seen.", flush=True)
    return 3


def ramboot_main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser(
        prog="echo64-install.py ramboot",
        description="RAM-boot an unsigned arm64 FIT over USB (BL2 -> unlocked fastboot U-Boot -> fastboot boot). "
                    "Writes no flash. Exit 0 = booted or rebooted, 2 = bootm failed, 3 = no USB response.",
    )
    ap.add_argument("fit", type=Path, help="Path to FIT image (e.g. out/cannoli-612-boot-a.itb)")
    ap.add_argument("--device", choices=sorted(BOARDS), default=None, help="Target board (default: detected from --uboot)")
    ap.add_argument("--uboot", type=Path, default=REPO_ROOT / "out" / "uboot-unlocked-fastboot.img",
                    help="Unlocked --fastboot U-Boot image (default: out/uboot-unlocked-fastboot.img)")
    ap.add_argument("--firebreak", type=Path, required=True, help="Path to local firebreak checkout")
    ap.add_argument("--power-cycle-url", default=None,
                    help="HTTP URL to GET once BL2 listens, e.g. a smart plug's timed power-off endpoint")
    ap.add_argument("--wait", type=float, default=300.0, help="Seconds to wait for BL2 USB window (default: 300)")
    args = ap.parse_args(argv)

    for label, p in (("FIT image", args.fit), ("U-Boot image", args.uboot)):
        if not p.is_file():
            raise SystemExit(f"error: missing {label} {p}")
    fit = args.fit.read_bytes()
    if fit[:4] != lib.FIT_MAGIC:
        raise SystemExit(f"error: {args.fit} does not start with FIT magic 0xd00dfeed")
    uboot = args.uboot.read_bytes()
    candidates = [BOARDS[args.device]] if args.device else list(BOARDS.values())
    errors: list[str] = []
    for board in candidates:
        try:
            lib.validate_unlocked_uboot(uboot, board, fastboot_env=True)
            break
        except ValueError as exc:
            errors.append(f"{board.name}: {exc}")
    else:
        raise SystemExit(f"error: {args.uboot} is not an unlocked fastboot U-Boot ({'; '.join(errors)})")

    def power_cycle() -> None:
        time.sleep(0.5)
        print(f"  Requesting power cycle via {args.power_cycle_url}...", flush=True)
        with urllib.request.urlopen(args.power_cycle_url, timeout=5) as r:
            print(f"  Response: {r.read().decode(errors='replace').strip()}", flush=True)

    print(f"FIT image: {args.fit.name} ({len(fit):,} B) for {board.name}", flush=True)
    if args.power_cycle_url is None:
        print("STEP 1: unplug & replug power when BL2 starts listening.", flush=True)
    lib.bl2_upload(args.firebreak, args.uboot, args.wait, on_listen=power_cycle if args.power_cycle_url else None)
    print("STEP 2: booting the FIT over fastboot...", flush=True)
    lib.fastboot_boot(fit, (board.fastboot_pid,), 20.0)
    return watch_usb(board)


def main(argv: list[str] | None = None) -> int:
    argv = sys.argv[1:] if argv is None else argv
    if argv[:1] == ["ramboot"]:
        return ramboot_main(argv[1:])
    return install_main(argv)


if __name__ == "__main__":
    raise SystemExit(lib.run_main(main))
