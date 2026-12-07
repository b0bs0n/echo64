# Installing & Migrating to `echo64`

Three paths install or upgrade **64-bit Linux 6.12 + Alpine 3.25 (`echo64`)** onto **Echo Dot 5th Gen (`cannoli`)** and **Echo Pop 1st Gen (`churro`)**, depending on whether you are starting from 32-bit TECHO5, a USB-connected unit, or a classic pre-`apk` `echo64` image.

---

## Step 0: Download & Verify Prebuilt Images

Prebuilt, signed images are published on [GitHub Releases (`rolling`)](https://github.com/b0bs0n/echo64/releases/tag/rolling) (or build them locally per [aports/README.md](../aports/README.md)):

- **Boot FIT:** `cannoli-612-boot-a.itb` or `churro-612-boot-a.itb` (~11 MiB)
- **Rootfs SquashFS:**
  - `system-<board>-techo5.sqfs` (~34 MiB): full `echo64` + Bluetooth + AirPlay 2 + 64-bit `echod`
  - `system-<board>-base.sqfs` (~13 MiB): minimal Alpine + DSP + `echo-micd` + `echo64-ota` (no TECHO5; add packages later with `echo64-ota add`)

Verify the release checksums against [keys/echo64-2026.rsa.pub](../keys/echo64-2026.rsa.pub) committed in git:

```bash
mkdir -p out && cd out
gh release download rolling --repo b0bs0n/echo64 \
  -p "cannoli-612-boot-a.itb" \
  -p "system-cannoli-techo5.sqfs" \
  -p "SHA256SUMS" -p "SHA256SUMS.sig"

openssl dgst -sha256 -verify ../keys/echo64-2026.rsa.pub \
  -signature SHA256SUMS.sig SHA256SUMS
sha256sum -c --ignore-missing SHA256SUMS
cd ..
```

---

## Path 1: Existing 32-bit TECHO5 User on Echo Dot 5 (`cannoli`) — 100% Over Wi-Fi (SSH)

No USB cable, no opening the case, and no stock OTA file needed.

Because 32-bit TECHO5 runs from **slot B (`boot_b`)**, **slot A (`boot_a` / `system_a`)** is inactive and unmounted, and `uboot_a` is already a shadowed 8349 FIT image. `scripts/echo64-migrate-ssh.py`:

1. Runs pre-flight checks (root SSH, `amazon,cannoli`, active slot `!= _a`, `ubi0` RW, `tee1`/`tee2` 8349 BL31 match, tmpfs staging space, and `ubiupdatevol` or `ubiblock update`).
2. Pulls and backs up `uboot_a`, reverts any `cannoli-boot-default.py` `techo5`/`techo5-only` slot-B override back to **slot A default (Vol+ = slot B)**, and applies the 8-byte `amzn_target_is_unlocked()` patch.
3. Flashes **inactive `boot_a`**, then **inactive `system_a`** in detached `setsid` sessions (survives Wi-Fi drops) with full SHA-256 readback.
4. Backs up `uboot_a` to `/data/uboot_a.bak` and writes **`uboot_a` last** (with automatic rollback on readback mismatch).

```bash
# Dry-run first (backs up uboot_a and verifies all checks without touching flash):
python3 scripts/echo64-migrate-ssh.py root@<ECHO_IP> \
  --boot out/cannoli-612-boot-a.itb \
  --system out/system-cannoli-techo5.sqfs \
  --backup ./backup-cannoli \
  --dry-run

# Live migration (keeps 32-bit TECHO5 intact on slot B via Vol+ at power-on):
python3 scripts/echo64-migrate-ssh.py root@<ECHO_IP> \
  --boot out/cannoli-612-boot-a.itb \
  --system out/system-cannoli-techo5.sqfs \
  --backup ./backup-cannoli \
  --reboot
```

After rebooting into 64-bit `echo64` on slot A, your existing `/data/misc/echolocal/` settings remain intact, and holding **Vol+** at power-on boots back into your previous 32-bit TECHO5 slot B until your first `echo64-ota upgrade` / `add` / `del` populates slot B.

---

## Path 2: USB RAM-Boot Installer (`cannoli` and `churro`)

For a fresh unlocked unit (or USB recovery/re-install) on either **Echo Dot 5 (`cannoli`, fastboot PID `0x0660`)** or **Echo Pop (`churro`, fastboot PID `0x0690`)**.

> **Echo Pop (`churro`) thermal warning:** Accessing `churro`'s internal USB test pads requires opening the enclosure, disconnecting the speaker, and removing the factory heatsink. Attach a temporary aluminum heatsink to the MT8519 SoC before powering on.

### Prerequisites
- Verified `echo64` images: `out/<board>-612-boot-a.itb` and `out/system-<board>-techo5.sqfs` (or `system-<board>-base.sqfs`).
- Two unlocked shadowed `uboot_a` images produced by `scripts/patch-uboot-unlocked.py` from your shadowed `root-a` `uboot_a.img` (`1,032,192` B):
  ```bash
  # Permanent on-flash uboot_a (unlocked + Vol+ alternate-slot hook):
  python3 scripts/patch-uboot-unlocked.py --device <cannoli|churro> \
    --in /path/to/root-a/uboot_a.img --out out/uboot_a-<board>-unlocked.img

  # Temporary RAM-only fastboot U-Boot:
  python3 scripts/patch-uboot-unlocked.py --device <cannoli|churro> --fastboot \
    --in /path/to/root-a/uboot_a.img --out out/uboot-<board>-ram-fastboot.img
  ```
- Host Python packages: `pyusb` (macOS/Linux; Linux also supports zero-dep `usbfs`) and `pyserial`, plus a local `firebreak` checkout (`--firebreak`) for BL2 RAM upload (or `--skip-bl2` if already in unlocked fastboot).

### Run the Installer

```bash
python3 scripts/echo64-install.py \
  --device churro \
  --boot out/churro-612-boot-a.itb \
  --system out/system-churro-techo5.sqfs \
  --uboot-a out/uboot_a-churro-unlocked.img \
  --uboot-ram out/uboot-churro-ram-fastboot.img \
  --firebreak /path/to/firebreak \
  --backup ./backup-churro \
  --wifi ./wpa_supplicant.conf \
  --ssh-key ~/.ssh/id_ed25519.pub \
  --reboot
```

What `echo64-install.py` does:
1. Flips `/chosen/echo64,install-mode = <1>` inside an in-memory copy of `<board>-612-boot-a.itb`'s DTB (untouched by U-Boot `fdt_chosen` and `CONFIG_CMDLINE_FORCE`) and updates `fdt-1/hash-1`.
2. Uploads `--uboot-ram` via BL2 (`0e8d:2000`) and RAM-boots the installer FIT via `fastboot-boot-fit.py` (**zero flash written**).
3. Connects to the Linux USB CDC-ACM gadget console (`/dev/ttyGS0`, VID `0x0525`), verifies `/proc/device-tree/compatible`, `ubi0` RW state, and `tee1`/`tee2` 8349 hashes (pass `--tee <8349-tee.img>` to upgrade an older unit's `tee1`/`tee2`; note that upgrading `tee1`/`tee2` to 8349 is a **one-way** MT8519 anti-rollback eFuse update on first boot).
4. Streams pre-flash UBI backups (`uboot_a`, `boot_a`, `tee1`, `tee2`, `mcupm_a`, `scp_a`, plus optional `--backup-system` for `system_a`) with SHA-256 verification.
5. Flashes `boot_a` → `system_a` (bypasses fastboot's 30 MiB download cap!) → optional `tee1`/`tee2` → optional Wi-Fi/SSH seed on `userdata` → **`uboot_a` last** (with full SHA-256 readback and automatic rollback on mismatch).

---

## Path 3: Migrating from Classic `echo64` (`system-alpine-3.25.sqfs`)

Units already running a classic `build-alpine-rootfs.sh` image do not yet have `echo64-ota` or the signed `echo64` `apk` repo configured. Flash the inactive slot once over Wi-Fi:

```bash
scp out/<board>-612-boot-a.itb out/system-<board>-techo5.sqfs root@<ECHO_IP>:/tmp/
ssh root@<ECHO_IP> '
  set -e
  cannoli-ota status
  cannoli-ota flash-slot <inactive_a_or_b> /tmp/<board>-612-boot-a.itb /tmp/system-<board>-techo5.sqfs
  rm -f /tmp/<board>-612-boot-a.itb /tmp/system-<board>-techo5.sqfs
  cannoli-ota set-default <inactive_a_or_b>
  reboot
'
```

---

## Ongoing Wireless Updates (`echo64-ota`)

After booting an `apk`-built `echo64` image, all future kernel and userspace updates run directly on the device against `https://b0bs0n.github.io/echo64/apk/v3.25`:

```bash
echo64-ota status
echo64-ota upgrade --dry-run
echo64-ota upgrade --reboot
echo64-ota add echo64-debug --reboot
```

`echo64-ota` builds the next A/B SquashFS in RAM, synchronizes `boot_<target>` if a newer signed `echo64-boot-<board>` FIT is available, verifies full SHA-256 readback, and switches the default slot atomically via `echo64-slot-ctl` (`UBI_IOCEBCH` on LEB 3). Holding **Vol+** at power-on always boots the untouched previous slot.
