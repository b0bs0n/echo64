# `echo64` Native TUI & CLI Flasher

Single-binary cross-platform installer, backup tool, and RAM-boot utility for 64-bit Linux
(`echo64` + TECHO5) on MT8519 Echo devices (**Echo Dot 5th Gen `cannoli`** and **Echo Pop 1st Gen `churro`**).

## Features

- **Multi-device portable working directory:** Runs strictly out of the directory you launch it
  from (on first start it asks whether to initialize `.` or create `./echo64-workspace/` one level
  deeper). Shared firmware, releases, APK caches, and SSH keys live once in the workspace, while
  every Echo you connect automatically gets its own per-serial folder
  `devices/<serial>/{config.json,project.json,backups/<timestamp>/,checkpoint.json}`.
- **Full keyboard & mouse TUI:** Navigate with arrow keys (`↑↓←→`), vim keys (`h/j/k/l`), `Tab`,
  `Enter`/`Space`, `Backspace`/`Esc` to go back, or click tabs, rows, and scroll logs with the mouse.
  Press `v` anytime to toggle text-select mode (mark & copy directly from the terminal) or `y` to copy
  the console log to your clipboard.
- **RAM-boot rescue shell:** Boot the bare Linux 6.12 initramfs in RAM (zero flash writes) and drop
  directly into an interactive USB shell (`Ctrl-]` returns to the TUI).
- **Fast 8349 firmware prep:** Slices only ~1.1 MiB via HTTP `Range` from the official 8349
  firmware archive (or reads a local `.bin` dropped in `firmware/stock/`), extracts verified
  `tee1.img`, builds dual-slot unlocked `uboot_a.img` + `uboot-ram.img`, and verifies the BL2
  RSA-PSS signature on both images.
- **Native 5 ms BL2 catch:** Reliably catches the ~500 ms MT8519 BL2 (`0e8d:2000`) boot window
  on macOS, Linux, and Windows, then drives Fastboot (`1949:*`) via pure-Rust `nusb` and the
  Linux 6.12 USB gadget console (`/dev/ttyGS0`) automatically.
- **In-process custom SquashFS builder:** Downloads RSA-4096 verified `SHA256SUMS` / `APKINDEX`
  catalogs and builds custom ZSTD SquashFS v4 images natively (or uses signed prebuilt images).
- **Safe NAND flashing & disk backups:** Streams verified UBI backups to
  `devices/<serial>/backups/`, refuses cross-serial restores, uses atomic checkpoints, writes
  `uboot_a` last with automatic rollback on readback mismatch, supports reusing saved Wi-Fi and
  SSH credentials from previous TECHO5, `echo64`, or stock OS installations directly on-device
  (passphrases never leave the Echo), optionally sets the TECHO5 display name, Linux hostname, and
  ESPHome encryption key, and keeps Wi-Fi passphrases and ESPHome keys strictly in RAM (never
  written to disk or logs).

## Installation

### Prebuilt Binary (Recommended)

Download the archive for your platform plus `SHA256SUMS` from the
[GitHub Releases](https://github.com/b0bs0n/echo64/releases) page, verify the checksum, unpack
into a folder, and run `./echo64`:

- **macOS (Apple Silicon / Intel):** works out of the box, no drivers required.
- **Linux (`x86_64` / `aarch64`):** run `./echo64 setup-linux` for the udev rules and
  ModemManager ignore snippet (`0e8d:2000`, `1949:*`, `0525:a4a7`).
- **Windows (`x86_64`):** USB serial (`0e8d:2000` and `0525:a4a7`) works out of the box on
  Windows 10/11; bind WinUSB to Fastboot (`1949:0660` / `1949:0819`) via Zadig if needed.

### Build from Source

```sh
cd flasher
cargo build --release -p echo64-tui
./target/release/echo64
```

## CLI Subcommands

Running `echo64` with no arguments launches the interactive TUI. Scriptable subcommands share the
exact same verified core:

```sh
echo64 prep --board all                  # Prepare verified 8349 firmware into firmware/built/
echo64 rescue --board cannoli            # RAM-boot bare Linux 6.12 rescue shell over USB (zero flash writes)
echo64 ramboot --board cannoli           # Zero-flash RAM-boot of signed Linux 6.12 FIT
echo64 backup --board cannoli            # Verified backup into devices/<serial>/backups/
echo64 setup-linux                       # Print Linux udev / ModemManager rules
```

## License

`GPL-2.0-only` (see `NOTICE.md` for BSD-2-Clause and third-party crate attributions).
