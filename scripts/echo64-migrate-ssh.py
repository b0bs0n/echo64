#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Migrate an existing unlocked Echo Dot 5th Gen (cannoli) running 32-bit TECHO5 to echo64 over SSH.

No USB cables, case opening, or stock OTA files: 32-bit TECHO5 runs from slot B, so slot A
(boot_a / system_a) is inactive, and uboot_a is already a shadowed 8349 FIT.

Safe write order:
  1. Pre-flight: root SSH, cannoli board, 32-bit userspace, active slot _b, ubi0 RW, slot A
     unmounted, tee1/tee2 8349, tmpfs + MemAvailable, a UBI writer (ubiupdatevol or
     `ubiblock update`), and local image magics/sizes against the true UBI volume capacity.
  2. Back up uboot_a (never clobbering an existing original), revert any TECHO5/ONLY slot-B
     default back to slot A (Vol+ = slot B), apply the unlock patch, and update hash-1.
  3. Flash boot_a, then system_a (staged in tmpfs, detached setsid writes that survive SSH drops,
     full SHA-256 readback each).
  4. Copy uboot_a to /data/uboot_a.bak if space allows and write uboot_a LAST (readback, automatic
     rollback on mismatch).
  5. Reboot into echo64 on slot A; hold Vol+ at power-on for 32-bit TECHO5 on slot B.
"""
from __future__ import annotations

import argparse
import re
import shlex
import signal
import subprocess
import time
from pathlib import Path

import echo64lib as lib
from echo64lib import PAYLOAD_OFF, UBOOT_SIZE, Patch

BOARD = lib.BOARDS["cannoli"]

# The techo5-dot TECHO5-only build hooks every path of the selector into slot B.
ONLY_PAIR = (bytes.fromhex("a1000054"), bytes.fromhex("1f2003d5"))
REVERT_ONLY = tuple(
    Patch(PAYLOAD_OFF + poff, bytes.fromhex(old), bytes.fromhex(new), f"revert TECHO5-only branch at payload+0x{poff:x}")
    for poff, old, new in (
        (0xD55C8, "00040035", "60050035"),  # cbnz w0, set_boot_b -> cbnz w0, done
        (0xD55D0, "c00300b4", "200500b4"),  # cbz x0, set_boot_b  -> cbz x0, done
        (0xD55E4, "20030035", "80040035"),  # cbnz w0, set_boot_b -> cbnz w0, done
        (0xD5614, "a0010035", "00030035"),  # cbnz w0, set_boot_b -> cbnz w0, done
        (0xD5634, "a1000054", "01020054"),  # b.ne set_boot_b     -> b.ne done
        (0xD5644, "1f2003d5", "81010054"),  # nop                 -> b.ne done
    )
)

REMOTE_PATH = "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin"
END_MARKER = "__ECHO64_MIGRATE_END__"
KNOWN_UBOOT = {sha: label for sha, label in lib.KNOWN_UBOOT.items() if label.startswith("cannoli ")}


def find_mounted_targets(mounts_text: str, vols: dict[str, lib.UBIVolume], names: tuple[str, ...]) -> list[str]:
    """Lines in /proc/mounts referencing target UBI volumes or their ubiblock devices."""
    tokens: set[str] = set()
    for name in names:
        tokens.add(f"ubi0:{name}")
        if name in vols:
            v = vols[name]
            tokens.update((v.dev, f"/dev/ubiblock{v.node.removeprefix('ubi')}"))
    return [line for line in mounts_text.splitlines() if (f := line.split()) and f[0] in tokens]


def prepare_migrated_uboot_a(raw: bytes, allow_unknown_sha: bool = False) -> tuple[bytes, str, bool]:
    """Return (patched, label, changed): unlocked, slot A default, Vol+ still boots slot B."""
    lib.check_uboot(raw, BOARD)
    in_sha = lib.sha256_bytes(raw)
    unlocked = lib.is_unlocked(raw)
    if in_sha in KNOWN_UBOOT:
        label = KNOWN_UBOOT[in_sha]
    elif unlocked:
        label = "already unlocked cannoli uboot_a"
    elif allow_unknown_sha:
        label = f"unrecognized shadowed cannoli uboot_a ({in_sha[:16]}...)"
    else:
        raise ValueError(f"unrecognized uboot_a sha256 {in_sha} (expected root-a, techo5, techo5-only, or unlocked echo64)")

    pair = lib.branch_pair(raw, BOARD)
    if pair == lib.SLOT_A_BRANCHES:
        patches: list[Patch] = []
    elif pair == lib.SLOT_B_BRANCHES:
        patches = lib.slot_a_patches(BOARD, pair)
    elif pair == ONLY_PAIR:
        patches = list(REVERT_ONLY)
    else:
        raise ValueError(f"unrecognized Vol+ hook branch pair ({pair[0].hex()}:{pair[1].hex()})")
    if not unlocked:
        patches += lib.unlock_patches(BOARD)
    if not patches:
        return bytes(raw), label, False

    data = lib.apply_uboot_patches(raw, BOARD, patches)
    if lib.branch_pair(data, BOARD) != lib.SLOT_A_BRANCHES or not lib.is_unlocked(data):
        raise RuntimeError("internal error: patched uboot_a is not unlocked with slot A default")
    return data, label, True



class SshClient:
    """Strict host-key-checking SSH transport implementing echo64lib.Remote."""

    def __init__(self, target: str, key: str | None = None, port: int | None = None) -> None:
        self.base = ["ssh", "-o", "BatchMode=yes", "-o", "ConnectTimeout=10",
                     "-o", "ServerAliveInterval=5", "-o", "ServerAliveCountMax=3"]
        if key:
            self.base += ["-i", key]
        if port:
            self.base += ["-p", str(port)]
        self.base.append(target)
        self.writer = "ubiupdatevol"

    def _ssh(self, cmd: str, *, stdin=None, timeout: float = 60.0) -> subprocess.CompletedProcess[bytes]:
        argv = self.base + [f"export PATH={REMOTE_PATH}; {cmd}"]
        try:
            return subprocess.run(argv, stdin=stdin if stdin is not None else subprocess.DEVNULL,
                                  capture_output=True, timeout=timeout)
        except subprocess.TimeoutExpired:
            return subprocess.CompletedProcess(argv, 255, b"", f"timeout after {timeout}s".encode())

    def run(self, cmd: str, timeout: float = 60.0) -> tuple[int, str]:
        """(rc, stdout); rc 255 means the connection failed."""
        r = self._ssh(cmd, timeout=timeout)
        return r.returncode, r.stdout.decode("utf-8", "replace").strip()

    def checked(self, cmd: str, what: str, timeout: float = 60.0) -> str:
        r = self._ssh(f"({cmd}); printf '\\n{END_MARKER}%d\\n' $?", timeout=timeout)
        if r.returncode == 255:
            raise SystemExit(f"error: SSH connection lost during {what}: {r.stderr.decode('utf-8', 'replace').strip()}")
        text = r.stdout.decode("utf-8", "replace")
        m = re.search(rf"\n?{re.escape(END_MARKER)}(\d+)\s*$", text)
        if not m:
            raise SystemExit(f"error: incomplete SSH output during {what}: {text[-200:]!r}")
        rc, body = int(m.group(1)), text[: m.start()].strip()
        if rc != 0:
            err = r.stderr.decode("utf-8", "replace").strip()
            raise SystemExit(f"error: remote command failed ({what}, rc={rc}): {body} {err}".strip())
        return body

    def push(self, local: Path, remote: str) -> None:
        with local.open("rb") as f:
            r = self._ssh(f"umask 077; cat > {shlex.quote(remote)}", stdin=f, timeout=300)
        if r.returncode != 0:
            raise SystemExit(f"error: failed pushing {local.name} -> {remote}: {r.stderr.decode('utf-8', 'replace').strip()}")

    def pull_volume(self, dev: str, size: int) -> bytes:
        r = self._ssh(f"head -c {size} {shlex.quote(dev)}", timeout=120)
        if r.returncode != 0 or len(r.stdout) != size:
            raise SystemExit(f"error: failed reading {size} B from {dev} (got {len(r.stdout)} B, rc={r.returncode}): "
                             f"{r.stderr.decode('utf-8', 'replace').strip()}")
        return r.stdout

    def update_volume(self, dev: str, stage: str) -> tuple[int | None, str]:
        """Run the writer detached (setsid, HUP/INT/TERM/PIPE ignored) so an SSH drop cannot kill it."""
        done = f"{stage}.rc"
        cmd = f"{self.writer} {dev} {stage} && sync"
        if "'" in cmd:
            raise ValueError(f"detached command must not contain single quotes: {cmd!r}")
        self.checked(
            f"rm -f {done} {done}.tmp {done}.log; "
            f"(trap '' HUP INT TERM PIPE; S=$(command -v setsid); "
            f"$S sh -c '({cmd}) </dev/null >{done}.log 2>&1; "
            f"echo rc=$? >{done}.tmp; mv {done}.tmp {done}' </dev/null >/dev/null 2>&1 &)",
            f"launch detached write ({dev})",
        )
        rc = self._wait_done(done, 240.0)
        _, log = self.run(f"cat {shlex.quote(done)}.log 2>/dev/null; rm -f {shlex.quote(done)} {shlex.quote(done)}.log")
        return rc, log

    def _wait_done(self, done: str, timeout_s: float) -> int | None:
        deadline = time.monotonic() + timeout_s
        away = False
        while time.monotonic() < deadline:
            rc, out = self.run(f"cat {shlex.quote(done)} 2>/dev/null; echo {END_MARKER}", timeout=20)
            if rc != 255 and END_MARKER in out:
                m = re.match(r"rc=(\d+)", out)
                if m:
                    return int(m.group(1))
                if away:
                    print("  SSH connection resumed; write still in progress...", flush=True)
                    away = False
            elif rc == 255 and not away:
                print("  SSH temporarily unreachable; detached write continues on device...", flush=True)
                away = True
            time.sleep(1.0)
        return None


def detect_writer(ssh, ubiblock_bin: Path | None, stage_dir: str) -> tuple[str, str | None, str | None]:
    """Return (writer_cmd, ubiblock_remove_cmd_or_None, staged_temp_binary_or_None)."""
    ubiblock = ssh.run("command -v ubiblock || true")[1]
    ubiblock_rm: str | None = None
    if ubiblock:
        is_go = ssh.run(f"{shlex.quote(ubiblock)} 2>&1 | grep -c 'ubiblock update' || true")[1]
        ubiblock_rm = f"{ubiblock} remove" if is_go.isdigit() and int(is_go) > 0 else f"{ubiblock} --remove"

    ubiupd = ssh.run("command -v ubiupdatevol || true")[1]
    if ubiupd:
        return ubiupd, ubiblock_rm, None
    if ubiblock_rm and ubiblock_rm.endswith(" remove"):
        return f"{ubiblock} update", ubiblock_rm, None
    if ubiblock_bin and ubiblock_bin.is_file():
        remote_bin = f"{stage_dir}/ubiblock-update"
        ssh.push(ubiblock_bin, remote_bin)
        ssh.checked(f"chmod 700 {shlex.quote(remote_bin)}", "chmod ubiblock")
        cnt = ssh.run(f"{shlex.quote(remote_bin)} 2>&1 | grep -c 'ubiblock update' || true")[1]
        if not (cnt.isdigit() and int(cnt) > 0):
            ssh.run(f"rm -f {shlex.quote(remote_bin)}")
            raise SystemExit(f"error: {ubiblock_bin} does not support `ubiblock update`")
        return f"{remote_bin} update", f"{remote_bin} remove", remote_bin
    raise SystemExit(
        f"error: unit has neither `ubiupdatevol` nor `ubiblock update` in PATH ({REMOTE_PATH}); "
        "pass --ubiblock <arm-ubiblock-binary>"
    )


def safe_backup_path(backup_dir: Path, filename: str, data: bytes) -> Path:
    """Save a backup without clobbering a different existing original."""
    target = backup_dir / filename
    if target.exists() and lib.sha256_file(target) == lib.sha256_bytes(data):
        return target
    target = lib.unique_path(backup_dir, filename)
    target.write_bytes(data)
    return target


def detect_active_slot(ssh) -> str:
    src = ssh.run(
        "cat /etc/cannoli-slot 2>/dev/null; echo; "
        "tr '\\0' ' ' < /sys/firmware/devicetree/base/chosen/bootargs 2>/dev/null; echo; "
        "cat /proc/cmdline 2>/dev/null"
    )[1]
    first = src.splitlines()[0].strip() if src else ""
    if first in ("_a", "_b"):
        return first
    m = re.search(r"androidboot\.slot_suffix=(_[ab])", src)
    return m.group(1) if m else "unknown"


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

    boot_sz, sys_sz = lib.check_images(args.boot, args.system)
    ssh = SshClient(args.host, key=args.ssh_key, port=args.ssh_port)

    print(f"[1/6] Pre-flight checks on {args.host}...", flush=True)
    uid = ssh.checked("id -u", "check root UID")
    if uid != "0":
        raise SystemExit(f"error: SSH user must be root (got uid={uid})")
    arch = ssh.checked("uname -m", "check architecture")
    if arch == "aarch64" and not args.force:
        raise SystemExit("error: unit already runs 64-bit Linux; use `echo64-ota flash-slot <a|b>` instead (or pass --force)")
    compat = ssh.run("tr '\\0' '\\n' < /proc/device-tree/compatible 2>/dev/null || true")[1].lower()
    if "churro" in compat:
        raise SystemExit("error: target is Echo Pop (churro); this SSH migrator is for Echo Dot 5 (cannoli)")
    if compat and "cannoli" not in compat and "mt8519" not in compat:
        raise SystemExit(f"error: unexpected device compatible string (expected cannoli/mt8519): {compat!r}")
    lib.check_ubi_writable(ssh)
    active_slot = detect_active_slot(ssh)
    print(f"  Architecture: {arch}, active slot: {active_slot}", flush=True)
    if active_slot != "_b" and not args.force:
        raise SystemExit(f"error: expected active slot _b (32-bit TECHO5), found {active_slot!r}; refusing without --force")

    vols = lib.list_volumes(ssh)
    lib.require_volumes(vols, {"boot_a": boot_sz, "system_a": sys_sz, "uboot_a": UBOOT_SIZE}, idle=True)
    if vols["uboot_a"].used != UBOOT_SIZE:
        raise SystemExit(f"error: uboot_a used={vols['uboot_a'].used}, expected {UBOOT_SIZE}")
    mounted = find_mounted_targets(ssh.checked("cat /proc/mounts", "check /proc/mounts"), vols, ("uboot_a", "boot_a", "system_a"))
    if mounted:
        raise SystemExit("error: slot A volume is mounted (e.g. slot-volumes mode); refusing to overwrite:\n  " + "\n  ".join(mounted))
    if not args.allow_old_tee:
        bad = lib.tee_mismatches(ssh, vols, BOARD)
        if bad:
            raise SystemExit(f"error: {bad} do not hold the 8349 BL31 ({BOARD.tee_sha256}); "
                             "upgrade to 8349 first or pass --allow-old-tee at your own risk")
        print("  tee1/tee2 8349 BL31 verified OK.", flush=True)

    stage_dir = "/run/echo64-migrate"
    ssh.checked(f"mkdir -p -m 0700 {stage_dir}", "create staging dir")
    avail_kb = int(ssh.checked(f"df -Pk {stage_dir} | awk 'NR==2{{print $4}}'", "check staging tmpfs space"))
    need_kb = max(boot_sz, sys_sz) // 1024 + 8192
    if avail_kb < need_kb:
        raise SystemExit(f"error: {stage_dir} has {avail_kb} KiB free, need >= {need_kb} KiB")

    ssh.writer, ubiblock_rm, temp_writer = detect_writer(ssh, args.ubiblock, stage_dir)
    mem_avail = ssh.run("awk '/^MemAvailable:/{print $2}' /proc/meminfo")[1]
    if mem_avail.isdigit():
        # Go `ubiblock update` reads the full image into heap on top of the tmpfs staged copy
        need_mem_kb = (2 if "ubiblock" in ssh.writer else 1) * (sys_sz // 1024) + 32768
        if int(mem_avail) < need_mem_kb:
            raise SystemExit(f"error: MemAvailable is {int(mem_avail) // 1024} MiB, need >= {need_mem_kb // 1024} MiB for `{ssh.writer}`")
    print(f"  UBI writer: `{ssh.writer}` (staging free: {avail_kb // 1024} MiB)", flush=True)

    uboot_dev = vols["uboot_a"].dev
    try:
        print(f"[2/6] Backing up and preparing uboot_a ({uboot_dev})...", flush=True)
        orig_uboot = ssh.pull_volume(uboot_dev, UBOOT_SIZE)
        remote_sha = lib.remote_sha256(ssh, uboot_dev, "verify pulled uboot_a", size=UBOOT_SIZE)
        if lib.sha256_bytes(orig_uboot) != remote_sha:
            raise SystemExit("error: pulled uboot_a SHA-256 mismatch")
        orig_path = safe_backup_path(args.backup, "uboot_a.orig.img", orig_uboot)
        print(f"  Saved original uboot_a -> {orig_path} (sha256={remote_sha[:16]}...)", flush=True)

        patched, label, changed = prepare_migrated_uboot_a(orig_uboot, allow_unknown_sha=args.allow_unknown_uboot_sha)
        write_uboot = changed and not args.keep_uboot
        print(f"  Detected uboot_a: {label}", flush=True)
        patched_path = args.backup / "uboot_a.echo64.img"
        patched_path.write_bytes(patched)
        print(f"  Prepared uboot_a -> {patched_path} (sha256={lib.sha256_bytes(patched)[:16]}..., changed={changed})", flush=True)

        if args.dry_run:
            print("Dry-run passed cleanly (no flash writes performed).")
            return 0
        if not args.yes and not lib.confirm_write(
            [
                "Ready to migrate this Echo Dot 5 (cannoli) to 64-bit echo64:",
                f"  - boot_a   ({vols['boot_a'].dev}): {args.boot} ({boot_sz:,} B / {vols['boot_a'].capacity:,} B)",
                f"  - system_a ({vols['system_a'].dev}): {args.system} ({sys_sz:,} B / {vols['system_a'].capacity:,} B)",
                f"  - uboot_a  ({uboot_dev}): unlock + default slot A (Vol+ stays slot B / 32-bit TECHO5)"
                if write_uboot else "  - uboot_a: unchanged",
            ],
            "Type WRITE to flash inactive slot A and update uboot_a: ",
        ):
            return 1

        old_sigint = signal.signal(signal.SIGINT, signal.SIG_IGN)
        try:
            # A stale kernel ubiblock on unmounted system_a makes UBI_IOCVOLUP fail with EBUSY
            sys_blk = f"ubiblock{vols['system_a'].node.removeprefix('ubi')}"
            if ssh.run(f"[ -e /sys/class/block/{sys_blk} ] && echo yes || true")[1] == "yes":
                if not ubiblock_rm:
                    raise SystemExit(f"error: /dev/{sys_blk} is attached to system_a and no ubiblock remove tool found")
                print(f"  Removing kernel /dev/{sys_blk} from unmounted system_a...", flush=True)
                ssh.checked(f"{ubiblock_rm} {shlex.quote(vols['system_a'].dev)}", f"remove {sys_blk}")

            print("[3/6] Flashing inactive boot_a...", flush=True)
            lib.flash_verified(ssh, vols["boot_a"].dev, "boot_a", args.boot, f"{stage_dir}/boot_a.itb")
            print("[4/6] Flashing inactive system_a...", flush=True)
            lib.flash_verified(ssh, vols["system_a"].dev, "system_a", args.system, f"{stage_dir}/system_a.sqfs")

            if not write_uboot:
                print("[5/6] Skipping uboot_a write (already unlocked & slot A default).", flush=True)
            else:
                print("[5/6] Flashing uboot_a LAST (with /data backup & rollback guard)...", flush=True)
                ssh.run(
                    f"if [ -d /data ] && [ -w /data ] && [ \"$(df -Pk /data | awk 'NR==2{{print $4}}')\" -ge 4096 ]; then "
                    f"umask 077; head -c {UBOOT_SIZE} {shlex.quote(uboot_dev)} > /data/uboot_a.bak.tmp && "
                    f"mv /data/uboot_a.bak.tmp /data/uboot_a.bak && sync; fi"
                )
                lib.flash_verified(ssh, uboot_dev, "uboot_a", patched_path, f"{stage_dir}/uboot_a.img", rollback=orig_path)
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
            ssh.run(f"rm -f {shlex.quote(temp_writer)}")
        ssh.run(f"rmdir {stage_dir} 2>/dev/null || true")


if __name__ == "__main__":
    raise SystemExit(lib.run_main(main))
