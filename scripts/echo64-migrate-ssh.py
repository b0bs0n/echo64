#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Migrate an existing unlocked Echo Dot 5th Gen (cannoli) running 32-bit TECHO5 to echo64 over SSH.

Zero USB cables, zero case opening, and zero stock OTA files required:
  - Existing 32-bit TECHO5 runs from slot B (boot_b), leaving slot A (boot_a / system_a) inactive.
  - uboot_a on the unit is already a shadowed 8349 FIT image (1,032,192 bytes).

Safe write order:
  1. Pre-flight checks: root SSH, MT8519/cannoli board, 32-bit userspace (not already aarch64),
     active slot != _a (and not unknown), ubi0 RW, /proc/mounts clean for slot A, tee1/tee2 8349,
     tmpfs + MemAvailable check, full-PATH UBI writer (ubiupdatevol or ubiblock update), and local
     image magics/sizes against true UBI volume capacity (reserved_ebs * usable_eb_size).
  2. Pull and safely back up uboot_a (never clobbering an existing original backup), verify its
     SHA-256 against known 8349 shadowed uboot_a images, revert any TECHO5/ONLY default-slot
     override back to slot A default (Vol+ = slot B fallback), apply the 8-byte
     amzn_target_is_unlocked() patch, and update FIT hash-1.
  3. Remove any kernel ubiblock device on unmounted system_a, then flash inactive boot_a FIRST
     and inactive system_a SECOND (staged in tmpfs, detached setsid writes ignoring
     HUP/INT/TERM/PIPE, full SHA-256 readback on each).
  4. Back up uboot_a atomically to /data/uboot_a.bak (if free space >= 4 MiB) and write uboot_a
     LAST (detached setsid write, full SHA-256 readback, automatic rollback on any mismatch).
  5. Reboot into 64-bit echo64 on slot A — keeping existing /data/misc/echolocal/ config and
     leaving 32-bit TECHO5 intact on slot B (reachable anytime by holding Vol+ at power-on).
"""
from __future__ import annotations

import argparse
import hashlib
import os
import re
import shlex
import signal
import subprocess
import sys
import time
from dataclasses import dataclass
from pathlib import Path

IMAGE_SIZE = 1032192
PAYLOAD_AT = 0xCC
PAYLOAD_LEN = 988520
HASH_AT = 0xF16BC
BOOT_LIMIT = 0xD0B000
UNLOCK_OFF = 0x14960
UNLOCK_OLD = bytes.fromhex("fd7bbfa9a00700f0")
UNLOCK_NEW = bytes.fromhex("20008052c0035fd6")  # mov w0, #1; ret

# Verified 8349 cannoli tee1/tee2 (BL31) prerequisite for AArch64 SMP boot
CANNOLI_TEE_SIZE = 647168
CANNOLI_TEE_SHA256 = "b3be918bb0e3dd74e5e7b436809bfd83b9667e9ce58c0081e29aa8d78e7199d6"

# Known shadowed 8349 cannoli uboot_a inputs (matching patch-uboot-unlocked.py & cannoli-boot-default.py)
ROOT_A_SHA256 = "05881ce6e338b1726c62c5665a4dfcb35a6c63bd513883acb190bc28cb0a2631"
TECHO5_SHA256 = "f6103b5d95a6c885762795593411d77497c9e67a2823e79d426128644a03a246"
ONLY_SHA256 = "e46093154a55433f10a93ad6ec45ffa4def019bc679cd0cc8e2a445efe3eed9a"

REVERT_TECHO5 = (
    (0xD5634, "a1000054", "01020054"),  # b.ne set_boot_b -> b.ne done
    (0xD5644, "80010054", "81010054"),  # b.eq done       -> b.ne done
)
REVERT_ONLY = (
    (0xD55C8, "00040035", "60050035"),  # cbnz w0, set_boot_b -> cbnz w0, done
    (0xD55D0, "c00300b4", "200500b4"),  # cbz x0, set_boot_b  -> cbz x0, done
    (0xD55E4, "20030035", "80040035"),  # cbnz w0, set_boot_b -> cbnz w0, done
    (0xD5614, "a0010035", "00030035"),  # cbnz w0, set_boot_b -> cbnz w0, done
    (0xD5634, "a1000054", "01020054"),  # b.ne set_boot_b     -> b.ne done
    (0xD5644, "1f2003d5", "81010054"),  # nop                 -> b.ne done
)

SLOT_A_PAIR = (bytes.fromhex("01020054"), bytes.fromhex("81010054"))
SLOT_B_PAIR = (bytes.fromhex("a1000054"), bytes.fromhex("80010054"))
ONLY_PAIR = (bytes.fromhex("a1000054"), bytes.fromhex("1f2003d5"))

REMOTE_PATH = "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin"
END_MARKER = "__ECHO64_MIGRATE_END__"
SHA256_RE = re.compile(r"^[0-9a-f]{64}$")
UBI_NODE_RE = re.compile(r"^ubi0_\d+$")


@dataclass(frozen=True)
class UBIVolume:
    node: str
    dev: str
    name: str
    used: int
    capacity: int
    updating: bool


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
        used = int(used_s)
        capacity = int(rebs_s) * int(ueb_s)
        updating = int(upd_s) != 0
        vols[name] = UBIVolume(node=node, dev=f"/dev/{node}", name=name, used=used, capacity=capacity, updating=updating)
    return vols


def find_mounted_targets(mounts_text: str, vols: dict[str, UBIVolume], names: tuple[str, ...]) -> list[str]:
    """Return any lines in /proc/mounts referencing target UBI volumes or their ubiblock devices."""
    tokens: set[str] = set()
    for name in names:
        tokens.add(f"ubi0:{name}")
        if name in vols:
            v = vols[name]
            tokens.add(v.dev)
            tokens.add(f"/dev/ubiblock{v.node.removeprefix('ubi')}")
    hits: list[str] = []
    for line in mounts_text.splitlines():
        fields = line.split()
        if fields and fields[0] in tokens:
            hits.append(line)
    return hits


def prepare_migrated_uboot_a(raw: bytes, allow_unknown_sha: bool = False) -> tuple[bytes, str, bool]:
    """Validate shadowed 8349 cannoli uboot_a and return (patched_bytes, label, changed).

    Reverts TECHO5/ONLY slot-B overrides so slot A (echo64) boots by default while Vol+ still boots
    slot B (existing 32-bit TECHO5), and applies the 8-byte amzn_target_is_unlocked() patch.
    """
    if len(raw) != IMAGE_SIZE:
        raise ValueError(f"uboot_a size is {len(raw)} bytes, expected {IMAGE_SIZE}")
    if raw[:4] != b"\xd0\x0d\xfe\xed":
        raise ValueError("uboot_a does not start with FIT magic 0xd00dfeed")
    if b"/images/archive/kernel-1" not in raw:
        raise ValueError("uboot_a is not a shadowed FIT (/images/archive/kernel-1 missing)")

    payload = raw[PAYLOAD_AT : PAYLOAD_AT + PAYLOAD_LEN]
    stored_hash = raw[HASH_AT : HASH_AT + 32]
    if hashlib.sha256(payload).digest() != stored_hash:
        raise ValueError(f"uboot_a hash-1 mismatch at 0x{HASH_AT:x}")

    in_sha = sha256_bytes(raw)
    unlock_cur = raw[PAYLOAD_AT + UNLOCK_OFF : PAYLOAD_AT + UNLOCK_OFF + 8]
    i1 = raw[PAYLOAD_AT + 0xD5634 : PAYLOAD_AT + 0xD5638]
    i2 = raw[PAYLOAD_AT + 0xD5644 : PAYLOAD_AT + 0xD5648]

    patches: list[tuple[int, bytes, bytes, str]] = []
    if in_sha == ROOT_A_SHA256:
        label = "cannoli 8349 root-a (slot A default)"
    elif in_sha == TECHO5_SHA256:
        label = "cannoli techo5-dot 8349 uboot_a (slot B default -> reverting to slot A)"
        for off, old_hex, new_hex in REVERT_TECHO5:
            patches.append((off, bytes.fromhex(old_hex), bytes.fromhex(new_hex), f"revert TECHO5 branch at 0x{off:x}"))
    elif in_sha == ONLY_SHA256:
        label = "cannoli techo5-dot 8349 uboot_a (TECHO5-only -> reverting to slot A + Vol+ slot B)"
        for off, old_hex, new_hex in REVERT_ONLY:
            patches.append((off, bytes.fromhex(old_hex), bytes.fromhex(new_hex), f"revert ONLY branch at 0x{off:x}"))
    elif unlock_cur == UNLOCK_NEW and (i1, i2) == SLOT_A_PAIR:
        return bytes(raw), "already unlocked echo64 uboot_a (slot A default)", False
    elif unlock_cur == UNLOCK_NEW and (i1, i2) == SLOT_B_PAIR:
        label = "already unlocked echo64 uboot_a (slot B default -> switching to slot A)"
        for off, old_hex, new_hex in REVERT_TECHO5:
            patches.append((off, bytes.fromhex(old_hex), bytes.fromhex(new_hex), f"switch default slot to A at 0x{off:x}"))
    elif unlock_cur == UNLOCK_NEW and (i1, i2) == ONLY_PAIR:
        label = "already unlocked TECHO5-only uboot_a (-> reverting to slot A + Vol+ slot B)"
        for off, old_hex, new_hex in REVERT_ONLY:
            patches.append((off, bytes.fromhex(old_hex), bytes.fromhex(new_hex), f"revert ONLY branch at 0x{off:x}"))
    elif allow_unknown_sha:
        label = f"unrecognized shadowed cannoli uboot_a ({in_sha[:16]}...)"
        if (i1, i2) == SLOT_B_PAIR:
            for off, old_hex, new_hex in REVERT_TECHO5:
                patches.append((off, bytes.fromhex(old_hex), bytes.fromhex(new_hex), f"switch default slot to A at 0x{off:x}"))
        elif (i1, i2) == ONLY_PAIR:
            for off, old_hex, new_hex in REVERT_ONLY:
                patches.append((off, bytes.fromhex(old_hex), bytes.fromhex(new_hex), f"revert ONLY branch at 0x{off:x}"))
        elif (i1, i2) != SLOT_A_PAIR:
            raise ValueError(f"unrecognized Vol+ hook branch pair ({i1.hex()}:{i2.hex()})")
    else:
        raise ValueError(
            f"unrecognized uboot_a sha256 {in_sha} (expected root-a, techo5, techo5-only, or unlocked echo64)"
        )

    if unlock_cur == UNLOCK_OLD:
        patches.append((UNLOCK_OFF, UNLOCK_OLD, UNLOCK_NEW, "amzn_target_is_unlocked() -> 1"))
    elif unlock_cur != UNLOCK_NEW:
        raise ValueError(f"unexpected instruction bytes at payload+0x{UNLOCK_OFF:x}: {unlock_cur.hex()}")

    data = bytearray(raw)
    patched_ranges: list[tuple[int, int]] = []
    for off, old, new, _desc in patches:
        if len(old) != len(new):
            raise ValueError(f"patch length mismatch at 0x{off:x}")
        at = PAYLOAD_AT + off
        cur = bytes(data[at : at + len(old)])
        if cur != old:
            raise ValueError(
                f"unexpected bytes at payload+0x{off:x} (file 0x{at:x}): found {cur.hex()}, expected {old.hex()}"
            )
        data[at : at + len(new)] = new
        patched_ranges.append((at, at + len(new)))

    new_payload = bytes(data[PAYLOAD_AT : PAYLOAD_AT + PAYLOAD_LEN])
    new_hash = hashlib.sha256(new_payload).digest()
    data[HASH_AT : HASH_AT + 32] = new_hash
    patched_ranges.append((HASH_AT, HASH_AT + 32))

    for idx in range(IMAGE_SIZE):
        if data[idx] != raw[idx] and not any(lo <= idx < hi for lo, hi in patched_ranges):
            raise RuntimeError(f"internal error: unexpected byte change at offset 0x{idx:x}")

    if (
        bytes(data[PAYLOAD_AT + 0xD5634 : PAYLOAD_AT + 0xD5638]) != SLOT_A_PAIR[0]
        or bytes(data[PAYLOAD_AT + 0xD5644 : PAYLOAD_AT + 0xD5648]) != SLOT_A_PAIR[1]
    ):
        raise RuntimeError("internal error: patched uboot_a does not default to slot A")
    if bytes(data[PAYLOAD_AT + UNLOCK_OFF : PAYLOAD_AT + UNLOCK_OFF + 8]) != UNLOCK_NEW:
        raise RuntimeError("internal error: patched uboot_a missing unlock instruction")

    return bytes(data), label, True


class SshClient:
    """Strict host-key-checking SSH transport for a running Linux Echo."""

    def __init__(self, target: str, key: str | None = None, port: int | None = None) -> None:
        self.base = [
            "ssh",
            "-o", "BatchMode=yes",
            "-o", "ConnectTimeout=10",
            "-o", "ServerAliveInterval=5",
            "-o", "ServerAliveCountMax=3",
        ]
        if key:
            self.base += ["-i", key]
        if port:
            self.base += ["-p", str(port)]
        self.base.append(target)

    def run(self, cmd: str, *, stdin_file=None, timeout: int = 60) -> subprocess.CompletedProcess[bytes]:
        wrapped = f"export PATH={REMOTE_PATH}; {cmd}"
        try:
            return subprocess.run(
                self.base + [wrapped],
                stdin=stdin_file if stdin_file is not None else subprocess.DEVNULL,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                timeout=timeout,
            )
        except subprocess.TimeoutExpired:
            return subprocess.CompletedProcess(self.base + [wrapped], 255, b"", f"timeout after {timeout}s".encode())

    def checked(self, cmd: str, what: str, timeout: int = 60) -> str:
        r = self.run(f"({cmd}); printf '\\n{END_MARKER}%d\\n' $?", timeout=timeout)
        if r.returncode == 255:
            err = r.stderr.decode("utf-8", "replace").strip()
            raise SystemExit(f"error: SSH connection lost during {what}: {err}")
        text = r.stdout.decode("utf-8", "replace")
        m = re.search(rf"\n?{re.escape(END_MARKER)}(\d+)\s*$", text)
        if not m:
            raise SystemExit(f"error: incomplete SSH output during {what}: {text[-200:]!r}")
        rc = int(m.group(1))
        body = text[: m.start()].strip()
        if rc != 0:
            err = r.stderr.decode("utf-8", "replace").strip()
            raise SystemExit(f"error: remote command failed ({what}, rc={rc}): {body} {err}".strip())
        return body

    def sh_optional(self, cmd: str, timeout: int = 30) -> str:
        r = self.run(cmd, timeout=timeout)
        if r.returncode == 255:
            return ""
        return r.stdout.decode("utf-8", "replace").strip()

    def push_file(self, local: Path, remote: str, timeout: int = 300) -> None:
        with local.open("rb") as f:
            r = self.run(f"umask 077; cat > {shlex.quote(remote)}", stdin_file=f, timeout=timeout)
        if r.returncode != 0:
            err = r.stderr.decode("utf-8", "replace").strip()
            raise SystemExit(f"error: failed pushing {local.name} -> {remote}: {err}")

    def pull_volume(self, dev_node: str, size_bytes: int, timeout: int = 120) -> bytes:
        r = self.run(f"head -c {size_bytes} {shlex.quote(dev_node)}", timeout=timeout)
        if r.returncode != 0 or len(r.stdout) != size_bytes:
            err = r.stderr.decode("utf-8", "replace").strip()
            raise SystemExit(
                f"error: failed reading {size_bytes} B from {dev_node} (got {len(r.stdout)} B, rc={r.returncode}): {err}"
            )
        return r.stdout


def detached_run(ssh: SshClient, cmd: str, done_file: str, timeout_s: int = 240) -> int | None:
    """Run cmd on the unit in a detached setsid session ignoring HUP/INT/TERM/PIPE."""
    if "'" in cmd:
        raise ValueError(f"detached command must not contain single quotes: {cmd!r}")
    launch = (
        f"rm -f {done_file} {done_file}.tmp {done_file}.log; "
        f"(trap '' HUP INT TERM PIPE; S=$(command -v setsid); "
        f"$S sh -c '({cmd}) </dev/null >{done_file}.log 2>&1; "
        f"echo rc=$? >{done_file}.tmp; mv {done_file}.tmp {done_file}' </dev/null >/dev/null 2>&1 &)"
    )
    ssh.checked(launch, f"launch detached job ({done_file})")
    deadline = time.monotonic() + timeout_s
    away = False
    while time.monotonic() < deadline:
        r = ssh.run(f"cat {shlex.quote(done_file)} 2>/dev/null; echo {END_MARKER}", timeout=20)
        if r.returncode != 255:
            out = r.stdout.decode("utf-8", "replace")
            if END_MARKER in out:
                m = re.match(r"rc=(\d+)", out.strip())
                if m:
                    return int(m.group(1))
                if away:
                    print("  SSH connection resumed; write still in progress...", flush=True)
                    away = False
        elif not away:
            print("  SSH temporarily unreachable; detached write continues on device...", flush=True)
            away = True
        time.sleep(1.0)
    return None


def detect_writer(ssh: SshClient, ubiblock_bin: Path | None, stage_dir: str) -> tuple[str, str | None, str | None]:
    """Return (writer_cmd, ubiblock_remove_cmd_or_None, staged_temp_binary_or_None)."""
    ubiblock_exe = ssh.sh_optional("command -v ubiblock || true").strip()
    ubiblock_rm: str | None = None
    if ubiblock_exe:
        is_go = ssh.sh_optional(f"{shlex.quote(ubiblock_exe)} 2>&1 | grep -c 'ubiblock update' || true")
        if is_go.isdigit() and int(is_go) > 0:
            ubiblock_rm = f"{ubiblock_exe} remove"
        else:
            ubiblock_rm = f"{ubiblock_exe} --remove"

    ubiupd = ssh.sh_optional("command -v ubiupdatevol || true").strip()
    if ubiupd:
        return ubiupd, ubiblock_rm, None

    if ubiblock_exe and ubiblock_rm and ubiblock_rm.endswith(" remove"):
        return f"{ubiblock_exe} update", ubiblock_rm, None

    if ubiblock_bin and ubiblock_bin.is_file():
        remote_bin = f"{stage_dir}/ubiblock-update"
        ssh.push_file(ubiblock_bin, remote_bin)
        ssh.checked(f"chmod 700 {shlex.quote(remote_bin)}", "chmod ubiblock")
        cnt = ssh.sh_optional(f"{shlex.quote(remote_bin)} 2>&1 | grep -c 'ubiblock update' || true")
        if not (cnt.isdigit() and int(cnt) > 0):
            ssh.sh_optional(f"rm -f {shlex.quote(remote_bin)}")
            raise SystemExit(f"error: {ubiblock_bin} does not support `ubiblock update`")
        return f"{remote_bin} update", f"{remote_bin} remove", remote_bin

    raise SystemExit(
        "error: unit has neither `ubiupdatevol` nor `ubiblock update` in PATH "
        f"({REMOTE_PATH}); pass --ubiblock <arm-ubiblock-binary>"
    )


def safe_backup_path(backup_dir: Path, filename: str, data: bytes) -> Path:
    """Save backup without silently clobbering a different existing original backup."""
    backup_dir.mkdir(parents=True, exist_ok=True)
    target = backup_dir / filename
    if target.exists():
        if sha256_file(target) == sha256_bytes(data):
            return target
        stamp = time.strftime("%Y%m%d-%H%M%S")
        target = backup_dir / f"{target.stem}.{stamp}{target.suffix}"
    target.write_bytes(data)
    return target


def write_volume_verified(
    ssh: SshClient,
    writer: str,
    dev_node: str,
    vol_name: str,
    local_file: Path,
    stage_path: str,
    *,
    previous_local: Path | None = None,
) -> str:
    """Stage local_file on unit, verify staged SHA-256, run detached UBI write, verify full SHA-256 readback."""
    sz = local_file.stat().st_size
    exp_sha = sha256_file(local_file)
    print(f"  Staging {local_file.name} ({sz:,} B, sha256={exp_sha[:16]}...) -> {stage_path}", flush=True)
    ssh.push_file(local_file, stage_path)
    staged_sha = require_sha256(
        ssh.checked(f"sha256sum {shlex.quote(stage_path)}", f"verify staged {vol_name}"),
        f"staged {vol_name}",
    )
    if staged_sha != exp_sha:
        ssh.sh_optional(f"rm -f {shlex.quote(stage_path)}")
        raise SystemExit(f"error: staged SHA-256 mismatch for {vol_name} (exp={exp_sha}, got={staged_sha}); flash untouched")

    done_file = f"{stage_path}.rc"
    print(f"  Writing {vol_name} ({dev_node}) via `{writer}` (detached)...", flush=True)
    rc = detached_run(ssh, f"{writer} {dev_node} {stage_path} && sync", done_file)
    log_txt = ssh.sh_optional(
        f"cat {shlex.quote(done_file)}.log 2>/dev/null; "
        f"rm -f {shlex.quote(stage_path)} {shlex.quote(done_file)} {shlex.quote(done_file)}.log"
    )
    if rc is None:
        raise SystemExit(
            f"error: timed out waiting for detached write of {vol_name}. Do NOT reboot until you verify {dev_node}!"
        )

    got_sha = require_sha256(
        ssh.checked(f"head -c {sz} {shlex.quote(dev_node)} | sha256sum", f"readback {vol_name}"),
        f"readback {vol_name}",
    )
    if rc == 0 and got_sha == exp_sha:
        print(f"  Verified {vol_name} ({dev_node}): sha256={got_sha[:16]}... OK", flush=True)
        return got_sha

    print(f"ERROR: {vol_name} write/readback failed (rc={rc}, exp={exp_sha}, got={got_sha}, log={log_txt!r})", file=sys.stderr)
    if previous_local is not None:
        print(f"  Rolling back {vol_name} from {previous_local}...", file=sys.stderr, flush=True)
        write_volume_verified(ssh, writer, dev_node, vol_name, previous_local, stage_path, previous_local=None)
        raise SystemExit(f"error: {vol_name} write failed; original {vol_name} restored and verified.")
    raise SystemExit(f"CRITICAL: {vol_name} write/readback mismatch! Do NOT reboot before restoring {vol_name}!")


def main() -> int:
    ap = argparse.ArgumentParser(
        description="Migrate an existing unlocked Echo Dot 5th Gen (32-bit TECHO5) to 64-bit echo64 over SSH."
    )
    ap.add_argument("host", help="SSH target, e.g. root@192.0.2.10 or root@<ECHO_IP>")
    ap.add_argument("--boot", type=Path, required=True, help="Path to cannoli-612-boot-a.itb")
    ap.add_argument("--system", type=Path, required=True, help="Path to system-alpine-3.25.sqfs")
    ap.add_argument("--backup", type=Path, required=True, help="Directory to store original uboot_a backup")
    ap.add_argument("--ssh-key", default=None, help="Optional SSH identity file (-i)")
    ap.add_argument("--ssh-port", type=int, default=None, help="Optional SSH port (-p)")
    ap.add_argument("--ubiblock", type=Path, default=None, help="Optional ARMv7 ubiblock binary if unit lacks `ubiblock update`")
    ap.add_argument("--keep-uboot", action="store_true", help="Do not modify uboot_a (only if already unlocked & slot A default)")
    ap.add_argument("--allow-unknown-uboot-sha", action="store_true", help="Allow unrecognized shadowed uboot_a SHA-256")
    ap.add_argument("--allow-old-tee", action="store_true", help="Skip 8349 tee1/tee2 SHA-256 prerequisite check")
    ap.add_argument("--force", action="store_true", help="Override active-slot / aarch64 safety guards")
    ap.add_argument("--dry-run", action="store_true", help="Run all checks, back up uboot_a, and validate patches without flashing")
    ap.add_argument("--yes", action="store_true", help="Skip interactive WRITE confirmation prompt")
    ap.add_argument("--reboot", action="store_true", help="Reboot into 64-bit echo64 after verified flash")
    args = ap.parse_args()

    for label, p, magic in (
        ("boot_a FIT", args.boot, b"\xd0\x0d\xfe\xed"),
        ("system_a SquashFS", args.system, b"hsqs"),
    ):
        if not p.is_file():
            raise SystemExit(f"error: {label} not found: {p}")
        if p.read_bytes()[:4] != magic:
            raise SystemExit(f"error: {p} has wrong magic for {label}")
    boot_sz = args.boot.stat().st_size
    sys_sz = args.system.stat().st_size
    if boot_sz > BOOT_LIMIT:
        raise SystemExit(f"error: {args.boot} ({boot_sz:,} B) exceeds boot_a limit ({BOOT_LIMIT:,} B)")

    ssh = SshClient(args.host, key=args.ssh_key, port=args.ssh_port)

    print(f"[1/6] Pre-flight checks on {args.host}...", flush=True)
    uid = ssh.checked("id -u", "check root UID")
    if uid != "0":
        raise SystemExit(f"error: SSH user must be root (got uid={uid})")

    arch = ssh.checked("uname -m", "check architecture")
    if arch == "aarch64" and not args.force:
        raise SystemExit(
            "error: unit is already running 64-bit aarch64 Linux; use `cannoli-ota flash-slot <a|b>` instead "
            "(or pass --force)"
        )

    compat = ssh.sh_optional("tr '\\0' '\\n' < /proc/device-tree/compatible 2>/dev/null || true").lower()
    if "churro" in compat:
        raise SystemExit("error: target is Echo Pop (churro); this SSH migrator is for Echo Dot 5 (cannoli)")
    if compat and ("cannoli" not in compat and "mt8519" not in compat):
        raise SystemExit(f"error: unexpected device compatible string (expected cannoli/mt8519): {compat!r}")

    ro_mode = ssh.checked("cat /sys/class/ubi/ubi0/ro_mode", "check ubi0 ro_mode")
    if ro_mode != "0":
        raise SystemExit(f"error: ubi0 is read-only (ro_mode={ro_mode})")

    slot_src = ssh.sh_optional(
        "cat /etc/cannoli-slot 2>/dev/null; echo; "
        "tr '\\0' ' ' < /sys/firmware/devicetree/base/chosen/bootargs 2>/dev/null; echo; "
        "cat /proc/cmdline 2>/dev/null"
    )
    active_slot = "unknown"
    first_line = slot_src.splitlines()[0].strip() if slot_src.splitlines() else ""
    if first_line in ("_a", "_b"):
        active_slot = first_line
    else:
        m_slot = re.search(r"androidboot\.slot_suffix=(_[ab])", slot_src)
        if m_slot:
            active_slot = m_slot.group(1)
    print(f"  Architecture: {arch}, active slot: {active_slot}", flush=True)
    if active_slot != "_b" and not args.force:
        raise SystemExit(
            f"error: expected active slot _b (32-bit TECHO5), found {active_slot!r}; "
            "refusing to touch slot A without --force"
        )

    vol_raw = ssh.checked(
        "for d in /sys/class/ubi/ubi0/ubi0_*; do "
        "[ -f \"$d/name\" ] && echo \"${d##*/} $(cat $d/name) $(cat $d/data_bytes) "
        "$(cat $d/reserved_ebs) $(cat $d/usable_eb_size) $(cat $d/upd_marker)\"; done",
        "enumerate ubi0 volumes",
    )
    vols = parse_volumes(vol_raw)
    for req in ("uboot_a", "boot_a", "system_a"):
        if req not in vols:
            raise SystemExit(f"error: UBI volume {req!r} not found on ubi0")
        if vols[req].updating:
            raise SystemExit(f"error: UBI volume {req!r} has upd_marker=1 (interrupted update); recover before migrating")
    if boot_sz > vols["boot_a"].capacity:
        raise SystemExit(f"error: boot_a image ({boot_sz:,} B) exceeds volume capacity ({vols['boot_a'].capacity:,} B)")
    if sys_sz > vols["system_a"].capacity:
        raise SystemExit(f"error: system_a image ({sys_sz:,} B) exceeds volume capacity ({vols['system_a'].capacity:,} B)")
    if vols["uboot_a"].used != IMAGE_SIZE or IMAGE_SIZE > vols["uboot_a"].capacity:
        raise SystemExit(
            f"error: uboot_a used={vols['uboot_a'].used} capacity={vols['uboot_a'].capacity} (expected used={IMAGE_SIZE})"
        )

    mounts_txt = ssh.checked("cat /proc/mounts", "check /proc/mounts")
    mounted = find_mounted_targets(mounts_txt, vols, ("uboot_a", "boot_a", "system_a"))
    if mounted:
        raise SystemExit(
            "error: slot A volume is currently mounted (e.g. slot-volumes mode); refusing to overwrite:\n  "
            + "\n  ".join(mounted)
        )

    if not args.allow_old_tee:
        for tee_name in ("tee1", "tee2"):
            if tee_name not in vols:
                raise SystemExit(f"error: UBI volume {tee_name!r} not found (pass --allow-old-tee to skip)")
            tv = vols[tee_name]
            if tv.updating or tv.used < CANNOLI_TEE_SIZE:
                raise SystemExit(f"error: {tee_name} invalid (used={tv.used}, updating={tv.updating})")
            t_sha = require_sha256(
                ssh.checked(f"head -c {CANNOLI_TEE_SIZE} {shlex.quote(tv.dev)} | sha256sum", f"check {tee_name} sha256"),
                tee_name,
            )
            if t_sha != CANNOLI_TEE_SHA256:
                raise SystemExit(
                    f"error: {tee_name} SHA-256 {t_sha} does not match 8349 BL31 ({CANNOLI_TEE_SHA256}); "
                    "upgrade to 8349 first or pass --allow-old-tee at your own risk"
                )
        print("  tee1/tee2 8349 BL31 verified OK.", flush=True)

    stage_dir = "/run/echo64-migrate"
    ssh.checked(f"mkdir -p -m 0700 {stage_dir}", "create staging dir")
    avail_kb = int(ssh.checked(f"df -Pk {stage_dir} | awk 'NR==2{{print $4}}'", "check staging tmpfs space"))
    need_kb = (max(boot_sz, sys_sz) // 1024) + 8192
    if avail_kb < need_kb:
        raise SystemExit(f"error: {stage_dir} has {avail_kb} KiB free, need >= {need_kb} KiB")

    writer, ubiblock_rm, temp_writer = detect_writer(ssh, args.ubiblock, stage_dir)
    mem_avail_s = ssh.sh_optional("awk '/^MemAvailable:/{print $2}' /proc/meminfo")
    if mem_avail_s.isdigit():
        mem_avail_kb = int(mem_avail_s)
        # Go `ubiblock update` reads the full image into heap on top of the tmpfs staged copy
        factor = 2 if "ubiblock" in writer else 1
        need_mem_kb = factor * (sys_sz // 1024) + 32768
        if mem_avail_kb < need_mem_kb:
            raise SystemExit(
                f"error: MemAvailable is {mem_avail_kb // 1024} MiB, need >= {need_mem_kb // 1024} MiB for `{writer}`"
            )
    print(f"  UBI writer: `{writer}` (staging free: {avail_kb // 1024} MiB)", flush=True)

    try:
        print(f"[2/6] Backing up and preparing uboot_a ({vols['uboot_a'].dev})...", flush=True)
        orig_uboot = ssh.pull_volume(vols["uboot_a"].dev, IMAGE_SIZE)
        remote_uboot_sha = require_sha256(
            ssh.checked(f"head -c {IMAGE_SIZE} {shlex.quote(vols['uboot_a'].dev)} | sha256sum", "verify pulled uboot_a"),
            "uboot_a",
        )
        if sha256_bytes(orig_uboot) != remote_uboot_sha:
            raise SystemExit("error: pulled uboot_a SHA-256 mismatch")

        orig_backup_path = safe_backup_path(args.backup, "uboot_a.orig.img", orig_uboot)
        print(f"  Saved original uboot_a -> {orig_backup_path} (sha256={remote_uboot_sha[:16]}...)", flush=True)

        patched_uboot, uboot_label, uboot_changed = prepare_migrated_uboot_a(
            orig_uboot, allow_unknown_sha=args.allow_unknown_uboot_sha
        )
        print(f"  Detected uboot_a: {uboot_label}", flush=True)
        patched_path = args.backup / "uboot_a.echo64.img"
        patched_path.write_bytes(patched_uboot)
        print(f"  Prepared uboot_a -> {patched_path} (sha256={sha256_bytes(patched_uboot)[:16]}..., changed={uboot_changed})", flush=True)

        if args.dry_run:
            print("Dry-run passed cleanly (no flash writes performed).")
            return 0

        if not args.yes:
            print("\nReady to migrate this Echo Dot 5 (cannoli) to 64-bit echo64:")
            print(f"  - boot_a   ({vols['boot_a'].dev}): {args.boot} ({boot_sz:,} B / {vols['boot_a'].capacity:,} B)")
            print(f"  - system_a ({vols['system_a'].dev}): {args.system} ({sys_sz:,} B / {vols['system_a'].capacity:,} B)")
            if args.keep_uboot or not uboot_changed:
                print("  - uboot_a: unchanged")
            else:
                print(f"  - uboot_a  ({vols['uboot_a'].dev}): unlock + default slot A (Vol+ stays slot B / 32-bit TECHO5)")
            if input("Type WRITE to flash inactive slot A and update uboot_a: ").strip() != "WRITE":
                print("Aborted (no flash writes performed).")
                return 1

        old_sigint = signal.signal(signal.SIGINT, signal.SIG_IGN)
        try:
            # Remove any stale kernel ubiblock device on unmounted system_a so UBI_IOCVOLUP does not EBUSY
            sys_blk = f"ubiblock{vols['system_a'].node.removeprefix('ubi')}"
            if ssh.sh_optional(f"[ -e /sys/class/block/{sys_blk} ] && echo yes || true") == "yes":
                if not ubiblock_rm:
                    raise SystemExit(f"error: /dev/{sys_blk} is attached to system_a and no ubiblock remove tool found")
                print(f"  Removing kernel /dev/{sys_blk} from unmounted system_a...", flush=True)
                ssh.checked(f"{ubiblock_rm} {shlex.quote(vols['system_a'].dev)}", f"remove {sys_blk}")

            print("[3/6] Flashing inactive boot_a...", flush=True)
            write_volume_verified(ssh, writer, vols["boot_a"].dev, "boot_a", args.boot, f"{stage_dir}/boot_a.itb")

            print("[4/6] Flashing inactive system_a...", flush=True)
            write_volume_verified(ssh, writer, vols["system_a"].dev, "system_a", args.system, f"{stage_dir}/system_a.sqfs")

            if args.keep_uboot or not uboot_changed:
                print("[5/6] Skipping uboot_a write (already unlocked & slot A default).", flush=True)
            else:
                print("[5/6] Flashing uboot_a LAST (with /data backup & rollback guard)...", flush=True)
                ssh.sh_optional(
                    f"if [ -d /data ] && [ -w /data ] && [ \"$(df -Pk /data | awk 'NR==2{{print $4}}')\" -ge 4096 ]; then "
                    f"umask 077; head -c {IMAGE_SIZE} {shlex.quote(vols['uboot_a'].dev)} > /data/uboot_a.bak.tmp && "
                    f"mv /data/uboot_a.bak.tmp /data/uboot_a.bak && sync; fi"
                )
                write_volume_verified(
                    ssh,
                    writer,
                    vols["uboot_a"].dev,
                    "uboot_a",
                    patched_path,
                    f"{stage_dir}/uboot_a.img",
                    previous_local=orig_backup_path,
                )
        finally:
            signal.signal(signal.SIGINT, old_sigint)

        print("[6/6] Migration complete! Slot A = 64-bit echo64; hold Vol+ on power-on for slot B (32-bit TECHO5).", flush=True)
        if args.reboot:
            print("Rebooting unit into 64-bit echo64...", flush=True)
            ssh.run("sync && reboot", timeout=15)
        else:
            print("Run `ssh <host> 'sync && reboot'` when ready to boot into echo64.")
        return 0
    finally:
        if temp_writer:
            ssh.sh_optional(f"rm -f {shlex.quote(temp_writer)}")
        ssh.sh_optional(f"rmdir {stage_dir} 2>/dev/null || true")


if __name__ == "__main__":
    raise SystemExit(main())
