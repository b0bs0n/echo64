# Installing `echo64`

Install **64-bit Linux 6.18 LTS (`6.18.56`) + Alpine 3.25 (`echo64`)** onto **Echo Dot 5th Gen (`cannoli`)**, **Echo Pop 1st Gen (`churro`)**, or **Echo Show 8 1st Gen (`crown`)**.

Choose the path that fits your device and setup:

1. **[USB Flasher (`cannoli` & `churro`)](#path-1-native-echo64-flasher-recommended--usb)** — zero-dependency single-file C11 binary for macOS, Linux, and Windows. Boots straight over BL2 USB on fully stock unpatched units or units with corrupted UBI volumes, and handles 8349 firmware prep, RSA-4096-verified prebuilt image downloads or custom first-boot package selection, credential reuse, disk backups, NAND flashing, restore, and a RAM-boot rescue shell.
2. **[Wi-Fi SSH Migration from 32-bit TECHO5 (`cannoli` only)](#path-2-existing-32-bit-techo5-on-echo-dot-5-cannoli--over-wi-fi-ssh)** — 100% over Wi-Fi (`./echo64 migrate root@<ECHO_IP> --reboot`) using the exact same `echo64` binary, with no USB cable and no case opening.
3. **[Echo Show 8 1st Gen (`crown`) — Unlocked Fastboot + USB Serial](#path-3-echo-show-8-1st-gen-crown--unlocked-fastboot--usb-serial)** — unlocks via `amonet` over micro-USB, backs up stock eMMC partitions, extracts and SHA-256-verifies unit-owned FPGA and MT7668 wireless firmware read-only before formatting `system` as `/store`, and flashes Linux 6.18 + Alpine 3.25 with eMMC A/B OTA support.

---

## Path 1: Native `echo64` Flasher (Recommended — USB)

### 1. Download & Verify the Flasher

Download the binary for your OS plus `SHA256SUMS` from [GitHub Releases (`flasher-v0.3.1`)](https://github.com/b0bs0n/echo64/releases/tag/flasher-v0.3.1) (for `crown` support, build from `main` below until a newer flasher release is tagged):

| Platform | Archive |
|---|---|
| macOS (Apple Silicon) | `echo64-aarch64-apple-darwin.tar.gz` |
| macOS (Intel) | `echo64-x86_64-apple-darwin.tar.gz` |
| Linux (`x86_64`) | `echo64-x86_64-unknown-linux-gnu.tar.gz` |
| Linux (`aarch64`) | `echo64-aarch64-unknown-linux-gnu.tar.gz` |
| Windows (`x86_64`) | `echo64-x86_64-pc-windows-msvc.zip` |

Create a dedicated workspace folder (the flasher keeps all firmware, caches, keys, and per-device backups inside its working directory), verify the checksum, and unpack:

```bash
mkdir -p echo64-flasher && cd echo64-flasher

# Example for macOS Apple Silicon (swap filename for your platform):
gh release download flasher-v0.3.1 --repo b0bs0n/echo64 \
  -p "echo64-aarch64-apple-darwin.tar.gz" -p "SHA256SUMS"

shasum -a 256 -c --ignore-missing SHA256SUMS   # Linux: sha256sum -c --ignore-missing SHA256SUMS
tar -xzf echo64-aarch64-apple-darwin.tar.gz
```

Or build the zero-dependency C11 unity binary from source in under a second:

```bash
make -C flasher          # macOS & Linux (Windows MSVC: cl /std:c11 /O1 flasher\echo64.c)
./flasher/echo64
```

### 2. One-Time OS USB Setup

- **macOS:** Works out of the box (no drivers needed). If Gatekeeper warns on a downloaded binary, clear the quarantine attribute once:
  ```bash
  xattr -d com.apple.quarantine ./echo64
  ```
- **Linux:** Install the udev and ModemManager ignore rules (prevents ModemManager from grabbing the 500 ms BL2 boot window or `/dev/ttyGS0`):
  ```bash
  ./echo64 setup-linux | sudo tee /etc/udev/rules.d/99-echo64.rules
  sudo udevadm control --reload-rules && sudo udevadm trigger
  sudo usermod -aG dialout "$USER"   # uucp on Arch; log out and back in once
  ```
- **Windows:** USB serial (`0e8d:2000` BL2 and `0525:a4a7` Linux gadget console) works out of the box on Windows 10/11. If Fastboot (`1949:0660` for `cannoli`, `1949:0690` / `1949:0819` for `churro`, `0bb4:0c01` for `crown`) is not recognized, bind **WinUSB** to it once using [Zadig](https://zadig.akeo.ie/).

### 3. Run the Guided Interactive Flasher

```bash
./echo64
```

Running `./echo64` with no arguments launches the guided interactive wizard (firmware, verified release images, SSH keys, and per-serial backups under `devices/<serial>/backups/<timestamp>/` stay self-contained inside `--dir`, default `.`):

1. **Board & Action:** Pick your board (`cannoli`, `churro`, or `crown`) and action (`Install USB`, `Backup`, `Restore`, `Rescue Shell`, `RAM-Boot`, or `Migrate 32-bit TECHO5 over SSH`).
2. **Profile & Credentials:**
   - **Packages:** Pick a preset (`base`, `full`, or `display` on `crown`) or select a custom package list (`echo64-bluetooth`, `echo64-debug`, `echo64-display` — seeds `/data/techo5-linux/firstboot-world` so `echo64-ota` converges the package set on first boot).
   - **Wi-Fi & SSH:** Defaults to reusing saved Wi-Fi directly from `/data` on the Echo (previous TECHO5, `echo64`, or stock OS — passphrases never leave the device) or configure new Wi-Fi credentials (kept strictly in RAM, wiped after push) and generate/import an Ed25519 SSH key.
   - **Identity & ESPHome key (optional):** Set a **TECHO5 display name** (`/data/misc/echolocal/name`), **Linux hostname** (`/data/techo5-linux/hostname`, auto-derived from the TECHO5 name when blank), and **ESPHome / Home Assistant encryption key** (`/data/misc/echolocal/psk`, mode `0600` — leave blank to keep an existing key or enter `gen` to generate a fresh 32-byte key).
3. **Connect & RAM-Boot (`cannoli` & `churro`):** Unplug the Echo's power cable for 5 seconds, connect USB, and plug power back in. The flasher prepares the 8349 bootloader + TEE (~925 KiB HTTPS `Range` slice) automatically if needed, catches the 500 ms BL2 window (`0e8d:2000`) with an in-memory EL3 GICv3 + SMC handoff (bypassing whatever bootloader or corrupted `ubi0` state is on NAND), boots the Linux 6.18 installer FIT in RAM (**zero flash writes**), probes `ubi0`, and inspects existing `/data` credentials.
4. **Verified Backup:** Streams `uboot_a`, `boot_a`, `tee1`, `tee2`, `mcupm_a`, and `scp_a` to `devices/<serial>/backups/<timestamp>/` with double SHA-256 verification (device-side + host-side).
5. **Frozen Write Plan & Flash:** Inspect the frozen write plan and type `WRITE` to unlock NAND flashing. Volumes write via detached `setsid ubiupdatevol` with SHA-256 readback; `uboot_a` is always written **last** with autonomous target-side RAM rollback (`/tmp/e64/uboot_a.orig`) on mismatch.
6. **Done:** Prints your `ssh root@<hostname>.local` command (and any newly generated ESPHome key), then lets you reboot straight into `echo64` or drop into an interactive USB rescue shell (`Ctrl-]` exits).

### Scriptable CLI Subcommands

```bash
./echo64 prep --board all                    # Prepare 8349 firmware into firmware/built/
./echo64 install --board cannoli --wifi-reuse --ssh-gen --reboot
./echo64 install --board crown --profile display --ssh-gen --reboot
./echo64 migrate root@<ECHO_IP> --reboot     # Cable-free SSH migration from 32-bit TECHO5 (cannoli)
./echo64 backup --board cannoli              # Verified UBI/eMMC backup into devices/<serial>/backups/
./echo64 restore --board cannoli --backup <dir>
./echo64 rescue --board cannoli              # RAM-boot bare Linux 6.18 rescue shell over USB
./echo64 ramboot --board cannoli [boot.itb]  # Zero-flash RAM-boot of Linux 6.18 FIT
./echo64 setup-linux                         # Print Linux udev / ModemManager rules
```

---

## Path 2: Existing 32-bit TECHO5 on Echo Dot 5 (`cannoli`) — Over Wi-Fi (SSH)

No USB cable, no opening the case, and no stock OTA file needed — `./echo64 migrate` downloads and RSA-4096-verifies the `cannoli` release images automatically (or accepts local `--boot` / `--system` paths).

Because 32-bit TECHO5 runs from **slot B (`boot_b`)**, **slot A (`boot_a` / `system_a`)** is inactive and unmounted, and `uboot_a` is already a shadowed 8349 FIT image. `./echo64 migrate`:

1. Runs pre-flight checks (root SSH, `amazon,cannoli`, active slot `_b`, `ubi0` RW, `tee1`/`tee2` 8349 BL31 match, tmpfs + `MemAvailable` headroom, and `ubiupdatevol` or `ubiblock update`).
2. Pulls and backs up `uboot_a` into `devices/<serial>/backups/<timestamp>/` (with SHA-256 verification), reverts any TECHO5 `techo5`/`techo5-only` slot-B default override back to **slot A default (Vol+ = slot B)**, and applies the 8-byte unlock patch.
3. Detaches any stale kernel `ubiblock` on `system_a`, then flashes **inactive `boot_a`** and **inactive `system_a`** in detached `setsid` sessions (survives Wi-Fi drops) with full SHA-256 readback.
4. Saves `/data/uboot_a.bak` and writes **`uboot_a` last** (with autonomous target-side RAM rollback on readback mismatch).

```bash
# Dry-run first (downloads & RSA-verifies release images, backs up uboot_a, zero flash writes):
./echo64 migrate root@<ECHO_IP> --dry-run

# Live migration (keeps 32-bit TECHO5 intact on slot B via Vol+ at power-on):
./echo64 migrate root@<ECHO_IP> --reboot
```

Optional flags: `-i <ssh_privkey>`, `-p <ssh_port>`, `--profile base|full`, `--packages pkg1,pkg2`, `--boot <boot.itb>`, `--system <sys.sqfs>`, `--ubiblock <armv7-ubiblock>`.

After rebooting into 64-bit `echo64` on slot A, your existing `/data/misc/echolocal/` settings (name, ESPHome key, state), Wi-Fi, and SSH keys remain intact, and holding **Vol+** at power-on boots back into your previous 32-bit TECHO5 slot B until your first `echo64-ota upgrade` / `add` / `del` populates slot B.

---

## Path 3: Echo Show 8 1st Gen (`crown`) — Unlocked Fastboot + USB Serial

### 1. Keep Offline & Unlock with `amonet`

1. **Keep the unit offline** before unlocking — do not connect to Wi-Fi on stock firmware so it cannot take an OTA that blocks unlock.
2. Unlock via external micro-USB using `amonet` (which installs hacked LK fastboot + TWRP; its `kaeru 2.0.0` exploit payload resides in eMMC partition `expdb`).
3. Boot into fastboot by holding **Volume Down** while plugging power (note the 30 W power brick holds charge for >4 seconds after unplugging; wait ~8 seconds when cold-cycling), and verify USB fastboot enumerates (`0bb4:0c01`, `product=CROWN`):
   ```bash
   fastboot devices
   fastboot getvar product   # expected: CROWN
   ```

> **Note on stock LK fastboot:** Hacked `crown` LK does **not** support `fastboot boot` (it returns `unknown command`). The `echo64` flasher handles this automatically, or you can attach to an already-booted USB ACM rescue console (`/dev/ttyGS0`, `0525:a4a7`) with `--attach-console <serial-port>`.

### 2. Install via `./echo64`

Build the latest flasher (`make -C flasher`) and run the installer (omit `--boot` / `--system` to download and RSA-4096-verify the rolling release images automatically, or pass locally built images — for example, a `system-crown-display.sqfs` built with `mt76x8_wlan.ko` via `patches/mt7668-618/build-modules.sh`):

```bash
# Automated install from fastboot (downloads verified rolling images or uses local paths):
./flasher/echo64 install --board crown --profile display --ssh-gen --reboot

# Or with local images (e.g. built with out-of-tree mt76x8_wlan.ko):
./flasher/echo64 install --board crown --profile display \
  --boot out/crown-618-boot.img \
  --system out/system-crown-display.sqfs \
  --ssh-gen --reboot

# If the Linux 6.18 rescue console (/dev/ttyGS0) is already booted over USB:
./flasher/echo64 install --board crown --attach-console /dev/cu.usbmodem* \
  --profile display --ssh-gen --reboot
```

### 3. What the Flasher Does Automatically

Before modifying eMMC storage, `./echo64 install --board crown`:

1. **Verifies & backs up critical stock partitions:** streams `boot`, `recovery`, `lk`, `tee1`, `tee2`, `expdb`, and `misc` (or uppercase `MISC`) into `devices/<serial>/backups/<timestamp>/` with double SHA-256 verification. Firmware partitions (`lk`, `tee1`, `tee2`, `expdb`, `mmcblk0boot*`) are never modified and restore refuses them unless `--allow-firmware` is explicitly passed.
2. **Extracts & verifies the 6-ch SPI mic FPGA bitstream:** locates `i2s_to_spi_6ch_v183.bin` (`30,964 B`) inside the backed-up stock `boot.img`, verifies its pinned SHA-256 (`58d6afad...`), saves a local backup copy, and stages it for `/store/fw/`.
3. **Extracts unit-owned MT7668 wireless firmware read-only:** mounts stock `system` read-only and copies + verifies the 6 unit-owned wireless files from `/system/vendor/firmware/` into RAM before touching `system`:
   - `EEPROM_MT7668.bin`
   - `WIFI_RAM_CODE_MT7668.bin`
   - `WIFI_RAM_CODE2_SDIO_MT7668.bin`
   - `mt7668_patch_e2_hdr.bin`
   - `TxPwrLimit_MT76x8.dat`
   - `wifi.cfg`
   The installer fails closed (zero flash writes) if essential firmware cannot be extracted.
4. **Shows a frozen write plan & stages `/store`:** after you type `WRITE`, formats `system` (`mmcblk0p12`) as ext4 `/store`, writes `/store/fw/*` (FPGA + wireless firmware), stages slot `_a` (`/store/slots/a/{boot.img,system.sqfs,sha256}` and `/store/slot.state`), and installs Wi-Fi/SSH/identity configuration onto `userdata` (`/data`).
5. **Flashes `boot` last with readback verification:** writes `crown-618-boot.img` to `by-name/boot` **last**, verifies SHA-256 readback, and autonomously rolls back to the original `boot` backup if readback mismatches.

> **Out-of-tree Wi-Fi module note:** `mt76x8_wlan.ko` is built out-of-tree via `patches/mt7668-618/build-modules.sh` (or `MT7668_AMZSRC=/path/to/gpl-tree scripts/build-boot-fit.sh crown`) and is not yet bundled automatically by CI. See [CROWN-BRINGUP.md](CROWN-BRINGUP.md) for build and installation instructions.

---

## Ongoing Wireless Updates (`echo64-ota`)

After installing `echo64`, all future kernel and userspace updates run directly on the device against `https://b0bs0n.github.io/echo64/apk/v3.25`:

```bash
echo64-ota status
echo64-ota upgrade --dry-run
echo64-ota upgrade --reboot
echo64-ota add echo64-bluetooth --reboot
echo64-ota add echo64-debug --reboot
```

`echo64-ota` builds the next A/B SquashFS in RAM, synchronizes the inactive slot's Linux 6.18 boot image if a newer `echo64-boot-<board>` package is available, and verifies SHA-256 readback before switching slots:

- **SPI-NAND UBI (`cannoli` & `churro`):** switches the default slot atomically via `echo64-slot-ctl` (`UBI_IOCEBCH` on `uboot_a` LEB 3). Holding **Vol+** at power-on always boots the untouched previous slot.
- **eMMC A/B (`crown`):** stages `/store/slots/<target>/{boot.img,system.sqfs,sha256}`, writes a 2-phase trial record (`trial=1, tries=2`) to `/store/slot.state` before flashing `by-name/boot`, and automatically commits the new slot (`echo64-ota commit`, invoked by `echo64-init` once healthy). Because stock `crown` LK has no Vol+ slot toggle, rollback is automatic: if a trial slot fails to boot and exhausts its tries, `stage1-init.sh` restores and SHA-256-verifies the previous slot's `boot.img` and reboots into the last known-good slot (and holding **Vol-** at power-on enters fastboot).
