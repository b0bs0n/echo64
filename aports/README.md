# echo64 Alpine `apk` Packages (`aports/`)

Native `aarch64` Alpine Linux 3.25 `APKBUILD` recipes for composing `echo64` SquashFS images and running on-device A/B updates via `echo64-ota` (`rebuild` / `upgrade` / `add` / `del`).

## Packages

| Package | Description |
|---|---|
| `echo64-keys` | Rotatable public signing key(s) under `/etc/apk/keys/` (`echo64-2026.rsa.pub`) and `/etc/apk/repositories.d/echo64.list`. |
| `echo64-firmware-mt7663` | Tag-pinned (`20250917`) upstream `linux-firmware` `mt7663pr2h.bin` and `mt7663_n9_v3.bin` (SHA-256 verified) under `/lib/firmware/mediatek/`. |
| `echo64-base` | `/sbin/echo64-init` (+ `/sbin/cannoli-init` symlink), `/sbin/reboot-bootloader`, `/usr/bin/echo64-slot-ctl` (atomic `UBI_IOCEBCH` LEB-3 `uboot_a` switcher), `echo64-ota`, `echo64-leds`, `echo64-mic-init`, `lsubi`, `wifi-connect`, `/etc/echo64/{services.d,shutdown.d}/`, `90-firstboot-ota.sh`, plus `mtd-utils-ubi` and `squashfs-tools`. |
| `echo64-dsp` (`-cannoli`, `-churro`) | ARMv8 NEON ALSA `extplug` playback DSP plugins, `echo-dsp-ctl`, `echo-dsp-play`, depending on Alpine's `alsa-plugins` (for `speexrate`). |
| `echo64-mic` | `echo-micd` (unified UL9 capture + FlushLock v2 NEON AEC/BF), `echo-mic-ctl`, `libasound_module_pcm_echo_mic.so`, and service/shutdown hooks. |
| `echo64-board` (`-cannoli`, `-churro`) | Mutually exclusive board profiles pulling `echo64-base`, board DSP, `echo64-mic`, and installing the single unified `/etc/alsa/conf.d/50-echo64.conf` (from `mic/asound.<board>.mic.conf`). |
| `echo64-bluetooth` | Optional Bluetooth A2DP speaker stack (`bluez`, `bluez-btmgmt`, `bluez-alsa`, `dbus`) + runtime `/data` persistence hook. |
| `echo64-debug` | Optional diagnostics metapackage (`htop`, `nano`, `curl`, `less`, `file`, `i2c-tools`, `usbutils`, `fastfetch`). |
| `techo5-airplay2` | AirPlay 2 `techo5-shairport-sync` 5.6.3 (static minimal FFmpeg ALAC/AAC) + `techo5-nqptp` 1.2.9 (SHM ABI verified) + `dbus`/`avahi` + `streaming`/`inet` user/group + runtime `/usr/local/bin/techo5-*` symlinks. |
| `techo5-echod` (`-cannoli`, `-churro`) | Board-agnostic `techo5-echod` meta + board-specific Go binaries (`GOTOOLCHAIN=local`) auto-selected via `install_if`, plus service/shutdown hooks. |
| `echo64-boot` (`-cannoli`, `-churro`) | Signed Linux 6.12.120 `boot.itb` FIT packages built by `scripts/build-boot-fit.sh` and staged into a temp dir by `echo64-ota upgrade` / `--with-boot` (never installed into `system_<slot>`). |

## Local Build (`aarch64` container)

```sh
# 0. (Optional) Build reproducible Linux 6.12 boot FIT images (cannoli & churro)
docker run --rm --platform linux/arm64 \
  -v "$PWD":/work \
  docker.io/library/alpine:3.25 \
  /work/scripts/build-boot-fit.sh all

# 1. Build all packages (includes echo64-boot when out/*-612-boot-a.itb exist;
#    use ECHO64_DEV_KEYS=1 for ephemeral local dev signing, or pass
#    -v /path/to/echo64-2026.rsa:/key.rsa:ro -e APK_SIGN_KEY=/key.rsa for release signing)
docker run --rm --platform linux/arm64 \
  -v "$PWD":/work \
  -v /path/to/techo5:/techo5:ro \
  -e TECHO5_SRC=/techo5 \
  -e ECHO64_DEV_KEYS=1 \
  docker.io/library/alpine:3.25 \
  /work/scripts/build-aports.sh all

# 2. Assemble SquashFS images (PROFILE: base | techo5 | full)
docker run --rm --platform linux/arm64 \
  -v "$PWD":/work \
  -v "$PWD/out/apk-repo":/repo:ro \
  -e TARGET_DEVICE=cannoli \
  -e PROFILE=techo5 \
  -e LOCAL_APK_REPO=/repo/v3.25 \
  -e TRUST_KEYS_DIR=/repo/keys \
  docker.io/library/alpine:3.25 \
  /work/scripts/build-image-from-apk.sh
```

## Signing Key, Key Rotation & Publishing to GitHub Pages

1. `keys/echo64-2026.rsa.pub` is committed in git; keep its 4096-bit private key (`echo64-2026.rsa`, gitignored via `*.rsa`) strictly offline / in GitHub Actions.
2. Create a GitHub Environment named **`apk-signing`** restricted to the **`main`** branch, add the private key as the environment secret **`APK_SIGN_KEY`**, and enable **GitHub Pages** (Source: *GitHub Actions*).
3. Push to `main` (or trigger `.github/workflows/apk-repo.yml` on `main`). `build-boot` compiles reproducible Linux 6.12 FIT images, `build` compiles all `.apk`s (including `echo64-boot`) without `APK_SIGN_KEY`, `sign-and-stage` verifies `echo64-keys` matches `keys/*.pub` byte-for-byte, re-signs all `.apk`s + `APKINDEX.tar.gz`, and verifies all 4 SquashFS images against the read-only signed repo, `deploy` publishes the `apk` repo at `https://b0bs0n.github.io/echo64/apk/v3.25`, and `publish-release` updates the `rolling` GitHub Release with prebuilt `system-*.sqfs`, `*-612-boot-a.itb`, `echo64-2026.rsa.pub`, and `SHA256SUMS`.
4. **Key rotation:** Commit the new `keys/echo64-<year>.rsa.pub` alongside the old `.pub` key first so devices receive both keys via `echo64-keys`, then update `APK_KEY_NAME` and `APK_SIGN_KEY` in CI.

## Switching to a Custom Repo Server Later

- **For new builds and existing devices:** edit `aports/echo64-keys/echo64.list` and publish an updated `echo64-keys` package. Because `apk 3.0+` reads `/etc/apk/repositories.d/echo64.list` directly, updating `echo64-keys` migrates devices cleanly.

## Migrating from Classic `system-alpine-3.25.sqfs`

Units currently running the classic `build-alpine-rootfs.sh` image do not yet have `echo64-ota` or the `echo64` apk key. Migrate once over Wi-Fi into the inactive A/B slot:

```sh
scp out/cannoli-612-boot-a.itb out/system-cannoli-techo5.sqfs root@<ECHO_IP>:/tmp/
ssh root@<ECHO_IP> '
  set -e
  cannoli-ota status
  cannoli-ota flash-slot <inactive_a_or_b> /tmp/cannoli-612-boot-a.itb /tmp/system-cannoli-techo5.sqfs
  rm -f /tmp/cannoli-612-boot-a.itb /tmp/system-cannoli-techo5.sqfs
  cannoli-ota set-default <inactive_a_or_b>
  reboot
'
```

After rebooting into the apk-built slot, future updates and package changes run directly on the device with `echo64-ota upgrade`, `echo64-ota add <pkg>`, and `echo64-ota del <pkg>`.
