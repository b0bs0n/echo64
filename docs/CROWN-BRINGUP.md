# Echo Show 8 1st Gen (`crown` / `C7H6N3`) Hardware Bring-Up Guide

Step-by-step bench bring-up plan for the first physical `crown` (MT8163, 1 GiB RAM, 8 GB eMMC) unit running unified **Linux 6.18.56 LTS + Alpine 3.25 (`aarch64`)** `echo64`.

---

## 1. Prerequisites & Unlock

1. **Keep the unit offline** (do not connect to Wi-Fi on stock firmware before unlocking).
2. Unlock via external micro-USB using `R0rt1z2/amonet` (`mt8163-crown` / `mt8163-echo-show`), which installs hacked LK fastboot + TWRP.
3. Verify fastboot access over micro-USB (hold **Volume Down** while plugging power):
   ```sh
   fastboot devices
   fastboot getvar product   # expected: CROWN (case-insensitive)
   ```

---

## 2. Backup, Firmware Extraction & First Boot

1. **Zero-flash RAM boot / rescue test first** (verifies kernel, eMMC, USB gadget `/dev/ttyGS0` without touching `boot` or `system`):
   ```sh
   ./flasher/echo64 rescue --board crown out/crown-618-boot.img
   ```
   Confirm `/dev/mmcblk0p*` GPT partitions appear, `uname -r` reports `6.18.56`, and `/dev/dri/card0` probes cleanly.
2. **Full verified install:**
   ```sh
   ./flasher/echo64 install --board crown \
     --boot out/crown-618-boot.img \
     --system out/system-crown-display.sqfs
   ```
   The flasher:
   - Backs up stock `boot`, `recovery`, `lk`, `tee1`, `tee2`, and `misc` into `devices/<serial>/backups/<ts>/`.
   - Extracts unit-owned non-redistributable firmware from read-only mounted stock `system`/`vendor` and stock `boot` backup into `/store/fw/`:
     - `i2s_to_spi_6ch_v183.bin` (verified against pinned SHA-256 `58d6afad...`)
     - `EEPROM_MT7668.bin`, `WIFI_RAM_CODE_MT7668.bin`, `WIFI_RAM_CODE2_SDIO_MT7668.bin`, `mt7668_patch_e2_hdr.bin`
   - Stages `/store/slots/a/{system.sqfs,boot.img,sha256}` and `/store/slot.state`, then flashes `boot` last with readback SHA-256 verification.

---

## 3. Hardware Verification Checklist

### 3.1 Storage, Boot & OTA
- [ ] `uname -a` shows `6.18.56` on 4× Cortex-A53 (`nproc` == `4`).
- [ ] `echo64-ota status` shows `board: crown`, `storage: emmc`, `active: a`, `trial: 0`.
- [ ] Verify `echo64-init` extracts factory Wi-Fi & BT MACs (check `/sys/firmware/devicetree/base/idme` vs `/proc/idme` vs `/dev/mmcblk0boot0` `"beefdeed"` fallback).
- [ ] Test A/B trial boot + automatic commit via `echo64-ota flash-slot b ... && echo64-ota set-default b && reboot`.

### 3.2 MT7668S SDIO Wi-Fi & Bluetooth
- [ ] Build `mt76x8_wlan.ko` against our Linux 6.18.56 MT8163 tree using `patches/mt7668-618/build-modules.sh` with the GPL `mt76x8` driver tree from the Echo Show 8 / Show 5 `6.5.7.1` open-source compliance archive.
- [ ] Verify `05-crown-wireless.sh` loads `mt76x8_wlan.ko` → waits for `wlan0` → then loads `btmtk.ko` + `btmtksdio.ko`.
- [ ] Verify warm `reboot` cleanly brings up both `wlan0` (2.4/5 GHz, WPA2/WPA3) and `hci0` (factory BDADDR) without TX stalls.

### 3.3 Display, Touch, ALS & 60 FPS Panfrost KMS
- [ ] Verify `jd9365da-h3` panel variant matches `/proc/cmdline` (`lcm=`), backlight responds via `/sys/class/backlight/display-backlight/brightness`, and `jsa1214` ALS reads sane lux values.
- [ ] Verify `echo64-splash` renders upright landscape status text (90° rotation) and releases `/dev/dri/card0` immediately when `touch /run/echo64/display-hold` is created.
- [ ] Verify FocalTech `ft5426` (`evdev`) touch coordinates + orientation match landscape rotation.
- [ ] Benchmark direct DRM/KMS + GBM + EGL/GLES2 (`panfrost`, Mali-T720 MP2) at locked **60.0 fps** (16.67 ms vblank cadence, < 5 ms GPU frame time) with Slint `backend-linuxkms` + `renderer-femtovg` (`SLINT_KMS_ROTATION=90`).

### 3.4 Stereo Playback (`crown_dsp`) & 4-Mic Capture (`echo-micd`)
- [ ] Verify ALSA card & mixer controls on `mt8163-show-sound`:
  - Confirm `RT5616` `DAC1` route + active-low `Ext_Speaker_Amp_Switch` + `hp-det` GPIO 26 jack detection.
  - Measure on-axis + nearfield frequency response of the stereo 2" drivers to replace the conservative initial RBJ baseline in `dsp/crown_dsp.c`.
- [ ] Verify Lattice SPI 6-ch FPGA capture (`4 mics + 2 loopback refs`) and dual `TLV320AIC3101` PGA gain controls:
  - Confirm exact ALSA PCM device index, sample format (`S32_LE` vs `S24_3LE`), native sample rate (`16000` Hz), and slot order `{m0, m1, m2, m3, refL, refR}` in `mic/echo_mic_hw.c`.
  - Measure exact physical 4-mic coordinates on the top PCB bar and update `crown` geometry in `mic/echo_mic_flushlock.c`.
  - Measure `echo-micd` + `crown_dsp` combined CPU share on 4× Cortex-A53 @ 1.3 GHz while running 60 fps UI.

---

## 4. Roadmap: Replacing Out-of-Tree `mt76x8_wlan.ko` with Mainline `mt76`

Once Day-1 bring-up is running on `mt76x8_wlan.ko`, moving MT7668S (`SDIO 037a:7608`) into mainline `drivers/net/wireless/mediatek/mt76/mt7615/` removes `CONFIG_MODULES=y` and unifies Wi-Fi/CSI with MT7663S:

| Subsystem | MT7663S (already in mainline `mt7615`) | MT7668S (`037a:7608`) delta |
|---|---|---|
| **SDIO HIF** | `mt76_sdio` (`sdio.c`, `sdio_txrx.c`, `WHLPCR`/`WHISR`) | Same Connac1/MT7615-era SDIO HIF register map; add `0x7608` to `mt7663s_table` and verify `WHISR` RX/TX FIFO depths. |
| **Firmware boot** | Single N9 (`mt7663_n9_v3.bin`) + ROM patch (`mt7663pr2h.bin`) | Dual RAM image (`WIFI_RAM_CODE_MT7668.bin` N9 + `WIFI_RAM_CODE2_SDIO_MT7668.bin` CR4) + `mt7668_patch_e2_hdr.bin` ROM patch semaphore. |
| **MCU / WTBL** | `mt7615_mcu_ops` (V2/V3 offload, 1×1/2×2) | 2×2 802.11ac; uses MediaTek gen4 MCU TLV commands (`mt7615` already has gen4m hooks from `0021-wifi-mt76-mt7615-mt7663-gen4m-csi.patch`). |
| **EEPROM / Cal** | EFUSE / flash EEPROM | External file `EEPROM_MT7668.bin` loaded via `request_firmware()` (similar to `mt76_eeprom_override`). |

Starting on hardened `mt76x8_wlan.ko` unblocks hardware bring-up immediately; porting `0x7608` into `mt7615` can then be developed live over USB console with zero risk to daily usability.
