# echo64 Alpine `apk` Packages (`aports/`)

Native `aarch64` Alpine Linux 3.25 `APKBUILD` recipes for composing `echo64` SquashFS images and running on-device A/B updates via `echo64-ota` (`rebuild` / `upgrade` / `add` / `del`).

## Packages

| Package | Description |
|---|---|
| `echo64-keys` | Rotatable public signing key(s) under `/etc/apk/keys/` (`echo64-2026.rsa.pub`) and `/etc/apk/repositories.d/echo64.list`. |
| `echo64-firmware-mt7663` | Tag-pinned (`20250917`) upstream `linux-firmware` `mt7663pr2h.bin` and `mt7663_n9_v3.bin` (SHA-256 verified) under `/lib/firmware/mediatek/`. |
| `echo64-base` | Static C11 `/sbin/echo64-init` PID 1 supervisor, `/sbin/reboot-bootloader`, unified static C11 `/usr/bin/echo64-ota` (`echo64-slot-ctl`, `lsubi`), `echo64-leds`, `wifi-connect`, `/etc/echo64/{services.d,shutdown.d}/`, plus `mtd-utils-ubi` and `squashfs-tools`. |
| `echo64-dsp` (`-cannoli`, `-churro`) | ARMv8 NEON ALSA `extplug` playback DSP plugins, `echo-dsp-ctl`, `echo-dsp-play`, depending on Alpine's `alsa-plugins` (for `speexrate`). |
| `echo64-mic` | `echo-micd` (unified UL9 capture + FlushLock v2 NEON AEC/BF), `echo-mic-ctl`, `libasound_module_pcm_echo_mic.so`, and supervised `20-echo-micd.conf`. |
| `echo64-board` (`-cannoli`, `-churro`) | Mutually exclusive board profiles pulling `echo64-base`, board DSP (`40-echo64-dsp.conf`), `echo64-mic` (`41-echo64-mic.conf`), and installing `/etc/alsa/conf.d/50-echo64.conf` (`asym` default routing). |
| `echo64-bluetooth` | Optional Bluetooth A2DP speaker stack (`bluez`, `bluez-btmgmt`, `bluez-alsa`, `dbus`), `/data` persistence symlinks, and supervised `10-bluetoothd.conf` / `15-bluealsad.conf`. |
| `echo64-debug` | Optional diagnostics metapackage (`bluez-btmon`, `htop`, `nano`, `curl`, `less`, `file`, `i2c-tools`, `usbutils`, `fastfetch`). |
| `techo5-models` | Pinned microWakeWord v2 wake word models and manifests (11 words, SHA-256 verified) under `/usr/share/techo5/models/` + first-boot seeding hook (`25-techo5-models.sh`). |
| `techo5-airplay2` | AirPlay 2 `techo5-shairport-sync` 5.6.3 (static minimal FFmpeg ALAC/AAC) + `techo5-nqptp` 1.2.9 (SHM ABI verified) + classic `shairport-sync` fallback + `dbus`/`avahi` + `streaming`/`inet` user/group + `/usr/local/bin/techo5-*` symlinks. |
| `techo5-librespot` | Spotify Connect `techo5-librespot` 0.8.0 (with `--volume-fifo` patch, pure-Rust Avahi + rustls) + `dbus`/`avahi` + `streaming`/`inet` user/group + `/usr/local/bin/techo5-librespot` symlink. |
| `techo5-aec` | Optional WebRTC AudioProcessing echo canceller helper (`techo5-aec`, linked against Alpine's `webrtc-audio-processing-1`) + `/usr/local/bin/techo5-aec` symlink. |
| `techo5-tailscale` | Optional size-trimmed static Tailscale daemon (`tailscaled` 1.102.4 with `ts_omit_*` tags) + `/usr/local/bin/tailscaled` symlink. |
| `techo5-echod` (`-cannoli`, `-churro`) | Board-agnostic `techo5-echod` meta (depends on `techo5-models`, ships `/etc/dbus-1/system.d/techo5-addons.conf` and supervised `30-echod.conf`) + board-specific Go binaries (`GOTOOLCHAIN=local`) auto-selected via `install_if`. |
| `echo64-boot` (`-cannoli`, `-churro`) | Signed Linux 6.12.120 `boot.itb` FIT packages built by `scripts/build-boot-fit.sh` and staged into a temp dir by `echo64-ota upgrade` / `--with-boot` (never installed into `system_<slot>`). |

## Local Build (`aarch64` container)

Follow [Building from Source](../README.md#building-from-source). `build-aports.sh` also packages `echo64-boot` when `out/*-612-boot-a.itb` exist. Use `-e ECHO64_DEV_KEYS=1` for ephemeral dev signing, or `-v /path/to/echo64-2026.rsa:/key.rsa:ro -e APK_SIGN_KEY=/key.rsa` for release signing.

## Signing Key, Key Rotation & Publishing to GitHub Pages

1. `keys/echo64-2026.rsa.pub` is committed in git; keep its 4096-bit private key (`echo64-2026.rsa`, gitignored via `*.rsa`) strictly offline / in GitHub Actions.
2. Create a GitHub Environment named **`apk-signing`** restricted to the **`main`** branch, add the private key as the environment secret **`APK_SIGN_KEY`**, and enable **GitHub Pages** (Source: *GitHub Actions*).
3. Push to `main` (or trigger `.github/workflows/apk-repo.yml` on `main`). `build-boot` compiles reproducible Linux 6.12 FIT images, `build` compiles all `.apk`s (including `echo64-boot`) without `APK_SIGN_KEY`, `sign-and-stage` verifies `echo64-keys` matches `keys/*.pub` byte-for-byte, re-signs all `.apk`s + `APKINDEX.tar.gz`, and verifies all 4 SquashFS images against the read-only signed repo, `deploy` publishes the `apk` repo at `https://b0bs0n.github.io/echo64/apk/v3.25`, and `publish-release` updates the `rolling` GitHub Release with prebuilt `system-*.sqfs`, `*-612-boot-a.itb`, `echo64-2026.rsa.pub`, and `SHA256SUMS`.
4. **Key rotation:** Commit the new `keys/echo64-<year>.rsa.pub` alongside the old `.pub` key first so devices receive both keys via `echo64-keys`, then update `APK_KEY_NAME` and `APK_SIGN_KEY` in CI.

## Switching to a Custom Repo Server Later

- **For new builds and existing devices:** edit `aports/echo64-keys/echo64.list` and publish an updated `echo64-keys` package. Because `apk 3.0+` reads `/etc/apk/repositories.d/echo64.list` directly, updating `echo64-keys` migrates devices cleanly.
