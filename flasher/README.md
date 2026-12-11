# `echo64` Native C11 Flasher

Zero-dependency single-file C11 installer, backup tool, and RAM-boot utility (`flasher/echo64.c`)
for 64-bit Linux (`echo64` + TECHO5) on MT8519 Echo devices (**Echo Dot 5th Gen `cannoli`** and
**Echo Pop 1st Gen `churro`**).

- **Guided wizard & CLI:** Run `./echo64` for interactive setup, or automate via subcommands (`--dir` keeps all firmware, verified releases, SSH keys, and `devices/<serial>/backups/<ts>/` self-contained).
- **8349 firmware prep:** Slices ~925 KiB via HTTPS `Range` (or local `firmware/stock/*.bin`) to produce verified `tee1.img`, `uboot_a.img`, and `uboot-ram.img`.
- **Pure BL2-USB & rescue shell:** 5 ms BL2 (`0e8d:2000`) RAM upload with EL3 GICv3 + SMC handoff (works on stock locked bootloaders and corrupted `ubi0`), native USB Fastboot (`IOKit` / `usbfs` / `WinUSB`), and `/dev/ttyGS0` (`0525:a4a7`) console + live shell (`Ctrl-]` exits).
- **Wi-Fi SSH migration (`cannoli`):** `./echo64 migrate root@<ECHO_IP> --reboot` migrates an unlocked Echo Dot 5 running 32-bit TECHO5 (slot B) to 64-bit `echo64` (slot A) over SSH with zero USB cables, preserving 32-bit TECHO5 on **Vol+**.
- **Fail-closed NAND safety:** Verified UBI backups, cross-serial restore refusal, in-place `/data` Wi-Fi & SSH reuse, optional TECHO5 name / hostname / ESPHome key / custom first-boot package world, and `uboot_a` written last with autonomous target-side RAM rollback.

## Build & Usage

```sh
make -C flasher && make -C flasher test  # macOS & Linux (Windows MSVC: cl /std:c11 /O1 flasher\echo64.c)
./echo64                                 # Guided interactive wizard
./echo64 prep --board all                # Prepare 8349 firmware into firmware/built/
./echo64 install --board cannoli ...     # Full RAM-boot backup + verified NAND install
./echo64 migrate root@<ECHO_IP> --reboot # Cable-free SSH migration from 32-bit TECHO5 (cannoli)
./echo64 backup  --board cannoli         # Verified UBI backup into devices/<serial>/backups/
./echo64 restore --board cannoli --backup <dir>
./echo64 rescue  --board cannoli         # Zero-flash RAM-boot interactive USB rescue shell
./echo64 ramboot --board cannoli [fit]   # Zero-flash RAM-boot of a Linux 6.12 FIT
./echo64 setup-linux                     # Print Linux udev / ModemManager rules
```

Licensed under `GPL-2.0-only` (see [`../NOTICE`](../NOTICE) for attributions).
