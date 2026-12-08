# SPDX-License-Identifier: GPL-2.0-only
"""Canonical echo64 board table and shared host-side helpers.

BOARDS must stay byte-identical to the C table in aports/echo64-base/echo64-slot-ctl.c;
scripts/tests/test_slot_ctl.py compiles that file and asserts parity.

Offsets into the 8349 shadowed uboot_a FIT: `*_off` fields are file offsets, `*_poff`
fields are relative to the U-Boot payload at PAYLOAD_OFF.

Validation helpers raise ValueError; run_main() turns that into a clean CLI error. Remote
helpers take any transport implementing Remote (USB gadget console or SSH).
"""
from __future__ import annotations

import ctypes
import hashlib
import os
import re
import shlex
import struct
import subprocess
import sys
import threading
import time
from dataclasses import dataclass
from pathlib import Path
from typing import Callable, NamedTuple, Protocol

UBOOT_SIZE = 1032192
PAYLOAD_OFF = 0xCC
UBOOT_LEB_SIZE = 258048  # 0x3F000
UBOOT_SLOT_LEB = 3  # every slot-switch byte lies in this LEB
BOOT_LIMIT = 0xD0B000

UNLOCK_POFF = 0x14960
UNLOCK_NEW = bytes.fromhex("20008052c0035fd6")  # mov w0, #1; ret

# Default-slot branch pairs in the boot-slot selector
SLOT_A_BRANCHES = (bytes.fromhex("01020054"), bytes.fromhex("81010054"))
SLOT_B_BRANCHES = (bytes.fromhex("a1000054"), bytes.fromhex("80010054"))

# default_environment edits; same length so no early double NUL ends the table
ENV_BOOTDELAY = (b"bootdelay=-2\0", b"bootdelay=03\0")
ENV_MTK_BOOT = (
    b"mtk_boot=run boot_rd_img;bootm ${loadaddr}#${loadcfg};reset\0",
    b"mtk_boot=fastboot usb 0;fastboot usb 0;                    \0",  # twice: re-enter if bootm fails
)

FIT_MAGIC = b"\xd0\x0d\xfe\xed"
SQUASHFS_MAGIC = b"hsqs"
SHADOW_MARKER = b"/images/archive/kernel-1"

FASTBOOT_VID = 0x1949
BL2_USB_ID = (0x0E8D, 0x2000)
GADGET_USB_IDS = ((0x0525, 0xA4A7), (0x0525, 0xA4A6))  # Linux g_serial CDC-ACM


@dataclass(frozen=True)
class Board:
    name: str
    model: str
    compatible: str
    fastboot_pid: int
    payload_len: int
    hash_off: int  # /images/kernel-1/hash-1 value (SHA-256 of the payload)
    branch_offs: tuple[int, int]  # the two slot-select branch instructions
    unlock_old: bytes  # stock bytes at UNLOCK_POFF
    bootdelay_poff: int  # "bootdelay=-2" in default_environment
    mtk_boot_poff: int  # "mtk_boot=..." in default_environment
    tee_size: int
    tee_sha256: str  # 8349 tee1/tee2 (BL31) required for AArch64 SMP boot


BOARDS: dict[str, Board] = {
    "cannoli": Board(
        name="cannoli",
        model="Echo Dot 5th Gen",
        compatible="amazon,cannoli",
        fastboot_pid=0x0660,
        payload_len=988520,
        hash_off=0xF16BC,
        branch_offs=(PAYLOAD_OFF + 0xD5634, PAYLOAD_OFF + 0xD5644),
        unlock_old=bytes.fromhex("fd7bbfa9a00700f0"),
        bootdelay_poff=0xA691E,
        mtk_boot_poff=0xA692B,
        tee_size=647168,
        tee_sha256="b3be918bb0e3dd74e5e7b436809bfd83b9667e9ce58c0081e29aa8d78e7199d6",
    ),
    "churro": Board(
        name="churro",
        model="Echo Pop 1st Gen",
        compatible="amazon,churro",
        fastboot_pid=0x0690,
        payload_len=982128,
        hash_off=0xEFDC4,
        branch_offs=(PAYLOAD_OFF + 0xD5254, PAYLOAD_OFF + 0xD5264),
        unlock_old=bytes.fromhex("fd7bbfa9a00700b0"),
        bootdelay_poff=0xA644D,
        mtk_boot_poff=0xA645A,
        tee_size=647168,
        tee_sha256="064d2aa419f807e3b242e97be63cdd76fb0beeca4f104aa9c19db8e6777047f4",
    ),
}

# Known 8349 shadowed uboot_a images sharing the verified U-Boot layouts
KNOWN_UBOOT = {
    "05881ce6e338b1726c62c5665a4dfcb35a6c63bd513883acb190bc28cb0a2631": "cannoli 8349 root-a (slot A default)",
    "f6103b5d95a6c885762795593411d77497c9e67a2823e79d426128644a03a246": "cannoli techo5-dot 8349 uboot_a (slot B default)",
    "e46093154a55433f10a93ad6ec45ffa4def019bc679cd0cc8e2a445efe3eed9a": "cannoli techo5-dot 8349 uboot_a (TECHO5-only)",
    "9c7bb0afefbc5cd1c6d6b6fd043fb58f4fce75054aff577e87aa6ae569acc42d": "churro 8349 root-a (shadowed, i2c3 Vol+ hook)",
}

SHA256_RE = re.compile(r"^[0-9a-f]{64}$")
UBI_NODE_RE = re.compile(r"^ubi0_\d+$")


def run_main(main: Callable[[], int]) -> int:
    """Run a CLI main(), turning validation errors into a clean error exit."""
    try:
        return main()
    except ValueError as exc:
        raise SystemExit(f"error: {exc}") from None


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


def unique_path(directory: Path, filename: str) -> Path:
    """directory/filename, or a timestamped sibling if that already exists."""
    directory.mkdir(parents=True, exist_ok=True)
    target = directory / filename
    if target.exists():
        stamp = time.strftime("%Y%m%d-%H%M%S")
        return directory / f"{target.stem}.{stamp}{target.suffix}"
    return target


# --- U-Boot patching ---------------------------------------------------------------------------


class Patch(NamedTuple):
    off: int  # file offset
    old: bytes
    new: bytes
    desc: str


def check_uboot(raw: bytes, board: Board) -> None:
    """Size, FIT magic, shadowed layout, and a hash-1 that matches the payload."""
    if len(raw) != UBOOT_SIZE:
        raise ValueError(f"uboot_a size is {len(raw)} B, expected {UBOOT_SIZE} B for {board.name}")
    if raw[:4] != FIT_MAGIC:
        raise ValueError("uboot_a does not start with FIT magic 0xd00dfeed")
    if SHADOW_MARKER not in raw:
        raise ValueError(
            "uboot_a is not a shadowed FIT (/images/archive/kernel-1 missing); BL2 rejects a patched "
            "unshadowed image, so start from the shadowed root-a uboot_a.img"
        )
    payload = raw[PAYLOAD_OFF : PAYLOAD_OFF + board.payload_len]
    if hashlib.sha256(payload).digest() != raw[board.hash_off : board.hash_off + 32]:
        raise ValueError(f"uboot_a hash-1 mismatch at 0x{board.hash_off:x} for {board.name}")


def is_unlocked(raw: bytes) -> bool:
    return raw[PAYLOAD_OFF + UNLOCK_POFF : PAYLOAD_OFF + UNLOCK_POFF + 8] == UNLOCK_NEW


def branch_pair(raw: bytes, board: Board) -> tuple[bytes, bytes]:
    return tuple(raw[off : off + 4] for off in board.branch_offs)  # type: ignore[return-value]


def unlock_patches(board: Board, *, interactive: bool = False, fastboot: bool = False) -> list[Patch]:
    patches = [Patch(PAYLOAD_OFF + UNLOCK_POFF, board.unlock_old, UNLOCK_NEW,
                     "amzn_target_is_unlocked() -> 1 (skip FIT conf sig verify & unlock fastboot)")]
    if interactive:
        patches.append(Patch(PAYLOAD_OFF + board.bootdelay_poff, *ENV_BOOTDELAY,
                             "default_environment: bootdelay=-2 -> 03 (3 s interactive prompt)"))
    if fastboot:
        patches.append(Patch(PAYLOAD_OFF + board.mtk_boot_poff, *ENV_MTK_BOOT,
                             "default_environment: mtk_boot -> fastboot usb 0"))
    return patches


def slot_a_patches(board: Board, old_pair: tuple[bytes, bytes]) -> list[Patch]:
    return [Patch(off, old, new, f"default slot A at 0x{off:x}")
            for off, old, new in zip(board.branch_offs, old_pair, SLOT_A_BRANCHES)]


def apply_uboot_patches(raw: bytes, board: Board, patches: list[Patch]) -> bytes:
    """Apply byte-verified patches, recompute hash-1, and refuse any other change."""
    check_uboot(raw, board)
    data = bytearray(raw)
    for p in patches:
        if len(p.old) != len(p.new):
            raise ValueError(f"patch length mismatch at 0x{p.off:x}")
        cur = bytes(data[p.off : p.off + len(p.old)])
        if cur != p.old:
            raise ValueError(f"unexpected bytes at 0x{p.off:x} ({p.desc}): found {cur.hex()}, expected {p.old.hex()}")
        data[p.off : p.off + len(p.new)] = p.new
    data[board.hash_off : board.hash_off + 32] = hashlib.sha256(data[PAYLOAD_OFF : PAYLOAD_OFF + board.payload_len]).digest()
    restored = bytearray(data)
    for off, size in [(p.off, len(p.new)) for p in patches] + [(board.hash_off, 32)]:
        restored[off : off + size] = raw[off : off + size]
    if restored != raw:
        raise RuntimeError("internal error: byte changed outside the patched ranges")
    return bytes(data)


def patch_uboot(raw: bytes, board: Board, *, interactive: bool = False, fastboot: bool = False) -> bytes:
    return apply_uboot_patches(raw, board, unlock_patches(board, interactive=interactive, fastboot=fastboot))


def validate_unlocked_uboot(raw: bytes, board: Board, *, fastboot_env: bool) -> None:
    """A patched image for this board; fastboot_env selects the RAM (True) or NAND (False) build."""
    check_uboot(raw, board)
    if not is_unlocked(raw):
        raise ValueError(f"not unlocked (run scripts/patch-uboot-unlocked.py --device {board.name} first)")
    at = PAYLOAD_OFF + board.mtk_boot_poff
    has_fb = raw[at : at + len(ENV_MTK_BOOT[1])] == ENV_MTK_BOOT[1]
    if fastboot_env and not has_fb:
        raise ValueError("lacks the fastboot mtk_boot env (build with patch-uboot-unlocked.py --fastboot)")
    if not fastboot_env and has_fb:
        raise ValueError("has the fastboot-only mtk_boot env; refusing to flash a RAM U-Boot onto NAND uboot_a")


# --- UBI and remote flashing -------------------------------------------------------------------


@dataclass(frozen=True)
class UBIVolume:
    node: str
    dev: str
    name: str
    used: int
    capacity: int
    updating: bool


class Remote(Protocol):
    """Shell on the unit: GadgetConsole (USB) or SshClient."""

    def run(self, cmd: str, timeout: float = 60.0) -> tuple[int, str]: ...

    def checked(self, cmd: str, what: str, timeout: float = 60.0) -> str: ...

    def push(self, local: Path, remote: str) -> None: ...

    def update_volume(self, dev: str, stage: str) -> tuple[int | None, str]:
        """Write stage into dev; (rc or None on timeout, log)."""
        ...


UBI_LIST_CMD = (
    "for d in /sys/class/ubi/ubi0/ubi0_*; do "
    "[ -f \"$d/name\" ] && echo \"${d##*/} $(cat $d/name) $(cat $d/data_bytes) "
    "$(cat $d/reserved_ebs) $(cat $d/usable_eb_size) $(cat $d/upd_marker)\"; done"
)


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


def list_volumes(remote: Remote) -> dict[str, UBIVolume]:
    return parse_volumes(remote.checked(UBI_LIST_CMD, "enumerate ubi0 volumes"))


def remote_sha256(remote: Remote, path: str, what: str, *, size: int | None = None, timeout: float = 180.0) -> str:
    src = f"head -c {size} {shlex.quote(path)} | sha256sum" if size is not None else f"sha256sum {shlex.quote(path)}"
    return require_sha256(remote.checked(src, what, timeout), what)


def check_images(boot: Path, system: Path) -> tuple[int, int]:
    """Local boot_a FIT and system_a SquashFS magics and boot_a limit; returns their sizes."""
    for label, p, magic in (("boot_a FIT", boot, FIT_MAGIC), ("system_a SquashFS", system, SQUASHFS_MAGIC)):
        if not p.is_file():
            raise SystemExit(f"error: {label} not found: {p}")
        with p.open("rb") as f:
            if f.read(4) != magic:
                raise SystemExit(f"error: {p} has wrong magic for {label}")
    boot_size = boot.stat().st_size
    if boot_size > BOOT_LIMIT:
        raise SystemExit(f"error: {boot} ({boot_size:,} B) exceeds boot_a limit ({BOOT_LIMIT:,} B)")
    return boot_size, system.stat().st_size


def check_tee_image(path: Path, board: Board) -> None:
    if not path.is_file() or path.stat().st_size != board.tee_size:
        raise SystemExit(f"error: --tee must be {board.tee_size} B")
    if sha256_file(path) != board.tee_sha256:
        raise SystemExit(f"error: --tee SHA-256 does not match 8349 {board.name} tee ({board.tee_sha256})")


def check_ubi_writable(remote: Remote) -> None:
    ro_mode = remote.checked("cat /sys/class/ubi/ubi0/ro_mode", "check ubi0 ro_mode")
    if ro_mode != "0":
        raise SystemExit(f"error: ubi0 is read-only (ro_mode={ro_mode})")


def require_volumes(vols: dict[str, UBIVolume], sizes: dict[str, int], *, idle: bool = False) -> None:
    """Each named volume exists and holds its image; idle also refuses an interrupted update."""
    for name, size in sizes.items():
        v = vols.get(name)
        if v is None:
            raise SystemExit(f"error: UBI volume {name!r} missing on ubi0")
        if idle and v.updating:
            raise SystemExit(f"error: UBI volume {name!r} has upd_marker=1 (interrupted update); recover it first")
        if size > v.capacity:
            raise SystemExit(f"error: {name} image ({size:,} B) exceeds volume capacity ({v.capacity:,} B)")


def tee_mismatches(remote: Remote, vols: dict[str, UBIVolume], board: Board, *, allow_missing: bool = False) -> list[str]:
    """tee1/tee2 volumes that do not hold the 8349 BL31."""
    bad: list[str] = []
    for name in ("tee1", "tee2"):
        v = vols.get(name)
        if v is None:
            if allow_missing:
                continue
            raise SystemExit(f"error: UBI volume {name!r} missing on ubi0 (pass --allow-old-tee to skip)")
        if v.updating or v.used < board.tee_size or remote_sha256(remote, v.dev, name, size=board.tee_size) != board.tee_sha256:
            bad.append(name)
    return bad


def confirm_write(lines: list[str], prompt: str = "Type WRITE to begin flashing: ") -> bool:
    print()
    for line in lines:
        print(line)
    if input(prompt).strip() == "WRITE":
        return True
    print("Aborted (no flash writes performed).")
    return False


def push_verified(remote: Remote, local: Path, path: str) -> str:
    """Push local to path on the unit and check its SHA-256 there."""
    exp = sha256_file(local)
    remote.push(local, path)
    got = remote_sha256(remote, path, f"verify staged {local.name}")
    if got != exp:
        remote.run(f"rm -f {shlex.quote(path)}", 10.0)
        raise SystemExit(f"error: staged SHA-256 mismatch for {path} (exp={exp}, got={got}); flash untouched")
    return exp


def flash_verified(remote: Remote, dev: str, name: str, local: Path, stage: str, *, rollback: Path | None = None) -> str:
    """Stage, write, and read back a UBI volume; rewrite rollback and fail if the readback differs."""
    exp = push_verified(remote, local, stage)
    print(f"  Writing {name} ({dev})...", flush=True)
    rc, log = remote.update_volume(dev, stage)
    remote.run(f"rm -f {shlex.quote(stage)}", 10.0)
    if rc is None:
        raise SystemExit(f"error: timed out writing {name}. Do NOT reboot until you verify {dev}!")
    got = remote_sha256(remote, dev, f"readback {name}", size=local.stat().st_size)
    if rc == 0 and got == exp:
        print(f"  Verified {name} ({dev}): sha256={got[:16]}... OK", flush=True)
        return got

    print(f"ERROR: {name} write/readback failed (rc={rc}, exp={exp}, got={got}, log={log!r})", file=sys.stderr)
    if rollback is not None:
        print(f"  Rolling back {name} from {rollback}...", file=sys.stderr, flush=True)
        flash_verified(remote, dev, name, rollback, stage)
        raise SystemExit(f"error: {name} write failed; original {name} restored and verified.")
    raise SystemExit(f"CRITICAL: {name} write/readback failed! Do NOT reboot before restoring {name}!")


# --- BL2 and fastboot over USB -----------------------------------------------------------------

BL2_LISTENING = "Listening for MT8519 BL2"
BL2_SNIPPET = f"""
import sys
from firebreak.mediatek import bl2
data = open(sys.argv[1], "rb").read()
print("{BL2_LISTENING} (0e8d:2000); power on the unit now...", flush=True)
with bl2.listen(float(sys.argv[2])) as port:
    bl2.upload(port, data)
print("BL2 RAM upload complete.", flush=True)
"""


def bl2_upload(firebreak: Path, image: Path, wait_s: float, *, on_listen: Callable[[], None] | None = None) -> None:
    """Upload image into RAM through an external firebreak checkout; on_listen runs once BL2 listens."""
    if not firebreak.is_dir():
        raise SystemExit(f"error: --firebreak directory not found: {firebreak}")
    cmd = ["uv", "run", "--project", str(firebreak), "python", "-c", BL2_SNIPPET, str(image), str(wait_s)]
    with subprocess.Popen(cmd, stdout=subprocess.PIPE, text=True, bufsize=1) as proc:
        assert proc.stdout is not None
        for line in proc.stdout:
            print(line, end="", flush=True)
            if on_listen is not None and line.startswith(BL2_LISTENING):
                threading.Thread(target=on_listen, daemon=True).start()
                on_listen = None
    if proc.returncode != 0:
        raise SystemExit(f"error: BL2 upload failed (rc={proc.returncode})")


FB_IFACE = (0xFF, 0x42, 0x03)
FB_CHUNK = 65536


class PyUSBTransport:
    def __init__(self, vid: int, pid: int, timeout_ms: int = 10000):
        import usb.core
        import usb.util

        self.usb_util = usb.util
        self.timeout_ms = timeout_ms
        dev = usb.core.find(idVendor=vid, idProduct=pid)
        if dev is None:
            raise LookupError("device not found")
        self.dev = dev
        try:
            dev.set_configuration()
        except Exception:
            pass
        intf = next((i for i in dev.get_active_configuration()
                     if (i.bInterfaceClass, i.bInterfaceSubClass, i.bInterfaceProtocol) == FB_IFACE), None)
        if intf is None:
            raise RuntimeError("fastboot interface (ff/42/03) not found")
        self.intf_num = intf.bInterfaceNumber
        try:
            if dev.is_kernel_driver_active(self.intf_num):
                dev.detach_kernel_driver(self.intf_num)
        except Exception:
            pass
        usb.util.claim_interface(dev, self.intf_num)

        def ep(direction: int):
            return usb.util.find_descriptor(
                intf, custom_match=lambda e: usb.util.endpoint_direction(e.bEndpointAddress) == direction
            )

        self.ep_out, self.ep_in = ep(usb.util.ENDPOINT_OUT), ep(usb.util.ENDPOINT_IN)
        if not self.ep_out or not self.ep_in:
            raise RuntimeError("fastboot bulk endpoints not found")

    def write(self, data: bytes) -> None:
        mv = memoryview(data)
        off = 0
        while off < len(mv):
            n = self.ep_out.write(mv[off : off + FB_CHUNK], timeout=self.timeout_ms)
            if n <= 0:
                raise IOError("short USB bulk write")
            off += n

    def read(self, size: int = 256) -> bytes:
        return bytes(self.ep_in.read(size, timeout=self.timeout_ms))

    def close(self) -> None:
        try:
            self.usb_util.release_interface(self.dev, self.intf_num)
        except Exception:
            pass


class LinuxUSBFSBulk(ctypes.Structure):
    _fields_ = [("ep", ctypes.c_uint), ("len", ctypes.c_uint), ("timeout", ctypes.c_uint), ("data", ctypes.c_void_p)]


class LinuxUSBFSTransport:
    """Zero-dependency Linux usbfs bulk transport for hosts without pyusb."""

    USBDEVFS_BULK = 0xC0185502 if ctypes.sizeof(ctypes.c_void_p) == 8 else 0xC0105502
    USBDEVFS_CLAIMINTERFACE = 0x8004550F
    USBDEVFS_RELEASEINTERFACE = 0x80045510

    def __init__(self, vid: int, pid: int, timeout_ms: int = 10000):
        import fcntl

        self.ioctl = fcntl.ioctl
        self.timeout_ms = timeout_ms
        self.fd = -1
        sys_usb = Path("/sys/bus/usb/devices")
        if not sys_usb.is_dir():
            raise LookupError("not Linux sysfs")
        for d in sorted(sys_usb.iterdir()):
            vp, pp = d / "idVendor", d / "idProduct"
            if not (vp.is_file() and pp.is_file()):
                continue
            if int(vp.read_text().strip(), 16) != vid or int(pp.read_text().strip(), 16) != pid:
                continue
            intf, ep_in, ep_out = self._parse_descriptors((d / "descriptors").read_bytes())
            if intf < 0:
                continue
            busnum = int((d / "busnum").read_text().strip())
            devnum = int((d / "devnum").read_text().strip())
            self.fd = os.open(f"/dev/bus/usb/{busnum:03d}/{devnum:03d}", os.O_RDWR)
            self.intf_num, self.ep_in, self.ep_out = intf, ep_in, ep_out
            self.ioctl(self.fd, self.USBDEVFS_CLAIMINTERFACE, struct.pack("I", self.intf_num))
            return
        raise LookupError("device not found")

    @staticmethod
    def _parse_descriptors(raw: bytes) -> tuple[int, int, int]:
        i = 0
        in_fb = False
        intf_num, ep_in, ep_out = -1, -1, -1
        while i + 2 <= len(raw):
            dlen, dtype = raw[i], raw[i + 1]
            if dlen < 2 or i + dlen > len(raw):
                break
            if dtype == 4 and dlen >= 9:  # INTERFACE
                in_fb = (raw[i + 5], raw[i + 6], raw[i + 7]) == FB_IFACE
                if in_fb:
                    intf_num = raw[i + 2]
                    ep_in = ep_out = -1
            elif dtype == 5 and dlen >= 7 and in_fb and (raw[i + 3] & 3) == 2:  # BULK ENDPOINT
                addr = raw[i + 2]
                if addr & 0x80:
                    ep_in = addr
                else:
                    ep_out = addr
                if ep_in >= 0 and ep_out >= 0:
                    return intf_num, ep_in, ep_out
            i += dlen
        return -1, -1, -1

    def _bulk(self, ep: int, buf, size: int) -> int:
        return self.ioctl(self.fd, self.USBDEVFS_BULK, LinuxUSBFSBulk(ep, size, self.timeout_ms, ctypes.addressof(buf)))

    def write(self, data: bytes) -> None:
        off = 0
        while off < len(data):
            chunk = bytes(data[off : off + FB_CHUNK])
            n = self._bulk(self.ep_out, ctypes.create_string_buffer(chunk, len(chunk)), len(chunk))
            if n <= 0:
                raise IOError("short usbfs bulk write")
            off += n

    def read(self, size: int = 256) -> bytes:
        buf = ctypes.create_string_buffer(size)
        return buf.raw[: self._bulk(self.ep_in, buf, size)]

    def close(self) -> None:
        if self.fd >= 0:
            try:
                self.ioctl(self.fd, self.USBDEVFS_RELEASEINTERFACE, struct.pack("I", self.intf_num))
            except Exception:
                pass
            os.close(self.fd)
            self.fd = -1


def open_fastboot(vid: int, pids: tuple[int, ...], wait_s: float):
    """Return (transport, pid) for the first fastboot device found within wait_s."""
    try:
        import usb.core  # noqa: F401

        transport = PyUSBTransport
    except ImportError:
        if not sys.platform.startswith("linux"):
            raise SystemExit("error: install pyusb (`pip install pyusb`) on non-Linux hosts") from None
        transport = LinuxUSBFSTransport
    deadline = time.monotonic() + wait_s
    pid_desc = "/".join(f"{p:04x}" for p in pids)
    printed = False
    while True:
        for pid in pids:
            try:
                return transport(vid, pid), pid
            except LookupError:
                continue
        if time.monotonic() >= deadline:
            raise SystemExit(f"error: timed out waiting for fastboot device {vid:04x}:{pid_desc}")
        if not printed:
            print(f"  Waiting for fastboot USB device {vid:04x}:{pid_desc}...", flush=True)
            printed = True
        time.sleep(0.25)


def fb_read_status(tr) -> tuple[str, str]:
    while True:
        pkt = tr.read(256).decode("ascii", errors="replace")
        code, msg = pkt[:4], pkt[4:]
        if code != "INFO":
            return code, msg
        print(f"  [fastboot INFO] {msg}")


def fb_cmd(tr, cmd: str) -> tuple[str, str]:
    tr.write(cmd.encode("ascii"))
    return fb_read_status(tr)


def fastboot_boot(
    fit: bytes,
    pids: tuple[int, ...],
    wait_s: float,
    *,
    product: str | None = None,
    stage_only: bool = False,
    vid: int = FASTBOOT_VID,
) -> int:
    """Download a raw FIT (no boot.img wrapper) and `boot` it; returns the PID that answered."""
    tr, pid = open_fastboot(vid, pids, wait_s)
    try:
        code, prod = fb_cmd(tr, "getvar:product")
        print(f"  Fastboot connected ({vid:04x}:{pid:04x}) product={prod!r} [{code}]", flush=True)
        if product and code == "OKAY" and prod and prod != product:
            raise SystemExit(f"error: connected fastboot product is {prod!r}, expected {product!r}")
        code, maxsz = fb_cmd(tr, "getvar:max-download-size")
        if code == "OKAY" and maxsz:
            limit = int(maxsz, 16) if maxsz.startswith("0x") else int(maxsz, 0)
            if len(fit) > limit:
                raise SystemExit(f"error: FIT ({len(fit):,} B) exceeds max-download-size ({limit:,} B)")
        code, msg = fb_cmd(tr, f"download:{len(fit):08x}")
        if code != "DATA":
            raise SystemExit(f"error: fastboot download rejected: {code}{msg}")
        print(f"  Uploading FIT ({len(fit):,} B) to RAM...", flush=True)
        t0 = time.monotonic()
        tr.write(fit)
        code, msg = fb_read_status(tr)
        if code != "OKAY":
            raise SystemExit(f"error: fastboot download failed: {code}{msg}")
        print(f"  Download OK in {time.monotonic() - t0:.2f}s.", flush=True)
        if not stage_only:
            code, msg = fb_cmd(tr, "boot")
            if code != "OKAY":
                raise SystemExit(f"error: fastboot boot failed: {code}{msg}")
            print("  U-Boot is booting the FIT.", flush=True)
        return pid
    finally:
        tr.close()
