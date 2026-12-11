// SPDX-License-Identifier: GPL-2.0
/*
 * Mediatek 8519 ALSA SoC AFE platform driver
 *
 * Copyright (c) 2021 MediaTek Inc.
 * Author: Jia Zeng <jia.zeng@mediatek.com>
 */

#include <linux/atomic.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/uio.h>
#include <sound/soc.h>
#include <sound/pcm_params.h>
#include "mt8519-afe-common.h"
#include "mt8519-afe-utils.h"
#include "mt8519-reg.h"
#include "../common/mtk-base-afe.h"
#include "../common/mtk-afe-platform-driver.h"
#include "../common/mtk-afe-fe-dai.h"

#define MT8519_ETDM1_IN_MCLK_MULTIPLIER 256
#define MT8519_ETDM2_OUT_MCLK_MULTIPLIER 256
#define MT8519_ETDM2_IN_MCLK_MULTIPLIER 256
#define MT8519_ETDM_NORMAL_MAX_BCK_RATE 24576000

#define AFE_BASE_END_OFFSET 8
#define MT8519_MEMIF_BUFFER_ALIGN 64

#define PCM_STREAM_STR(x) \
	(((x) == SNDRV_PCM_STREAM_CAPTURE) ? "capture" : "playback")

static const unsigned int mt8519_afe_backup_list[] = {
	AUDIO_TOP_CON0,
	AUDIO_TOP_CON1,
	AUDIO_TOP_CON2,
	AUDIO_TOP_CON3,
	AUDIO_TOP_CON4,
	AUDIO_TOP_CON5,
	ASYS_TOP_CON,
	AFE_DAC_CON0,
	PWR2_TOP_CON0,
	AFE_CONN0,
	AFE_CONN1,
	AFE_CONN2,
	AFE_CONN3,
	AFE_CONN4,
	AFE_CONN5,
	AFE_CONN6,
	AFE_CONN7,
	AFE_CONN8,
	AFE_CONN9,
	AFE_CONN10,
	AFE_CONN11,
	AFE_CONN12,
	AFE_CONN13,
	AFE_CONN14,
	AFE_CONN15,
	AFE_CONN16,
	AFE_CONN17,
	AFE_CONN18,
	AFE_CONN19,
	AFE_CONN20,
	AFE_CONN21,
	AFE_CONN26,
	AFE_CONN27,
	AFE_CONN28,
	AFE_CONN29,
	AFE_CONN30,
	AFE_CONN31,
	AFE_CONN32,
	AFE_CONN33,
	AFE_CONN34,
	AFE_CONN35,
	AFE_CONN36,
	AFE_CONN37,
	AFE_CONN38,
	AFE_CONN39,
	AFE_CONN40,
	AFE_CONN41,
	AFE_CONN42,
	AFE_CONN43,
	AFE_CONN44,
	AFE_CONN45,
	AFE_CONN46,
	AFE_CONN47,
	AFE_CONN48,
	AFE_CONN49,
	AFE_CONN53,
	AFE_CONN54,
	AFE_CONN55,
	AFE_CONN56,
	AFE_CONN57,
	AFE_CONN58,
	AFE_CONN59,
	AFE_CONN60,
	AFE_CONN61,
	AFE_CONN64,
	AFE_CONN0_1,
	AFE_CONN1_1,
	AFE_CONN2_1,
	AFE_CONN3_1,
	AFE_CONN4_1,
	AFE_CONN5_1,
	AFE_CONN6_1,
	AFE_CONN7_1,
	AFE_CONN8_1,
	AFE_CONN9_1,
	AFE_CONN10_1,
	AFE_CONN11_1,
	AFE_CONN12_1,
	AFE_CONN13_1,
	AFE_CONN14_1,
	AFE_CONN15_1,
	AFE_CONN16_1,
	AFE_CONN17_1,
	AFE_CONN18_1,
	AFE_CONN19_1,
	AFE_CONN20_1,
	AFE_CONN21_1,
	AFE_CONN22_1,
	AFE_CONN23_1,
	AFE_CONN24_1,
	AFE_CONN25_1,
	AFE_CONN26_1,
	AFE_CONN27_1,
	AFE_CONN28_1,
	AFE_CONN29_1,
	AFE_CONN30_1,
	AFE_CONN31_1,
	AFE_CONN32_1,
	AFE_CONN33_1,
	AFE_CONN34_1,
	AFE_CONN35_1,
	AFE_CONN36_1,
	AFE_CONN37_1,
	AFE_CONN38_1,
	AFE_CONN39_1,
	AFE_CONN40_1,
	AFE_CONN41_1,
	AFE_CONN42_1,
	AFE_CONN43_1,
	AFE_CONN44_1,
	AFE_CONN45_1,
	AFE_CONN46_1,
	AFE_CONN47_1,
	AFE_CONN48_1,
	AFE_CONN49_1,
	AFE_CONN_RS,
	AFE_CONN_RS_1,
	AFE_CONN_16BIT,
	AFE_CONN_24BIT,
	AFE_CONN_16BIT_1,
	AFE_CONN_24BIT_1,
	AFE_DL2_BASE,
	AFE_DL2_END,
	AFE_DL3_BASE,
	AFE_DL3_END,
	AFE_DL6_BASE,
	AFE_DL6_END,
	AFE_DL10_BASE,
	AFE_DL10_END,
	AFE_UL1_BASE,
	AFE_UL1_END,
	AFE_UL2_BASE,
	AFE_UL2_END,
	AFE_UL3_BASE,
	AFE_UL3_END,
	AFE_UL4_BASE,
	AFE_UL4_END,
	AFE_UL5_BASE,
	AFE_UL5_END,
	AFE_UL8_BASE,
	AFE_UL8_END,
	AFE_UL9_BASE,
	AFE_UL9_END,
	AFE_UL10_BASE,
	AFE_UL10_END,
	AFE_IRQ_MASK,
	ETDM_IN2_CON0,
};

static const struct snd_pcm_hardware mt8519_afe_hardware = {
	.info = (SNDRV_PCM_INFO_MMAP |
		 SNDRV_PCM_INFO_INTERLEAVED |
		 SNDRV_PCM_INFO_MMAP_VALID),
	.buffer_bytes_max = 256 * 1024,
	.period_bytes_min = 64,
	.period_bytes_max = 128 * 1024,
	.periods_min = 2,
	.periods_max = 256,
	.fifo_size = 0,
};

struct mt8519_afe_rate {
	unsigned int rate;
	unsigned int reg_val;
};

static const struct mt8519_afe_rate mt8519_afe_fs_rates[] = {
	{ .rate = 8000, .reg_val = MT8519_FS_8K },
	{ .rate = 12000, .reg_val = MT8519_FS_12K },
	{ .rate = 16000, .reg_val = MT8519_FS_16K },
	{ .rate = 24000, .reg_val = MT8519_FS_24K },
	{ .rate = 32000, .reg_val = MT8519_FS_32K },
	{ .rate = 48000, .reg_val = MT8519_FS_48K },
	{ .rate = 96000, .reg_val = MT8519_FS_96K },
	{ .rate = 192000, .reg_val = MT8519_FS_192K },
	{ .rate = 384000, .reg_val = MT8519_FS_384K },
	{ .rate = 7350, .reg_val = MT8519_FS_7P35K },
	{ .rate = 11025, .reg_val = MT8519_FS_11P025K },
	{ .rate = 14700, .reg_val = MT8519_FS_14P7K },
	{ .rate = 22050, .reg_val = MT8519_FS_22P05K },
	{ .rate = 29400, .reg_val = MT8519_FS_29P4K },
	{ .rate = 44100, .reg_val = MT8519_FS_44P1K },
	{ .rate = 88200, .reg_val = MT8519_FS_88P2K },
	{ .rate = 176400, .reg_val = MT8519_FS_176P4K },
	{ .rate = 352800, .reg_val = MT8519_FS_352P8K },
};

static int mt8519_afe_fs_timing(unsigned int rate)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(mt8519_afe_fs_rates); i++)
		if (mt8519_afe_fs_rates[i].rate == rate)
			return mt8519_afe_fs_rates[i].reg_val;

	return -EINVAL;
}

static int mt8519_afe_irq_direction_enable(struct mtk_base_afe *afe,
	int irq_id,
	int direction)
{
	struct mtk_base_afe_irq *irq;

	if (irq_id >= MT8519_AFE_IRQ_NUM)
		return -1;

	irq = &afe->irqs[irq_id];

	if (direction == MT8519_AFE_IRQ_DIR_MCU) {
		regmap_update_bits(afe->regmap, ASYS_IRQ_MASK,
		       (1 << irq->irq_data->irq_clr_shift),
		       0);
		regmap_update_bits(afe->regmap, AFE_IRQ_MASK,
		       (1 << irq->irq_data->irq_clr_shift),
		       (1 << irq->irq_data->irq_clr_shift));
	} else if (direction == MT8519_AFE_IRQ_DIR_DSP) {
		regmap_update_bits(afe->regmap, ASYS_IRQ_MASK,
		       (1 << irq->irq_data->irq_clr_shift),
		       (1 << irq->irq_data->irq_clr_shift));
		regmap_update_bits(afe->regmap, AFE_IRQ_MASK,
		       (1 << irq->irq_data->irq_clr_shift),
		       0);
	} else {
		regmap_update_bits(afe->regmap, ASYS_IRQ_MASK,
		       (1 << irq->irq_data->irq_clr_shift),
		       (1 << irq->irq_data->irq_clr_shift));
		regmap_update_bits(afe->regmap, AFE_IRQ_MASK,
		       (1 << irq->irq_data->irq_clr_shift),
		       (1 << irq->irq_data->irq_clr_shift));
	}
	return 0;
}


static bool is_ul3_in_direct_mode(struct mtk_base_afe *afe)
{
	unsigned int val = 0;

	regmap_read(afe->regmap, ETDM_COWORK_CON1, &val);

	if (val & ETDM_COWORK_CON1_TDM_IN2_BYPASS_INTERCONN)
		return true;
	else
		return false;
}

static void mt8519_afe_inc_etdm_occupy(struct mtk_base_afe *afe,
	unsigned int etdm_set, unsigned int stream)
{
	struct mt8519_afe_private *afe_priv = afe->platform_priv;
	struct mt8519_etdm_data *etdm_data = &afe_priv->etdm_data[etdm_set];
	unsigned long flags;

	spin_lock_irqsave(&afe_priv->afe_ctrl_lock, flags);

	etdm_data->occupied[stream]++;

	spin_unlock_irqrestore(&afe_priv->afe_ctrl_lock, flags);
}

static void mt8519_afe_dec_etdm_occupy(struct mtk_base_afe *afe,
	unsigned int etdm_set, unsigned int stream)
{
	struct mt8519_afe_private *afe_priv = afe->platform_priv;
	struct mt8519_etdm_data *etdm_data = &afe_priv->etdm_data[etdm_set];
	unsigned long flags;

	spin_lock_irqsave(&afe_priv->afe_ctrl_lock, flags);

	etdm_data->occupied[stream]--;
	if (etdm_data->occupied[stream] < 0)
		etdm_data->occupied[stream] = 0;

	spin_unlock_irqrestore(&afe_priv->afe_ctrl_lock, flags);
}

static unsigned int mt8519_afe_tdm_ch_fixup(unsigned int channels,
	unsigned int etdm_set)
{
	if ((channels > 8) && (!etdm_set))
		return 16;
	else if (channels > 4)
		return 8;
	else if (channels > 2)
		return 4;
	else
		return 2;
}

static const struct mt8519_etdm_ctrl_reg etdm_ctrl_reg[MT8519_ETDM_SETS][2] = {
	{
		{
			.con0 = -1,
			.con1 = -1,
			.con2 = -1,
			.con3 = -1,
			.con4 = -1,
		},
		{
			.con0 = ETDM_IN1_CON0,
			.con1 = ETDM_IN1_CON1,
			.con2 = ETDM_IN1_CON2,
			.con3 = ETDM_IN1_CON3,
			.con4 = ETDM_IN1_CON4,
		},
	},
	{
		{
			.con0 = ETDM_OUT2_CON0,
			.con1 = ETDM_OUT2_CON1,
			.con2 = ETDM_OUT2_CON2,
			.con3 = ETDM_OUT2_CON3,
			.con4 = ETDM_OUT2_CON4,
		},
		{
			.con0 = ETDM_IN2_CON0,
			.con1 = ETDM_IN2_CON1,
			.con2 = ETDM_IN2_CON2,
			.con3 = ETDM_IN2_CON3,
			.con4 = ETDM_IN2_CON4,
		},
	},
};

static void mt8519_afe_enable_etdm(struct mtk_base_afe *afe,
	unsigned int etdm_set, unsigned int stream)
{
	struct mt8519_afe_private *afe_priv = afe->platform_priv;
	struct mt8519_etdm_data *etdm_data =
		&afe_priv->etdm_data[etdm_set];
	unsigned int en_reg = etdm_ctrl_reg[etdm_set][stream].con0;
	unsigned long flags;
	bool need_update = false;

	dev_info(afe->dev, "%s, etdm_set %u active %d \n", __func__, etdm_set, etdm_data->active[stream]);

	spin_lock_irqsave(&afe_priv->afe_ctrl_lock, flags);

	etdm_data->active[stream]++;
	if (etdm_data->active[stream] == 1)
		need_update = true;

	spin_unlock_irqrestore(&afe_priv->afe_ctrl_lock, flags);

	if (need_update)
		regmap_update_bits(afe->regmap, en_reg, 0x1, 0x1);
}

static void mt8519_afe_disable_etdm(struct mtk_base_afe *afe,
	unsigned int etdm_set, unsigned int stream)
{
	struct mt8519_afe_private *afe_priv = afe->platform_priv;
	struct mt8519_etdm_data *etdm_data =
		&afe_priv->etdm_data[etdm_set];
	bool slave_mode = etdm_data->slave_mode[stream];
	unsigned int reg;
	unsigned long flags;
	bool need_update = false;

	dev_info(afe->dev, "%s, etdm_set %u active %d\n", __func__, etdm_set, etdm_data->active[stream]);

	spin_lock_irqsave(&afe_priv->afe_ctrl_lock, flags);

	etdm_data->active[stream]--;
	if (etdm_data->active[stream] == 0)
		need_update = true;
	else if (etdm_data->active[stream] < 0)
		etdm_data->active[stream] = 0;

	spin_unlock_irqrestore(&afe_priv->afe_ctrl_lock, flags);

	if (need_update) {
		reg = etdm_ctrl_reg[etdm_set][stream].con0;
		regmap_update_bits(afe->regmap, reg, 0x1, 0x0);

		if (slave_mode) {
			reg = etdm_ctrl_reg[etdm_set][stream].con4;
			regmap_update_bits(afe->regmap, reg,
					   ETDM_CON4_ASYNC_RESET,
					   ETDM_CON4_ASYNC_RESET);
			regmap_update_bits(afe->regmap, reg,
					   ETDM_CON4_ASYNC_RESET,
					   0);
		}
	}
}

static bool mt8519_afe_is_etdm_low_power(struct mtk_base_afe *afe,
	unsigned int etdm_set, unsigned int stream)
{
	unsigned int lp_mode_reg = etdm_ctrl_reg[etdm_set][stream].con0;
	unsigned int val;
	bool lp_mode;

	regmap_read(afe->regmap, lp_mode_reg, &val);

	lp_mode = (ETDM_CON0_LOW_POWER_MODE&val)?true:false;

	return lp_mode;
}

static bool mt8519_afe_is_int_1x_en_low_power(struct mtk_base_afe *afe)
{
	unsigned int val;
	bool lp_mode;

	regmap_read(afe->regmap, ASYS_TOP_CON, &val);

	lp_mode = (ASYS_TCON_LP_MODE_ON&val)?true:false;

	return lp_mode;
}

static int mt8519_afe_configure_etdm_out(struct mtk_base_afe *afe,
	unsigned int etdm_set, unsigned int rate,
	unsigned int channels, unsigned int bit_width)
{
	struct mt8519_afe_private *afe_priv = afe->platform_priv;
	struct mt8519_etdm_data *etdm_data =
		&afe_priv->etdm_data[etdm_set];
	unsigned int tdm_channels;
	unsigned int stream = SNDRV_PCM_STREAM_PLAYBACK;
	unsigned int clk_mode = etdm_data->clock_mode;
	unsigned int data_mode = etdm_data->data_mode[stream];
	unsigned int lrck_width = etdm_data->lrck_width[stream];
	bool slave_mode = etdm_data->slave_mode[stream];
	bool lrck_inv = etdm_data->lrck_inv[stream];
	bool bck_inv = etdm_data->bck_inv[stream];
	unsigned int fmt = etdm_data->format[stream];
	unsigned int ctrl_reg;
	unsigned int ctrl_mask;
	unsigned int val = 0;
	unsigned int bck;

	dev_info(afe->dev, "%s#%u rate:%u ch:%u bits:%u slave:%d data:%u\n",
		__func__, etdm_set + 1, rate, channels, bit_width,
		slave_mode, data_mode);

	tdm_channels = (data_mode == MT8519_ETDM_DATA_ONE_PIN) ?
		mt8519_afe_tdm_ch_fixup(channels, etdm_set) : 2;

	bck = rate * tdm_channels * bit_width;

	val |= ETDM_CON0_BIT_LEN(bit_width);
	val |= ETDM_CON0_WORD_LEN(bit_width);
	val |= ETDM_CON0_FORMAT(fmt);
	val |= ETDM_CON0_CH_NUM(tdm_channels);

	if (clk_mode == MT8519_ETDM_SHARED_CLOCK)
		val |= ETDM_CON0_SYNC_MODE;

	if (slave_mode) {
		val |= ETDM_CON0_SLAVE_MODE;
		if (lrck_inv)
			val |= ETDM_CON0_SLAVE_LRCK_INV;
		if (bck_inv)
			val |= ETDM_CON0_SLAVE_BCK_INV;
	} else {
		if (lrck_inv)
			val |= ETDM_CON0_MASTER_LRCK_INV;
		if (bck_inv)
			val |= ETDM_CON0_MASTER_BCK_INV;
	}

	ctrl_reg = etdm_ctrl_reg[etdm_set][stream].con0;
	ctrl_mask = ETDM_OUT_CON0_CTRL_MASK;
	regmap_update_bits(afe->regmap, ctrl_reg, ctrl_mask, val);

	val = 0;

	val |= ETDM_CON1_LRCK_MANUAL_MODE;

	if (!slave_mode) {
		val |= ETDM_CON1_MCLK_OUTPUT;

		if (bck > MT8519_ETDM_NORMAL_MAX_BCK_RATE)
			val |= ETDM_CON1_BCK_FROM_DIVIDER;
	}

	if (lrck_width > 0)
		val |= ETDM_OUT_CON1_LRCK_WIDTH(lrck_width);
	else
		val |= ETDM_OUT_CON1_LRCK_WIDTH(bit_width);

	ctrl_reg = etdm_ctrl_reg[etdm_set][stream].con1;
	ctrl_mask = ETDM_OUT_CON1_CTRL_MASK;
	regmap_update_bits(afe->regmap, ctrl_reg, ctrl_mask, val);

	val = ETDM_OUT_CON4_FS(mt8519_afe_fs_timing(rate));
	ctrl_mask = ETDM_OUT_CON4_CTRL_MASK;

	if (etdm_set == MT8519_ETDM2) {
		if (slave_mode)
			val |= ETDM_OUT_CON4_CONN_FS(MT8519_FS_ETDMOUT2_1X_EN);
		else
			val |= ETDM_OUT_CON4_CONN_FS(
				mt8519_afe_fs_timing(rate));
		ctrl_mask |= ETDM_OUT_CON4_INTERCONN_EN_SEL_MASK;
	}

	ctrl_reg = etdm_ctrl_reg[etdm_set][stream].con4;
	regmap_update_bits(afe->regmap, ctrl_reg, ctrl_mask, val);

	return 0;
}

static int mt8519_afe_configure_etdm_in(struct mtk_base_afe *afe,
	unsigned int etdm_set, unsigned int rate,
	unsigned int channels, unsigned int bit_width)
{
	struct mt8519_afe_private *afe_priv = afe->platform_priv;
	struct mt8519_etdm_data *etdm_data =
		&afe_priv->etdm_data[etdm_set];
	unsigned int tdm_channels;
	unsigned int stream = SNDRV_PCM_STREAM_CAPTURE;
	unsigned int data_mode = etdm_data->data_mode[stream];
	unsigned int lrck_width = etdm_data->lrck_width[stream];
	bool slave_mode = etdm_data->slave_mode[stream];
	bool lrck_inv = etdm_data->lrck_inv[stream];
	bool bck_inv = etdm_data->bck_inv[stream];
	unsigned int fmt = etdm_data->format[stream];
	unsigned int ctrl_reg;
	unsigned int ctrl_mask;
	unsigned int val = 0;
	unsigned int bck;

	dev_info(afe->dev, "%s#%u rate:%u ch:%u bits:%u slave:%d data:%u\n",
		__func__, etdm_set + 1, rate, channels, bit_width,
		slave_mode, data_mode);

	tdm_channels = (data_mode == MT8519_ETDM_DATA_ONE_PIN) ?
		mt8519_afe_tdm_ch_fixup(channels, etdm_set) : 2;

	val |= ETDM_CON0_BIT_LEN(bit_width);
	val |= ETDM_CON0_WORD_LEN(bit_width);
	val |= ETDM_CON0_FORMAT(fmt);
	val |= ETDM_CON0_CH_NUM(tdm_channels);

	bck = rate * tdm_channels * bit_width;

	if (slave_mode) {
		val |= ETDM_CON0_SLAVE_MODE;
		if (lrck_inv)
			val |= ETDM_CON0_SLAVE_LRCK_INV;
		if (bck_inv)
			val |= ETDM_CON0_SLAVE_BCK_INV;
	} else {
		if (lrck_inv)
			val |= ETDM_CON0_MASTER_LRCK_INV;
		if (bck_inv)
			val |= ETDM_CON0_MASTER_BCK_INV;
	}

	ctrl_reg = etdm_ctrl_reg[etdm_set][stream].con0;
	ctrl_mask = ETDM_IN_CON0_CTRL_MASK;
	regmap_update_bits(afe->regmap, ctrl_reg, ctrl_mask, val);

	val = 0;

	val |= ETDM_CON1_LRCK_MANUAL_MODE;

	val |= ETDM_CON1_MCLK_OUTPUT;

	if (bck > MT8519_ETDM_NORMAL_MAX_BCK_RATE)
		val |= ETDM_CON1_BCK_FROM_DIVIDER;

	if (lrck_width > 0)
		val |= ETDM_IN_CON1_LRCK_WIDTH(lrck_width);
	else
		val |= ETDM_IN_CON1_LRCK_WIDTH(bit_width);

	ctrl_reg = etdm_ctrl_reg[etdm_set][stream].con1;
	ctrl_mask = ETDM_IN_CON1_CTRL_MASK;

	val |= ETDM_IN_CON1_LRCK_RESET_MASK;
	regmap_update_bits(afe->regmap, ctrl_reg, ctrl_mask, val);

	val = ETDM_IN_CON3_FS(mt8519_afe_fs_timing(rate));

	ctrl_reg = etdm_ctrl_reg[etdm_set][stream].con3;
	ctrl_mask = ETDM_IN_CON3_CTRL_MASK;
	regmap_update_bits(afe->regmap, ctrl_reg, ctrl_mask, val);

	if (slave_mode) {
		if (etdm_set == MT8519_ETDM1)
			val = ETDM_IN_CON4_CONN_FS(MT8519_FS_ETDMIN1_1X_EN);
		else
			val = ETDM_IN_CON4_CONN_FS(MT8519_FS_ETDMIN2_1X_EN);
	} else
		val = ETDM_IN_CON4_CONN_FS(
			mt8519_afe_fs_timing(rate));

	ctrl_mask = ETDM_IN_CON4_CTRL_MASK;

	ctrl_reg = etdm_ctrl_reg[etdm_set][stream].con4;
	regmap_update_bits(afe->regmap, ctrl_reg, ctrl_mask, val);

	val = 0;
	if (data_mode == MT8519_ETDM_DATA_MULTI_PIN) {
		val |= ETDM_IN_CON2_MULTI_IP_2CH_MODE |
		       ETDM_IN_CON2_MULTI_IP_ONE_DATA |
		       ETDM_IN_CON2_MULTI_IP_CH(tdm_channels);
	}

	val |= ETDM_IN_CON2_UPDATE_POINT_AUTO_DIS |
	       ETDM_IN_CON2_UPDATE_POINT(1);

	ctrl_reg = etdm_ctrl_reg[etdm_set][stream].con2;
	ctrl_mask = ETDM_IN_CON2_CTRL_MASK;
	regmap_update_bits(afe->regmap, ctrl_reg, ctrl_mask, val);

	return 0;
}

static void mt8519_afe_etdm1_in_force_on(struct mtk_base_afe *afe)
{
	struct mt8519_afe_private *priv = afe->platform_priv;
	struct mt8519_etdm_data *etdm1 = &priv->etdm_data[MT8519_ETDM1];
	unsigned int mclk, rate;
	bool need_tuner = false;
	bool slave_mode = false;

	mclk = etdm1->mclk_freq[SNDRV_PCM_STREAM_CAPTURE];
	rate = etdm1->force_rate[SNDRV_PCM_STREAM_CAPTURE];
	slave_mode = etdm1->slave_mode[SNDRV_PCM_STREAM_CAPTURE];

	if (rate % 8000)
		mt8519_afe_enable_clk(afe, priv->clocks[MT8519_CLK_FA2SYS]);

	if (mclk == 0)
		mclk = MT8519_ETDM1_IN_MCLK_MULTIPLIER * rate;

	mt8519_afe_enable_clk(afe, priv->clocks[MT8519_CLK_TDMIN_MCK]);
	mt8519_afe_enable_top_cg(afe, MT8519_TOP_CG_TDM_IN);

	mt8519_afe_configure_etdm_in(afe,
		MT8519_ETDM1,
		rate,
		etdm1->force_channels[SNDRV_PCM_STREAM_CAPTURE],
		etdm1->force_bit_width[SNDRV_PCM_STREAM_CAPTURE]);

	need_tuner = (mt8519_afe_is_int_1x_en_low_power(afe)
		  && !mt8519_afe_is_etdm_low_power(afe, MT8519_ETDM1,
				SNDRV_PCM_STREAM_CAPTURE))
		 || (!mt8519_afe_is_int_1x_en_low_power(afe)
		   && mt8519_afe_is_etdm_low_power(afe, MT8519_ETDM1,
				SNDRV_PCM_STREAM_CAPTURE));

	if (need_tuner) {
		if (rate % 8000) {
			mt8519_afe_enable_apll_associated_cfg(afe,
				MT8519_AFE_APLL1);
		} else {
			mt8519_afe_enable_apll_associated_cfg(afe,
				MT8519_AFE_APLL2);
		}
	}

	mt8519_afe_set_clk_parent(afe,
		priv->clocks[MT8519_CLK_TDMIN_M_SEL],
		(rate % 8000) ? priv->clocks[MT8519_CLK_AUD1] :
		priv->clocks[MT8519_CLK_AUD2]);
	mt8519_afe_set_clk_rate(afe, priv->clocks[MT8519_CLK_APLL12_DIV1],
		mclk);

	if (!slave_mode)
		mt8519_afe_enable_etdm(afe, MT8519_ETDM1,
			SNDRV_PCM_STREAM_CAPTURE);

	etdm1->force_on_status[SNDRV_PCM_STREAM_CAPTURE] = true;
}

static void mt8519_afe_etdm2_out_force_on(struct mtk_base_afe *afe)
{
	struct mt8519_afe_private *priv = afe->platform_priv;
	struct mt8519_etdm_data *etdm2 = &priv->etdm_data[MT8519_ETDM2];
	unsigned int mclk, rate;
	bool need_tuner = false;
	bool slave_mode = false;

	mclk = etdm2->mclk_freq[SNDRV_PCM_STREAM_PLAYBACK];
	rate = etdm2->force_rate[SNDRV_PCM_STREAM_PLAYBACK];
	slave_mode = etdm2->slave_mode[SNDRV_PCM_STREAM_PLAYBACK];

	if (rate % 8000)
		mt8519_afe_enable_clk(afe, priv->clocks[MT8519_CLK_FA2SYS]);

	if (mclk == 0)
		mclk = MT8519_ETDM2_OUT_MCLK_MULTIPLIER * rate;

	mt8519_afe_enable_clk(afe, priv->clocks[MT8519_CLK_I2SOUT_MCK]);
	mt8519_afe_enable_top_cg(afe, MT8519_TOP_CG_I2S_OUT);

	mt8519_afe_configure_etdm_out(afe,
		MT8519_ETDM2,
		rate,
		etdm2->force_channels[SNDRV_PCM_STREAM_PLAYBACK],
		etdm2->force_bit_width[SNDRV_PCM_STREAM_PLAYBACK]);

	need_tuner = (mt8519_afe_is_int_1x_en_low_power(afe)
		  && !mt8519_afe_is_etdm_low_power(afe, MT8519_ETDM2,
				SNDRV_PCM_STREAM_PLAYBACK))
		 || (!mt8519_afe_is_int_1x_en_low_power(afe)
		   && mt8519_afe_is_etdm_low_power(afe, MT8519_ETDM2,
				SNDRV_PCM_STREAM_PLAYBACK));

	if (need_tuner) {
		if (rate % 8000) {
			mt8519_afe_enable_apll_associated_cfg(afe,
				MT8519_AFE_APLL1);
		} else {
			mt8519_afe_enable_apll_associated_cfg(afe,
				MT8519_AFE_APLL2);
		}
	}

	mt8519_afe_set_clk_parent(afe,
		priv->clocks[MT8519_CLK_I2SOUT_M_SEL],
		(rate % 8000) ?
		priv->clocks[MT8519_CLK_AUD1] :
		priv->clocks[MT8519_CLK_AUD2]);
	mt8519_afe_set_clk_rate(afe,
		priv->clocks[MT8519_CLK_APLL12_DIV2],
		mclk);

	if (!slave_mode)
		mt8519_afe_enable_etdm(afe, MT8519_ETDM2,
			SNDRV_PCM_STREAM_PLAYBACK);

	etdm2->force_on_status[SNDRV_PCM_STREAM_PLAYBACK] = true;
}

static void mt8519_afe_etdm2_in_force_on(struct mtk_base_afe *afe)
{
	struct mt8519_afe_private *priv = afe->platform_priv;
	struct mt8519_etdm_data *etdm2 = &priv->etdm_data[MT8519_ETDM2];
	unsigned int mclk, rate;
	bool need_tuner = false;
	bool slave_mode = false;

	mclk = etdm2->mclk_freq[SNDRV_PCM_STREAM_CAPTURE];
	rate = etdm2->force_rate[SNDRV_PCM_STREAM_CAPTURE];
	slave_mode = etdm2->slave_mode[SNDRV_PCM_STREAM_CAPTURE];

	if (rate % 8000)
		mt8519_afe_enable_clk(afe, priv->clocks[MT8519_CLK_FA2SYS]);

	if (mclk == 0)
		mclk = MT8519_ETDM2_IN_MCLK_MULTIPLIER * rate;

	mt8519_afe_enable_clk(afe, priv->clocks[MT8519_CLK_I2SIN_MCK]);
	mt8519_afe_enable_top_cg(afe, MT8519_TOP_CG_I2S_IN);

	mt8519_afe_configure_etdm_in(afe,
		MT8519_ETDM2,
		rate,
		etdm2->force_channels[SNDRV_PCM_STREAM_CAPTURE],
		etdm2->force_bit_width[SNDRV_PCM_STREAM_CAPTURE]);

	need_tuner = (mt8519_afe_is_int_1x_en_low_power(afe)
		  && !mt8519_afe_is_etdm_low_power(afe, MT8519_ETDM2,
			SNDRV_PCM_STREAM_CAPTURE))
		 || (!mt8519_afe_is_int_1x_en_low_power(afe)
		   && mt8519_afe_is_etdm_low_power(afe, MT8519_ETDM2,
			SNDRV_PCM_STREAM_CAPTURE));

	if (need_tuner) {
		if (rate % 8000) {
			mt8519_afe_enable_apll_associated_cfg(afe,
				MT8519_AFE_APLL1);
		} else {
			mt8519_afe_enable_apll_associated_cfg(afe,
				MT8519_AFE_APLL2);
		}
	}

	mt8519_afe_set_clk_parent(afe,
		priv->clocks[MT8519_CLK_I2SIN_M_SEL],
		(rate % 8000) ?
		priv->clocks[MT8519_CLK_AUD1] :
		priv->clocks[MT8519_CLK_AUD2]);
	mt8519_afe_set_clk_rate(afe,
		priv->clocks[MT8519_CLK_APLL12_DIV0],
		mclk);

	if (!slave_mode)
		mt8519_afe_enable_etdm(afe, MT8519_ETDM2,
			SNDRV_PCM_STREAM_CAPTURE);

	etdm2->force_on_status[SNDRV_PCM_STREAM_CAPTURE] = true;
}

static int mt8519_afe_prepare_etdm_out(struct mtk_base_afe *afe,
	struct snd_pcm_substream *substream,
	struct snd_soc_dai *dai,
	unsigned int etdm_set)
{
	struct mt8519_afe_private *afe_priv = afe->platform_priv;
	struct mt8519_etdm_data *etdm_data =
		&afe_priv->etdm_data[etdm_set];
	unsigned int rate = dai->symmetric_rate;
	unsigned int channels = dai->symmetric_channels;
	unsigned int bit_width = dai->symmetric_sample_bits;
	unsigned int stream = SNDRV_PCM_STREAM_PLAYBACK;

	dev_info(dai->dev, "%s#%u rate:%u ch:%u bits:%u slave:%d data:%u\n",
		__func__, etdm_set + 1, rate, channels, bit_width,
		etdm_data->slave_mode[stream],
		etdm_data->data_mode[stream]);

	mt8519_afe_configure_etdm_out(afe, etdm_set, rate,
		channels, bit_width);

	return 0;
}

static int mt8519_afe_prepare_etdm_in(struct mtk_base_afe *afe,
	struct snd_pcm_substream *substream,
	struct snd_soc_dai *dai,
	unsigned int etdm_set)
{
	struct mt8519_afe_private *afe_priv = afe->platform_priv;
	struct mt8519_etdm_data *etdm_data =
		&afe_priv->etdm_data[etdm_set];
	unsigned int rate = dai->symmetric_rate;
	unsigned int channels = dai->symmetric_channels;
	unsigned int bit_width = dai->symmetric_sample_bits;
	unsigned int stream = SNDRV_PCM_STREAM_CAPTURE;

	dev_info(dai->dev, "%s#%u rate:%u ch:%u bits:%u slave:%d data:%u\n",
		__func__, etdm_set + 1, rate, channels, bit_width,
		etdm_data->slave_mode[stream],
		etdm_data->data_mode[stream]);

	mt8519_afe_configure_etdm_in(afe, etdm_set, rate,
		channels, bit_width);

	return 0;
}

static int mt8519_afe_etdm1_startup(struct snd_pcm_substream *substream,
	struct snd_soc_dai *dai)
{
	struct mtk_base_afe *afe = snd_soc_dai_get_drvdata(dai);
	struct mt8519_afe_private *afe_priv = afe->platform_priv;
	struct mt8519_etdm_data *etdm_data =
		&afe_priv->etdm_data[MT8519_ETDM1];
	unsigned int clk_mode = etdm_data->clock_mode;
	unsigned int stream = substream->stream;

	dev_dbg(dai->dev, "%s stream %u clk_mode %u\n",
		__func__, stream, clk_mode);

	if (etdm_data->force_on[stream]) {
		bool force_apply_in_change =
			!etdm_data->force_on_status[SNDRV_PCM_STREAM_CAPTURE]
			&&
			(etdm_data->force_on_policy[SNDRV_PCM_STREAM_CAPTURE]
			 == MT8519_ETDM_FORCE_ON_1ST_TRIGGER);

		if (force_apply_in_change) {
			mt8519_afe_enable_main_clk(afe);

			if (force_apply_in_change)
				mt8519_afe_etdm1_in_force_on(afe);
		}

		return 0;
	}

	mt8519_afe_enable_main_clk(afe);

	if (stream == SNDRV_PCM_STREAM_PLAYBACK)
		dev_info(dai->dev, "%s stream %u is not supported!\n",
		__func__, stream);

	if (stream == SNDRV_PCM_STREAM_CAPTURE ||
	    clk_mode == MT8519_ETDM_SHARED_CLOCK) {
		mt8519_afe_enable_clk(afe,
			afe_priv->clocks[MT8519_CLK_TDMIN_MCK]);
		mt8519_afe_enable_top_cg(afe, MT8519_TOP_CG_TDM_IN);
	}

	return 0;
}

static void mt8519_afe_etdm1_shutdown(struct snd_pcm_substream *substream,
	struct snd_soc_dai *dai)
{
	struct mtk_base_afe *afe = snd_soc_dai_get_drvdata(dai);
	struct mt8519_afe_private *afe_priv = afe->platform_priv;
	struct mt8519_be_dai_data *be =
		&afe_priv->be_data[dai->id - MT8519_AFE_BACKEND_BASE];
	unsigned int etdm_set = MT8519_ETDM1;
	struct mt8519_etdm_data *etdm_data = &afe_priv->etdm_data[etdm_set];
	unsigned int clk_mode = etdm_data->clock_mode;
	unsigned int stream = substream->stream;
	bool reset_in_change = (stream == SNDRV_PCM_STREAM_CAPTURE) ||
		(clk_mode == MT8519_ETDM_SHARED_CLOCK);
	unsigned int rate = be->prepared_rate[stream] ?: substream->runtime->rate;
	bool need_tuner = false;
	bool slave_mode = etdm_data->slave_mode[stream];

	dev_dbg(dai->dev, "%s stream %u clk_mode %u\n",
		__func__, stream, clk_mode);

	if (reset_in_change) {
		if ((etdm_data->occupied[stream] == 1)
			&& !etdm_data->force_on[stream]) {
			need_tuner = (mt8519_afe_is_int_1x_en_low_power(afe)
				&& !mt8519_afe_is_etdm_low_power(afe, etdm_set,
					SNDRV_PCM_STREAM_CAPTURE))
				|| (!mt8519_afe_is_int_1x_en_low_power(afe)
				&& mt8519_afe_is_etdm_low_power(afe, etdm_set,
					SNDRV_PCM_STREAM_CAPTURE));

			if (need_tuner) {
				if (rate % 8000) {
					mt8519_afe_disable_apll_associated_cfg(
						afe, MT8519_AFE_APLL1);
				} else {
					mt8519_afe_disable_apll_associated_cfg(
						afe, MT8519_AFE_APLL2);
				}
			}
		}
		mt8519_afe_dec_etdm_occupy(afe, etdm_set,
			SNDRV_PCM_STREAM_CAPTURE);
	}

	if (etdm_data->force_on[stream] && !slave_mode)
		return;

	if (etdm_data->occupied[stream] == 0) {
		if (reset_in_change)
			mt8519_afe_disable_etdm(afe, etdm_set,
				SNDRV_PCM_STREAM_CAPTURE);
	}
	if (etdm_data->force_on[stream] && slave_mode)
		return;

	if (reset_in_change) {
		mt8519_afe_disable_top_cg(afe, MT8519_TOP_CG_TDM_IN);
		mt8519_afe_disable_clk(afe,
			afe_priv->clocks[MT8519_CLK_TDMIN_MCK]);
	}

	if (be->prepared[stream]) {
		be->prepared[stream] = false;
		be->prepared_rate[stream] = 0;
		if (rate % 8000)
			mt8519_afe_disable_clk(afe,
					afe_priv->clocks[MT8519_CLK_FA2SYS]);
	}

	mt8519_afe_disable_main_clk(afe);
}

static int mt8519_afe_etdm1_prepare(struct snd_pcm_substream *substream,
	struct snd_soc_dai *dai)
{
	struct mtk_base_afe *afe = snd_soc_dai_get_drvdata(dai);
	struct mt8519_afe_private *afe_priv = afe->platform_priv;
	struct mt8519_be_dai_data *be =
		&afe_priv->be_data[dai->id - MT8519_AFE_BACKEND_BASE];
	unsigned int etdm_set = MT8519_ETDM1;
	struct mt8519_etdm_data *etdm_data = &afe_priv->etdm_data[etdm_set];
	unsigned int clk_mode = etdm_data->clock_mode;
	unsigned int stream = substream->stream;
	bool apply_in_change = (stream == SNDRV_PCM_STREAM_CAPTURE) ||
		(clk_mode == MT8519_ETDM_SHARED_CLOCK);
	bool need_tuner = false;
	bool slave_mode = etdm_data->slave_mode[stream];
	unsigned int rate = dai->symmetric_rate;
	unsigned int mclk = afe_priv->etdm_data[etdm_set].mclk_freq[stream];
	int ret;

	dev_dbg(dai->dev, "%s stream %u clk_mode %u occupied %d\n",
		__func__, stream, clk_mode, etdm_data->occupied[stream]);

	if (etdm_data->occupied[stream] || be->prepared[stream]) {
		dev_info(afe->dev, "%s '%s' prepared %d, occupied %d\n",
			__func__, snd_pcm_stream_str(substream),
			be->prepared[stream], etdm_data->occupied[stream]);
		return 0;
	}

	if (apply_in_change)
		mt8519_afe_inc_etdm_occupy(afe, etdm_set,
			SNDRV_PCM_STREAM_CAPTURE);

	if (etdm_data->force_on[stream]) {
		if (apply_in_change && slave_mode)
			mt8519_afe_enable_etdm(afe, etdm_set,
				SNDRV_PCM_STREAM_CAPTURE);
		return 0;
	}

	if (apply_in_change) {
		ret = mt8519_afe_prepare_etdm_in(afe, substream, dai,
						 etdm_set);
		if (ret)
			return ret;
	}

	if (rate % 8000)
		mt8519_afe_enable_clk(afe, afe_priv->clocks[MT8519_CLK_FA2SYS]);

	if (apply_in_change) {
		if (mclk == 0)
			mclk = MT8519_ETDM1_IN_MCLK_MULTIPLIER * rate;

		need_tuner =
			(mt8519_afe_is_int_1x_en_low_power(afe)
			&& !mt8519_afe_is_etdm_low_power(afe, etdm_set,
				SNDRV_PCM_STREAM_CAPTURE))
			|| (!mt8519_afe_is_int_1x_en_low_power(afe)
			&& mt8519_afe_is_etdm_low_power(afe, etdm_set,
				SNDRV_PCM_STREAM_CAPTURE));

		if (need_tuner) {
			if (rate % 8000) {
				mt8519_afe_enable_apll_associated_cfg(afe,
					MT8519_AFE_APLL1);
			} else {
				mt8519_afe_enable_apll_associated_cfg(afe,
					MT8519_AFE_APLL2);
			}
		}

		mt8519_afe_set_clk_parent(afe,
			afe_priv->clocks[MT8519_CLK_TDMIN_M_SEL],
			(rate % 8000) ?
			afe_priv->clocks[MT8519_CLK_AUD1] :
			afe_priv->clocks[MT8519_CLK_AUD2]);
		mt8519_afe_set_clk_rate(afe,
			afe_priv->clocks[MT8519_CLK_APLL12_DIV1],
			mclk);
		mt8519_afe_enable_etdm(afe, etdm_set,
			SNDRV_PCM_STREAM_CAPTURE);
	}

	be->prepared[stream] = true;
	be->prepared_rate[stream] = rate;

	return 0;
}

static int mt8519_afe_etdm2_startup(struct snd_pcm_substream *substream,
	struct snd_soc_dai *dai)
{
	struct mtk_base_afe *afe = snd_soc_dai_get_drvdata(dai);
	struct mt8519_afe_private *afe_priv = afe->platform_priv;
	struct mt8519_etdm_data *etdm_data =
		&afe_priv->etdm_data[MT8519_ETDM2];
	unsigned int clk_mode = etdm_data->clock_mode;
	unsigned int stream = substream->stream;

	dev_info(dai->dev, "%s stream %u clk_mode %u occupied %d\n",
		__func__, stream, clk_mode, etdm_data->occupied[stream]);

	if (etdm_data->force_on[stream]) {
		bool force_apply_out_change =
			!etdm_data->force_on_status[SNDRV_PCM_STREAM_PLAYBACK]
			&&
			(etdm_data->force_on_policy[SNDRV_PCM_STREAM_PLAYBACK]
			 == MT8519_ETDM_FORCE_ON_1ST_TRIGGER);
		bool force_apply_in_change =
			!etdm_data->force_on_status[SNDRV_PCM_STREAM_CAPTURE]
			&&
			(etdm_data->force_on_policy[SNDRV_PCM_STREAM_CAPTURE]
			 == MT8519_ETDM_FORCE_ON_1ST_TRIGGER);

		if (force_apply_out_change || force_apply_in_change) {
			if (clk_mode == MT8519_ETDM_SHARED_CLOCK) {
				force_apply_out_change = true;
				force_apply_in_change = true;
			}

			mt8519_afe_enable_main_clk(afe);

			if (force_apply_out_change)
				mt8519_afe_etdm2_out_force_on(afe);

			if (force_apply_in_change)
				mt8519_afe_etdm2_in_force_on(afe);
		}

		return 0;
	}

	mt8519_afe_enable_main_clk(afe);

	if (stream == SNDRV_PCM_STREAM_PLAYBACK ||
	    clk_mode == MT8519_ETDM_SHARED_CLOCK) {
		mt8519_afe_enable_clk(afe,
			afe_priv->clocks[MT8519_CLK_I2SOUT_MCK]);
		mt8519_afe_enable_top_cg(afe, MT8519_TOP_CG_I2S_OUT);
	}

	if (stream == SNDRV_PCM_STREAM_CAPTURE ||
	    clk_mode == MT8519_ETDM_SHARED_CLOCK) {
		mt8519_afe_enable_clk(afe,
			afe_priv->clocks[MT8519_CLK_I2SIN_MCK]);
		mt8519_afe_enable_top_cg(afe, MT8519_TOP_CG_I2S_IN);
	}

	return 0;
}

static void mt8519_afe_etdm2_shutdown(struct snd_pcm_substream *substream,
				      struct snd_soc_dai *dai)
{
	struct mtk_base_afe *afe = snd_soc_dai_get_drvdata(dai);
	struct mt8519_afe_private *afe_priv = afe->platform_priv;
	struct mt8519_be_dai_data *be =
		&afe_priv->be_data[dai->id - MT8519_AFE_BACKEND_BASE];
	unsigned int etdm_set = MT8519_ETDM2;
	struct mt8519_etdm_data *etdm_data = &afe_priv->etdm_data[etdm_set];
	unsigned int clk_mode = etdm_data->clock_mode;
	unsigned int stream = substream->stream;
	bool reset_out_change = (stream == SNDRV_PCM_STREAM_PLAYBACK) ||
		(clk_mode == MT8519_ETDM_SHARED_CLOCK);
	bool reset_in_change = (stream == SNDRV_PCM_STREAM_CAPTURE) ||
		(clk_mode == MT8519_ETDM_SHARED_CLOCK);
	bool need_tuner = false;
	bool slave_mode = etdm_data->slave_mode[stream];
	unsigned int rate = be->prepared_rate[stream] ?: substream->runtime->rate;

	dev_info(dai->dev, "%s stream %u clk_mode %u occupied %d\n",
		__func__, stream, clk_mode, etdm_data->occupied[stream]);

	if (reset_out_change) {
		if ((etdm_data->occupied[stream] == 1)
			&& !etdm_data->force_on[stream]) {
			need_tuner = (mt8519_afe_is_int_1x_en_low_power(afe)
				&& !mt8519_afe_is_etdm_low_power(afe, etdm_set,
					SNDRV_PCM_STREAM_PLAYBACK))
				|| (!mt8519_afe_is_int_1x_en_low_power(afe)
				&& mt8519_afe_is_etdm_low_power(afe, etdm_set,
					SNDRV_PCM_STREAM_PLAYBACK));

			if (need_tuner) {
				if (rate % 8000) {
					mt8519_afe_disable_apll_associated_cfg(
						afe, MT8519_AFE_APLL1);
				} else {
					mt8519_afe_disable_apll_associated_cfg(
						afe, MT8519_AFE_APLL2);
				}
			}
		}
		mt8519_afe_dec_etdm_occupy(afe, etdm_set,
			SNDRV_PCM_STREAM_PLAYBACK);
	}

	if (reset_in_change) {
		if ((etdm_data->occupied[stream] == 1)
			&& !etdm_data->force_on[stream]) {
			need_tuner = (mt8519_afe_is_int_1x_en_low_power(afe)
				&& !mt8519_afe_is_etdm_low_power(afe, etdm_set,
					SNDRV_PCM_STREAM_CAPTURE))
				|| (!mt8519_afe_is_int_1x_en_low_power(afe)
				&& mt8519_afe_is_etdm_low_power(afe, etdm_set,
					SNDRV_PCM_STREAM_CAPTURE));

			if (need_tuner) {
				if (rate % 8000) {
					mt8519_afe_disable_apll_associated_cfg(
						afe, MT8519_AFE_APLL1);
				} else {
					mt8519_afe_disable_apll_associated_cfg(
						afe, MT8519_AFE_APLL2);
				}
			}
		}
		mt8519_afe_dec_etdm_occupy(afe, etdm_set,
			SNDRV_PCM_STREAM_CAPTURE);
	}

	if (etdm_data->force_on[stream] && !slave_mode)
		return;

	if (etdm_data->occupied[stream] == 0) {
		if (reset_out_change)
			mt8519_afe_disable_etdm(afe, etdm_set,
				SNDRV_PCM_STREAM_PLAYBACK);

		if (reset_in_change)
			mt8519_afe_disable_etdm(afe, etdm_set,
				SNDRV_PCM_STREAM_CAPTURE);
	}

	if (etdm_data->force_on[stream] && slave_mode)
		return;

	if (reset_out_change) {
		mt8519_afe_disable_top_cg(afe, MT8519_TOP_CG_I2S_OUT);
		mt8519_afe_disable_clk(afe,
			afe_priv->clocks[MT8519_CLK_I2SOUT_MCK]);
	}

	if (reset_in_change) {
		mt8519_afe_disable_top_cg(afe, MT8519_TOP_CG_I2S_IN);
		mt8519_afe_disable_clk(afe,
			afe_priv->clocks[MT8519_CLK_I2SIN_MCK]);
	}
	if (be->prepared[stream]) {
		be->prepared[stream] = false;
		be->prepared_rate[stream] = 0;
		if (rate % 8000)
			mt8519_afe_disable_clk(afe,
					afe_priv->clocks[MT8519_CLK_FA2SYS]);
	}
	mt8519_afe_disable_main_clk(afe);
}

static int mt8519_afe_etdm2_prepare(struct snd_pcm_substream *substream,
				    struct snd_soc_dai *dai)
{
	struct mtk_base_afe *afe = snd_soc_dai_get_drvdata(dai);
	struct mt8519_afe_private *afe_priv = afe->platform_priv;
	struct mt8519_be_dai_data *be =
		&afe_priv->be_data[dai->id - MT8519_AFE_BACKEND_BASE];
	unsigned int etdm_set = MT8519_ETDM2;
	struct mt8519_etdm_data *etdm_data =
		&afe_priv->etdm_data[etdm_set];
	unsigned int clk_mode = etdm_data->clock_mode;
	unsigned int stream = substream->stream;
	bool apply_out_change = (stream == SNDRV_PCM_STREAM_PLAYBACK) ||
		(clk_mode == MT8519_ETDM_SHARED_CLOCK);
	bool apply_in_change = (stream == SNDRV_PCM_STREAM_CAPTURE) ||
		(clk_mode == MT8519_ETDM_SHARED_CLOCK);
	bool need_tuner = false;
	bool slave_mode = etdm_data->slave_mode[stream];
	unsigned int rate = dai->symmetric_rate;
	unsigned int mclk = afe_priv->etdm_data[etdm_set].mclk_freq[stream];
	int ret;

	dev_info(dai->dev, "%s stream %u clk_mode %u occupied %d\n",
		__func__, stream, clk_mode, etdm_data->occupied[stream]);

	if (etdm_data->occupied[stream] || be->prepared[stream]) {
		dev_info(afe->dev, "%s '%s' prepared %d, occupied %d\n",
			__func__, snd_pcm_stream_str(substream),
			be->prepared[stream], etdm_data->occupied[stream]);
		return 0;
	}

	if (apply_out_change)
		mt8519_afe_inc_etdm_occupy(afe, etdm_set,
			SNDRV_PCM_STREAM_PLAYBACK);

	if (apply_in_change)
		mt8519_afe_inc_etdm_occupy(afe, etdm_set,
			SNDRV_PCM_STREAM_CAPTURE);

	if (etdm_data->force_on[stream]) {
		if (apply_out_change && slave_mode)
			mt8519_afe_enable_etdm(afe, etdm_set,
				SNDRV_PCM_STREAM_PLAYBACK);
		if (apply_in_change && slave_mode)
			mt8519_afe_enable_etdm(afe, etdm_set,
				SNDRV_PCM_STREAM_CAPTURE);
		return 0;
	}

	if (apply_out_change) {
		ret = mt8519_afe_prepare_etdm_out(afe, substream, dai,
						  etdm_set);
		if (ret)
			return ret;
	}

	if (apply_in_change) {
		ret = mt8519_afe_prepare_etdm_in(afe, substream, dai,
						 etdm_set);
		if (ret)
			return ret;
	}

	if (rate % 8000)
		mt8519_afe_enable_clk(afe, afe_priv->clocks[MT8519_CLK_FA2SYS]);

	if (apply_out_change) {
		if (mclk == 0)
			mclk = MT8519_ETDM2_OUT_MCLK_MULTIPLIER * rate;

		need_tuner = (mt8519_afe_is_int_1x_en_low_power(afe)
			  && !mt8519_afe_is_etdm_low_power(afe,
				etdm_set, SNDRV_PCM_STREAM_PLAYBACK))
			  || (!mt8519_afe_is_int_1x_en_low_power(afe)
			    && mt8519_afe_is_etdm_low_power(afe,
				etdm_set, SNDRV_PCM_STREAM_PLAYBACK));

		if (need_tuner) {
			if (rate % 8000) {
				mt8519_afe_enable_apll_associated_cfg(afe,
					MT8519_AFE_APLL1);
			} else {
				mt8519_afe_enable_apll_associated_cfg(afe,
					MT8519_AFE_APLL2);
			}
		}

		mt8519_afe_set_clk_parent(afe,
			afe_priv->clocks[MT8519_CLK_I2SOUT_M_SEL],
			(rate % 8000) ?
			afe_priv->clocks[MT8519_CLK_AUD1] :
			afe_priv->clocks[MT8519_CLK_AUD2]);
		mt8519_afe_set_clk_rate(afe,
			afe_priv->clocks[MT8519_CLK_APLL12_DIV2],
			mclk);
		mt8519_afe_enable_etdm(afe, etdm_set,
			SNDRV_PCM_STREAM_PLAYBACK);
	}

	if (apply_in_change) {
		if (mclk == 0)
			mclk = MT8519_ETDM2_IN_MCLK_MULTIPLIER * rate;

		need_tuner = (mt8519_afe_is_int_1x_en_low_power(afe)
			  && !mt8519_afe_is_etdm_low_power(afe, etdm_set,
				SNDRV_PCM_STREAM_CAPTURE))
			 || (!mt8519_afe_is_int_1x_en_low_power(afe)
			   && mt8519_afe_is_etdm_low_power(afe, etdm_set,
				SNDRV_PCM_STREAM_CAPTURE));

		if (need_tuner) {
			if (rate % 8000) {
				mt8519_afe_enable_apll_associated_cfg(afe,
					MT8519_AFE_APLL1);
			} else {
				mt8519_afe_enable_apll_associated_cfg(afe,
					MT8519_AFE_APLL2);
			}
		}

		mt8519_afe_set_clk_parent(afe,
			afe_priv->clocks[MT8519_CLK_I2SIN_M_SEL],
			(rate % 8000) ?
			afe_priv->clocks[MT8519_CLK_AUD1] :
			afe_priv->clocks[MT8519_CLK_AUD2]);
		mt8519_afe_set_clk_rate(afe,
			afe_priv->clocks[MT8519_CLK_APLL12_DIV0],
			mclk);
		mt8519_afe_enable_etdm(afe, etdm_set,
			SNDRV_PCM_STREAM_CAPTURE);
	}
	be->prepared[stream] = true;
	be->prepared_rate[stream] = rate;

	return 0;
}

/* be_clients will get connected after startup callback */
static bool mt8519_match_1st_be_cpu_dai(struct snd_pcm_substream *substream,
	char *dai_name)
{
	struct snd_soc_pcm_runtime *fe = snd_soc_substream_to_rtd(substream);
	int stream = substream->stream;
	struct snd_soc_dpcm *dpcm;

	/* only the first BE counts */
	for_each_dpcm_be(fe, stream, dpcm)
		return !strcmp(snd_soc_rtd_to_cpu(dpcm->be, 0)->name, dai_name);

	return false;
}

static int mt8519_memif_fs(struct snd_pcm_substream *substream,
	unsigned int rate)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_component *component =
		snd_soc_rtdcom_lookup(rtd, AFE_PCM_NAME);
	struct mtk_base_afe *afe = snd_soc_component_get_drvdata(component);
	struct mt8519_afe_private *afe_priv = afe->platform_priv;
	const int dai_id = snd_soc_rtd_to_cpu(rtd, 0)->id;
	struct mt8519_fe_dai_data *fe_data = &afe_priv->fe_data[dai_id];
	int fs;

	if (dai_id == MT8519_AFE_MEMIF_UL8)
		return MT8519_FS_ETDMIN1_NX_EN;

	if (dai_id == MT8519_AFE_MEMIF_UL3 && is_ul3_in_direct_mode(afe))
		return MT8519_FS_ETDMIN2_NX_EN;

	fs = mt8519_afe_fs_timing(rate);

	if (!fe_data->slave_mode)
		return fs;

	// slave mode
	switch (dai_id) {
	case MT8519_AFE_MEMIF_UL2:
	case MT8519_AFE_MEMIF_UL3:
	case MT8519_AFE_MEMIF_UL4:
	case MT8519_AFE_MEMIF_UL9:
	case MT8519_AFE_MEMIF_UL10:
		if (mt8519_match_1st_be_cpu_dai(substream, "ETDM1_IN"))
			fs = MT8519_FS_ETDMIN1_1X_EN;
		else if (mt8519_match_1st_be_cpu_dai(substream, "ETDM2_IN"))
			fs = MT8519_FS_ETDMIN2_1X_EN;
		break;
	case MT8519_AFE_MEMIF_DLM:
	case MT8519_AFE_MEMIF_DL2:
	case MT8519_AFE_MEMIF_DL3:
		if (mt8519_match_1st_be_cpu_dai(substream, "ETDM2_OUT"))
			fs = MT8519_FS_ETDMOUT2_1X_EN;
		break;
	default:
		break;
	}

	return fs;
}

static int mt8519_irq_fs(struct snd_pcm_substream *substream,
	unsigned int rate)
{
	int irq_fs = mt8519_memif_fs(substream, rate);

	if (irq_fs == MT8519_FS_ETDMIN1_NX_EN)
		irq_fs = MT8519_FS_ETDMIN1_1X_EN;
	else if (irq_fs == MT8519_FS_ETDMIN2_NX_EN)
		irq_fs = MT8519_FS_ETDMIN2_1X_EN;

	return irq_fs;
}

static int mt8519_alloc_dmabuf(struct snd_pcm_substream *substream,
			       struct snd_pcm_hw_params *params,
			       struct snd_soc_dai *dai)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct mtk_base_afe *afe = snd_soc_dai_get_drvdata(dai);
	struct mt8519_afe_private *afe_priv = afe->platform_priv;
	const int dai_id = snd_soc_rtd_to_cpu(rtd, 0)->id;
	struct mtk_base_afe_memif *memif = &afe->memif[dai_id];
	const struct mtk_base_memif_data *data = memif->data;
	struct mt8519_fe_dai_data *fe_data = &afe_priv->fe_data[dai_id];
	const size_t request_size = params_buffer_bytes(params);
	int ret;

	if (request_size > fe_data->sram_size) {
		ret = snd_pcm_lib_malloc_pages(substream, request_size);
		if (ret < 0) {
			dev_info(afe->dev,
				"%s %s malloc pages %zu bytes failed %d\n",
				__func__, data->name, request_size, ret);
			return ret;
		}

		fe_data->use_sram = false;

		mt8519_afe_block_dpidle(afe);
	} else {
		/* own descriptor: never clobber the preallocated DRAM buffer */
		struct snd_dma_buffer *dma_buf = &fe_data->sram_buf;

		dma_buf->dev.type = SNDRV_DMA_TYPE_DEV;
		dma_buf->dev.dev = afe->dev;
		dma_buf->area = (unsigned char __force *)fe_data->sram_vir_addr;
		dma_buf->addr = fe_data->sram_phy_addr;
		dma_buf->bytes = request_size;
		snd_pcm_set_runtime_buffer(substream, dma_buf);

		fe_data->use_sram = true;
	}

	return 0;
}

static int mt8519_free_dmabuf(struct snd_pcm_substream *substream,
			      struct snd_soc_dai *dai)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct mtk_base_afe *afe = snd_soc_dai_get_drvdata(dai);
	struct mt8519_afe_private *afe_priv = afe->platform_priv;
	const int dai_id = snd_soc_rtd_to_cpu(rtd, 0)->id;
	struct mt8519_fe_dai_data *fe_data = &afe_priv->fe_data[dai_id];
	int ret = 0;

	if (fe_data->use_sram) {
		snd_pcm_set_runtime_buffer(substream, NULL);
	} else {
		ret = snd_pcm_lib_free_pages(substream);

		mt8519_afe_unblock_dpidle(afe);
	}

	return ret;
}

static int mt8519_afe_fe_startup(struct snd_pcm_substream *substream,
			  struct snd_soc_dai *dai)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct mtk_base_afe *afe = snd_soc_dai_get_drvdata(dai);
	struct snd_pcm_runtime *runtime = substream->runtime;
	int memif_num = snd_soc_rtd_to_cpu(rtd, 0)->id;
	struct mtk_base_afe_memif *memif = &afe->memif[memif_num];
	const struct snd_pcm_hardware *mtk_afe_hardware = afe->mtk_afe_hardware;
	int ret;


	dev_dbg(dai->dev, "%s %d\n", __func__, dai->id);

	memif->substream = substream;

	/* every memif on this SoC needs 64-byte aligned buffers */
	snd_pcm_hw_constraint_step(substream->runtime, 0,
				   SNDRV_PCM_HW_PARAM_BUFFER_BYTES,
				   MT8519_MEMIF_BUFFER_ALIGN);

	mt8519_afe_enable_main_clk(afe);

	/* enable agent */
	regmap_update_bits(afe->regmap, memif->data->agent_disable_reg,
			   1 << memif->data->agent_disable_shift,
			   0 << memif->data->agent_disable_shift);

	snd_soc_set_runtime_hwparams(substream, mtk_afe_hardware);

	mt8519_afe_irq_direction_enable(afe,
		memif->irq_usage,
		MT8519_AFE_IRQ_DIR_MCU);

	ret = snd_pcm_hw_constraint_integer(runtime,
					    SNDRV_PCM_HW_PARAM_PERIODS);
	if (ret < 0) {
		dev_info(afe->dev, "snd_pcm_hw_constraint_integer failed\n");
		return ret;
	}

	return ret;
}

static void mt8519_afe_fe_shutdown(struct snd_pcm_substream *substream,
	struct snd_soc_dai *dai)
{
	struct mtk_base_afe *afe = snd_soc_dai_get_drvdata(dai);

	dev_dbg(dai->dev, "%s %d\n", __func__, dai->id);

	mtk_afe_fe_shutdown(substream, dai);

	mt8519_afe_disable_main_clk(afe);
}

static int mt8519_afe_fe_hw_params(struct snd_pcm_substream *substream,
				   struct snd_pcm_hw_params *params,
				   struct snd_soc_dai *dai)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct mtk_base_afe *afe = snd_soc_dai_get_drvdata(dai);
	const int dai_id = snd_soc_rtd_to_cpu(rtd, 0)->id;
	struct mtk_base_afe_memif *memif = &afe->memif[dai_id];
	const struct mtk_base_memif_data *data = memif->data;
	unsigned int channels = params_channels(params);
	int msb_at_bit33 = 0;
	int msb2_at_bit33 = 0;
	int ret, fs = 0;

	dev_dbg(afe->dev, "%s [%s] rate %u ch %u bit %u period %u-%u\n",
		__func__, data->name, params_rate(params), channels,
		params_width(params), params_period_size(params),
		params_periods(params));

	if (data->ch_num_shift >= 0)
		regmap_update_bits(afe->regmap,
			data->ch_num_reg,
			data->ch_num_maskbit << data->ch_num_shift,
			channels << data->ch_num_shift);

	if (data->int_odd_flag_shift >= 0) {
		unsigned int odd_en = (channels == 1) ? 1 : 0;

		regmap_update_bits(afe->regmap, data->int_odd_flag_reg,
				   1 << data->int_odd_flag_shift,
				   odd_en << data->int_odd_flag_shift);
	}

	if (dai_id == MT8519_AFE_MEMIF_UL2) {
		unsigned int val = UL_REORDER_START_DATA(8) |
				   UL_REORDER_CHANNEL(channels) |
				   UL_REORDER_NO_BYPASS;

		regmap_update_bits(afe->regmap, ASYS_TOP_CON,
				   ASYS_TCON_O34_O41_1X_EN_MASK,
				   ASYS_TCON_O34_O41_1X_EN_UL2);
		regmap_update_bits(afe->regmap, AFE_I2S_UL2_REORDER,
				   UL_REORDER_CTRL_MASK, val);
	} else if (dai_id == MT8519_AFE_MEMIF_UL9) {
		unsigned int val = UL_REORDER_START_DATA(0) |
				   UL_REORDER_CHANNEL(channels) |
				   UL_REORDER_NO_BYPASS;

		regmap_update_bits(afe->regmap, ASYS_TOP_CON,
				   ASYS_TCON_O26_O33_1X_EN_MASK,
				   ASYS_TCON_O26_O33_1X_EN_UL9);
		if (channels > 8)
			regmap_update_bits(afe->regmap, ASYS_TOP_CON,
					   ASYS_TCON_O34_O41_1X_EN_MASK,
					   ASYS_TCON_O34_O41_1X_EN_UL9);
		regmap_update_bits(afe->regmap, AFE_I2S_UL9_REORDER,
				   UL_REORDER_CTRL_MASK, val);
	}

	/* DMA allocate */
	ret = mt8519_alloc_dmabuf(substream, params, dai);

	if (ret < 0)
		return ret;

	msb_at_bit33 = upper_32_bits(substream->runtime->dma_addr) ? 1 : 0;
	memif->phys_buf_addr = lower_32_bits(substream->runtime->dma_addr);
	memif->buffer_size = substream->runtime->dma_bytes;
	msb2_at_bit33 =
		upper_32_bits(substream->runtime->dma_addr + memif->buffer_size - 1) ? 1 : 0;

	/*
	 * MT8519 AFE DMA sits on the ADSP bus where EMI/DRAM is decoded at
	 * 0x50000000 (CPU DRAM 0x40000000 + 0x10000000); AFE SRAM (0x10620000)
	 * is untranslated.
	 */
	if (memif->phys_buf_addr >= 0x40000000U)
		memif->phys_buf_addr += 0x10000000U;

	/* start */
	if (memif->data->reg_ofs_base >= 0)
		regmap_write(afe->regmap, memif->data->reg_ofs_base,
			 memif->phys_buf_addr);
	/* end */
	if ((memif->data->reg_ofs_base + AFE_BASE_END_OFFSET) >= 0)
		regmap_write(afe->regmap,
				 memif->data->reg_ofs_base + AFE_BASE_END_OFFSET,
				 memif->phys_buf_addr + memif->buffer_size - 1);

	/* set MSB to 33-bit */
	if ((memif->data->msb_reg) >= 0 && (memif->data->msb_shift) >= 0)
		regmap_update_bits(afe->regmap, memif->data->msb_reg,
			       1 << memif->data->msb_shift,
			       msb_at_bit33 << memif->data->msb_shift);

	/* set buf end MSB to 33-bit */
	if ((memif->data->msb_end_reg) >= 0 && (memif->data->msb_end_shift) >= 0)
		regmap_update_bits(afe->regmap, memif->data->msb_end_reg,
			       1 << memif->data->msb_end_shift,
			       msb2_at_bit33 << memif->data->msb_end_shift);

	/* set channel */
	if (memif->data->mono_shift >= 0) {
		unsigned int mono = (params_channels(params) == 1) ? 1 : 0;

		if ((memif->data->mono_reg) >= 0 && (memif->data->mono_shift) >= 0)
			regmap_update_bits(afe->regmap, memif->data->mono_reg,
				       1 << memif->data->mono_shift,
				       mono << memif->data->mono_shift);
	}

	/* set rate */
	if (memif->data->fs_shift < 0)
		return 0;

	fs = afe->memif_fs(substream, params_rate(params));

	if (fs < 0)
		return -EINVAL;

	if ((memif->data->fs_reg) >= 0 && (memif->data->fs_shift) >= 0)
		regmap_update_bits(afe->regmap, memif->data->fs_reg,
			       memif->data->fs_maskbit << memif->data->fs_shift,
			       fs << memif->data->fs_shift);

	return 0;
}

static int mt8519_afe_fe_hw_free(struct snd_pcm_substream *substream,
	struct snd_soc_dai *dai)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct mtk_base_afe *afe = snd_soc_dai_get_drvdata(dai);
	const int dai_id = snd_soc_rtd_to_cpu(rtd, 0)->id;
	struct mtk_base_afe_memif *memif = &afe->memif[dai_id];

	dev_dbg(afe->dev, "%s %s\n", __func__, memif->data->name);

	return mt8519_free_dmabuf(substream, dai);
}


static int mt8519_afe_fe_prepare(struct snd_pcm_substream *substream,
				 struct snd_soc_dai *dai)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct mtk_base_afe *afe = snd_soc_dai_get_drvdata(dai);
	const int dai_id = snd_soc_rtd_to_cpu(rtd, 0)->id;
	struct mtk_base_afe_memif *memif = &afe->memif[dai_id];
	int hd_audio = 0;

	dev_dbg(dai->dev, "%s %d\n", __func__, dai->id);

	/* set hd mode */
	switch (substream->runtime->format) {
	case SNDRV_PCM_FORMAT_S16_LE:
		hd_audio = 0;
		break;
	case SNDRV_PCM_FORMAT_S32_LE:
		hd_audio = 1;
		break;
	case SNDRV_PCM_FORMAT_S24_LE:
		hd_audio = 1;
		break;
	case SNDRV_PCM_FORMAT_S24_3LE:
		hd_audio = 1;
		break;
	default:
		dev_err(afe->dev, "%s() error: unsupported format %d\n",
			__func__, substream->runtime->format);
		break;
	}

	if (memif->data->hd_reg >= 0)
		regmap_update_bits(afe->regmap, memif->data->hd_reg,
				       1 << memif->data->hd_shift,
				       hd_audio << memif->data->hd_shift);

	return mtk_afe_fe_prepare(substream, dai);
}

static int mt8519_afe_fe_trigger(struct snd_pcm_substream *substream, int cmd,
			  struct snd_soc_dai *dai)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct mtk_base_afe *afe = snd_soc_dai_get_drvdata(dai);
	const int dai_id = snd_soc_rtd_to_cpu(rtd, 0)->id;

	dev_info(dai->dev, "%s %d cmd %d\n", __func__, dai->id, cmd);

	switch (cmd) {
	case SNDRV_PCM_TRIGGER_START:
	case SNDRV_PCM_TRIGGER_RESUME:
		/* enable channel merge */
		if (dai_id == MT8519_AFE_MEMIF_UL2) {
			regmap_update_bits(afe->regmap, AFE_I2S_UL2_REORDER,
					   UL_REORDER_EN, UL_REORDER_EN);
		} else if (dai_id == MT8519_AFE_MEMIF_UL9) {
			regmap_update_bits(afe->regmap, AFE_I2S_UL9_REORDER,
					   UL_REORDER_EN, UL_REORDER_EN);
		}
		break;
	case SNDRV_PCM_TRIGGER_STOP:
	case SNDRV_PCM_TRIGGER_SUSPEND:
		/* disable channel merge */
		if (dai_id == MT8519_AFE_MEMIF_UL2) {
			regmap_update_bits(afe->regmap, AFE_I2S_UL2_REORDER,
					   UL_REORDER_EN, 0x0);
		} else if (dai_id == MT8519_AFE_MEMIF_UL9) {
			regmap_update_bits(afe->regmap, AFE_I2S_UL9_REORDER,
					   UL_REORDER_EN, 0x0);
		}
		break;
	default:
		break;
	}

	return mtk_afe_fe_trigger(substream, cmd, dai);
}

static int mt8519_afe_fe_set_fmt(struct snd_soc_dai *dai, unsigned int fmt)
{
	struct mtk_base_afe *afe = snd_soc_dai_get_drvdata(dai);
	struct mt8519_afe_private *afe_priv = afe->platform_priv;
	struct mt8519_fe_dai_data *fe_data = &afe_priv->fe_data[dai->id];

	dev_dbg(dai->dev, "%s fmt 0x%x\n", __func__, fmt);

	switch (fmt & SND_SOC_DAIFMT_CLOCK_PROVIDER_MASK) {
	/* CPU DAIs get the direct spec: BP_FP means the AFE drives clocks */
	case SND_SOC_DAIFMT_BC_FC:
		fe_data->slave_mode = true;
		break;
	case SND_SOC_DAIFMT_BP_FP:
		fe_data->slave_mode = false;
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

static int mt8519_afe_etdm_set_fmt(struct snd_soc_dai *dai, unsigned int fmt)
{
	struct mtk_base_afe *afe = snd_soc_dai_get_drvdata(dai);
	struct mt8519_afe_private *afe_priv = afe->platform_priv;
	unsigned int etdm_set = (dai->id == MT8519_AFE_IO_ETDM1_IN) ?
				 MT8519_ETDM1 : MT8519_ETDM2;
	unsigned int stream = (dai->id == MT8519_AFE_IO_ETDM2_OUT) ?
			       SNDRV_PCM_STREAM_PLAYBACK :
			       SNDRV_PCM_STREAM_CAPTURE;

	if (afe_priv->etdm_data[etdm_set].force_on[stream])
		return 0;

	switch (fmt & SND_SOC_DAIFMT_FORMAT_MASK) {
	case SND_SOC_DAIFMT_I2S:
		afe_priv->etdm_data[etdm_set].format[stream] =
			MT8519_ETDM_FORMAT_I2S;
		break;
	case SND_SOC_DAIFMT_DSP_A:
		afe_priv->etdm_data[etdm_set].format[stream] =
			MT8519_ETDM_FORMAT_DSPA;
		break;
	case SND_SOC_DAIFMT_DSP_B:
		afe_priv->etdm_data[etdm_set].format[stream] =
			MT8519_ETDM_FORMAT_DSPB;
		break;
	case SND_SOC_DAIFMT_LEFT_J:
		afe_priv->etdm_data[etdm_set].format[stream] =
			MT8519_ETDM_FORMAT_LJ;
		break;
	case SND_SOC_DAIFMT_RIGHT_J:
		afe_priv->etdm_data[etdm_set].format[stream] =
			MT8519_ETDM_FORMAT_RJ;
		break;
	default:
		return -EINVAL;
	}

	switch (fmt & SND_SOC_DAIFMT_INV_MASK) {
	case SND_SOC_DAIFMT_NB_NF:
		afe_priv->etdm_data[etdm_set].bck_inv[stream] = false;
		afe_priv->etdm_data[etdm_set].lrck_inv[stream] = false;
		break;
	case SND_SOC_DAIFMT_NB_IF:
		afe_priv->etdm_data[etdm_set].bck_inv[stream] = false;
		afe_priv->etdm_data[etdm_set].lrck_inv[stream] = true;
		break;
	case SND_SOC_DAIFMT_IB_NF:
		afe_priv->etdm_data[etdm_set].bck_inv[stream] = true;
		afe_priv->etdm_data[etdm_set].lrck_inv[stream] = false;
		break;
	case SND_SOC_DAIFMT_IB_IF:
		afe_priv->etdm_data[etdm_set].bck_inv[stream] = true;
		afe_priv->etdm_data[etdm_set].lrck_inv[stream] = true;
		break;
	default:
		return -EINVAL;
	}

	switch (fmt & SND_SOC_DAIFMT_CLOCK_PROVIDER_MASK) {
	/* CPU DAIs get the direct spec: BP_FP means the AFE drives clocks */
	case SND_SOC_DAIFMT_BC_FC:
		afe_priv->etdm_data[etdm_set].slave_mode[stream] = true;
		break;
	case SND_SOC_DAIFMT_BP_FP:
		afe_priv->etdm_data[etdm_set].slave_mode[stream] = false;
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

static int mt8519_afe_etdm_set_tdm_slot(struct snd_soc_dai *dai,
					unsigned int tx_mask,
					unsigned int rx_mask,
					int slots,
					int slot_width)
{
	struct mtk_base_afe *afe = snd_soc_dai_get_drvdata(dai);
	struct mt8519_afe_private *afe_priv = afe->platform_priv;
	unsigned int etdm_set = (dai->id == MT8519_AFE_IO_ETDM1_IN) ?
				 MT8519_ETDM1 : MT8519_ETDM2;
	unsigned int stream = (dai->id == MT8519_AFE_IO_ETDM2_OUT) ?
			       SNDRV_PCM_STREAM_PLAYBACK :
			       SNDRV_PCM_STREAM_CAPTURE;

	dev_dbg(dai->dev, "%s %d etdm %u stream %u slot_width %d\n",
		__func__, dai->id, etdm_set, stream, slot_width);

	if (afe_priv->etdm_data[etdm_set].force_on[stream])
		return 0;

	afe_priv->etdm_data[etdm_set].lrck_width[stream] = slot_width;

	return 0;
}

static int mt8519_afe_etdm_set_sysclk(struct snd_soc_dai *dai,
				      int clk_id,
				      unsigned int freq,
				      int dir)
{
	struct mtk_base_afe *afe = snd_soc_dai_get_drvdata(dai);
	struct mt8519_afe_private *afe_priv = afe->platform_priv;
	unsigned int etdm_set = (dai->id == MT8519_AFE_IO_ETDM1_IN) ?
				 MT8519_ETDM1 : MT8519_ETDM2;
	unsigned int stream = (dai->id == MT8519_AFE_IO_ETDM2_OUT) ?
			       SNDRV_PCM_STREAM_PLAYBACK :
			       SNDRV_PCM_STREAM_CAPTURE;

	dev_dbg(dai->dev, "%s %d etdm %u stream %u freq %u\n",
		__func__, dai->id, etdm_set, stream, freq);

	if (afe_priv->etdm_data[etdm_set].force_on[stream])
		return 0;

	afe_priv->etdm_data[etdm_set].mclk_freq[stream] = freq;

	return 0;
}

static int mt8519_afe_handle_etdm_force_on(struct mtk_base_afe *afe,
	bool probe);

static int mt8519_afe_handle_etdm_force_off(struct mtk_base_afe *afe);

/*
 * DAI-level suspend/resume no longer exists, so the per-DAI main clock
 * references the stock driver dropped in its DAI callbacks are dropped here
 * for every active DAI before the AFE registers are saved.
 */
static int mt8519_afe_component_suspend(struct snd_soc_component *component)
{
	struct mtk_base_afe *afe = snd_soc_component_get_drvdata(component);
	struct mt8519_afe_private *afe_priv = afe->platform_priv;
	struct snd_soc_dai *dai;
	int i;

	for_each_component_dais(component, dai)
		for (i = 0; i < snd_soc_dai_active(dai); i++)
			mt8519_afe_disable_main_clk(afe);

	if (afe->suspended)
		return 0;

	mt8519_afe_handle_etdm_force_off(afe);

	mt8519_afe_enable_main_clk(afe);

	mtk_afe_suspend(component);

	mt8519_afe_disable_main_clk(afe);

	mt8519_afe_disable_top_cg(afe, MT8519_TOP_CG_AFE_CONN);
	mt8519_afe_disable_top_cg(afe, MT8519_TOP_CG_AFE);
	mt8519_afe_disable_top_cg(afe, MT8519_TOP_CG_A1SYS_HOPPING);
	mt8519_afe_disable_top_cg(afe, MT8519_TOP_CG_A1SYS);
	mt8519_afe_disable_clk(afe, afe_priv->clocks[MT8519_CLK_TOP_AUD_BUS]);

	return 0;
}

static int mt8519_afe_component_resume(struct snd_soc_component *component)
{
	struct mtk_base_afe *afe = snd_soc_component_get_drvdata(component);
	struct mt8519_afe_private *afe_priv = afe->platform_priv;
	struct snd_soc_dai *dai;
	int i;

	for_each_component_dais(component, dai)
		for (i = 0; i < snd_soc_dai_active(dai); i++)
			mt8519_afe_enable_main_clk(afe);

	if (!afe->suspended)
		return 0;

	mt8519_afe_enable_clk(afe, afe_priv->clocks[MT8519_CLK_TOP_AUD_BUS]);
	mt8519_afe_enable_top_cg(afe, MT8519_TOP_CG_A1SYS);
	mt8519_afe_enable_top_cg(afe, MT8519_TOP_CG_A1SYS_HOPPING);
	mt8519_afe_enable_top_cg(afe, MT8519_TOP_CG_AFE);
	mt8519_afe_enable_top_cg(afe, MT8519_TOP_CG_AFE_CONN);

	mt8519_afe_enable_main_clk(afe);

	mtk_afe_resume(component);

	mt8519_afe_disable_main_clk(afe);

	mt8519_afe_handle_etdm_force_on(afe, false);

	return 0;
}

/* FE DAIs */
static const struct snd_soc_dai_ops mt8519_afe_fe_dai_ops = {
	.startup	= mt8519_afe_fe_startup,
	.shutdown	= mt8519_afe_fe_shutdown,
	.hw_params	= mt8519_afe_fe_hw_params,
	.hw_free	= mt8519_afe_fe_hw_free,
	.prepare	= mt8519_afe_fe_prepare,
	.trigger	= mt8519_afe_fe_trigger,
	.set_fmt	= mt8519_afe_fe_set_fmt,
};

/* BE DAIs */
static const struct snd_soc_dai_ops mt8519_afe_etdm1_ops = {
	.startup	= mt8519_afe_etdm1_startup,
	.shutdown	= mt8519_afe_etdm1_shutdown,
	.prepare	= mt8519_afe_etdm1_prepare,
	.set_fmt	= mt8519_afe_etdm_set_fmt,
	.set_tdm_slot	= mt8519_afe_etdm_set_tdm_slot,
	.set_sysclk	= mt8519_afe_etdm_set_sysclk,
};

static const struct snd_soc_dai_ops mt8519_afe_etdm2_ops = {
	.startup	= mt8519_afe_etdm2_startup,
	.shutdown	= mt8519_afe_etdm2_shutdown,
	.prepare	= mt8519_afe_etdm2_prepare,
	.set_fmt	= mt8519_afe_etdm_set_fmt,
	.set_tdm_slot	= mt8519_afe_etdm_set_tdm_slot,
	.set_sysclk	= mt8519_afe_etdm_set_sysclk,
};

static struct snd_soc_dai_driver mt8519_afe_pcm_dais[] = {
	/* FE DAIs: memory intefaces to CPU */
	{
		.name = "DLM",
		.id = MT8519_AFE_MEMIF_DLM,
		.playback = {
			.stream_name = "DLM",
			.channels_min = 1,
			.channels_max = 8,
			.rates = SNDRV_PCM_RATE_8000_192000,
			.formats = SNDRV_PCM_FMTBIT_S16_LE |
				   SNDRV_PCM_FMTBIT_S32_LE,
		},
		.ops = &mt8519_afe_fe_dai_ops,
	}, {
		.name = "DL2",
		.id = MT8519_AFE_MEMIF_DL2,
		.playback = {
			.stream_name = "DL2",
			.channels_min = 1,
			.channels_max = 2,
			.rates = SNDRV_PCM_RATE_8000_192000,
			.formats = SNDRV_PCM_FMTBIT_S16_LE |
				   SNDRV_PCM_FMTBIT_S32_LE,
		},
		.ops = &mt8519_afe_fe_dai_ops,
	}, {
		.name = "DL3",
		.id = MT8519_AFE_MEMIF_DL3,
		.playback = {
			.stream_name = "DL3",
			.channels_min = 1,
			.channels_max = 2,
			.rates = SNDRV_PCM_RATE_8000_192000,
			.formats = SNDRV_PCM_FMTBIT_S16_LE |
				   SNDRV_PCM_FMTBIT_S32_LE,
		},
		.ops = &mt8519_afe_fe_dai_ops,
	}, {
		.name = "DL6",
		.id = MT8519_AFE_MEMIF_DL6,
		.playback = {
			.stream_name = "DL6",
			.channels_min = 1,
			.channels_max = 2,
			.rates = SNDRV_PCM_RATE_8000_192000,
			.formats = SNDRV_PCM_FMTBIT_S16_LE |
				   SNDRV_PCM_FMTBIT_S32_LE,
		},
		.ops = &mt8519_afe_fe_dai_ops,
	}, {
		.name = "UL1",
		.id = MT8519_AFE_MEMIF_UL1,
		.capture = {
			.stream_name = "UL1",
			.channels_min = 1,
			.channels_max = 8,
			.rates = SNDRV_PCM_RATE_8000_192000,
			.formats = SNDRV_PCM_FMTBIT_S16_LE |
				   SNDRV_PCM_FMTBIT_S24_3LE |
				   SNDRV_PCM_FMTBIT_S32_LE,
		},
		.ops = &mt8519_afe_fe_dai_ops,
	}, {
		.name = "UL2",
		.id = MT8519_AFE_MEMIF_UL2,
		.capture = {
			.stream_name = "UL2",
			.channels_min = 1,
			.channels_max = 8,
			.rates = SNDRV_PCM_RATE_8000_192000,
			.formats = SNDRV_PCM_FMTBIT_S16_LE |
				   SNDRV_PCM_FMTBIT_S32_LE,
		},
		.ops = &mt8519_afe_fe_dai_ops,
	}, {
		.name = "UL3",
		.id = MT8519_AFE_MEMIF_UL3,
		.capture = {
			.stream_name = "UL3",
			.channels_min = 1,
			.channels_max = 8,
			.rates = SNDRV_PCM_RATE_8000_192000,
			.formats = SNDRV_PCM_FMTBIT_S16_LE |
				   SNDRV_PCM_FMTBIT_S32_LE,
		},
		.ops = &mt8519_afe_fe_dai_ops,
	}, {
		.name = "UL4",
		.id = MT8519_AFE_MEMIF_UL4,
		.capture = {
			.stream_name = "UL4",
			.channels_min = 1,
			.channels_max = 2,
			.rates = SNDRV_PCM_RATE_8000_192000,
			.formats = SNDRV_PCM_FMTBIT_S16_LE |
				   SNDRV_PCM_FMTBIT_S32_LE,
		},
		.ops = &mt8519_afe_fe_dai_ops,
	}, {
		.name = "UL5",
		.id = MT8519_AFE_MEMIF_UL5,
		.capture = {
			.stream_name = "UL5",
			.channels_min = 1,
			.channels_max = 2,
			.rates = SNDRV_PCM_RATE_8000_192000,
			.formats = SNDRV_PCM_FMTBIT_S16_LE |
				   SNDRV_PCM_FMTBIT_S32_LE,
		},
		.ops = &mt8519_afe_fe_dai_ops,
	}, {
		.name = "UL8",
		.id = MT8519_AFE_MEMIF_UL8,
		.capture = {
			.stream_name = "UL8",
			.channels_min = 1,
			.channels_max = 16,
			.rates = SNDRV_PCM_RATE_8000_192000,
			.formats = SNDRV_PCM_FMTBIT_S16_LE |
				   SNDRV_PCM_FMTBIT_S32_LE,
		},
		.ops = &mt8519_afe_fe_dai_ops,
	}, {
		.name = "UL9",
		.id = MT8519_AFE_MEMIF_UL9,
		.capture = {
			.stream_name = "UL9",
			.channels_min = 1,
			.channels_max = 16,
			.rates = SNDRV_PCM_RATE_8000_192000,
			.formats = SNDRV_PCM_FMTBIT_S16_LE |
				   SNDRV_PCM_FMTBIT_S32_LE,
		},
		.ops = &mt8519_afe_fe_dai_ops,
	}, {
		.name = "UL10",
		.id = MT8519_AFE_MEMIF_UL10,
		.capture = {
			.stream_name = "UL10",
			.channels_min = 1,
			.channels_max = 2,
			.rates = SNDRV_PCM_RATE_8000_192000,
			.formats = SNDRV_PCM_FMTBIT_S16_LE |
				   SNDRV_PCM_FMTBIT_S32_LE,
		},
		.ops = &mt8519_afe_fe_dai_ops,
	}, {
	/* BE DAIs */
		.name = "ETDM1_IN",
		.id = MT8519_AFE_IO_ETDM1_IN,
		.capture = {
			.stream_name = "ETDM1 Capture",
			.channels_min = 1,
			.channels_max = 16,
			.rates = SNDRV_PCM_RATE_8000_192000,
			.formats = SNDRV_PCM_FMTBIT_S16_LE |
				   SNDRV_PCM_FMTBIT_S32_LE,
		},
		.ops = &mt8519_afe_etdm1_ops,
	}, {
	/* BE DAIs */
		.name = "ETDM2_OUT",
		.id = MT8519_AFE_IO_ETDM2_OUT,
		.playback = {
			.stream_name = "ETDM2 Playback",
			.channels_min = 1,
			.channels_max = 8,
			.rates = SNDRV_PCM_RATE_8000_192000,
			.formats = SNDRV_PCM_FMTBIT_S16_LE |
				   SNDRV_PCM_FMTBIT_S32_LE,
		},
		.ops = &mt8519_afe_etdm2_ops,
	}, {
	/* BE DAIs */
		.name = "ETDM2_IN",
		.id = MT8519_AFE_IO_ETDM2_IN,
		.capture = {
			.stream_name = "ETDM2 Capture",
			.channels_min = 1,
			.channels_max = 8,
			.rates = SNDRV_PCM_RATE_8000_192000,
			.formats = SNDRV_PCM_FMTBIT_S16_LE |
				   SNDRV_PCM_FMTBIT_S32_LE,
		},
		.ops = &mt8519_afe_etdm2_ops,
	}, {
		.name = "VIRTUAL_DL_SRC",
		.id = MT8519_AFE_IO_VIRTUAL_DL_SRC,
		.capture = {
			.stream_name = "VIRTUAL_DL_SRC",
			.channels_min = 1,
			.channels_max = 16,
			.rates = SNDRV_PCM_RATE_8000_192000,
			.formats = SNDRV_PCM_FMTBIT_S16_LE |
				   SNDRV_PCM_FMTBIT_S32_LE,
		},
	},
};

static int mt8519_snd_soc_dapm_get_enum_double(struct snd_kcontrol *kcontrol,
	struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_dapm_context *dapm =
		snd_soc_dapm_kcontrol_dapm(kcontrol);
	struct snd_soc_component *comp = snd_soc_dapm_to_component(dapm);
	struct mtk_base_afe *afe = snd_soc_component_get_drvdata(comp);
	int ret;

	mt8519_afe_enable_reg_rw_clk(afe);

	ret = snd_soc_dapm_get_enum_double(kcontrol, ucontrol);

	mt8519_afe_disable_reg_rw_clk(afe);

	return ret;
}

static int mt8519_snd_soc_dapm_put_enum_double(struct snd_kcontrol *kcontrol,
	struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_dapm_context *dapm =
		snd_soc_dapm_kcontrol_dapm(kcontrol);
	struct snd_soc_component *comp = snd_soc_dapm_to_component(dapm);
	struct mtk_base_afe *afe = snd_soc_component_get_drvdata(comp);
	int ret;

	mt8519_afe_enable_reg_rw_clk(afe);

	ret = snd_soc_dapm_put_enum_double(kcontrol, ucontrol);

	mt8519_afe_disable_reg_rw_clk(afe);

	return ret;
}

static const struct snd_kcontrol_new mt8519_afe_o04_mix[] = {
	SOC_DAPM_SINGLE_AUTODISABLE("I20 Switch", AFE_CONN4, 20, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I22 Switch", AFE_CONN4, 22, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I24 Switch", AFE_CONN4, 24, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I26 Switch", AFE_CONN4, 26, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I28 Switch", AFE_CONN4, 28, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I40 Switch", AFE_CONN4_1, 8, 1, 0),
};

static const struct snd_kcontrol_new mt8519_afe_o05_mix[] = {
	SOC_DAPM_SINGLE_AUTODISABLE("I21 Switch", AFE_CONN5, 21, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I23 Switch", AFE_CONN5, 23, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I25 Switch", AFE_CONN5, 25, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I27 Switch", AFE_CONN5, 27, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I29 Switch", AFE_CONN5, 29, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I41 Switch", AFE_CONN5_1, 9, 1, 0),
};

static const struct snd_kcontrol_new mt8519_afe_o06_mix[] = {
	SOC_DAPM_SINGLE_AUTODISABLE("I24 Switch", AFE_CONN6, 24, 1, 0),
};

static const struct snd_kcontrol_new mt8519_afe_o07_mix[] = {
	SOC_DAPM_SINGLE_AUTODISABLE("I25 Switch", AFE_CONN7, 25, 1, 0),
};

static const struct snd_kcontrol_new mt8519_afe_o08_mix[] = {
	SOC_DAPM_SINGLE_AUTODISABLE("I26 Switch", AFE_CONN8, 26, 1, 0),
};

static const struct snd_kcontrol_new mt8519_afe_o09_mix[] = {
	SOC_DAPM_SINGLE_AUTODISABLE("I27 Switch", AFE_CONN9, 27, 1, 0),
};

static const struct snd_kcontrol_new mt8519_afe_o10_mix[] = {
	SOC_DAPM_SINGLE_AUTODISABLE("I28 Switch", AFE_CONN10, 28, 1, 0),
};

static const struct snd_kcontrol_new mt8519_afe_o11_mix[] = {
	SOC_DAPM_SINGLE_AUTODISABLE("I29 Switch", AFE_CONN11, 29, 1, 0),
};

static const struct snd_kcontrol_new mt8519_afe_o12_mix[] = {
	SOC_DAPM_SINGLE_AUTODISABLE("I18 Switch", AFE_CONN12, 18, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I20 Switch", AFE_CONN12, 20, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I22 Switch", AFE_CONN12, 22, 1, 0),
};

static const struct snd_kcontrol_new mt8519_afe_o13_mix[] = {
	SOC_DAPM_SINGLE_AUTODISABLE("I19 Switch", AFE_CONN13, 19, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I21 Switch", AFE_CONN13, 21, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I23 Switch", AFE_CONN13, 23, 1, 0),
};

static const struct snd_kcontrol_new mt8519_afe_o14_mix[] = {
	SOC_DAPM_SINGLE_AUTODISABLE("I12 Switch", AFE_CONN14, 12, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I42 Switch", AFE_CONN14_1, 10, 1, 0),
};

static const struct snd_kcontrol_new mt8519_afe_o15_mix[] = {
	SOC_DAPM_SINGLE_AUTODISABLE("I13 Switch", AFE_CONN15, 13, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I43 Switch", AFE_CONN15_1, 11, 1, 0),
};

static const struct snd_kcontrol_new mt8519_afe_o16_mix[] = {
	SOC_DAPM_SINGLE_AUTODISABLE("I12 Switch", AFE_CONN16, 12, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I42 Switch", AFE_CONN16_1, 10, 1, 0),
};

static const struct snd_kcontrol_new mt8519_afe_o17_mix[] = {
	SOC_DAPM_SINGLE_AUTODISABLE("I13 Switch", AFE_CONN17, 13, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I43 Switch", AFE_CONN17_1, 11, 1, 0),
};

static const struct snd_kcontrol_new mt8519_afe_o18_mix[] = {
	SOC_DAPM_SINGLE_AUTODISABLE("I12 Switch", AFE_CONN18, 12, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I42 Switch", AFE_CONN18_1, 10, 1, 0),
};

static const struct snd_kcontrol_new mt8519_afe_o19_mix[] = {
	SOC_DAPM_SINGLE_AUTODISABLE("I13 Switch", AFE_CONN19, 13, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I43 Switch", AFE_CONN19_1, 11, 1, 0),
};

static const struct snd_kcontrol_new mt8519_afe_o26_mix[] = {
	SOC_DAPM_SINGLE_AUTODISABLE("I12 Switch", AFE_CONN26, 12, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I40 Switch", AFE_CONN26_1, 8, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I42 Switch", AFE_CONN26_1, 10, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I43 Switch", AFE_CONN26_1, 11, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I44 Switch", AFE_CONN26_1, 12, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I45 Switch", AFE_CONN26_1, 13, 1, 0),
};

static const struct snd_kcontrol_new mt8519_afe_o27_mix[] = {
	SOC_DAPM_SINGLE_AUTODISABLE("I13 Switch", AFE_CONN27, 13, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I41 Switch", AFE_CONN27_1, 9, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I42 Switch", AFE_CONN27_1, 10, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I43 Switch", AFE_CONN27_1, 11, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I44 Switch", AFE_CONN27_1, 12, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I45 Switch", AFE_CONN27_1, 13, 1, 0),
};

static const struct snd_kcontrol_new mt8519_afe_o28_mix[] = {
	SOC_DAPM_SINGLE_AUTODISABLE("I14 Switch", AFE_CONN28, 14, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I22 Switch", AFE_CONN28, 22, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I40 Switch", AFE_CONN28_1, 8, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I42 Switch", AFE_CONN28_1, 10, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I43 Switch", AFE_CONN28_1, 11, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I44 Switch", AFE_CONN28_1, 12, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I45 Switch", AFE_CONN28_1, 13, 1, 0),
};

static const struct snd_kcontrol_new mt8519_afe_o29_mix[] = {
	SOC_DAPM_SINGLE_AUTODISABLE("I15 Switch", AFE_CONN29, 15, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I23 Switch", AFE_CONN29, 23, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I40 Switch", AFE_CONN29_1, 8, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I42 Switch", AFE_CONN29_1, 10, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I43 Switch", AFE_CONN29_1, 11, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I44 Switch", AFE_CONN29_1, 12, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I45 Switch", AFE_CONN29_1, 13, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I41 Switch", AFE_CONN29_1, 9, 1, 0),
};

static const struct snd_kcontrol_new mt8519_afe_o30_mix[] = {
	SOC_DAPM_SINGLE_AUTODISABLE("I16 Switch", AFE_CONN30, 16, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I22 Switch", AFE_CONN30, 22, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I26 Switch", AFE_CONN30, 26, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I27 Switch", AFE_CONN30, 27, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I40 Switch", AFE_CONN30_1, 8, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I41 Switch", AFE_CONN30_1, 9, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I46 Switch", AFE_CONN30_1, 14, 1, 0),
};

static const struct snd_kcontrol_new mt8519_afe_o31_mix[] = {
	SOC_DAPM_SINGLE_AUTODISABLE("I17 Switch", AFE_CONN31, 17, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I23 Switch", AFE_CONN31, 23, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I27 Switch", AFE_CONN31, 27, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I28 Switch", AFE_CONN31, 28, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I41 Switch", AFE_CONN31_1, 9, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I47 Switch", AFE_CONN31_1, 15, 1, 0),
};

static const struct snd_kcontrol_new mt8519_afe_o32_mix[] = {
	SOC_DAPM_SINGLE_AUTODISABLE("I18 Switch", AFE_CONN32, 18, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I22 Switch", AFE_CONN32, 22, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I26 Switch", AFE_CONN32, 26, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I28 Switch", AFE_CONN32, 28, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I29 Switch", AFE_CONN32, 29, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I40 Switch", AFE_CONN32_1, 8, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I42 Switch", AFE_CONN32_1, 10, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I48 Switch", AFE_CONN32_1, 16, 1, 0),
};

static const struct snd_kcontrol_new mt8519_afe_o33_mix[] = {
	SOC_DAPM_SINGLE_AUTODISABLE("I19 Switch", AFE_CONN33, 19, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I23 Switch", AFE_CONN33, 23, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I27 Switch", AFE_CONN33, 27, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I29 Switch", AFE_CONN33, 29, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I41 Switch", AFE_CONN33_1, 9, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I43 Switch", AFE_CONN33_1, 11, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I49 Switch", AFE_CONN33_1, 17, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I58 Switch", AFE_CONN33_1, 26, 1, 0),
};

static const struct snd_kcontrol_new mt8519_afe_o34_mix[] = {
	SOC_DAPM_SINGLE_AUTODISABLE("I12 Switch", AFE_CONN34, 12, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I22 Switch", AFE_CONN34, 22, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I24 Switch", AFE_CONN34, 24, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I28 Switch", AFE_CONN34, 28, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I44 Switch", AFE_CONN34_1, 12, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I50 Switch", AFE_CONN34_1, 18, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I59 Switch", AFE_CONN34_1, 27, 1, 0),
};

static const struct snd_kcontrol_new mt8519_afe_o35_mix[] = {
	SOC_DAPM_SINGLE_AUTODISABLE("I12 Switch", AFE_CONN35, 12, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I13 Switch", AFE_CONN35, 13, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I23 Switch", AFE_CONN35, 23, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I25 Switch", AFE_CONN35, 25, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I29 Switch", AFE_CONN35, 29, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I45 Switch", AFE_CONN35_1, 13, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I51 Switch", AFE_CONN35_1, 19, 1, 0),
};

static const struct snd_kcontrol_new mt8519_afe_o36_mix[] = {
	SOC_DAPM_SINGLE_AUTODISABLE("I12 Switch", AFE_CONN36, 12, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I13 Switch", AFE_CONN36, 13, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I14 Switch", AFE_CONN36, 14, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I24 Switch", AFE_CONN36, 24, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I52 Switch", AFE_CONN36_1, 20, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I58 Switch", AFE_CONN36_1, 26, 1, 0),
};

static const struct snd_kcontrol_new mt8519_afe_o37_mix[] = {
	SOC_DAPM_SINGLE_AUTODISABLE("I13 Switch", AFE_CONN37, 13, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I14 Switch", AFE_CONN37, 14, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I15 Switch", AFE_CONN37, 15, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I25 Switch", AFE_CONN37, 25, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I53 Switch", AFE_CONN37_1, 21, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I59 Switch", AFE_CONN37_1, 27, 1, 0),
};

static const struct snd_kcontrol_new mt8519_afe_o38_mix[] = {
	SOC_DAPM_SINGLE_AUTODISABLE("I12 Switch", AFE_CONN38, 12, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I14 Switch", AFE_CONN38, 14, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I15 Switch", AFE_CONN38, 15, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I16 Switch", AFE_CONN38, 16, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I54 Switch", AFE_CONN38_1, 22, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I26 Switch", AFE_CONN38, 26, 1, 0),
};

static const struct snd_kcontrol_new mt8519_afe_o39_mix[] = {
	SOC_DAPM_SINGLE_AUTODISABLE("I13 Switch", AFE_CONN39, 13, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I15 Switch", AFE_CONN39, 15, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I16 Switch", AFE_CONN39, 16, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I17 Switch", AFE_CONN39, 17, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I55 Switch", AFE_CONN39_1, 23, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I27 Switch", AFE_CONN39, 27, 1, 0),
};

static const struct snd_kcontrol_new mt8519_afe_o40_mix[] = {
	SOC_DAPM_SINGLE_AUTODISABLE("I14 Switch", AFE_CONN40, 14, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I18 Switch", AFE_CONN40, 18, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I56 Switch", AFE_CONN40_1, 24, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I28 Switch", AFE_CONN40, 28, 1, 0),
};

static const struct snd_kcontrol_new mt8519_afe_o41_mix[] = {
	SOC_DAPM_SINGLE_AUTODISABLE("I15 Switch", AFE_CONN41, 15, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I19 Switch", AFE_CONN41, 19, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I57 Switch", AFE_CONN41_1, 25, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I29 Switch", AFE_CONN41, 29, 1, 0),
};

static const char * const ul3_mux_text[] = {
	"Interconn", "Direct",
};

static SOC_ENUM_SINGLE_DECL(ul3_mux_enum,
	ETDM_COWORK_CON1, 24, ul3_mux_text);

static const struct snd_kcontrol_new ul3_mux =
	SOC_DAPM_ENUM_EXT("UL3 Source", ul3_mux_enum,
		mt8519_snd_soc_dapm_get_enum_double,
		mt8519_snd_soc_dapm_put_enum_double);

static const struct snd_soc_dapm_widget mt8519_afe_pcm_widgets[] = {
	SND_SOC_DAPM_MIXER("I12", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_MIXER("I13", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_MIXER("I14", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_MIXER("I15", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_MIXER("I16", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_MIXER("I17", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_MIXER("I18", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_MIXER("I19", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_MIXER("I20", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_MIXER("I21", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_MIXER("I22", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_MIXER("I23", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_MIXER("I24", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_MIXER("I25", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_MIXER("I26", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_MIXER("I27", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_MIXER("I28", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_MIXER("I29", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_MIXER("I40", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_MIXER("I41", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_MIXER("I42", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_MIXER("I43", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_MIXER("I44", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_MIXER("I45", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_MIXER("I46", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_MIXER("I47", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_MIXER("I48", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_MIXER("I49", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_MIXER("I50", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_MIXER("I51", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_MIXER("I52", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_MIXER("I53", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_MIXER("I54", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_MIXER("I55", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_MIXER("I56", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_MIXER("I57", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_MIXER("I58", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_MIXER("I59", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_MIXER("I20V", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_MIXER("I21V", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_MIXER("I22V", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_MIXER("I23V", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_MIXER("I24V", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_MIXER("I25V", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_MIXER("I26V", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_MIXER("I27V", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_MIXER("I28V", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_MIXER("I29V", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_MIXER("I58V", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_MIXER("I59V", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_MIXER("I40V", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_MIXER("I41V", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_MIXER("O14_O15", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_MIXER("O04", SND_SOC_NOPM, 0, 0,
			   mt8519_afe_o04_mix, ARRAY_SIZE(mt8519_afe_o04_mix)),
	SND_SOC_DAPM_MIXER("O05", SND_SOC_NOPM, 0, 0,
			   mt8519_afe_o05_mix, ARRAY_SIZE(mt8519_afe_o05_mix)),
	SND_SOC_DAPM_MIXER("O06", SND_SOC_NOPM, 0, 0,
			   mt8519_afe_o06_mix, ARRAY_SIZE(mt8519_afe_o06_mix)),
	SND_SOC_DAPM_MIXER("O07", SND_SOC_NOPM, 0, 0,
			   mt8519_afe_o07_mix, ARRAY_SIZE(mt8519_afe_o07_mix)),
	SND_SOC_DAPM_MIXER("O08", SND_SOC_NOPM, 0, 0,
			   mt8519_afe_o08_mix, ARRAY_SIZE(mt8519_afe_o08_mix)),
	SND_SOC_DAPM_MIXER("O09", SND_SOC_NOPM, 0, 0,
			   mt8519_afe_o09_mix, ARRAY_SIZE(mt8519_afe_o09_mix)),
	SND_SOC_DAPM_MIXER("O10", SND_SOC_NOPM, 0, 0,
			   mt8519_afe_o10_mix, ARRAY_SIZE(mt8519_afe_o10_mix)),
	SND_SOC_DAPM_MIXER("O11", SND_SOC_NOPM, 0, 0,
			   mt8519_afe_o11_mix, ARRAY_SIZE(mt8519_afe_o11_mix)),
	SND_SOC_DAPM_MIXER("O12", SND_SOC_NOPM, 0, 0,
			   mt8519_afe_o12_mix, ARRAY_SIZE(mt8519_afe_o12_mix)),
	SND_SOC_DAPM_MIXER("O13", SND_SOC_NOPM, 0, 0,
			   mt8519_afe_o13_mix, ARRAY_SIZE(mt8519_afe_o13_mix)),
	SND_SOC_DAPM_MIXER("O14", SND_SOC_NOPM, 0, 0,
			   mt8519_afe_o14_mix, ARRAY_SIZE(mt8519_afe_o14_mix)),
	SND_SOC_DAPM_MIXER("O15", SND_SOC_NOPM, 0, 0,
			   mt8519_afe_o15_mix, ARRAY_SIZE(mt8519_afe_o15_mix)),
	SND_SOC_DAPM_MIXER("O16", SND_SOC_NOPM, 0, 0,
			   mt8519_afe_o16_mix, ARRAY_SIZE(mt8519_afe_o16_mix)),
	SND_SOC_DAPM_MIXER("O17", SND_SOC_NOPM, 0, 0,
			   mt8519_afe_o17_mix, ARRAY_SIZE(mt8519_afe_o17_mix)),
	SND_SOC_DAPM_MIXER("O18", SND_SOC_NOPM, 0, 0,
			   mt8519_afe_o18_mix, ARRAY_SIZE(mt8519_afe_o18_mix)),
	SND_SOC_DAPM_MIXER("O19", SND_SOC_NOPM, 0, 0,
			   mt8519_afe_o19_mix, ARRAY_SIZE(mt8519_afe_o19_mix)),
	SND_SOC_DAPM_MIXER("O26", SND_SOC_NOPM, 0, 0,
			   mt8519_afe_o26_mix, ARRAY_SIZE(mt8519_afe_o26_mix)),
	SND_SOC_DAPM_MIXER("O27", SND_SOC_NOPM, 0, 0,
			   mt8519_afe_o27_mix, ARRAY_SIZE(mt8519_afe_o27_mix)),
	SND_SOC_DAPM_MIXER("O28", SND_SOC_NOPM, 0, 0,
			   mt8519_afe_o28_mix, ARRAY_SIZE(mt8519_afe_o28_mix)),
	SND_SOC_DAPM_MIXER("O29", SND_SOC_NOPM, 0, 0,
			   mt8519_afe_o29_mix, ARRAY_SIZE(mt8519_afe_o29_mix)),
	SND_SOC_DAPM_MIXER("O30", SND_SOC_NOPM, 0, 0,
			   mt8519_afe_o30_mix, ARRAY_SIZE(mt8519_afe_o30_mix)),
	SND_SOC_DAPM_MIXER("O31", SND_SOC_NOPM, 0, 0,
			   mt8519_afe_o31_mix, ARRAY_SIZE(mt8519_afe_o31_mix)),
	SND_SOC_DAPM_MIXER("O32", SND_SOC_NOPM, 0, 0,
			   mt8519_afe_o32_mix, ARRAY_SIZE(mt8519_afe_o32_mix)),
	SND_SOC_DAPM_MIXER("O33", SND_SOC_NOPM, 0, 0,
			   mt8519_afe_o33_mix, ARRAY_SIZE(mt8519_afe_o33_mix)),
	SND_SOC_DAPM_MIXER("O34", SND_SOC_NOPM, 0, 0,
			   mt8519_afe_o34_mix, ARRAY_SIZE(mt8519_afe_o34_mix)),
	SND_SOC_DAPM_MIXER("O35", SND_SOC_NOPM, 0, 0,
			   mt8519_afe_o35_mix, ARRAY_SIZE(mt8519_afe_o35_mix)),
	SND_SOC_DAPM_MIXER("O36", SND_SOC_NOPM, 0, 0,
			   mt8519_afe_o36_mix, ARRAY_SIZE(mt8519_afe_o36_mix)),
	SND_SOC_DAPM_MIXER("O37", SND_SOC_NOPM, 0, 0,
			   mt8519_afe_o37_mix, ARRAY_SIZE(mt8519_afe_o37_mix)),
	SND_SOC_DAPM_MIXER("O38", SND_SOC_NOPM, 0, 0,
			   mt8519_afe_o38_mix, ARRAY_SIZE(mt8519_afe_o38_mix)),
	SND_SOC_DAPM_MIXER("O39", SND_SOC_NOPM, 0, 0,
			   mt8519_afe_o39_mix, ARRAY_SIZE(mt8519_afe_o39_mix)),
	SND_SOC_DAPM_MIXER("O40", SND_SOC_NOPM, 0, 0,
			   mt8519_afe_o40_mix, ARRAY_SIZE(mt8519_afe_o40_mix)),
	SND_SOC_DAPM_MIXER("O41", SND_SOC_NOPM, 0, 0,
			   mt8519_afe_o41_mix, ARRAY_SIZE(mt8519_afe_o41_mix)),
	SND_SOC_DAPM_INPUT("Virtual_DL_Input"),
	SND_SOC_DAPM_INPUT("ETDM1 In"),
	SND_SOC_DAPM_OUTPUT("ETDM2 Out"),
	SND_SOC_DAPM_INPUT("ETDM2 In"),
	SND_SOC_DAPM_MUX("UL3 Mux", SND_SOC_NOPM, 0, 0, &ul3_mux),
};

static const struct snd_soc_dapm_route mt8519_afe_pcm_routes[] = {
	{"I22", NULL, "DLM"},
	{"I23", NULL, "DLM"},
	{"I24", NULL, "DLM"},
	{"I25", NULL, "DLM"},
	{"I26", NULL, "DLM"},
	{"I27", NULL, "DLM"},
	{"I28", NULL, "DLM"},
	{"I29", NULL, "DLM"},
	{"O04", "I22 Switch", "I22"},
	{"O04", "I24 Switch", "I24"},
	{"O04", "I26 Switch", "I26"},
	{"O04", "I28 Switch", "I28"},
	{"O05", "I23 Switch", "I23"},
	{"O05", "I25 Switch", "I25"},
	{"O05", "I27 Switch", "I27"},
	{"O05", "I29 Switch", "I29"},
	{"O06", "I24 Switch", "I24"},
	{"O07", "I25 Switch", "I25"},
	{"O08", "I26 Switch", "I26"},
	{"O09", "I27 Switch", "I27"},
	{"O10", "I28 Switch", "I28"},
	{"O11", "I29 Switch", "I29"},
	{"ETDM2 Playback", NULL, "O04"},
	{"ETDM2 Playback", NULL, "O05"},
	{"ETDM2 Playback", NULL, "O06"},
	{"ETDM2 Playback", NULL, "O07"},
	{"ETDM2 Playback", NULL, "O08"},
	{"ETDM2 Playback", NULL, "O09"},
	{"ETDM2 Playback", NULL, "O10"},
	{"ETDM2 Playback", NULL, "O11"},
	{"ETDM2 Out", NULL, "ETDM2 Playback"},
	{"I40", NULL, "DL2"},
	{"I41", NULL, "DL2"},
	{"O04", "I40 Switch", "I40"},
	{"O05", "I41 Switch", "I41"},
	{"I20", NULL, "DL3"},
	{"I21", NULL, "DL3"},
	{"O04", "I20 Switch", "I20"},
	{"O05", "I21 Switch", "I21"},
	{"UL9", NULL, "O26"},
	{"UL9", NULL, "O27"},
	{"UL9", NULL, "O28"},
	{"UL9", NULL, "O29"},
	{"UL9", NULL, "O30"},
	{"UL9", NULL, "O31"},
	{"UL9", NULL, "O32"},
	{"UL9", NULL, "O33"},
	{"UL9", NULL, "O34"},
	{"UL9", NULL, "O35"},
	{"UL9", NULL, "O36"},
	{"UL9", NULL, "O37"},
	{"UL9", NULL, "O38"},
	{"UL9", NULL, "O39"},
	{"UL9", NULL, "O40"},
	{"UL9", NULL, "O41"},
	{"UL2", NULL, "O34"},
	{"UL2", NULL, "O35"},
	{"UL2", NULL, "O36"},
	{"UL2", NULL, "O37"},
	{"UL2", NULL, "O38"},
	{"UL2", NULL, "O39"},
	{"UL2", NULL, "O40"},
	{"UL2", NULL, "O41"},
	{"UL2", NULL, "O18"},
	{"UL2", NULL, "O19"},
	{"O26", "I12 Switch", "I12"},
	{"O27", "I13 Switch", "I13"},
	{"O28", "I14 Switch", "I14"},
	{"O29", "I15 Switch", "I15"},
	{"O30", "I16 Switch", "I16"},
	{"O31", "I17 Switch", "I17"},
	{"O32", "I18 Switch", "I18"},
	{"O33", "I19 Switch", "I19"},
	{"O34", "I12 Switch", "I12"},
	{"O35", "I13 Switch", "I13"},
	{"O36", "I14 Switch", "I14"},
	{"O37", "I15 Switch", "I15"},
	{"O38", "I16 Switch", "I16"},
	{"O39", "I17 Switch", "I17"},
	{"O40", "I18 Switch", "I18"},
	{"O41", "I19 Switch", "I19"},
	{"O18", "I12 Switch", "I12"},
	{"O19", "I13 Switch", "I13"},
	{"O18", "I42 Switch", "I42"},
	{"O19", "I43 Switch", "I43"},
	{"I12", NULL, "ETDM2 Capture"},
	{"I13", NULL, "ETDM2 Capture"},
	{"I14", NULL, "ETDM2 Capture"},
	{"I15", NULL, "ETDM2 Capture"},
	{"I16", NULL, "ETDM2 Capture"},
	{"I17", NULL, "ETDM2 Capture"},
	{"I18", NULL, "ETDM2 Capture"},
	{"I19", NULL, "ETDM2 Capture"},
	{"ETDM2 Capture", NULL, "ETDM2 In"},
	{"O26", "I42 Switch", "I42"},
	{"O27", "I43 Switch", "I43"},
	{"O28", "I44 Switch", "I44"},
	{"O29", "I42 Switch", "I42"},
	{"O29", "I43 Switch", "I43"},
	{"O29", "I44 Switch", "I44"},
	{"O29", "I45 Switch", "I45"},
	{"O30", "I46 Switch", "I46"},
	{"O31", "I47 Switch", "I47"},
	{"O32", "I48 Switch", "I48"},
	{"O33", "I49 Switch", "I49"},
	{"O34", "I50 Switch", "I50"},
	{"O35", "I51 Switch", "I51"},
	{"O36", "I52 Switch", "I52"},
	{"O37", "I53 Switch", "I53"},
	{"O38", "I54 Switch", "I54"},
	{"O39", "I55 Switch", "I55"},
	{"O40", "I56 Switch", "I56"},
	{"O41", "I57 Switch", "I57"},
	{"O26", "I43 Switch", "I43"},
	{"O26", "I44 Switch", "I44"},
	{"O26", "I45 Switch", "I45"},
	{"O27", "I42 Switch", "I42"},
	{"O27", "I45 Switch", "I45"},
	{"O28", "I42 Switch", "I42"},
	{"O28", "I43 Switch", "I43"},
	{"I42", NULL, "ETDM1 Capture"},
	{"I43", NULL, "ETDM1 Capture"},
	{"I44", NULL, "ETDM1 Capture"},
	{"I45", NULL, "ETDM1 Capture"},
	{"I46", NULL, "ETDM1 Capture"},
	{"I47", NULL, "ETDM1 Capture"},
	{"I48", NULL, "ETDM1 Capture"},
	{"I49", NULL, "ETDM1 Capture"},
	{"I50", NULL, "ETDM1 Capture"},
	{"I51", NULL, "ETDM1 Capture"},
	{"I52", NULL, "ETDM1 Capture"},
	{"I53", NULL, "ETDM1 Capture"},
	{"I54", NULL, "ETDM1 Capture"},
	{"I55", NULL, "ETDM1 Capture"},
	{"I56", NULL, "ETDM1 Capture"},
	{"I57", NULL, "ETDM1 Capture"},
	{"ETDM1 Capture", NULL, "ETDM1 In"},
	{"O32", "I42 Switch", "I42"},
	{"O33", "I43 Switch", "I43"},
	{"O34", "I44 Switch", "I44"},
	{"O35", "I45 Switch", "I45"},
	{"O30", "I26 Switch", "I26V"},
	{"O31", "I27 Switch", "I27V"},
	{"O32", "I28 Switch", "I28V"},
	{"O33", "I29 Switch", "I29V"},
	{"O30", "I40 Switch", "I40V"},
	{"O31", "I41 Switch", "I41V"},
	{"O30", "I27 Switch", "I27V"},
	{"O31", "I28 Switch", "I28V"},
	{"O32", "I29 Switch", "I29V"},
	{"O33", "I58 Switch", "I58V"},
	{"O34", "I59 Switch", "I59V"},
	{"O35", "I12 Switch", "I12"},
	{"O36", "I13 Switch", "I13"},
	{"O37", "I14 Switch", "I14"},
	{"O38", "I15 Switch", "I15"},
	{"O39", "I16 Switch", "I16"},
	{"O36", "I12 Switch", "I12"},
	{"O37", "I13 Switch", "I13"},
	{"O38", "I14 Switch", "I14"},
	{"O39", "I15 Switch", "I15"},
	{"O12", "I18 Switch", "I18"},
	{"O13", "I19 Switch", "I19"},
	{"UL8", NULL, "ETDM1 Capture"},
	{"O14", "I12 Switch", "I12"},
	{"O15", "I13 Switch", "I13"},
	{"O16", "I12 Switch", "I12"},
	{"O17", "I13 Switch", "I13"},
	{"O14", "I42 Switch", "I42"},
	{"O15", "I43 Switch", "I43"},
	{"O16", "I42 Switch", "I42"},
	{"O17", "I43 Switch", "I43"},
	{"UL10", NULL, "O12"},
	{"UL10", NULL, "O13"},
	{"O14_O15", NULL, "O14"},
	{"O14_O15", NULL, "O15"},
	{"UL3 Mux", "Interconn", "O14_O15"},
	{"UL3 Mux", "Direct", "ETDM2 Capture"},
	{"UL3", NULL, "UL3 Mux"},
	{"UL4", NULL, "O16"},
	{"UL4", NULL, "O17"},
	{"VIRTUAL_DL_SRC", NULL, "Virtual_DL_Input"},
	{"I20V", NULL, "VIRTUAL_DL_SRC"},
	{"I21V", NULL, "VIRTUAL_DL_SRC"},
	{"I22V", NULL, "VIRTUAL_DL_SRC"},
	{"I23V", NULL, "VIRTUAL_DL_SRC"},
	{"I24V", NULL, "VIRTUAL_DL_SRC"},
	{"I25V", NULL, "VIRTUAL_DL_SRC"},
	{"I26V", NULL, "VIRTUAL_DL_SRC"},
	{"I27V", NULL, "VIRTUAL_DL_SRC"},
	{"I28V", NULL, "VIRTUAL_DL_SRC"},
	{"I29V", NULL, "VIRTUAL_DL_SRC"},
	{"I58V", NULL, "VIRTUAL_DL_SRC"},
	{"I59V", NULL, "VIRTUAL_DL_SRC"},
	{"I40V", NULL, "VIRTUAL_DL_SRC"},
	{"I41V", NULL, "VIRTUAL_DL_SRC"},
	{"O12", "I20 Switch", "I20V"},
	{"O13", "I21 Switch", "I21V"},
	{"O12", "I22 Switch", "I22V"},
	{"O13", "I23 Switch", "I23V"},
	{"O28", "I22 Switch", "I22V"},
	{"O29", "I23 Switch", "I23V"},
	{"O30", "I22 Switch", "I22V"},
	{"O31", "I23 Switch", "I23V"},
	{"O32", "I22 Switch", "I22V"},
	{"O33", "I23 Switch", "I23V"},
	{"O34", "I22 Switch", "I22V"},
	{"O35", "I23 Switch", "I23V"},
	{"O36", "I24 Switch", "I24V"},
	{"O37", "I25 Switch", "I25V"},
	{"O38", "I26 Switch", "I26V"},
	{"O39", "I27 Switch", "I27V"},
	{"O40", "I28 Switch", "I28V"},
	{"O41", "I29 Switch", "I29V"},
	{"O32", "I26 Switch", "I26V"},
	{"O33", "I27 Switch", "I27V"},
	{"O34", "I28 Switch", "I28V"},
	{"O35", "I29 Switch", "I29V"},
	{"O38", "I12 Switch", "I12"},
	{"O39", "I13 Switch", "I13"},
	{"O40", "I14 Switch", "I14"},
	{"O41", "I15 Switch", "I15"},
	{"O32", "I40 Switch", "I40V"},
	{"O33", "I41 Switch", "I41V"},
	{"O26", "I40 Switch", "I40V"},
	{"O27", "I41 Switch", "I41V"},
	{"O36", "I58 Switch", "I58V"},
	{"O37", "I59 Switch", "I59V"},
	{"O34", "I24 Switch", "I24V"},
	{"O35", "I25 Switch", "I25V"},
	{"O29", "I40 Switch", "I40"},
	{"O30", "I41 Switch", "I41"},
	{"O27", "I44 Switch", "I44"},
	{"O28", "I45 Switch", "I45"},
};

static const struct mtk_base_memif_data memif_data[] = {
	{
		.name = "DLM",
		.id = MT8519_AFE_MEMIF_DLM,
		.reg_ofs_base = AFE_DL10_BASE,
		.reg_ofs_cur = AFE_DL10_CUR,
		.fs_reg = AFE_MEMIF_AGENT_FS_CON1,
		.fs_shift = 20,
		.fs_maskbit = 0x1f,
		.mono_reg = -1,
		.mono_shift = -1,
		.hd_reg = AFE_DL10_CON0,
		.hd_shift = 5,
		.enable_reg = AFE_DAC_CON0,
		.enable_shift = 26,
		.msb_reg = AFE_NORMAL_BASE_ADR_MSB,
		.msb_shift = 26,
		.msb_end_reg = AFE_NORMAL_END_ADR_MSB,
		.msb_end_shift = 26,
		.agent_disable_reg = AUDIO_TOP_CON5,
		.agent_disable_shift = 26,
		.ch_num_reg = AFE_DL10_CON0,
		.ch_num_shift = 0,
		.ch_num_maskbit = 0x1f,
		.int_odd_flag_reg = -1,
		.int_odd_flag_shift = -1,
	}, {
		.name = "DL2",
		.id = MT8519_AFE_MEMIF_DL2,
		.reg_ofs_base = AFE_DL2_BASE,
		.reg_ofs_cur = AFE_DL2_CUR,
		.fs_reg = AFE_MEMIF_AGENT_FS_CON0,
		.fs_shift = 10,
		.fs_maskbit = 0x1f,
		.mono_reg = -1,
		.mono_shift = -1,
		.hd_reg = AFE_DL2_CON0,
		.hd_shift = 5,
		.enable_reg = AFE_DAC_CON0,
		.enable_shift = 18,
		.msb_reg = AFE_NORMAL_BASE_ADR_MSB,
		.msb_shift = 18,
		.msb_end_reg = AFE_NORMAL_END_ADR_MSB,
		.msb_end_shift = 18,
		.agent_disable_reg = AUDIO_TOP_CON5,
		.agent_disable_shift = 18,
		.ch_num_reg = AFE_DL2_CON0,
		.ch_num_shift = 0,
		.ch_num_maskbit = 0x1f,
		.int_odd_flag_reg = -1,
		.int_odd_flag_shift = -1,
	}, {
		.name = "DL3",
		.id = MT8519_AFE_MEMIF_DL3,
		.reg_ofs_base = AFE_DL3_BASE,
		.reg_ofs_cur = AFE_DL3_CUR,
		.fs_reg = AFE_MEMIF_AGENT_FS_CON0,
		.fs_shift = 15,
		.fs_maskbit = 0x1f,
		.mono_reg = -1,
		.mono_shift = -1,
		.hd_reg = AFE_DL3_CON0,
		.hd_shift = 5,
		.enable_reg = AFE_DAC_CON0,
		.enable_shift = 19,
		.msb_reg = AFE_NORMAL_BASE_ADR_MSB,
		.msb_shift = 19,
		.msb_end_reg = AFE_NORMAL_END_ADR_MSB,
		.msb_end_shift = 19,
		.agent_disable_reg = AUDIO_TOP_CON5,
		.agent_disable_shift = 19,
		.ch_num_reg = AFE_DL3_CON0,
		.ch_num_shift = 0,
		.ch_num_maskbit = 0x1f,
		.int_odd_flag_reg = -1,
		.int_odd_flag_shift = -1,
	}, {
		.name = "DL6",
		.id = MT8519_AFE_MEMIF_DL6,
		.reg_ofs_base = AFE_DL6_BASE,
		.reg_ofs_cur = AFE_DL6_CUR,
		.fs_reg = AFE_MEMIF_AGENT_FS_CON1,
		.fs_shift = 0,
		.fs_maskbit = 0x1f,
		.mono_reg = -1,
		.mono_shift = -1,
		.hd_reg = AFE_DL6_CON0,
		.hd_shift = 5,
		.enable_reg = AFE_DAC_CON0,
		.enable_shift = 22,
		.msb_reg = AFE_NORMAL_BASE_ADR_MSB,
		.msb_shift = 22,
		.msb_end_reg = AFE_NORMAL_END_ADR_MSB,
		.msb_end_shift = 22,
		.agent_disable_reg = AUDIO_TOP_CON5,
		.agent_disable_shift = 22,
		.ch_num_reg = AFE_DL6_CON0,
		.ch_num_shift = 0,
		.ch_num_maskbit = 0x1f,
		.int_odd_flag_reg = -1,
		.int_odd_flag_shift = -1,
	}, {
		.name = "UL1",
		.id = MT8519_AFE_MEMIF_UL1,
		.reg_ofs_base = AFE_UL1_BASE,
		.reg_ofs_cur = AFE_UL1_CUR,
		.fs_reg = AFE_MEMIF_AGENT_FS_CON2,
		.fs_shift = 0,
		.fs_maskbit = 0x1f,
		.mono_reg = AFE_UL1_CON0,
		.mono_shift = 16,
		.hd_reg = AFE_UL1_CON0,
		.hd_shift = 5,
		.enable_reg = AFE_DAC_CON0,
		.enable_shift = 1,
		.msb_reg = AFE_NORMAL_BASE_ADR_MSB,
		.msb_shift = 0,
		.msb_end_reg = AFE_NORMAL_END_ADR_MSB,
		.msb_end_shift = 0,
		.agent_disable_reg = AUDIO_TOP_CON5,
		.agent_disable_shift = 0,
		.ch_num_reg = -1,
		.ch_num_shift = -1,
		.ch_num_maskbit = -1,
		.int_odd_flag_reg = AFE_UL1_CON0,
		.int_odd_flag_shift = 0,
	}, {
		.name = "UL2",
		.id = MT8519_AFE_MEMIF_UL2,
		.reg_ofs_base = AFE_UL2_BASE,
		.reg_ofs_cur = AFE_UL2_CUR,
		.fs_reg = AFE_MEMIF_AGENT_FS_CON2,
		.fs_shift = 5,
		.fs_maskbit = 0x1f,
		.mono_reg = AFE_UL2_CON0,
		.mono_shift = 16,
		.hd_reg = AFE_UL2_CON0,
		.hd_shift = 5,
		.enable_reg = AFE_DAC_CON0,
		.enable_shift = 2,
		.msb_reg = AFE_NORMAL_BASE_ADR_MSB,
		.msb_shift = 1,
		.msb_end_reg = AFE_NORMAL_END_ADR_MSB,
		.msb_end_shift = 1,
		.agent_disable_reg = AUDIO_TOP_CON5,
		.agent_disable_shift = 1,
		.ch_num_reg = -1,
		.ch_num_shift = -1,
		.ch_num_maskbit = -1,
		.int_odd_flag_reg = AFE_UL2_CON0,
		.int_odd_flag_shift = 0,
	}, {
		.name = "UL3",
		.id = MT8519_AFE_MEMIF_UL3,
		.reg_ofs_base = AFE_UL3_BASE,
		.reg_ofs_cur = AFE_UL3_CUR,
		.fs_reg = AFE_MEMIF_AGENT_FS_CON2,
		.fs_shift = 10,
		.fs_maskbit = 0x1f,
		.mono_reg = AFE_UL3_CON0,
		.mono_shift = 16,
		.hd_reg = AFE_UL3_CON0,
		.hd_shift = 5,
		.enable_reg = AFE_DAC_CON0,
		.enable_shift = 3,
		.msb_reg = AFE_NORMAL_BASE_ADR_MSB,
		.msb_shift = 2,
		.msb_end_reg = AFE_NORMAL_END_ADR_MSB,
		.msb_end_shift = 2,
		.agent_disable_reg = AUDIO_TOP_CON5,
		.agent_disable_shift = 2,
		.ch_num_reg = -1,
		.ch_num_shift = -1,
		.ch_num_maskbit = -1,
		.int_odd_flag_reg = AFE_UL3_CON0,
		.int_odd_flag_shift = 0,
	}, {
		.name = "UL4",
		.id = MT8519_AFE_MEMIF_UL4,
		.reg_ofs_base = AFE_UL4_BASE,
		.reg_ofs_cur = AFE_UL4_CUR,
		.fs_reg = AFE_MEMIF_AGENT_FS_CON2,
		.fs_shift = 15,
		.fs_maskbit = 0x1f,
		.mono_reg = AFE_UL4_CON0,
		.mono_shift = 16,
		.hd_reg = AFE_UL4_CON0,
		.hd_shift = 5,
		.enable_reg = AFE_DAC_CON0,
		.enable_shift = 4,
		.msb_reg = AFE_NORMAL_BASE_ADR_MSB,
		.msb_shift = 3,
		.msb_end_reg = AFE_NORMAL_END_ADR_MSB,
		.msb_end_shift = 3,
		.agent_disable_reg = AUDIO_TOP_CON5,
		.agent_disable_shift = 3,
		.ch_num_reg = -1,
		.ch_num_shift = -1,
		.ch_num_maskbit = -1,
		.int_odd_flag_reg = AFE_UL4_CON0,
		.int_odd_flag_shift = 0,
	}, {
		.name = "UL5",
		.id = MT8519_AFE_MEMIF_UL5,
		.reg_ofs_base = AFE_UL5_BASE,
		.reg_ofs_cur = AFE_UL5_CUR,
		.fs_reg = AFE_MEMIF_AGENT_FS_CON2,
		.fs_shift = 20,
		.fs_maskbit = 0x1f,
		.mono_reg = AFE_UL5_CON0,
		.mono_shift = 16,
		.hd_reg = AFE_UL5_CON0,
		.hd_shift = 5,
		.enable_reg = AFE_DAC_CON0,
		.enable_shift = 5,
		.msb_reg = AFE_NORMAL_BASE_ADR_MSB,
		.msb_shift = 4,
		.msb_end_reg = AFE_NORMAL_END_ADR_MSB,
		.msb_end_shift = 4,
		.agent_disable_reg = AUDIO_TOP_CON5,
		.agent_disable_shift = 4,
		.ch_num_reg = -1,
		.ch_num_shift = -1,
		.ch_num_maskbit = -1,
		.int_odd_flag_reg = AFE_UL5_CON0,
		.int_odd_flag_shift = 0,
	},  {
		.name = "UL8",
		.id = MT8519_AFE_MEMIF_UL8,
		.reg_ofs_base = AFE_UL8_BASE,
		.reg_ofs_cur = AFE_UL8_CUR,
		.fs_reg = AFE_MEMIF_AGENT_FS_CON3,
		.fs_shift = 5,
		.fs_maskbit = 0x1f,
		.mono_reg = AFE_UL8_CON0,
		.mono_shift = 16,
		.hd_reg = AFE_UL8_CON0,
		.hd_shift = 5,
		.enable_reg = AFE_DAC_CON0,
		.enable_shift = 8,
		.msb_reg = AFE_NORMAL_BASE_ADR_MSB,
		.msb_shift = 7,
		.msb_end_reg = AFE_NORMAL_END_ADR_MSB,
		.msb_end_shift = 7,
		.agent_disable_reg = AUDIO_TOP_CON5,
		.agent_disable_shift = 7,
		.ch_num_reg = -1,
		.ch_num_shift = -1,
		.ch_num_maskbit = -1,
		.int_odd_flag_reg = AFE_UL8_CON0,
		.int_odd_flag_shift = 0,
	}, {
		.name = "UL9",
		.id = MT8519_AFE_MEMIF_UL9,
		.reg_ofs_base = AFE_UL9_BASE,
		.reg_ofs_cur = AFE_UL9_CUR,
		.fs_reg = AFE_MEMIF_AGENT_FS_CON3,
		.fs_shift = 10,
		.fs_maskbit = 0x1f,
		.mono_reg = AFE_UL9_CON0,
		.mono_shift = 16,
		.hd_reg = AFE_UL9_CON0,
		.hd_shift = 5,
		.enable_reg = AFE_DAC_CON0,
		.enable_shift = 9,
		.msb_reg = AFE_NORMAL_BASE_ADR_MSB,
		.msb_shift = 8,
		.msb_end_reg = AFE_NORMAL_END_ADR_MSB,
		.msb_end_shift = 8,
		.agent_disable_reg = AUDIO_TOP_CON5,
		.agent_disable_shift = 8,
		.ch_num_reg = -1,
		.ch_num_shift = -1,
		.ch_num_maskbit = -1,
		.int_odd_flag_reg = AFE_UL9_CON0,
		.int_odd_flag_shift = 0,
	}, {
		.name = "UL10",
		.id = MT8519_AFE_MEMIF_UL10,
		.reg_ofs_base = AFE_UL10_BASE,
		.reg_ofs_cur = AFE_UL10_CUR,
		.fs_reg = AFE_MEMIF_AGENT_FS_CON3,
		.fs_shift = 15,
		.fs_maskbit = 0x1f,
		.mono_reg = AFE_UL10_CON0,
		.mono_shift = 16,
		.hd_reg = AFE_UL10_CON0,
		.hd_shift = 5,
		.enable_reg = AFE_DAC_CON0,
		.enable_shift = 10,
		.msb_reg = AFE_NORMAL_BASE_ADR_MSB,
		.msb_shift = 10,
		.msb_end_reg = AFE_NORMAL_END_ADR_MSB,
		.msb_end_shift = 10,
		.agent_disable_reg = AUDIO_TOP_CON5,
		.agent_disable_shift = 9,
		.ch_num_reg = -1,
		.ch_num_shift = -1,
		.ch_num_maskbit = -1,
		.int_odd_flag_reg = AFE_UL10_CON0,
		.int_odd_flag_shift = 0,
	},
};

static const struct mtk_base_irq_data irq_data[MT8519_AFE_IRQ_NUM] = {
	{
		.id = MT8519_AFE_IRQ1,
		.irq_cnt_reg = -1,
		.irq_cnt_shift = -1,
		.irq_cnt_maskbit = -1,
		.irq_en_reg = AFE_IRQ1_CON,
		.irq_en_shift = 31,
		.irq_fs_reg = -1,
		.irq_fs_shift = -1,
		.irq_fs_maskbit = -1,
		.irq_clr_reg = AFE_IRQ_MCU_CLR,
		.irq_clr_shift = 0,
		.irq_status_shift = 16,
	}, {
		.id = MT8519_AFE_IRQ2,
		.irq_cnt_reg = -1,
		.irq_cnt_shift = -1,
		.irq_cnt_maskbit = -1,
		.irq_en_reg = AFE_IRQ2_CON,
		.irq_en_shift = 31,
		.irq_fs_reg = -1,
		.irq_fs_shift = -1,
		.irq_fs_maskbit = -1,
		.irq_clr_reg = AFE_IRQ_MCU_CLR,
		.irq_clr_shift = 1,
		.irq_status_shift = 17,
	}, {
		.id = MT8519_AFE_IRQ3,
		.irq_cnt_reg = -1,
		.irq_cnt_shift = -1,
		.irq_cnt_maskbit = -1,
		.irq_en_reg = AFE_IRQ3_CON,
		.irq_en_shift = 31,
		.irq_fs_reg = -1,
		.irq_fs_shift = -1,
		.irq_fs_maskbit = -1,
		.irq_clr_reg = AFE_IRQ_MCU_CLR,
		.irq_clr_shift = 2,
		.irq_status_shift = 18,
	}, {
		.id = MT8519_AFE_IRQ4,
		.irq_cnt_reg = -1,
		.irq_cnt_shift = -1,
		.irq_cnt_maskbit = -1,
		.irq_en_reg = AFE_IRQ4_CON,
		.irq_en_shift = 31,
		.irq_fs_reg = -1,
		.irq_fs_shift = -1,
		.irq_fs_maskbit = -1,
		.irq_clr_reg = AFE_IRQ_MCU_CLR,
		.irq_clr_shift = 3,
		.irq_status_shift = 19,
	}, {
		.id = MT8519_AFE_IRQ5,
		.irq_cnt_reg = -1,
		.irq_cnt_shift = -1,
		.irq_cnt_maskbit = -1,
		.irq_en_reg = AFE_IRQ5_CON,
		.irq_en_shift = 31,
		.irq_fs_reg = -1,
		.irq_fs_shift = -1,
		.irq_fs_maskbit = -1,
		.irq_clr_reg = AFE_IRQ_MCU_CLR,
		.irq_clr_shift = 4,
		.irq_status_shift = 20,
	}, {
		.id = MT8519_AFE_IRQ6,
		.irq_cnt_reg = -1,
		.irq_cnt_shift = -1,
		.irq_cnt_maskbit = -1,
		.irq_en_reg = AFE_IRQ6_CON,
		.irq_en_shift = 31,
		.irq_fs_reg = -1,
		.irq_fs_shift = -1,
		.irq_fs_maskbit = -1,
		.irq_clr_reg = AFE_IRQ_MCU_CLR,
		.irq_clr_shift = 5,
		.irq_status_shift = 21,
	}, {
		.id = MT8519_AFE_IRQ7,
		.irq_cnt_reg = -1,
		.irq_cnt_shift = -1,
		.irq_cnt_maskbit = -1,
		.irq_en_reg = AFE_IRQ7_CON,
		.irq_en_shift = 31,
		.irq_fs_reg = -1,
		.irq_fs_shift = -1,
		.irq_fs_maskbit = -1,
		.irq_clr_reg = AFE_IRQ_MCU_CLR,
		.irq_clr_shift = 6,
		.irq_status_shift = 22,
	}, {
		.id = MT8519_AFE_IRQ8,
		.irq_cnt_reg = -1,
		.irq_cnt_shift = -1,
		.irq_cnt_maskbit = -1,
		.irq_en_reg = AFE_TSF_CON1,
		.irq_en_shift = 0,
		.irq_fs_reg = -1,
		.irq_fs_shift = -1,
		.irq_fs_maskbit = -1,
		.irq_clr_reg = AFE_IRQ_MCU_CLR,
		.irq_clr_shift = 7,
		.irq_status_shift = 23,
	}, {
		.id = MT8519_AFE_IRQ9,
		.irq_cnt_reg = -1,
		.irq_cnt_shift = -1,
		.irq_cnt_maskbit = -1,
		.irq_en_reg = AFE_TSF_CON1,
		.irq_en_shift = 1,
		.irq_fs_reg = -1,
		.irq_fs_shift = -1,
		.irq_fs_maskbit = -1,
		.irq_clr_reg = AFE_IRQ_MCU_CLR,
		.irq_clr_shift = 8,
		.irq_status_shift = 24,
	}, {
		.id = MT8519_AFE_IRQ10,
		.irq_cnt_reg = ASYS_IRQ1_CON,
		.irq_cnt_shift = 0,
		.irq_cnt_maskbit = 0xffffff,
		.irq_en_reg = ASYS_IRQ1_CON,
		.irq_en_shift = 31,
		.irq_fs_reg = ASYS_IRQ1_CON,
		.irq_fs_shift = 24,
		.irq_fs_maskbit = 0x1f,
		.irq_clr_reg = ASYS_IRQ_CLR,
		.irq_clr_shift = 0,
		.irq_status_shift = 0,
	}, {
		.id = MT8519_AFE_IRQ11,
		.irq_cnt_reg = ASYS_IRQ2_CON,
		.irq_cnt_shift = 0,
		.irq_cnt_maskbit = 0xffffff,
		.irq_en_reg = ASYS_IRQ2_CON,
		.irq_en_shift = 31,
		.irq_fs_reg = ASYS_IRQ2_CON,
		.irq_fs_shift = 24,
		.irq_fs_maskbit = 0x1f,
		.irq_clr_reg = ASYS_IRQ_CLR,
		.irq_clr_shift = 1,
		.irq_status_shift = 1,
	}, {
		.id = MT8519_AFE_IRQ12,
		.irq_cnt_reg = ASYS_IRQ3_CON,
		.irq_cnt_shift = 0,
		.irq_cnt_maskbit = 0xffffff,
		.irq_en_reg = ASYS_IRQ3_CON,
		.irq_en_shift = 31,
		.irq_fs_reg = ASYS_IRQ3_CON,
		.irq_fs_shift = 24,
		.irq_fs_maskbit = 0x1f,
		.irq_clr_reg = ASYS_IRQ_CLR,
		.irq_clr_shift = 2,
		.irq_status_shift = 2,
	}, {
		.id = MT8519_AFE_IRQ13,
		.irq_cnt_reg = ASYS_IRQ4_CON,
		.irq_cnt_shift = 0,
		.irq_cnt_maskbit = 0xffffff,
		.irq_en_reg = ASYS_IRQ4_CON,
		.irq_en_shift = 31,
		.irq_fs_reg = ASYS_IRQ4_CON,
		.irq_fs_shift = 24,
		.irq_fs_maskbit = 0x1f,
		.irq_clr_reg = ASYS_IRQ_CLR,
		.irq_clr_shift = 3,
		.irq_status_shift = 3,
	}, {
		.id = MT8519_AFE_IRQ14,
		.irq_cnt_reg = ASYS_IRQ5_CON,
		.irq_cnt_shift = 0,
		.irq_cnt_maskbit = 0xffffff,
		.irq_en_reg = ASYS_IRQ5_CON,
		.irq_en_shift = 31,
		.irq_fs_reg = ASYS_IRQ5_CON,
		.irq_fs_shift = 24,
		.irq_fs_maskbit = 0x1f,
		.irq_clr_reg = ASYS_IRQ_CLR,
		.irq_clr_shift = 4,
		.irq_status_shift = 4,
	}, {
		.id = MT8519_AFE_IRQ15,
		.irq_cnt_reg = ASYS_IRQ6_CON,
		.irq_cnt_shift = 0,
		.irq_cnt_maskbit = 0xffffff,
		.irq_en_reg = ASYS_IRQ6_CON,
		.irq_en_shift = 31,
		.irq_fs_reg = ASYS_IRQ6_CON,
		.irq_fs_shift = 24,
		.irq_fs_maskbit = 0x1f,
		.irq_clr_reg = ASYS_IRQ_CLR,
		.irq_clr_shift = 5,
		.irq_status_shift = 5,
	}, {
		.id = MT8519_AFE_IRQ16,
		.irq_cnt_reg = ASYS_IRQ7_CON,
		.irq_cnt_shift = 0,
		.irq_cnt_maskbit = 0xffffff,
		.irq_en_reg = ASYS_IRQ7_CON,
		.irq_en_shift = 31,
		.irq_fs_reg = ASYS_IRQ7_CON,
		.irq_fs_shift = 24,
		.irq_fs_maskbit = 0x1f,
		.irq_clr_reg = ASYS_IRQ_CLR,
		.irq_clr_shift = 6,
		.irq_status_shift = 6,
	}, {
		.id = MT8519_AFE_IRQ17,
		.irq_cnt_reg = ASYS_IRQ8_CON,
		.irq_cnt_shift = 0,
		.irq_cnt_maskbit = 0xffffff,
		.irq_en_reg = ASYS_IRQ8_CON,
		.irq_en_shift = 31,
		.irq_fs_reg = ASYS_IRQ8_CON,
		.irq_fs_shift = 24,
		.irq_fs_maskbit = 0x1f,
		.irq_clr_reg = ASYS_IRQ_CLR,
		.irq_clr_shift = 7,
		.irq_status_shift = 7,
	}, {
		.id = MT8519_AFE_IRQ18,
		.irq_cnt_reg = ASYS_IRQ9_CON,
		.irq_cnt_shift = 0,
		.irq_cnt_maskbit = 0xffffff,
		.irq_en_reg = ASYS_IRQ9_CON,
		.irq_en_shift = 31,
		.irq_fs_reg = ASYS_IRQ9_CON,
		.irq_fs_shift = 24,
		.irq_fs_maskbit = 0x1f,
		.irq_clr_reg = ASYS_IRQ_CLR,
		.irq_clr_shift = 8,
		.irq_status_shift = 8,
	}, {
		.id = MT8519_AFE_IRQ19,
		.irq_cnt_reg = ASYS_IRQ10_CON,
		.irq_cnt_shift = 0,
		.irq_cnt_maskbit = 0xffffff,
		.irq_en_reg = ASYS_IRQ10_CON,
		.irq_en_shift = 31,
		.irq_fs_reg = ASYS_IRQ10_CON,
		.irq_fs_shift = 24,
		.irq_fs_maskbit = 0x1f,
		.irq_clr_reg = ASYS_IRQ_CLR,
		.irq_clr_shift = 9,
		.irq_status_shift = 9,
	}, {
		.id = MT8519_AFE_IRQ20,
		.irq_cnt_reg = ASYS_IRQ11_CON,
		.irq_cnt_shift = 0,
		.irq_cnt_maskbit = 0xffffff,
		.irq_en_reg = ASYS_IRQ11_CON,
		.irq_en_shift = 31,
		.irq_fs_reg = ASYS_IRQ11_CON,
		.irq_fs_shift = 24,
		.irq_fs_maskbit = 0x1f,
		.irq_clr_reg = ASYS_IRQ_CLR,
		.irq_clr_shift = 10,
		.irq_status_shift = 10,
	}, {
		.id = MT8519_AFE_IRQ21,
		.irq_cnt_reg = ASYS_IRQ12_CON,
		.irq_cnt_shift = 0,
		.irq_cnt_maskbit = 0xffffff,
		.irq_en_reg = ASYS_IRQ12_CON,
		.irq_en_shift = 31,
		.irq_fs_reg = ASYS_IRQ12_CON,
		.irq_fs_shift = 24,
		.irq_fs_maskbit = 0x1f,
		.irq_clr_reg = ASYS_IRQ_CLR,
		.irq_clr_shift = 11,
		.irq_status_shift = 11,
	}, {
		.id = MT8519_AFE_IRQ22,
		.irq_cnt_reg = ASYS_IRQ13_CON,
		.irq_cnt_shift = 0,
		.irq_cnt_maskbit = 0xffffff,
		.irq_en_reg = ASYS_IRQ13_CON,
		.irq_en_shift = 31,
		.irq_fs_reg = ASYS_IRQ13_CON,
		.irq_fs_shift = 24,
		.irq_fs_maskbit = 0x1f,
		.irq_clr_reg = ASYS_IRQ_CLR,
		.irq_clr_shift = 12,
		.irq_status_shift = 12,
	}, {
		.id = MT8519_AFE_IRQ23,
		.irq_cnt_reg = ASYS_IRQ14_CON,
		.irq_cnt_shift = 0,
		.irq_cnt_maskbit = 0xffffff,
		.irq_en_reg = ASYS_IRQ14_CON,
		.irq_en_shift = 31,
		.irq_fs_reg = ASYS_IRQ14_CON,
		.irq_fs_shift = 24,
		.irq_fs_maskbit = 0x1f,
		.irq_clr_reg = ASYS_IRQ_CLR,
		.irq_clr_shift = 13,
		.irq_status_shift = 13,
	}, {
		.id = MT8519_AFE_IRQ24,
		.irq_cnt_reg = ASYS_IRQ15_CON,
		.irq_cnt_shift = 0,
		.irq_cnt_maskbit = 0xffffff,
		.irq_en_reg = ASYS_IRQ15_CON,
		.irq_en_shift = 31,
		.irq_fs_reg = ASYS_IRQ15_CON,
		.irq_fs_shift = 24,
		.irq_fs_maskbit = 0x1f,
		.irq_clr_reg = ASYS_IRQ_CLR,
		.irq_clr_shift = 14,
		.irq_status_shift = 14,
	}, {
		.id = MT8519_AFE_IRQ25,
		.irq_cnt_reg = ASYS_IRQ16_CON,
		.irq_cnt_shift = 0,
		.irq_cnt_maskbit = 0xffffff,
		.irq_en_reg = ASYS_IRQ16_CON,
		.irq_en_shift = 31,
		.irq_fs_reg = ASYS_IRQ16_CON,
		.irq_fs_shift = 24,
		.irq_fs_maskbit = 0x1f,
		.irq_clr_reg = ASYS_IRQ_CLR,
		.irq_clr_shift = 15,
		.irq_status_shift = 15,
	},
};

static const int memif_specified_irqs[MT8519_AFE_MEMIF_NUM] = {
	[MT8519_AFE_MEMIF_DLM] = MT8519_AFE_IRQ10,
	[MT8519_AFE_MEMIF_DL2] = MT8519_AFE_IRQ11,
	[MT8519_AFE_MEMIF_DL3] = MT8519_AFE_IRQ12,
	[MT8519_AFE_MEMIF_DL6] = MT8519_AFE_IRQ13,
	[MT8519_AFE_MEMIF_UL1] = MT8519_AFE_IRQ14,
	[MT8519_AFE_MEMIF_UL2] = MT8519_AFE_IRQ15,
	[MT8519_AFE_MEMIF_UL3] = MT8519_AFE_IRQ16,
	[MT8519_AFE_MEMIF_UL4] = MT8519_AFE_IRQ17,
	[MT8519_AFE_MEMIF_UL5] = MT8519_AFE_IRQ18,
	[MT8519_AFE_MEMIF_UL8] = MT8519_AFE_IRQ19,
	[MT8519_AFE_MEMIF_UL9] = MT8519_AFE_IRQ20,
	[MT8519_AFE_MEMIF_UL10] = MT8519_AFE_IRQ21,
};

static const struct regmap_config mt8519_afe_regmap_config = {
	.reg_bits = 32,
	.reg_stride = 4,
	.val_bits = 32,
	.max_register = MAX_REGISTER,
	.cache_type = REGCACHE_NONE,
};

static irqreturn_t mt8519_afe_irq_handler(int irq, void *dev_id)
{
	struct mtk_base_afe *afe = dev_id;
	unsigned int val;
	unsigned int asys_irq_clr_bits = 0;
	unsigned int afe_irq_clr_bits = 0;
	unsigned int irq_status_bits;
	unsigned int irq_clr_bits;
	unsigned int mcu_irq_mask;
	int i, ret;

	ret = regmap_read(afe->regmap, AFE_IRQ_STATUS, &val);
	if (ret) {
		dev_info(afe->dev, "%s irq status err\n", __func__);
		afe_irq_clr_bits = AFE_IRQ_MCU_CLR_BITS;
		asys_irq_clr_bits = ASYS_IRQ_CLR_BITS;
		goto err_irq;
	}

	ret = regmap_read(afe->regmap, AFE_IRQ_MASK, &mcu_irq_mask);
	if (ret) {
		dev_info(afe->dev, "%s read irq mask err\n", __func__);
		afe_irq_clr_bits = AFE_IRQ_MCU_CLR_BITS;
		asys_irq_clr_bits = ASYS_IRQ_CLR_BITS;
		goto err_irq;
	}

	/* only clr cpu irq */
	val &= mcu_irq_mask;

	for (i = 0; i < MT8519_AFE_MEMIF_NUM; i++) {
		struct mtk_base_afe_memif *memif = &afe->memif[i];
		struct mtk_base_irq_data const *irq_data;

		if (memif->irq_usage < 0)
			continue;

		irq_data = afe->irqs[memif->irq_usage].irq_data;

		irq_status_bits = BIT(irq_data->irq_status_shift);
		irq_clr_bits = BIT(irq_data->irq_clr_shift);

		if (!(val & irq_status_bits))
			continue;

		if (irq_data->irq_clr_reg == ASYS_IRQ_CLR)
			asys_irq_clr_bits |= irq_clr_bits;
		else
			afe_irq_clr_bits |= irq_clr_bits;

		snd_pcm_period_elapsed(memif->substream);
	}


err_irq:
	/* clear irq */
	if (asys_irq_clr_bits)
		regmap_write(afe->regmap, ASYS_IRQ_CLR, asys_irq_clr_bits);
	if (afe_irq_clr_bits)
		regmap_write(afe->regmap, AFE_IRQ_MCU_CLR, afe_irq_clr_bits);

	return IRQ_HANDLED;
}

static int mt8519_afe_handle_etdm_force_on(struct mtk_base_afe *afe,
	bool probe)
{
	struct mt8519_afe_private *priv = afe->platform_priv;
	struct mt8519_etdm_data *etdm1 = &priv->etdm_data[MT8519_ETDM1];
	struct mt8519_etdm_data *etdm2 = &priv->etdm_data[MT8519_ETDM2];
	bool force_apply_etdm1_in;
	bool force_apply_etdm2_out;
	bool force_apply_etdm2_in;

	force_apply_etdm1_in =
		(etdm1->force_on[SNDRV_PCM_STREAM_CAPTURE] &&
		 (!probe ||
		  etdm1->force_on_policy[SNDRV_PCM_STREAM_CAPTURE] ==
		  MT8519_ETDM_FORCE_ON_DEFAULT));

	force_apply_etdm2_out =
		(etdm2->force_on[SNDRV_PCM_STREAM_PLAYBACK] &&
		 (!probe ||
		  etdm2->force_on_policy[SNDRV_PCM_STREAM_PLAYBACK] ==
		  MT8519_ETDM_FORCE_ON_DEFAULT)) ||
		(etdm2->force_on[SNDRV_PCM_STREAM_CAPTURE] &&
		 (!probe ||
		  etdm2->force_on_policy[SNDRV_PCM_STREAM_CAPTURE] ==
		  MT8519_ETDM_FORCE_ON_DEFAULT) &&
		 (etdm2->clock_mode == MT8519_ETDM_SHARED_CLOCK));

	force_apply_etdm2_in =
		(etdm2->force_on[SNDRV_PCM_STREAM_CAPTURE] &&
		 (!probe ||
		  etdm2->force_on_policy[SNDRV_PCM_STREAM_CAPTURE] ==
		  MT8519_ETDM_FORCE_ON_DEFAULT)) ||
		(etdm2->force_on[SNDRV_PCM_STREAM_PLAYBACK] &&
		 (!probe ||
		  etdm2->force_on_policy[SNDRV_PCM_STREAM_PLAYBACK] ==
		  MT8519_ETDM_FORCE_ON_DEFAULT) &&
		 (etdm2->clock_mode == MT8519_ETDM_SHARED_CLOCK));

	if (!force_apply_etdm1_in &&
	    !force_apply_etdm2_out &&
	    !force_apply_etdm2_in)
		return 0;

	mt8519_afe_enable_main_clk(afe);

	if (force_apply_etdm1_in)
		mt8519_afe_etdm1_in_force_on(afe);

	if (force_apply_etdm2_out)
		mt8519_afe_etdm2_out_force_on(afe);

	if (force_apply_etdm2_in)
		mt8519_afe_etdm2_in_force_on(afe);

	return 0;
}

static int mt8519_afe_handle_etdm_force_off(struct mtk_base_afe *afe)
{
	struct mt8519_afe_private *priv = afe->platform_priv;
	struct mt8519_etdm_data *etdm1 = &priv->etdm_data[MT8519_ETDM1];
	struct mt8519_etdm_data *etdm2 = &priv->etdm_data[MT8519_ETDM2];
	bool force_apply_etdm1_in;
	bool force_apply_etdm2_out;
	bool force_apply_etdm2_in;
	bool need_tuner = false;
	unsigned int rate;

	force_apply_etdm1_in = etdm1->force_on[SNDRV_PCM_STREAM_CAPTURE];

	force_apply_etdm2_out = etdm2->force_on[SNDRV_PCM_STREAM_PLAYBACK] ||
		(etdm2->force_on[SNDRV_PCM_STREAM_CAPTURE] &&
		(etdm2->clock_mode == MT8519_ETDM_SHARED_CLOCK));

	force_apply_etdm2_in = etdm2->force_on[SNDRV_PCM_STREAM_CAPTURE] ||
		(etdm2->force_on[SNDRV_PCM_STREAM_PLAYBACK] &&
		(etdm2->clock_mode == MT8519_ETDM_SHARED_CLOCK));

	if (!force_apply_etdm1_in &&
	    !force_apply_etdm2_out &&
	    !force_apply_etdm2_in)
		return 0;

	if (force_apply_etdm1_in) {
		rate = etdm1->force_rate[SNDRV_PCM_STREAM_CAPTURE];

		mt8519_afe_disable_etdm(afe, MT8519_ETDM1,
			SNDRV_PCM_STREAM_CAPTURE);

		need_tuner = (mt8519_afe_is_int_1x_en_low_power(afe)
			  && !mt8519_afe_is_etdm_low_power(afe, MT8519_ETDM1,
					SNDRV_PCM_STREAM_CAPTURE))
			 || (!mt8519_afe_is_int_1x_en_low_power(afe)
			   && mt8519_afe_is_etdm_low_power(afe, MT8519_ETDM1,
					SNDRV_PCM_STREAM_CAPTURE));

		if (need_tuner) {
			if (rate % 8000) {
				mt8519_afe_disable_apll_associated_cfg(
					afe, MT8519_AFE_APLL1);
			} else {
				mt8519_afe_disable_apll_associated_cfg(
					afe, MT8519_AFE_APLL2);
			}
		}

		mt8519_afe_disable_top_cg(afe, MT8519_TOP_CG_TDM_IN);
		mt8519_afe_disable_clk(afe, priv->clocks[MT8519_CLK_TDMIN_MCK]);

		etdm1->force_on_status[SNDRV_PCM_STREAM_CAPTURE] = false;
	}

	if (force_apply_etdm2_out) {
		rate = etdm2->force_rate[SNDRV_PCM_STREAM_PLAYBACK];

		mt8519_afe_disable_etdm(afe, MT8519_ETDM2,
			SNDRV_PCM_STREAM_PLAYBACK);

		need_tuner = (mt8519_afe_is_int_1x_en_low_power(afe)
			  && !mt8519_afe_is_etdm_low_power(afe, MT8519_ETDM2,
					SNDRV_PCM_STREAM_PLAYBACK))
			 || (!mt8519_afe_is_int_1x_en_low_power(afe)
			   && mt8519_afe_is_etdm_low_power(afe, MT8519_ETDM2,
					SNDRV_PCM_STREAM_PLAYBACK));

		if (need_tuner) {
			if (rate % 8000) {
				mt8519_afe_disable_apll_associated_cfg(
					afe, MT8519_AFE_APLL1);
			} else {
				mt8519_afe_disable_apll_associated_cfg(
					afe, MT8519_AFE_APLL2);
			}
		}

		mt8519_afe_disable_top_cg(afe, MT8519_TOP_CG_I2S_OUT);
		mt8519_afe_disable_clk(afe,
			priv->clocks[MT8519_CLK_I2SOUT_MCK]);

		etdm2->force_on_status[SNDRV_PCM_STREAM_PLAYBACK] = false;
	}

	if (force_apply_etdm2_in) {
		rate = etdm2->force_rate[SNDRV_PCM_STREAM_CAPTURE];

		mt8519_afe_disable_etdm(afe, MT8519_ETDM2,
			SNDRV_PCM_STREAM_CAPTURE);

		need_tuner = (mt8519_afe_is_int_1x_en_low_power(afe)
			  && !mt8519_afe_is_etdm_low_power(afe, MT8519_ETDM2,
					SNDRV_PCM_STREAM_CAPTURE))
			 || (!mt8519_afe_is_int_1x_en_low_power(afe)
			   && mt8519_afe_is_etdm_low_power(afe, MT8519_ETDM2,
					SNDRV_PCM_STREAM_CAPTURE));

		if (need_tuner) {
			if (rate % 8000) {
				mt8519_afe_disable_apll_associated_cfg(
					afe, MT8519_AFE_APLL1);
			} else {
				mt8519_afe_disable_apll_associated_cfg(
					afe, MT8519_AFE_APLL2);
			}
		}

		mt8519_afe_disable_top_cg(afe, MT8519_TOP_CG_I2S_IN);
		mt8519_afe_disable_clk(afe, priv->clocks[MT8519_CLK_I2SIN_MCK]);

		etdm2->force_on_status[SNDRV_PCM_STREAM_CAPTURE] = false;
	}

	if (rate % 8000)
		mt8519_afe_disable_clk(afe, priv->clocks[MT8519_CLK_FA2SYS]);

	mt8519_afe_disable_main_clk(afe);

	return 0;
}

static int mt8519_afe_runtime_suspend(struct device *dev)
{
	return 0;
}

static int mt8519_afe_runtime_resume(struct device *dev)
{
	return 0;
}

static int mt8519_afe_dev_runtime_suspend(struct device *dev)
{
	struct mtk_base_afe *afe = dev_get_drvdata(dev);

	dev_dbg(afe->dev, "%s suspend %d %d >>\n", __func__,
		pm_runtime_status_suspended(dev), afe->suspended);

	if (pm_runtime_status_suspended(dev) || afe->suspended)
		return 0;

	afe->suspended = true;

	dev_dbg(afe->dev, "%s <<\n", __func__);

	return 0;
}

static int mt8519_afe_dev_runtime_resume(struct device *dev)
{
	struct mtk_base_afe *afe = dev_get_drvdata(dev);

	dev_dbg(afe->dev, "%s suspend %d %d >>\n", __func__,
		pm_runtime_status_suspended(dev), afe->suspended);

	if (pm_runtime_status_suspended(dev) || !afe->suspended)
		return 0;

	afe->suspended = false;

	dev_dbg(afe->dev, "%s <<\n", __func__);

	return 0;
}

/*
 * read()/write() path: the audio bus runs from 26 MHz when idle, so raise it
 * to univpll_d6 while the CPU touches the buffer (matters for AFE SRAM).
 */
static int mt8519_afe_pcm_copy(struct snd_soc_component *component,
			       struct snd_pcm_substream *substream,
			       int channel, unsigned long pos,
			       struct iov_iter *iter, unsigned long bytes)
{
	struct mtk_base_afe *afe = snd_soc_component_get_drvdata(component);
	struct mt8519_afe_private *afe_priv = afe->platform_priv;
	void *ptr = substream->runtime->dma_area + pos;
	size_t done;

	mt8519_afe_set_clk_parent(afe,
		afe_priv->clocks[MT8519_CLK_TOP_AUD_BUS],
		afe_priv->clocks[MT8519_CLK_AUD_UNIVPLL_D6]);

	if (substream->stream == SNDRV_PCM_STREAM_PLAYBACK)
		done = copy_from_iter(ptr, bytes, iter);
	else
		done = copy_to_iter(ptr, bytes, iter);

	mt8519_afe_set_clk_parent(afe,
		afe_priv->clocks[MT8519_CLK_TOP_AUD_BUS],
		afe_priv->clocks[MT8519_CLK_CLK26M]);

	return done == bytes ? 0 : -EFAULT;
}


static int mt8519_afe_init_registers(struct mtk_base_afe *afe)
{
	size_t i;
	struct mt8519_afe_private *afe_priv = afe->platform_priv;

	static struct {
		unsigned int reg;
		unsigned int mask;
		unsigned int val;
	} init_regs[] = {
		{ AFE_IRQ_MASK, AFE_IRQ_MASK_EN_MASK, AFE_IRQ_MASK_EN_BITS },
		{ AFE_CONN_24BIT, GENMASK(31, 0), 0x0 },
		{ AFE_CONN_24BIT_1, GENMASK(17, 0), 0x0 },
		{ AFE_CONN_16BIT, GENMASK(31, 0), 0x0 },
		{ AFE_CONN_16BIT_1, GENMASK(17, 0), 0x0 },
		{ AFE_SINEGEN_CON0, AFE_SINEGEN_CON0_INIT_MASK,
		  AFE_SINEGEN_CON0_INIT_VAL },
	};

	mt8519_afe_enable_main_clk(afe);

	for (i = 0; i < ARRAY_SIZE(init_regs); i++)
		regmap_update_bits(afe->regmap, init_regs[i].reg,
				   init_regs[i].mask, init_regs[i].val);

	if (afe_priv->use_bypass_afe_pinmux)
		regmap_update_bits(afe->regmap, ETDM_IN2_CON0,
				   ETDM_CON0_SLAVE_MODE,
				   ETDM_CON0_SLAVE_MODE);

	mt8519_afe_disable_main_clk(afe);

	return 0;
}

static bool mt8519_afe_validate_sram(struct mtk_base_afe *afe,
	u32 phy_addr, u32 size)
{
	struct mt8519_afe_private *afe_priv = afe->platform_priv;

	if (afe_priv->afe_sram_phy_addr &&
	    (phy_addr >= afe_priv->afe_sram_phy_addr) &&
	    ((phy_addr + size) <=
	     (afe_priv->afe_sram_phy_addr + afe_priv->afe_sram_size))) {
		return true;
	}

	return false;
}

static void __iomem *mt8519_afe_sram_pa_to_va(struct mtk_base_afe *afe,
	u32 phy_addr)
{
	struct mt8519_afe_private *afe_priv = afe->platform_priv;
	u32 off = phy_addr - afe_priv->afe_sram_phy_addr;

	if (afe_priv->afe_sram_phy_addr &&
	    (off >= 0) && (off < afe_priv->afe_sram_size)) {
		return ((unsigned char *)afe_priv->afe_sram_vir_addr + off);
	}

	return NULL;
}

static void mt8519_afe_parse_of(struct mtk_base_afe *afe,
				struct device_node *np)
{
	struct mt8519_afe_private *afe_priv = afe->platform_priv;
	size_t i;
	int ret;
	unsigned int stream;
	unsigned int temps[4];
	char prop[128];
	unsigned int val[2];
	struct mt8519_etdm_data *etdm_data;
	struct {
		char *name;
		unsigned int val;
	} of_fe_table[] = {
		{ "dlm",	MT8519_AFE_MEMIF_DLM },
		{ "dl2",	MT8519_AFE_MEMIF_DL2 },
		{ "dl3",	MT8519_AFE_MEMIF_DL3 },
		{ "dl6",	MT8519_AFE_MEMIF_DL6 },
		{ "ul1",	MT8519_AFE_MEMIF_UL1 },
		{ "ul2",	MT8519_AFE_MEMIF_UL2 },
		{ "ul3",	MT8519_AFE_MEMIF_UL3 },
		{ "ul4",	MT8519_AFE_MEMIF_UL4 },
		{ "ul5",	MT8519_AFE_MEMIF_UL5 },
		{ "ul8",	MT8519_AFE_MEMIF_UL8 },
		{ "ul9",	MT8519_AFE_MEMIF_UL9 },
		{ "ul10",	MT8519_AFE_MEMIF_UL10 },
	};
	struct {
		char *name;
		unsigned int set;
		unsigned int stream;
	} of_afe_etdms[] = {
		{"etdm1-in", MT8519_ETDM1, SNDRV_PCM_STREAM_CAPTURE},
		{"etdm2-out", MT8519_ETDM2, SNDRV_PCM_STREAM_PLAYBACK},
		{"etdm2-in", MT8519_ETDM2, SNDRV_PCM_STREAM_CAPTURE},
	};

	ret = of_property_read_u32_array(np, "mediatek,etdm-clock-modes",
					 &temps[0],
					 MT8519_ETDM_SETS);
	if (ret == 0) {
		for (i = 0; i < MT8519_ETDM_SETS; i++)
			afe_priv->etdm_data[i].clock_mode = temps[i];
	}

	ret = of_property_read_u32_array(np, "mediatek,etdm-out-data-modes",
					 &temps[0],
					 MT8519_ETDM_SETS);
	if (ret == 0) {
		stream = SNDRV_PCM_STREAM_PLAYBACK;
		for (i = 0; i < MT8519_ETDM_SETS; i++)
			afe_priv->etdm_data[i].data_mode[stream] = temps[i];
	}

	ret = of_property_read_u32_array(np, "mediatek,etdm-in-data-modes",
					 &temps[0],
					 MT8519_ETDM_SETS);
	if (ret == 0) {
		stream = SNDRV_PCM_STREAM_CAPTURE;
		for (i = 0; i < MT8519_ETDM_SETS; i++)
			afe_priv->etdm_data[i].data_mode[stream] = temps[i];
	}

	for (i = 0; i < ARRAY_SIZE(of_afe_etdms); i++) {
		unsigned int stream = of_afe_etdms[i].stream;
		const char *str;
		bool force_on = false;
		bool force_on_1st_trigger = false;

		etdm_data = &afe_priv->etdm_data[of_afe_etdms[i].set];

		snprintf(prop, sizeof(prop),
			 "mediatek,%s-force-on",
			 of_afe_etdms[i].name);
		force_on = of_property_read_bool(np, prop);

		snprintf(prop, sizeof(prop),
			 "mediatek,%s-force-on-1st-trigger",
			 of_afe_etdms[i].name);
		force_on_1st_trigger = of_property_read_bool(np, prop);

		if (force_on) {
			etdm_data->force_on[stream] = true;
			etdm_data->force_on_policy[stream] =
				MT8519_ETDM_FORCE_ON_DEFAULT;
		} else if (force_on_1st_trigger) {
			etdm_data->force_on[stream] = true;
			etdm_data->force_on_policy[stream] =
				MT8519_ETDM_FORCE_ON_1ST_TRIGGER;
		}

		/* skip related force-on properties parsing */
		if (!etdm_data->force_on[stream])
			continue;

		snprintf(prop, sizeof(prop),
			 "mediatek,%s-force-format",
			 of_afe_etdms[i].name);
		ret = of_property_read_string(np, prop, &str);
		if (ret == 0) {
			if (strcmp(str, "i2s") == 0) {
				etdm_data->format[stream] =
					MT8519_ETDM_FORMAT_I2S;
			} else if (strcmp(str, "right_j") == 0) {
				etdm_data->format[stream] =
					MT8519_ETDM_FORMAT_RJ;
			} else if (strcmp(str, "left_j") == 0) {
				etdm_data->format[stream] =
					MT8519_ETDM_FORMAT_LJ;
			} else if (strcmp(str, "dsp_a") == 0) {
				etdm_data->format[stream] =
					MT8519_ETDM_FORMAT_DSPA;
			} else if (strcmp(str, "dsp_b") == 0) {
				etdm_data->format[stream] =
					MT8519_ETDM_FORMAT_DSPB;
			}
		}

		snprintf(prop, sizeof(prop),
			 "mediatek,%s-force-mclk-freq",
			 of_afe_etdms[i].name);
		ret = of_property_read_u32(np, prop, &temps[0]);
		if (ret == 0)
			etdm_data->mclk_freq[stream] = temps[0];

		snprintf(prop, sizeof(prop),
			 "mediatek,%s-force-lrck-inverse",
			 of_afe_etdms[i].name);
		etdm_data->lrck_inv[stream] =
			of_property_read_bool(np, prop);

		snprintf(prop, sizeof(prop),
			 "mediatek,%s-force-bck-inverse",
			 of_afe_etdms[i].name);
		etdm_data->bck_inv[stream] =
			of_property_read_bool(np, prop);

		snprintf(prop, sizeof(prop),
			 "mediatek,%s-force-lrck-width",
			 of_afe_etdms[i].name);
		ret = of_property_read_u32(np, prop, &temps[0]);
		if (ret == 0)
			etdm_data->lrck_width[stream] = temps[0];

		snprintf(prop, sizeof(prop),
			 "mediatek,%s-force-rate",
			 of_afe_etdms[i].name);
		ret = of_property_read_u32(np, prop, &temps[0]);
		if (ret == 0)
			etdm_data->force_rate[stream] = temps[0];

		snprintf(prop, sizeof(prop),
			 "mediatek,%s-force-channels",
			 of_afe_etdms[i].name);
		ret = of_property_read_u32(np, prop, &temps[0]);
		if (ret == 0)
			etdm_data->force_channels[stream] = temps[0];

		snprintf(prop, sizeof(prop),
			 "mediatek,%s-force-bit-width",
			 of_afe_etdms[i].name);
		ret = of_property_read_u32(np, prop, &temps[0]);
		if (ret == 0)
			etdm_data->force_bit_width[stream] = temps[0];

		snprintf(prop, sizeof(prop),
			"mediatek,%s-force-master-clock",
			 of_afe_etdms[i].name);
		ret = of_property_read_u32(np, prop, &temps[0]);
		if (ret == 0) {
			if (temps[0])
				etdm_data->slave_mode[stream] = false;
			else
				etdm_data->slave_mode[stream] = true;
		}
	}


	for (i = 0; i < ARRAY_SIZE(of_fe_table); i++) {
		bool valid_sram;
		struct mt8519_fe_dai_data *fe_data;

		memset(val, 0, sizeof(val));

		snprintf(prop, sizeof(prop), "mediatek,%s-use-sram",
			 of_fe_table[i].name);
		ret = of_property_read_u32_array(np, prop, &val[0], 2);
		if (ret)
			continue;

		valid_sram = mt8519_afe_validate_sram(afe, val[0], val[1]);
		if (!valid_sram) {
			dev_info(afe->dev, "%s %s validate 0x%x 0x%x fail\n",
				 __func__, of_fe_table[i].name,
				 val[0], val[1]);
			continue;
		}

		fe_data = &afe_priv->fe_data[of_fe_table[i].val];

		fe_data->sram_phy_addr = val[0];
		fe_data->sram_size = val[1];
		fe_data->sram_vir_addr = mt8519_afe_sram_pa_to_va(afe,
			fe_data->sram_phy_addr);
	}

	afe_priv->use_bypass_afe_pinmux = of_property_read_bool(np,
		"mediatek,use-bypass-afe-pinmux");
}

static int mt8519_afe_component_probe(struct snd_soc_component *component)
{
	int ret;
	struct mtk_base_afe *afe = snd_soc_component_get_drvdata(component);

	snd_soc_component_init_regmap(component, afe->regmap);


	ret = mt8519_afe_handle_etdm_force_on(afe, true);
	if (ret)
		return ret;

	return 0;
}

static snd_pcm_uframes_t
mt8519_afe_pcm_pointer(struct snd_soc_component *component,
		       struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);

	if (snd_soc_rtd_to_cpu(rtd, 0)->id >= MT8519_AFE_MEMIF_NUM)
		return 0;

	return mtk_afe_pcm_pointer(component, substream);
}

/*
 * Preallocate (not managed) buffers: the FE hw_params callback picks either
 * these pages or an AFE SRAM window per memif.
 */
static int mt8519_afe_pcm_construct(struct snd_soc_component *component,
				    struct snd_soc_pcm_runtime *rtd)
{
	struct mtk_base_afe *afe = snd_soc_component_get_drvdata(component);
	size_t size = afe->mtk_afe_hardware->buffer_bytes_max;

	snd_pcm_lib_preallocate_pages_for_all(rtd->pcm, SNDRV_DMA_TYPE_DEV,
					      afe->dev, size, size);

	return 0;
}

static const struct snd_soc_component_driver mt8519_afe_component = {
	.name = AFE_PCM_NAME,
	.probe = mt8519_afe_component_probe,
	.suspend = mt8519_afe_component_suspend,
	.resume = mt8519_afe_component_resume,
	.pcm_construct = mt8519_afe_pcm_construct,
	.pointer = mt8519_afe_pcm_pointer,
	.copy = mt8519_afe_pcm_copy,
	.dapm_widgets = mt8519_afe_pcm_widgets,
	.num_dapm_widgets = ARRAY_SIZE(mt8519_afe_pcm_widgets),
	.dapm_routes = mt8519_afe_pcm_routes,
	.num_dapm_routes = ARRAY_SIZE(mt8519_afe_pcm_routes),
};

static int mt8519_afe_pcm_dev_probe(struct platform_device *pdev)
{
	int ret, i, sel_irq, irq;
	struct mtk_base_afe *afe;
	struct mt8519_afe_private *afe_priv;
	struct resource *res;

	ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(33));
	if (ret)
		return ret;

	afe = devm_kzalloc(&pdev->dev, sizeof(*afe), GFP_KERNEL);
	if (!afe)
		return -ENOMEM;

	afe->platform_priv = devm_kzalloc(&pdev->dev, sizeof(*afe_priv),
					  GFP_KERNEL);
	afe_priv = afe->platform_priv;
	if (!afe_priv)
		return -ENOMEM;

	spin_lock_init(&afe_priv->afe_ctrl_lock);

	mutex_init(&afe_priv->afe_clk_mutex);

	mutex_init(&afe_priv->block_dpidle_mutex);

	afe->dev = &pdev->dev;

	afe->base_addr = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(afe->base_addr))
		return PTR_ERR(afe->base_addr);

	/* optional AFE SRAM window, only used by FEs with *-use-sram */
	res = platform_get_resource(pdev, IORESOURCE_MEM, 1);
	if (res) {
		afe_priv->afe_sram_vir_addr =
			devm_ioremap_resource(&pdev->dev, res);
		if (!IS_ERR(afe_priv->afe_sram_vir_addr)) {
			afe_priv->afe_sram_phy_addr = res->start;
			afe_priv->afe_sram_size = resource_size(res);
		} else {
			afe_priv->afe_sram_vir_addr = NULL;
		}
	}

	ret = mt8519_afe_init_audio_clk(afe);
	if (ret)
		return dev_err_probe(afe->dev, ret, "failed to get clocks\n");

	afe->regmap = devm_regmap_init_mmio_clk(&pdev->dev, "top_aud_26m",
						afe->base_addr,
						&mt8519_afe_regmap_config);
	if (IS_ERR(afe->regmap))
		return PTR_ERR(afe->regmap);

	/* memif % irq initialize*/
	afe->memif_size = MT8519_AFE_MEMIF_NUM;
	afe->memif = devm_kcalloc(afe->dev, afe->memif_size,
				  sizeof(*afe->memif), GFP_KERNEL);
	if (!afe->memif)
		return -ENOMEM;

	afe->irqs_size = MT8519_AFE_IRQ_NUM;
	afe->irqs = devm_kcalloc(afe->dev, afe->irqs_size,
				 sizeof(*afe->irqs), GFP_KERNEL);
	if (!afe->irqs)
		return -ENOMEM;

	for (i = 0; i < afe->irqs_size; i++)
		afe->irqs[i].irq_data = &irq_data[i];

	for (i = 0; i < afe->memif_size; i++) {
		afe->memif[i].data = &memif_data[i];
		sel_irq = memif_specified_irqs[i];
		if (sel_irq >= 0) {
			afe->memif[i].irq_usage = sel_irq;
			afe->memif[i].const_irq = 1;
			afe->irqs[sel_irq].irq_occupyed = true;
		} else {
			afe->memif[i].irq_usage = -1;
		}
	}

	afe->mtk_afe_hardware = &mt8519_afe_hardware;
	afe->memif_fs = mt8519_memif_fs;
	afe->irq_fs = mt8519_irq_fs;

	platform_set_drvdata(pdev, afe);

	/* the handler walks afe->memif/irqs, so request it once they exist */
	irq = platform_get_irq(pdev, 0);
	if (irq < 0)
		return irq;

	ret = devm_request_irq(afe->dev, irq, mt8519_afe_irq_handler,
			       0, "mt8519-afe", afe);
	if (ret)
		return dev_err_probe(afe->dev, ret, "failed to request irq\n");

	pm_runtime_enable(&pdev->dev);
	if (!pm_runtime_enabled(&pdev->dev)) {
		dev_info(afe->dev, "%s pm_runtime not enabled\n", __func__);
		ret = mt8519_afe_runtime_resume(&pdev->dev);
		if (ret)
			goto err_pm_disable;
	}

	pm_runtime_get_sync(&pdev->dev);

	afe->reg_back_up_list = mt8519_afe_backup_list;
	afe->reg_back_up_list_num = ARRAY_SIZE(mt8519_afe_backup_list);
	afe->runtime_resume = mt8519_afe_runtime_resume;
	afe->runtime_suspend = mt8519_afe_runtime_suspend;

	/* keep these cg open for dapm to read/write audio register */
	mt8519_afe_enable_clk(afe, afe_priv->clocks[MT8519_CLK_TOP_AUD_BUS]);
	mt8519_afe_enable_top_cg(afe, MT8519_TOP_CG_A1SYS);
	mt8519_afe_enable_top_cg(afe, MT8519_TOP_CG_A1SYS_HOPPING);
	mt8519_afe_enable_top_cg(afe, MT8519_TOP_CG_AFE);
	mt8519_afe_enable_top_cg(afe, MT8519_TOP_CG_AFE_CONN);

	mt8519_afe_parse_of(afe, pdev->dev.of_node);

	ret = snd_soc_register_component(&pdev->dev,
					 &mt8519_afe_component,
					 mt8519_afe_pcm_dais,
					 ARRAY_SIZE(mt8519_afe_pcm_dais));
	if (ret)
		goto err_component;

	/*
	 * Configure ADSP-bus -> EMI DRAM remap (0x50000000 -> CPU 0x40000000)
	 * when running AFE directly without the HiFi5 ADSP driver.
	 */
	{
		void __iomem *bus_cfg = ioremap(0x1068f000, 0x1000);

		if (bus_cfg) {
			writel(0xff0, bus_cfg + 0x190);
			writel(readl(bus_cfg + 0x120) & ~BIT(3), bus_cfg + 0x120);
			writel(1, bus_cfg + 0x110);
			writel(0, bus_cfg + 0xa00);
			iounmap(bus_cfg);
		}
	}

	mt8519_afe_init_registers(afe);


	return 0;

err_component:
	mt8519_afe_disable_top_cg(afe, MT8519_TOP_CG_AFE_CONN);
	mt8519_afe_disable_top_cg(afe, MT8519_TOP_CG_AFE);
	mt8519_afe_disable_top_cg(afe, MT8519_TOP_CG_A1SYS_HOPPING);
	mt8519_afe_disable_top_cg(afe, MT8519_TOP_CG_A1SYS);
	mt8519_afe_disable_clk(afe, afe_priv->clocks[MT8519_CLK_TOP_AUD_BUS]);
	pm_runtime_put_sync(&pdev->dev);
err_pm_disable:
	pm_runtime_disable(&pdev->dev);
	return ret;
}

static void mt8519_afe_pcm_dev_remove(struct platform_device *pdev)
{
	struct mtk_base_afe *afe = platform_get_drvdata(pdev);
	struct mt8519_afe_private *afe_priv = afe->platform_priv;

	/* DAPM may still write registers while unregistering: clocks on */
	snd_soc_unregister_component(&pdev->dev);


	mt8519_afe_disable_top_cg(afe, MT8519_TOP_CG_AFE_CONN);
	mt8519_afe_disable_top_cg(afe, MT8519_TOP_CG_AFE);
	mt8519_afe_disable_top_cg(afe, MT8519_TOP_CG_A1SYS_HOPPING);
	mt8519_afe_disable_top_cg(afe, MT8519_TOP_CG_A1SYS);
	mt8519_afe_disable_clk(afe, afe_priv->clocks[MT8519_CLK_TOP_AUD_BUS]);

	pm_runtime_put_sync(&pdev->dev);
	pm_runtime_disable(&pdev->dev);
	if (!pm_runtime_status_suspended(&pdev->dev))
		mt8519_afe_runtime_suspend(&pdev->dev);
}

static const struct of_device_id mt8519_afe_pcm_dt_match[] = {
	{ .compatible = "mediatek,mt8519-afe-pcm", },
	{ }
};
MODULE_DEVICE_TABLE(of, mt8519_afe_pcm_dt_match);

static const struct dev_pm_ops mt8519_afe_pm_ops = {
	RUNTIME_PM_OPS(mt8519_afe_dev_runtime_suspend,
		       mt8519_afe_dev_runtime_resume, NULL)
};

static struct platform_driver mt8519_afe_pcm_driver = {
	.driver = {
		.name = "mt8519-afe-pcm",
		.of_match_table = mt8519_afe_pcm_dt_match,
		.pm = pm_ptr(&mt8519_afe_pm_ops),
	},
	.probe = mt8519_afe_pcm_dev_probe,
	.remove = mt8519_afe_pcm_dev_remove,
};

module_platform_driver(mt8519_afe_pcm_driver);

MODULE_DESCRIPTION("Mediatek ALSA SoC AFE platform driver");
MODULE_AUTHOR("Jia Zeng <jia.zeng@mediatek.com>");
MODULE_LICENSE("GPL");
