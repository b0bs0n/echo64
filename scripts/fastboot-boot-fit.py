#!/usr/bin/env python3
"""Boot a raw U-Boot FIT (.itb) over USB fastboot without Android header wrapping.

Google's `fastboot boot <file>` wraps non-ANDROID! files inside an Android boot.img
header, which U-Boot's `do_bootm` rejects when expecting a raw FIT image. This script
speaks the minimal Fastboot USB bulk protocol directly:
  1. getvar:max-download-size
  2. download:<8-hex-len>  -> DATA<len> -> raw FIT bytes -> OKAY
  3. boot                  -> OKAY  (U-Boot runs do_bootm(0x47000000)!)

Backends:
  - Prefers `pyusb` (`usb.core`) if installed (works on macOS and Linux).
  - Falls back to zero-dependency Linux `usbfs` (`/dev/bus/usb/*/*` ioctl) on
    Raspberry Pi / Linux hosts if `pyusb` is not installed.

Example:
  python3 scripts/fastboot-boot-fit.py out/cannoli-612-arm64.itb --wait 20
"""
from __future__ import annotations

import argparse
import ctypes
import fcntl
import os
import struct
import sys
import time
from pathlib import Path

DEFAULT_VID = 0x1949
DEFAULT_PIDS = (0x0660, 0x0690)
FB_CLASS = 0xFF
FB_SUBCLASS = 0x42
FB_PROTOCOL = 0x03
CHUNK_SIZE = 65536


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
        cfg = dev.get_active_configuration()
        intf = None
        for i in cfg:
            if (i.bInterfaceClass, i.bInterfaceSubClass, i.bInterfaceProtocol) == (FB_CLASS, FB_SUBCLASS, FB_PROTOCOL):
                intf = i
                break
        if intf is None:
            raise RuntimeError("fastboot interface (ff/42/03) not found")
        self.intf_num = intf.bInterfaceNumber
        try:
            if dev.is_kernel_driver_active(self.intf_num):
                dev.detach_kernel_driver(self.intf_num)
        except Exception:
            pass
        usb.util.claim_interface(dev, self.intf_num)
        self.ep_out = usb.util.find_descriptor(
            intf, custom_match=lambda e: usb.util.endpoint_direction(e.bEndpointAddress) == usb.util.ENDPOINT_OUT
        )
        self.ep_in = usb.util.find_descriptor(
            intf, custom_match=lambda e: usb.util.endpoint_direction(e.bEndpointAddress) == usb.util.ENDPOINT_IN
        )
        if not self.ep_out or not self.ep_in:
            raise RuntimeError("fastboot bulk endpoints not found")

    def write(self, data: bytes) -> None:
        mv = memoryview(data)
        off = 0
        while off < len(mv):
            n = self.ep_out.write(mv[off : off + CHUNK_SIZE], timeout=self.timeout_ms)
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
    _fields_ = [
        ("ep", ctypes.c_uint),
        ("len", ctypes.c_uint),
        ("timeout", ctypes.c_uint),
        ("data", ctypes.c_void_p),
    ]


class LinuxUSBFSTransport:
    """Zero-dependency Linux usbfs bulk transport (works out of the box on Raspberry Pi)."""

    USBDEVFS_BULK = 0xC0185502 if ctypes.sizeof(ctypes.c_void_p) == 8 else 0xC0105502
    USBDEVFS_CLAIMINTERFACE = 0x8004550F
    USBDEVFS_RELEASEINTERFACE = 0x80045510

    def __init__(self, vid: int, pid: int, timeout_ms: int = 10000):
        self.timeout_ms = timeout_ms
        self.fd = -1
        self.intf_num = -1
        self.ep_in = -1
        self.ep_out = -1

        sys_usb = Path("/sys/bus/usb/devices")
        if not sys_usb.is_dir():
            raise LookupError("not Linux sysfs")
        for d in sorted(sys_usb.iterdir()):
            vp, pp = d / "idVendor", d / "idProduct"
            if not (vp.is_file() and pp.is_file()):
                continue
            if int(vp.read_text().strip(), 16) != vid or int(pp.read_text().strip(), 16) != pid:
                continue
            busnum = int((d / "busnum").read_text().strip())
            devnum = int((d / "devnum").read_text().strip())
            dev_path = f"/dev/bus/usb/{busnum:03d}/{devnum:03d}"
            # Parse raw USB descriptors to find fastboot interface & bulk endpoints
            raw = (d / "descriptors").read_bytes()
            intf, ep_in, ep_out = self._parse_descriptors(raw)
            if intf < 0:
                continue
            self.fd = os.open(dev_path, os.O_RDWR)
            self.intf_num = intf
            self.ep_in = ep_in
            self.ep_out = ep_out
            fcntl.ioctl(self.fd, self.USBDEVFS_CLAIMINTERFACE, struct.pack("I", self.intf_num))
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
                cls, sub, proto = raw[i + 5], raw[i + 6], raw[i + 7]
                in_fb = (cls, sub, proto) == (FB_CLASS, FB_SUBCLASS, FB_PROTOCOL)
                if in_fb:
                    intf_num = raw[i + 2]
                    ep_in = ep_out = -1
            elif dtype == 5 and dlen >= 7 and in_fb:  # ENDPOINT
                addr, attr = raw[i + 2], raw[i + 3]
                if (attr & 3) == 2:  # BULK
                    if addr & 0x80:
                        ep_in = addr
                    else:
                        ep_out = addr
                    if ep_in >= 0 and ep_out >= 0:
                        return intf_num, ep_in, ep_out
            i += dlen
        return -1, -1, -1

    def write(self, data: bytes) -> None:
        mv = memoryview(data)
        off = 0
        while off < len(mv):
            chunk = bytes(mv[off : off + CHUNK_SIZE])
            buf = ctypes.create_string_buffer(chunk, len(chunk))
            req = LinuxUSBFSBulk(self.ep_out, len(chunk), self.timeout_ms, ctypes.addressof(buf))
            n = fcntl.ioctl(self.fd, self.USBDEVFS_BULK, req)
            if n <= 0:
                raise IOError("short usbfs bulk write")
            off += n

    def read(self, size: int = 256) -> bytes:
        buf = ctypes.create_string_buffer(size)
        req = LinuxUSBFSBulk(self.ep_in, size, self.timeout_ms, ctypes.addressof(buf))
        n = fcntl.ioctl(self.fd, self.USBDEVFS_BULK, req)
        return buf.raw[:n]

    def close(self) -> None:
        if self.fd >= 0:
            try:
                fcntl.ioctl(self.fd, self.USBDEVFS_RELEASEINTERFACE, struct.pack("I", self.intf_num))
            except Exception:
                pass
            os.close(self.fd)
            self.fd = -1


def open_fastboot(vid: int, pids: tuple[int, ...], wait_s: float):
    deadline = time.monotonic() + wait_s
    has_pyusb = False
    try:
        import usb.core  # noqa: F401
        has_pyusb = True
    except ImportError:
        pass

    printed = False
    pid_desc = "/".join(f"{p:04x}" for p in pids)
    while True:
        for pid in pids:
            try:
                if has_pyusb:
                    return PyUSBTransport(vid, pid), pid
                if sys.platform.startswith("linux"):
                    return LinuxUSBFSTransport(vid, pid), pid
                raise SystemExit("error: install pyusb (`pip install pyusb`) on non-Linux hosts")
            except LookupError:
                continue
        if time.monotonic() >= deadline:
            raise SystemExit(f"error: timed out waiting for fastboot device {vid:04x}:{pid_desc}")
        if not printed:
            print(f"Waiting for fastboot USB device {vid:04x}:{pid_desc}...", flush=True)
            printed = True
        time.sleep(0.25)


def fb_read_status(tr) -> tuple[str, str]:
    while True:
        pkt = tr.read(256).decode("ascii", errors="replace")
        code, msg = pkt[:4], pkt[4:]
        if code == "INFO":
            print(f"  [fastboot INFO] {msg}")
            continue
        return code, msg


def fb_cmd(tr, cmd: str) -> tuple[str, str]:
    tr.write(cmd.encode("ascii"))
    return fb_read_status(tr)


def main() -> int:
    ap = argparse.ArgumentParser(description="Upload and boot a raw FIT (.itb) over USB fastboot.")
    ap.add_argument("fit", help="Path to raw FIT image (.itb)")
    ap.add_argument("--vid", type=lambda x: int(x, 16), default=DEFAULT_VID, help="USB VID hex (default: 1949)")
    ap.add_argument("--pid", type=lambda x: int(x, 16), default=None, help="USB PID hex (default: auto-probe 0660/0690)")
    ap.add_argument("--wait", type=float, default=20.0, help="Seconds to wait for fastboot device (default: 20)")
    ap.add_argument("--stage-only", action="store_true", help="Upload FIT to RAM (0x47000000) without sending boot")
    args = ap.parse_args()

    fit_bytes = Path(args.fit).read_bytes()
    if fit_bytes[:4] != b"\xd0\x0d\xfe\xed":
        raise SystemExit(f"error: {args.fit} does not start with FDT/FIT magic 0xd00dfeed")

    pids = (args.pid,) if args.pid is not None else DEFAULT_PIDS
    tr, found_pid = open_fastboot(args.vid, pids, args.wait)
    try:
        code, prod = fb_cmd(tr, "getvar:product")
        print(f"Connected to fastboot ({args.vid:04x}:{found_pid:04x}) product={prod!r} [{code}]")
        code, maxsz = fb_cmd(tr, "getvar:max-download-size")
        print(f"max-download-size={maxsz!r} [{code}]")
        if code == "OKAY" and maxsz:
            limit = int(maxsz, 16) if maxsz.startswith("0x") else int(maxsz, 0)
            if len(fit_bytes) > limit:
                raise SystemExit(f"error: FIT ({len(fit_bytes)} B) exceeds max-download-size ({limit} B)")

        t0 = time.monotonic()
        dl_cmd = f"download:{len(fit_bytes):08x}"
        code, msg = fb_cmd(tr, dl_cmd)
        if code != "DATA":
            raise SystemExit(f"error: {dl_cmd} rejected: {code}{msg}")
        print(f"Uploading {args.fit} ({len(fit_bytes)} bytes) to 0x47000000...", flush=True)
        tr.write(fit_bytes)
        code, msg = fb_read_status(tr)
        if code != "OKAY":
            raise SystemExit(f"error: download failed: {code}{msg}")
        print(f"Download OK in {time.monotonic() - t0:.2f}s.")

        if args.stage_only:
            return 0

        print("Sending `boot` -> U-Boot do_bootm(0x47000000)...", flush=True)
        code, msg = fb_cmd(tr, "boot")
        print(f"boot -> {code}{msg}")
        return 0 if code == "OKAY" else 1
    finally:
        tr.close()


if __name__ == "__main__":
    raise SystemExit(main())
