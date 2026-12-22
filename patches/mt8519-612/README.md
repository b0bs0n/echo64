# MT8519 drivers for Linux 6.12.120

Drop-in files and unified patches for a mainline Linux 6.12 LTS tree (`src/linux-6.12`).

| Path | Origin |
|---|---|
| `include/dt-bindings/clock/mt8519-clk.h` | vendor 5.4, unchanged IDs |
| `include/dt-bindings/power/mt8519-power.h` | vendor 5.4, unchanged IDs |
| `drivers/clk/mediatek/clk-mt8519.c` | apmixedsys + topckgen + infracfg_ao, local probe sized by `*_NR_CLK` |
| `drivers/clk/mediatek/clk-mt8519-pericfg.c` | `mtk_clk_simple_probe` |
| `drivers/clk/mediatek/clk-mt8519-imp_iic_wrap_{ao,peri}.c` | `mtk_clk_simple_probe` |
| `drivers/pinctrl/mediatek/pinctrl-mt8519.c`, `pinctrl-mtk-mt8519.h` | pinctrl-paris, tables verbatim |
| `drivers/pmdomain/mediatek/mt8519-pm-domains.h` | vendor 5.4 table on 6.12 `BUS_PROT_WR(INFRA, ...)`; needs 0002 + 0003 |
| `drivers/gpio/gpio-amzncpld.c`, `include/dt-bindings/gpio/amzncpld-gpio.h` | board CPLD GPIO/IRQ expander (`0x08`), 6.12 `gpio_irq_chip` |
| `drivers/leds/leds-aw210xx.c` | AW21018 multicolor LED driver on `led-class-multicolor` |
| `drivers/leds/leds-is31fl3246.c` | IS31FL3246 LED driver on `led-class-multicolor` |
| `drivers/misc/cannoli-board-probe.c` | Table-driven multi-SKU I2C hardware detector for `cannoli` and `churro` using mainline `of_changeset` |
| `drivers/regulator/mt6395-regulator.c` | MT6395 PMIC (i2c1) |
| `sound/soc/mediatek/mt8519/*` | Lean MT8519 AFE PCM/ETDM/utils + `mendocino` machine driver (ADSP-free, with `0x1068f000` ADSP-bus DRAM remap) |
| `sound/soc/codecs/ak5704.{c,h}` | AKM AK5704 4-channel microphone ADC (`S16_LE \| S24_LE \| S32_LE`) |
| `sound/soc/codecs/es7243l.{c,h}` | Everest ES7243L 2-channel microphone ADC (supports dual-chip 4-channel TDM DSP-A) |

Unified patches against upstream Linux `6.12.120` (apply with `patch -p1` from the kernel top
directory, after copying the drop-in files):

| Patch | Change |
|---|---|
| `0001-usb-mtu3-add-force-vbus.patch` | `mediatek,force-vbus` support for `mtu3` peripheral mode |
| `0002-soc-mediatek-infracfg-add-mt8519-bus-prot.patch` | `MT8519_TOP_AXI_PROT_EN_*` offsets and per-domain step masks in `include/linux/soc/mediatek/infracfg.h` |
| `0003-pmdomain-mediatek-add-mt8519.patch` | optional `sram_ctl_offs` (ADSP_INFRA SRAM bits at 0xEA4), `#include "mt8519-pm-domains.h"`, `mediatek,mt8519-power-controller` |
| `0004-i2c-mt65xx-add-mt8519-compat.patch` | `mediatek,mt8519-i2c`: mt8186 flags with `mt_i2c_regs_v3` (slave address at 0x94) + `mediatek,enable-multi-user` (`I2C_FIFO_ADDR_CLR_MCH`) for MCUPM-shared i2c0/i2c1 |
| `0005-mmc-mtk-sd-add-mt8519-sdio.patch` | `mediatek,mt8519-mmc`: mt8183-class flags, top register block |
| `0006-arm64-mt8519-bl31-sip-aarch64-boot.patch` | Invoke `MTK_SIP_KERNEL_BOOT` (`0x82000115`, `x4=1`) in `primary_entry` so MediaTek TF-A v1.6 BL31 boots CPU1..3 in AArch64 EL2 via PSCI |
| `0007-spi-mtk-snfi-add-mt8519.patch` | `mediatek,mt8519-snand`: MT7986 NFI v10 caps with `fdm_ecc_size = 8` for stock SPI-NAND ECC parity |
| `0008-wifi-mt76-mt7615-retry-patch-semaphore.patch` | Retry `mt76_connac_mcu_patch_sem_ctrl()` (30×100 ms) so built-in `mt7663s` waits cleanly while `btmtksdio` holds the combo-chip patch semaphore on cold boot |
| `0009-wifi-mt76-mt7615-mt7663-wf1-chainmask.patch` | Select WF1-only chain (`chainmask = BIT(1)`) on 1×1 MT7663 boards with `MT7663_EE_HW_CONF1` bit 3 set (`0x09`) |
| `0010-thermal-mediatek-add-mt8519.patch` | `mediatek,mt8519-thermal`: 6-sensor 2-controller AUXADC thermal support (`0x0`/`0x100`, ch 11, `APMIXED_SYS_TS_CON0`) + OP-TEE `efuse` TA factory calibration (`degc_cali`, `adc_ge`, `slope`, `vts[0..5]`) |
| `0011-spi-mtk-snfi-mt8519-subpage-write.patch` | MT8519 2048-byte SPI-NAND sub-page writes (`subpage_sft=1`, DMA-mode `mtk_ecc_encode` + BBM swap), per-sector empty-sector recovery (`failed_mask`), and stale `oobbuf` fix on full-page writes |
| `0012-bluetooth-btmtksdio-retry-low-power-cmd.patch` | Wait 1 s after `BTMTK_WMT_PATCH_DONE` and retry `WMT_FUNC_CTRL` / `0xfc7a` on `-ETIMEDOUT` in `mt76xx_setup()` so `btmtksdio` does not collide with concurrent `mt7663s` N9 firmware upload/boot |
| `0013-iio-light-add-ams-tsl2540.patch` | Out-of-tree IIO driver (`drivers/iio/light/tsl2540.c`) for ams TSL2540 ambient light sensor |
| `0014-misc-add-cannoli-board-probe.patch` | Wire `cannoli-board-probe.c` into `drivers/misc/{Kconfig,Makefile}` (`CONFIG_MT8519_CANNOLI_BOARD_PROBE`, selects `OF_DYNAMIC`) |
| `0015-mmc-pwrseq-simple-hold-reset-pre-power-on.patch` | Honor `power-off-delay-us` in `mmc_pwrseq_simple_pre_power_on()` so MT7663S receives a full 100 ms hardware reset pulse on warm & fastboot reboots |
| `0016-mt8519-wire-kconfig-and-makefiles.patch` | Wire all MT8519 drop-in drivers (`clk`, `pinctrl`, `gpio-amzncpld`, `leds-aw210xx`, `leds-is31fl3246`, `mt6395-regulator`, `sound/soc/mediatek/mt8519`, `ak5704`, `es7243l`) into Linux 6.12 Kconfig and Makefile files |
| `0017-asoc-tlv320adcx140-clock-provider-mclk-and-rate.patch` | Implement `set_sysclk()` (`MST_CFG0` MCLK select) and clock-provider `MST_CFG0`/`MST_CFG1` rate/BCLK-ratio setup in mainline `tlv320adcx140` |
| `0018-asoc-tlv320adcx140-adc5120-and-tdm-slot-mask.patch` | Add `ti,tlv320adc5120` compatible, 16/32 kHz rates, and arbitrary `tx_mask` TDM slot assignment in `tlv320adcx140` |
| `0019-pwm-mediatek-add-mt8519-support.patch` | Add `mediatek,mt8519-pwm` (7 channels, v2 register offsets) to `pwm-mediatek` |
| `0020-asoc-tas5805m-optional-pdn-pvdd-and-mono-mini.patch` | Support optional `pvdd-supply`/`pdn-gpios` and built-in `ti,mono-mini` PBTL bypass init + digital volume in `tas5805m` |
| `0021-wifi-mt76-mt7615-mt7663-gen4m-csi.patch` | Auto-detect MT7663 gen4m (`7663mp*`) N9 firmware (`sta_update_ops`, V3 WTBL=32, `MT_DMA_RCFR0`, direct WTBL `DW3` `SPE_IDX=24` + `DW5` SGI for native 1×1 WF1 hardware auto-rate, decline RX/TX A-MPDU, stop/re-arm CSI across channel switches) and expose `/dev/mt76_csi` 256-frame ring buffer (1072 B parsed I/Q frames, `ktime_get_ns()`, `read()`/`poll()`/`write()` control, promiscuous multi-TA mesh option) |
