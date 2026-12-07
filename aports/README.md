# echo64 Alpine `apk` Packages (`aports/`)

Native `aarch64` Alpine Linux 3.25 `APKBUILD` recipes for composing `echo64` SquashFS images and running on-device A/B updates via `echo64-ota` (`upgrade` / `add` / `del` / `rebuild`).

## Packages

| Package | Description |
|---|---|
| `echo64-keys` | Public signing key (`/etc/apk/keys/echo64.rsa.pub`) and default repo config (`/etc/echo64/repo.conf`). |
| `echo64-firmware-mt7663` | Upstream `linux-firmware` `mt7663pr2h.bin` and `mt7663_n9_v3.bin` (SHA-256 verified) under `/lib/firmware/mediatek/`. |
| `echo64-base` | `/usr/bin/echo64-init` (+ `/sbin/{echo64-init,cannoli-init}` relative symlinks), `echo64-ota`, `echo64-leds`, `echo64-mic-init`, `lsubi`, `wifi-connect`, `reboot-bootloader`, `/etc/echo64/{services.d,shutdown.d}/`, `90-firstboot-ota.sh`, plus `mtd-utils-ubi` and `squashfs-tools`. |
| `echo64-dsp` (`-cannoli`, `-churro`) | ARMv8 NEON ALSA `extplug` playback DSP plugins, `echo-dsp-ctl`, `echo-dsp-play`, `speexrate`, and `/etc/alsa/conf.d/50-echo-dsp.conf`. Board subpackage is auto-selected via `install_if`. |
| `echo64-mic` | `echo-micd` (unified UL9 capture + FlushLock v2 NEON AEC/BF), `echo-mic-ctl`, `libasound_module_pcm_echo_mic.so`, `/etc/alsa/conf.d/60-echo-mic.conf` (upgrades `pcm.!default` to `asym`), and service hooks. |
| `echo64-board` (`-cannoli`, `-churro`) | Mutually exclusive board profiles pulling `echo64-base`, board DSP, and `echo64-mic`. |
| `echo64-bluetooth` | Optional Bluetooth A2DP speaker stack (`dbus`, `bluez`, `bluez-btmgmt`, `bluez-alsa`) + `/data` persistence symlinks. |
| `echo64-debug` | Optional diagnostics metapackage (`htop`, `nano`, `curl`, `less`, `file`, `i2c-tools`, `usbutils`, `fastfetch`). |
| `techo5-airplay2` | AirPlay 2 `techo5-shairport-sync` 5.6.3 (static minimal FFmpeg ALAC/AAC) + `techo5-nqptp` 1.2.9 (SHM ABI verified) + `streaming`/`inet` user/group + `/usr/local/bin/techo5-*` compat symlinks. |
| `techo5-echod` (`-cannoli`, `-churro`) | Board-agnostic `techo5-echod` meta + board-specific Go binaries auto-selected via `install_if`, plus service/shutdown hooks. |
| `echo64-boot` (`-cannoli`, `-churro`) | Signed `boot.itb` FIT packages fetched by `echo64-ota upgrade` via `apk fetch` (never installed into `system_<slot>`). |

## Local Build (`aarch64` container)

```sh
# 1. Build core packages (or pass `all` with TECHO5_SRC mounted for AirPlay 2 + echod)
docker run --rm --platform linux/arm64 \
  -v "$PWD":/work \
  -v /path/to/techo5:/techo5:ro \
  -e TECHO5_SRC=/techo5 \
  docker.io/library/alpine:3.25 \
  /work/scripts/build-aports.sh all

# 2. Assemble SquashFS images (PROFILE: base | techo5 | full)
docker run --rm --platform linux/arm64 \
  -v "$PWD":/work \
  -e TARGET_DEVICE=cannoli \
  -e PROFILE=techo5 \
  docker.io/library/alpine:3.25 \
  /work/scripts/build-image-from-apk.sh
```

## Signing Key & Publishing to GitHub Pages

1. Generate a persistent 2048-bit RSA signing key pair locally (keep the private key out of git — `*.rsa` is gitignored):
   ```sh
   openssl genrsa -out echo64.rsa 2048
   openssl rsa -in echo64.rsa -pubout -out keys/echo64.rsa.pub
   ```
2. Commit `keys/echo64.rsa.pub` to the repository.
3. Add the contents of `echo64.rsa` as the repository secret **`APK_SIGN_KEY`** and enable **GitHub Pages** (Source: *GitHub Actions*).
4. Push to `main` (or trigger `.github/workflows/apk-repo.yml` manually). The signed repo publishes at:
   `https://b0bs0n.github.io/echo64/apk/v3.25`

## Switching to a Custom Repo Server Later

- **For new builds:** edit `ECHO64_REPO_URL` in `aports/echo64-keys/repo.conf` (or pass `-e ECHO64_REPO_URL=...` to `build-aports.sh` / `build-image-from-apk.sh`).
- **On existing devices:** update the `echo64` line in `/etc/apk/repositories` (or publish a redirect/transition `echo64-keys` update).
