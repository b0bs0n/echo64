/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Mediatek 8519 audio driver common definitions
 *
 * Copyright (c) 2021 MediaTek Inc.
 * Author: Jia Zeng <jia.zeng@mediatek.com>
 *
 */

#ifndef _MT8519_AFE_COMMON_H_
#define _MT8519_AFE_COMMON_H_

#include <linux/atomic.h>
#include <linux/clk.h>
#include <linux/mutex.h>
#include <linux/regmap.h>
#include <linux/spinlock.h>
#include <sound/asound.h>
#include <sound/memalloc.h>
#include "../common/mtk-base-afe.h"

enum {
	MT8519_AFE_MEMIF_DLM,
	MT8519_AFE_MEMIF_DL2,
	MT8519_AFE_MEMIF_DL3,
	MT8519_AFE_MEMIF_DL6,
	MT8519_AFE_MEMIF_UL1,
	MT8519_AFE_MEMIF_UL2,
	MT8519_AFE_MEMIF_UL3,
	MT8519_AFE_MEMIF_UL4,
	MT8519_AFE_MEMIF_UL5,
	MT8519_AFE_MEMIF_UL8,
	MT8519_AFE_MEMIF_UL9,
	MT8519_AFE_MEMIF_UL10,
	MT8519_AFE_MEMIF_NUM,
	MT8519_AFE_BACKEND_BASE = MT8519_AFE_MEMIF_NUM,
	MT8519_AFE_IO_ETDM1_IN = MT8519_AFE_BACKEND_BASE,
	MT8519_AFE_IO_ETDM2_OUT,
	MT8519_AFE_IO_ETDM2_IN,
	MT8519_AFE_IO_PCM1,
	MT8519_AFE_IO_VIRTUAL_DL_SRC,
	MT8519_AFE_IO_DMIC,
	MT8519_AFE_IO_INT_ADDA,
	MT8519_AFE_IO_GASRC0,
	MT8519_AFE_IO_GASRC1,
	MT8519_AFE_IO_GASRC2,
	MT8519_AFE_IO_GASRC3,
	MT8519_AFE_IO_SPDIF_IN,
	MT8519_AFE_IO_MULTI_IN,
	MT8519_AFE_IO_VIRTUAL_GASRC2,
	MT8519_AFE_BACKEND_END,
	MT8519_AFE_BACKEND_NUM = (MT8519_AFE_BACKEND_END -
				  MT8519_AFE_BACKEND_BASE),
};

enum {
	MT8519_AFE_IRQ1, /* SPDIF OUT */
	MT8519_AFE_IRQ2, /* SPDIF IN DETECT */
	MT8519_AFE_IRQ3, /* SPDIF IN DATA */
	MT8519_AFE_IRQ4, /* TSF DLM */
	MT8519_AFE_IRQ5, /* TSF DL2 */
	MT8519_AFE_IRQ6, /* TSF DL3 */
	MT8519_AFE_IRQ7, /* TSF TDMOUT */
	MT8519_AFE_IRQ8, /* TSF ACC1 */
	MT8519_AFE_IRQ9, /* TSF ACC2 */
	MT8519_AFE_IRQ10,
	MT8519_AFE_IRQ11,
	MT8519_AFE_IRQ12,
	MT8519_AFE_IRQ13,
	MT8519_AFE_IRQ14,
	MT8519_AFE_IRQ15,
	MT8519_AFE_IRQ16,
	MT8519_AFE_IRQ17,
	MT8519_AFE_IRQ18,
	MT8519_AFE_IRQ19,
	MT8519_AFE_IRQ20,
	MT8519_AFE_IRQ21,
	MT8519_AFE_IRQ22,
	MT8519_AFE_IRQ23,
	MT8519_AFE_IRQ24,
	MT8519_AFE_IRQ25,
	MT8519_AFE_IRQ_NUM,
};

enum {
	MT8519_TOP_CG_AFE,
	MT8519_TOP_CG_APLL,
	MT8519_TOP_CG_APLL2,
	MT8519_TOP_CG_DAC,
	MT8519_TOP_CG_DAC_PREDIS,
	MT8519_TOP_CG_ADC,
	MT8519_TOP_CG_TML,
	MT8519_TOP_CG_UPLINK_TML,
	MT8519_TOP_CG_APLL_TUNER,
	MT8519_TOP_CG_APLL2_TUNER,
	MT8519_TOP_CG_SPIDFIN_TUNER_APLL,
	MT8519_TOP_CG_A1SYS_HOPPING,
	MT8519_TOP_CG_I2S_IN,
	MT8519_TOP_CG_TDM_IN,
	MT8519_TOP_CG_I2S_OUT,
	MT8519_TOP_CG_ASRC11,
	MT8519_TOP_CG_ASRC12,
	MT8519_TOP_CG_A1SYS,
	MT8519_TOP_CG_A2SYS,
	MT8519_TOP_CG_DL_ASRC,
	MT8519_TOP_CG_AFE_CONN,
	MT8519_TOP_CG_PCMIF,
	MT8519_TOP_CG_GASRC0,
	MT8519_TOP_CG_GASRC1,
	MT8519_TOP_CG_GASRC2,
	MT8519_TOP_CG_GASRC3,
	MT8519_TOP_CG_DMIC0,
	MT8519_TOP_CG_DMIC1,
	MT8519_TOP_CG_DMIC2,
	MT8519_TOP_CG_DMIC3,
	MT8519_TOP_CG_A1SYS_TIMING,
	MT8519_TOP_CG_A2SYS_TIMING,
	MT8519_TOP_CG_26M_TIMING,
	MT8519_TOP_CG_LP_MODE,
	MT8519_TOP_CG_MULTI_IN,
	MT8519_TOP_CG_INTDIR,
	MT8519_TOP_CG_NUM
};

enum {
	MT8519_CLK_TOP_AUD_26M,
	MT8519_CLK_TOP_AUD_BUS,
	MT8519_CLK_FA1SYS,
	MT8519_CLK_FA2SYS,
	MT8519_CLK_FAPLL1,
	MT8519_CLK_FAPLL2,
	MT8519_CLK_AUD1,
	MT8519_CLK_AUD2,
	MT8519_CLK_FASM_L,
	MT8519_CLK_FASM_M,
	MT8519_CLK_FASM_H,
	MT8519_CLK_SPDIF_IN,
	MT8519_CLK_I2SIN_M_SEL,
	MT8519_CLK_TDMIN_M_SEL,
	MT8519_CLK_I2SOUT_M_SEL,
	MT8519_CLK_APLL12_DIV0,
	MT8519_CLK_APLL12_DIV1,
	MT8519_CLK_APLL12_DIV2,
	MT8519_CLK_I2SIN_MCK,
	MT8519_CLK_TDMIN_MCK,
	MT8519_CLK_I2SOUT_MCK,
	MT8519_CLK_CLK26M,
	MT8519_CLK_AUD_SYSPLL1_D4,
	MT8519_CLK_AUD_UNIVPLL_D6,
	MT8519_CLK_NUM
};

enum {
	MT8519_AFE_APLL1 = 0,
	MT8519_AFE_APLL2,
	MT8519_AFE_APLL_NUM,
};

enum {
	MT8519_ETDM1 = 0,
	MT8519_ETDM2,
	MT8519_ETDM_SETS,
};

enum {
	MT8519_ETDM_DATA_ONE_PIN = 0,
	MT8519_ETDM_DATA_MULTI_PIN,
};

enum {
	MT8519_ETDM_SEPARATE_CLOCK = 0,
	MT8519_ETDM_SHARED_CLOCK,
};

enum {
	MT8519_ETDM_FORMAT_I2S = 0,
	MT8519_ETDM_FORMAT_LJ,
	MT8519_ETDM_FORMAT_RJ,
	MT8519_ETDM_FORMAT_EIAJ,
	MT8519_ETDM_FORMAT_DSPA,
	MT8519_ETDM_FORMAT_DSPB,
};

enum {
	MT8519_PCM_FORMAT_I2S = 0,
	MT8519_PCM_FORMAT_EIAJ,
	MT8519_PCM_FORMAT_PCMA,
	MT8519_PCM_FORMAT_PCMB,
};

enum {
	MT8519_MULTI_IN_FORMAT_I2S = 0,
	MT8519_MULTI_IN_FORMAT_LJ,
	MT8519_MULTI_IN_FORMAT_RJ,
};

enum {
	MT8519_FS_8K = 0,
	MT8519_FS_12K,
	MT8519_FS_16K,
	MT8519_FS_24K,
	MT8519_FS_32K,
	MT8519_FS_48K,
	MT8519_FS_96K,
	MT8519_FS_192K,
	MT8519_FS_384K,
	MT8519_FS_ETDMOUT1_1X_EN,
	MT8519_FS_ETDMOUT2_1X_EN,
	MT8519_FS_ETDMIN1_1X_EN = 12,
	MT8519_FS_ETDMIN2_1X_EN,
	MT8519_FS_EXT_PCM_1X_EN = 15,
	MT8519_FS_7P35K,
	MT8519_FS_11P025K,
	MT8519_FS_14P7K,
	MT8519_FS_22P05K,
	MT8519_FS_29P4K,
	MT8519_FS_44P1K,
	MT8519_FS_88P2K,
	MT8519_FS_176P4K,
	MT8519_FS_352P8K,
	MT8519_FS_ETDMIN1_NX_EN,
	MT8519_FS_ETDMIN2_NX_EN,
	MT8519_FS_AMIC_1X_EN_ASYNC = 28,
	MT8519_FS_DL_1X_EN = 30,
};

enum {
	SPDIF_IN_PORT_NONE = 0,
	SPDIF_IN_PORT_OPT,
	SPDIF_IN_PORT_COAXIAL,
	SPDIF_IN_PORT_ARC,
	SPDIF_IN_PORT_NUM
};

enum {
	SPDIF_IN_MUX_0 = 0,
	SPDIF_IN_MUX_1,
	SPDIF_IN_MUX_2,
};

enum {
	MT8519_ETDM_FORCE_ON_DEFAULT = 0,
	MT8519_ETDM_FORCE_ON_1ST_TRIGGER,
};

enum {
	MT8519_AFE_DEBUGFS_ETDM,
	MT8519_AFE_DEBUGFS_MEMIF,
	MT8519_AFE_DEBUGFS_IRQ,
	MT8519_AFE_DEBUGFS_CONN,
	MT8519_AFE_DEBUGFS_ADDA,
	MT8519_AFE_DEBUGFS_GASRC,
	MT8519_AFE_DEBUGFS_SPDIF,
	MT8519_AFE_DEBUGFS_DBG,
	MT8519_AFE_DEBUGFS_NUM,
};

enum {
	MT8519_AFE_IRQ_DIR_MCU = 0,
	MT8519_AFE_IRQ_DIR_DSP,
	MT8519_AFE_IRQ_DIR_BOTH,
};

struct mt8519_fe_dai_data {
	bool slave_mode;
	bool use_sram;
	unsigned int sram_phy_addr;
	void __iomem *sram_vir_addr;
	unsigned int sram_size;
	struct snd_dma_buffer sram_buf;
};

struct mt8519_be_dai_data {
	bool prepared[SNDRV_PCM_STREAM_LAST + 1];
	unsigned int prepared_rate[SNDRV_PCM_STREAM_LAST + 1];
	int apll_enabled[SNDRV_PCM_STREAM_LAST + 1];
	unsigned int fmt_mode;
};

struct mt8519_etdm_data {
	int occupied[SNDRV_PCM_STREAM_LAST + 1];
	int active[SNDRV_PCM_STREAM_LAST + 1];
	bool slave_mode[SNDRV_PCM_STREAM_LAST + 1];
	bool lrck_inv[SNDRV_PCM_STREAM_LAST + 1];
	bool bck_inv[SNDRV_PCM_STREAM_LAST + 1];
	bool enable_interlink[SNDRV_PCM_STREAM_LAST + 1];
	unsigned int lrck_width[SNDRV_PCM_STREAM_LAST + 1];
	unsigned int data_mode[SNDRV_PCM_STREAM_LAST + 1];
	unsigned int format[SNDRV_PCM_STREAM_LAST + 1];
	unsigned int mclk_freq[SNDRV_PCM_STREAM_LAST + 1];
	unsigned int clock_mode;
	bool force_on[SNDRV_PCM_STREAM_LAST + 1];
	bool force_on_status[SNDRV_PCM_STREAM_LAST + 1];
	unsigned int force_on_policy[SNDRV_PCM_STREAM_LAST + 1];
	unsigned int force_rate[SNDRV_PCM_STREAM_LAST + 1];
	unsigned int force_channels[SNDRV_PCM_STREAM_LAST + 1];
	unsigned int force_bit_width[SNDRV_PCM_STREAM_LAST + 1];
};

struct mt8519_pcm_intf_data {
	bool slave_mode;
	bool lrck_inv;
	bool bck_inv;
	unsigned int format;
};

struct mt8519_multi_in_data {
	bool lrck_inv;
	bool bck_inv;
	unsigned int format;
	unsigned int period_update_bytes;
	unsigned int notify_irq_count;
	unsigned int current_irq_count;
};

struct mt8519_spdif_in_data {
	unsigned int port;
	unsigned int rate;
	unsigned int ch_status[6];
	unsigned int ports_mux[SPDIF_IN_PORT_NUM];
};

struct mt8519_etdm_ctrl_reg {
	unsigned int con0;
	unsigned int con1;
	unsigned int con2;
	unsigned int con3;
	unsigned int con4;
};

struct mt8519_control_data {
	bool bypass_cm0;
	bool bypass_cm1;
	unsigned int cm1_start_ch;
	bool spdif_output_iec61937;
};

#define DMIC_MAX_CH (8)

enum {
	DMIC_3M25M = 0,
	DMIC_1P625M = 1,
	DMIC_812P5K = 2,
	DMIC_406P25K = 3
};

struct mt8519_dmic_data {
	bool two_wire_mode;
	unsigned int clk_phase_sel_ch1;
	unsigned int clk_phase_sel_ch2;
	unsigned int dmic_src_sel[DMIC_MAX_CH];
	bool iir_on;
	unsigned int setup_time_us;
	unsigned int ul_mode;
};

enum {
	MT8519_GASRC0 = 0,
	MT8519_GASRC1,
	MT8519_GASRC2,
	MT8519_GASRC3,
	MT8519_GASRC_NUM,
};

struct mt8519_gasrc_ctrl_reg {
	unsigned int con0;
	unsigned int con1;
	unsigned int con2;
	unsigned int con3;
	unsigned int con4;
	unsigned int con6;
	unsigned int con7;
	unsigned int con10;
	unsigned int con11;
	unsigned int con13;
	unsigned int con14;
};

struct mt8519_gasrc_data {
	unsigned int input_mux;
	unsigned int output_mux;
	unsigned int fix_input_rate;
	unsigned int fix_output_rate;
	bool cali_tx;
	bool cali_rx;
	bool one_heart;
	bool iir_on;
	bool duplex;
	bool op_freq_45m;
	unsigned int cali_cycles;
	bool re_enable[SNDRV_PCM_STREAM_LAST + 1];
	atomic_t ref_cnt;
};

enum mt8519_afe_gasrc_mux {
	MUX_GASRC_8CH = 0,
	MUX_GASRC_6CH,
	MUX_GASRC_4CH,
	MUX_GASRC_2CH,
};

struct mt8519_afe_gasrc_mux_map {
	int gasrc_id;
	int idx;
	int mux;
};

enum mt8519_afe_gasrc_lrck_sel_src {
	MT8519_AFE_GASRC_LRCK_SEL_ETDM_IN2 = 0,
	MT8519_AFE_GASRC_LRCK_SEL_ETDM_IN1,
	MT8519_AFE_GASRC_LRCK_SEL_ETDM_OUT2,
	MT8519_AFE_GASRC_LRCK_SEL_ETDM_OUT1,
	MT8519_AFE_GASRC_LRCK_SEL_PCM_IF,
	MT8519_AFE_GASRC_LRCK_SEL_UL_VIRTUAL,
};

struct mt8519_afe_private {
	struct clk *clocks[MT8519_CLK_NUM];
	struct mt8519_fe_dai_data fe_data[MT8519_AFE_MEMIF_NUM];
	struct mt8519_be_dai_data be_data[MT8519_AFE_BACKEND_NUM];
	struct mt8519_etdm_data etdm_data[MT8519_ETDM_SETS];
	struct mt8519_pcm_intf_data pcm_intf_data;
	struct mt8519_multi_in_data multi_in_data;
	struct mt8519_spdif_in_data spdif_in_data;
	struct mt8519_control_data ctrl_data;
	struct mt8519_dmic_data dmic_data;
	struct mt8519_gasrc_data gasrc_data[MT8519_GASRC_NUM];
	int afe_on_ref_cnt;
	int top_cg_ref_cnt[MT8519_TOP_CG_NUM];
	void __iomem *afe_sram_vir_addr;
	u32 afe_sram_phy_addr;
	u32 afe_sram_size;
	bool use_bypass_afe_pinmux;
	/* locks */
	spinlock_t afe_ctrl_lock;
	struct mutex afe_clk_mutex;
	struct regmap *topckgen;
	struct regmap *scpsys;
	int block_dpidle_ref_cnt;
	struct mutex block_dpidle_mutex;
#ifdef CONFIG_DEBUG_FS
	struct dentry *debugfs_dentry[MT8519_AFE_DEBUGFS_NUM];
#endif
	int apll_tuner_ref_cnt[MT8519_AFE_APLL_NUM];
};

bool mt8519_afe_rate_supported(unsigned int rate, unsigned int id);
bool mt8519_afe_channel_supported(unsigned int channel, unsigned int id);

#endif
