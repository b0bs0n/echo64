// SPDX-License-Identifier: GPL-2.0
/*
 * MediaTek MT8519 AFE clock and power-gate helpers
 *
 * Copyright (c) 2021 MediaTek Inc.
 * Author: Jia Zeng <jia.zeng@mediatek.com>
 */

#include <linux/device.h>
#include <linux/pm_qos.h>
#include "mt8519-afe-utils.h"
#include "mt8519-afe-common.h"
#include "mt8519-reg.h"
#include "../common/mtk-base-afe.h"

static struct pm_qos_request qos_request;

static const char * const aud_clks[MT8519_CLK_NUM] = {
	[MT8519_CLK_TOP_AUD_26M] = "top_aud_26m",
	[MT8519_CLK_TOP_AUD_BUS] = "top_aud_intbus",
	[MT8519_CLK_FA1SYS] = "fa1sys",
	[MT8519_CLK_FA2SYS] = "fa2sys",
	[MT8519_CLK_FAPLL1] = "hapll1",
	[MT8519_CLK_FAPLL2] = "hapll2",
	[MT8519_CLK_AUD1] = "aud1",
	[MT8519_CLK_AUD2] = "aud2",
	[MT8519_CLK_FASM_L] = "fasm_l",
	[MT8519_CLK_FASM_M] = "fasm_m",
	[MT8519_CLK_FASM_H] = "fasm_h",
	[MT8519_CLK_SPDIF_IN] = "spdif_in",
	[MT8519_CLK_I2SIN_M_SEL] = "i2si1_m_sel",
	[MT8519_CLK_TDMIN_M_SEL] = "tdmin_m_sel",
	[MT8519_CLK_I2SOUT_M_SEL] = "i2so1_m_sel",
	[MT8519_CLK_APLL12_DIV0] = "apll12_div0",
	[MT8519_CLK_APLL12_DIV1] = "apll12_div1",
	[MT8519_CLK_APLL12_DIV2] = "apll12_div2",
	[MT8519_CLK_I2SIN_MCK] = "i2si1_mck",
	[MT8519_CLK_TDMIN_MCK] = "tdmin_mck",
	[MT8519_CLK_I2SOUT_MCK] = "i2so1_mck",
	[MT8519_CLK_CLK26M] = "top_clk26m_clk",
	[MT8519_CLK_AUD_SYSPLL1_D4] = "syspll1_d4",
	[MT8519_CLK_AUD_UNIVPLL_D6] = "univpll_d6",
};

int mt8519_afe_init_audio_clk(struct mtk_base_afe *afe)
{
	struct mt8519_afe_private *afe_priv = afe->platform_priv;
	size_t i;

	for (i = 0; i < ARRAY_SIZE(aud_clks); i++) {
		afe_priv->clocks[i] = devm_clk_get(afe->dev, aud_clks[i]);
		if (IS_ERR(afe_priv->clocks[i]))
			return dev_err_probe(afe->dev,
					     PTR_ERR(afe_priv->clocks[i]),
					     "failed to get clock %s\n",
					     aud_clks[i]);
	}

	return 0;
}

int mt8519_afe_enable_clk(struct mtk_base_afe *afe, struct clk *clk)
{
	int ret;

	if (!clk)
		return 0;

	ret = clk_prepare_enable(clk);
	if (ret)
		dev_err(afe->dev, "failed to enable clk: %d\n", ret);

	return ret;
}

void mt8519_afe_disable_clk(struct mtk_base_afe *afe, struct clk *clk)
{
	if (clk)
		clk_disable_unprepare(clk);
}

int mt8519_afe_set_clk_rate(struct mtk_base_afe *afe, struct clk *clk,
			    unsigned int rate)
{
	int ret;

	if (!clk)
		return 0;

	ret = clk_set_rate(clk, rate);
	if (ret)
		dev_err(afe->dev, "failed to set rate %u: %d\n", rate, ret);

	return ret;
}

int mt8519_afe_set_clk_parent(struct mtk_base_afe *afe, struct clk *clk,
			      struct clk *parent)
{
	int ret;

	if (!clk || !parent)
		return 0;

	ret = clk_set_parent(clk, parent);
	if (ret)
		dev_err(afe->dev, "failed to set parent: %d\n", ret);

	return ret;
}

static unsigned int get_top_cg_reg(unsigned int cg_type)
{
	switch (cg_type) {
	case MT8519_TOP_CG_AFE:
	case MT8519_TOP_CG_APLL:
	case MT8519_TOP_CG_APLL2:
	case MT8519_TOP_CG_APLL_TUNER:
	case MT8519_TOP_CG_APLL2_TUNER:
		return AUDIO_TOP_CON0;
	case MT8519_TOP_CG_A1SYS_HOPPING:
		return AUDIO_TOP_CON1;
	case MT8519_TOP_CG_I2S_IN:
	case MT8519_TOP_CG_TDM_IN:
	case MT8519_TOP_CG_I2S_OUT:
	case MT8519_TOP_CG_A1SYS:
	case MT8519_TOP_CG_A2SYS:
	case MT8519_TOP_CG_AFE_CONN:
		return AUDIO_TOP_CON4;
	case MT8519_TOP_CG_A1SYS_TIMING:
	case MT8519_TOP_CG_A2SYS_TIMING:
	case MT8519_TOP_CG_26M_TIMING:
	case MT8519_TOP_CG_LP_MODE:
		return ASYS_TOP_CON;
	default:
		return 0;
	}
}

static unsigned int get_top_cg_mask(unsigned int cg_type)
{
	switch (cg_type) {
	case MT8519_TOP_CG_AFE:
		return AUD_TCON0_PDN_AFE;
	case MT8519_TOP_CG_APLL:
		return AUD_TCON0_PDN_APLL;
	case MT8519_TOP_CG_APLL2:
		return AUD_TCON0_PDN_APLL2;
	case MT8519_TOP_CG_APLL_TUNER:
		return AUD_TCON0_PDN_APLL_TUNER;
	case MT8519_TOP_CG_APLL2_TUNER:
		return AUD_TCON0_PDN_APLL2_TUNER;
	case MT8519_TOP_CG_A1SYS_HOPPING:
		return AUD_TCON1_PDN_A1SYS_HOPPING_CK;
	case MT8519_TOP_CG_I2S_IN:
		return AUD_TCON4_PDN_I2S_IN;
	case MT8519_TOP_CG_TDM_IN:
		return AUD_TCON4_PDN_TDM_IN;
	case MT8519_TOP_CG_I2S_OUT:
		return AUD_TCON4_PDN_I2S_OUT;
	case MT8519_TOP_CG_A1SYS:
		return AUD_TCON4_PDN_A1SYS;
	case MT8519_TOP_CG_A2SYS:
		return AUD_TCON4_PDN_A2SYS;
	case MT8519_TOP_CG_AFE_CONN:
		return AUD_TCON4_PDN_AFE_CONN;
	case MT8519_TOP_CG_A1SYS_TIMING:
		return ASYS_TCON_A1SYS_TIMING_ON;
	case MT8519_TOP_CG_A2SYS_TIMING:
		return ASYS_TCON_A2SYS_TIMING_ON;
	case MT8519_TOP_CG_26M_TIMING:
		return ASYS_TCON_LP_26M_ENGEN_ON;
	case MT8519_TOP_CG_LP_MODE:
		return ASYS_TCON_LP_MODE_ON;
	default:
		return 0;
	}
}

static bool is_positive_top_cg(unsigned int cg_type)
{
	switch (cg_type) {
	case MT8519_TOP_CG_A1SYS_TIMING:
	case MT8519_TOP_CG_A2SYS_TIMING:
	case MT8519_TOP_CG_26M_TIMING:
	case MT8519_TOP_CG_LP_MODE:
		return true;
	default:
		return false;
	}
}

int mt8519_afe_change_top_reg_point(struct mtk_base_afe *afe)
{
	regmap_update_bits(afe->regmap, ASYS_TOP_CON,
			   ASYS_TCON_REG_START_POINT_MASK,
			   ASYS_TCON_REG_START_POINT_VAL(0xf));
	return 0;
}

int mt8519_afe_enable_top_cg(struct mtk_base_afe *afe, unsigned int cg_type)
{
	struct mt8519_afe_private *afe_priv = afe->platform_priv;
	unsigned int reg = get_top_cg_reg(cg_type);
	unsigned int mask = get_top_cg_mask(cg_type);
	unsigned int val = is_positive_top_cg(cg_type) ? mask : 0;
	unsigned long flags;
	bool need_update = false;

	spin_lock_irqsave(&afe_priv->afe_ctrl_lock, flags);
	if (++afe_priv->top_cg_ref_cnt[cg_type] == 1)
		need_update = true;
	spin_unlock_irqrestore(&afe_priv->afe_ctrl_lock, flags);

	if (need_update)
		regmap_update_bits(afe->regmap, reg, mask, val);

	return 0;
}

int mt8519_afe_disable_top_cg(struct mtk_base_afe *afe, unsigned int cg_type)
{
	struct mt8519_afe_private *afe_priv = afe->platform_priv;
	unsigned int reg = get_top_cg_reg(cg_type);
	unsigned int mask = get_top_cg_mask(cg_type);
	unsigned int val = is_positive_top_cg(cg_type) ? 0 : mask;
	unsigned long flags;
	bool need_update = false;

	spin_lock_irqsave(&afe_priv->afe_ctrl_lock, flags);
	afe_priv->top_cg_ref_cnt[cg_type]--;
	if (afe_priv->top_cg_ref_cnt[cg_type] == 0)
		need_update = true;
	else if (afe_priv->top_cg_ref_cnt[cg_type] < 0)
		afe_priv->top_cg_ref_cnt[cg_type] = 0;
	spin_unlock_irqrestore(&afe_priv->afe_ctrl_lock, flags);

	if (need_update)
		regmap_update_bits(afe->regmap, reg, mask, val);

	return 0;
}

int mt8519_afe_enable_main_clk(struct mtk_base_afe *afe)
{
	struct mt8519_afe_private *afe_priv = afe->platform_priv;

	mt8519_afe_enable_clk(afe, afe_priv->clocks[MT8519_CLK_TOP_AUD_BUS]);
	mt8519_afe_enable_clk(afe, afe_priv->clocks[MT8519_CLK_TOP_AUD_26M]);
	mt8519_afe_enable_clk(afe, afe_priv->clocks[MT8519_CLK_FA1SYS]);

	mt8519_afe_enable_top_cg(afe, MT8519_TOP_CG_A1SYS);
	mt8519_afe_enable_top_cg(afe, MT8519_TOP_CG_A2SYS);
	mt8519_afe_enable_top_cg(afe, MT8519_TOP_CG_AFE);
	mt8519_afe_enable_top_cg(afe, MT8519_TOP_CG_A1SYS_HOPPING);
	mt8519_afe_enable_top_cg(afe, MT8519_TOP_CG_AFE_CONN);
	/* reg_start_point must be configured before enabling 26M timing */
	mt8519_afe_change_top_reg_point(afe);
	mt8519_afe_enable_top_cg(afe, MT8519_TOP_CG_26M_TIMING);
	mt8519_afe_enable_top_cg(afe, MT8519_TOP_CG_A1SYS_TIMING);
	mt8519_afe_enable_top_cg(afe, MT8519_TOP_CG_A2SYS_TIMING);

	mt8519_afe_enable_afe_on(afe);
	return 0;
}

int mt8519_afe_disable_main_clk(struct mtk_base_afe *afe)
{
	struct mt8519_afe_private *afe_priv = afe->platform_priv;

	mt8519_afe_disable_afe_on(afe);

	mt8519_afe_disable_top_cg(afe, MT8519_TOP_CG_A2SYS_TIMING);
	mt8519_afe_disable_top_cg(afe, MT8519_TOP_CG_A1SYS_TIMING);
	mt8519_afe_disable_top_cg(afe, MT8519_TOP_CG_26M_TIMING);
	mt8519_afe_disable_top_cg(afe, MT8519_TOP_CG_AFE_CONN);
	mt8519_afe_disable_top_cg(afe, MT8519_TOP_CG_A1SYS_HOPPING);
	mt8519_afe_disable_top_cg(afe, MT8519_TOP_CG_AFE);
	mt8519_afe_disable_top_cg(afe, MT8519_TOP_CG_A2SYS);
	mt8519_afe_disable_top_cg(afe, MT8519_TOP_CG_A1SYS);

	mt8519_afe_disable_clk(afe, afe_priv->clocks[MT8519_CLK_FA1SYS]);
	mt8519_afe_disable_clk(afe, afe_priv->clocks[MT8519_CLK_TOP_AUD_26M]);
	mt8519_afe_disable_clk(afe, afe_priv->clocks[MT8519_CLK_TOP_AUD_BUS]);
	return 0;
}

int mt8519_afe_enable_reg_rw_clk(struct mtk_base_afe *afe)
{
	struct mt8519_afe_private *afe_priv = afe->platform_priv;

	mt8519_afe_enable_clk(afe, afe_priv->clocks[MT8519_CLK_TOP_AUD_BUS]);
	mt8519_afe_enable_clk(afe, afe_priv->clocks[MT8519_CLK_FA1SYS]);
	mt8519_afe_enable_top_cg(afe, MT8519_TOP_CG_A1SYS);
	mt8519_afe_enable_top_cg(afe, MT8519_TOP_CG_AFE);
	mt8519_afe_enable_top_cg(afe, MT8519_TOP_CG_AFE_CONN);
	return 0;
}

int mt8519_afe_disable_reg_rw_clk(struct mtk_base_afe *afe)
{
	struct mt8519_afe_private *afe_priv = afe->platform_priv;

	mt8519_afe_disable_top_cg(afe, MT8519_TOP_CG_AFE_CONN);
	mt8519_afe_disable_top_cg(afe, MT8519_TOP_CG_A1SYS);
	mt8519_afe_disable_top_cg(afe, MT8519_TOP_CG_AFE);
	mt8519_afe_disable_clk(afe, afe_priv->clocks[MT8519_CLK_FA1SYS]);
	mt8519_afe_disable_clk(afe, afe_priv->clocks[MT8519_CLK_TOP_AUD_BUS]);
	return 0;
}

int mt8519_afe_enable_afe_on(struct mtk_base_afe *afe)
{
	struct mt8519_afe_private *afe_priv = afe->platform_priv;
	unsigned long flags;
	bool need_update = false;

	spin_lock_irqsave(&afe_priv->afe_ctrl_lock, flags);
	if (++afe_priv->afe_on_ref_cnt == 1)
		need_update = true;
	spin_unlock_irqrestore(&afe_priv->afe_ctrl_lock, flags);

	if (need_update)
		regmap_update_bits(afe->regmap, AFE_DAC_CON0, 0x1, 0x1);

	return 0;
}

int mt8519_afe_disable_afe_on(struct mtk_base_afe *afe)
{
	struct mt8519_afe_private *afe_priv = afe->platform_priv;
	unsigned long flags;
	bool need_update = false;

	spin_lock_irqsave(&afe_priv->afe_ctrl_lock, flags);
	afe_priv->afe_on_ref_cnt--;
	if (afe_priv->afe_on_ref_cnt == 0)
		need_update = true;
	else if (afe_priv->afe_on_ref_cnt < 0)
		afe_priv->afe_on_ref_cnt = 0;
	spin_unlock_irqrestore(&afe_priv->afe_ctrl_lock, flags);

	if (need_update)
		regmap_update_bits(afe->regmap, AFE_DAC_CON0, 0x1, 0x0);

	return 0;
}

int mt8519_afe_block_dpidle(struct mtk_base_afe *afe)
{
	struct mt8519_afe_private *afe_priv = afe->platform_priv;
	const s32 cpu_dma_latency_us = 1200;

	mutex_lock(&afe_priv->block_dpidle_mutex);
	if (afe_priv->block_dpidle_ref_cnt == 0)
		cpu_latency_qos_add_request(&qos_request, cpu_dma_latency_us);
	afe_priv->block_dpidle_ref_cnt++;
	mutex_unlock(&afe_priv->block_dpidle_mutex);
	return 0;
}

int mt8519_afe_unblock_dpidle(struct mtk_base_afe *afe)
{
	struct mt8519_afe_private *afe_priv = afe->platform_priv;

	mutex_lock(&afe_priv->block_dpidle_mutex);
	afe_priv->block_dpidle_ref_cnt--;
	if (afe_priv->block_dpidle_ref_cnt == 0)
		cpu_latency_qos_remove_request(&qos_request);
	else if (afe_priv->block_dpidle_ref_cnt < 0)
		afe_priv->block_dpidle_ref_cnt = 0;
	mutex_unlock(&afe_priv->block_dpidle_mutex);
	return 0;
}

int mt8519_afe_enable_apll_tuner_cfg(struct mtk_base_afe *afe,
				     unsigned int apll)
{
	struct mt8519_afe_private *afe_priv = afe->platform_priv;

	mutex_lock(&afe_priv->afe_clk_mutex);
	if (++afe_priv->apll_tuner_ref_cnt[apll] == 1) {
		if (apll == MT8519_AFE_APLL1) {
			regmap_update_bits(afe->regmap, AFE_APLL_TUNER_CFG,
					   AFE_APLL_TUNER_CFG_MASK, 0x372);
			regmap_update_bits(afe->regmap, AFE_APLL_TUNER_CFG,
					   AFE_APLL_TUNER_CFG_EN_MASK, 0x1);
		} else {
			regmap_update_bits(afe->regmap, AFE_APLL_TUNER_CFG1,
					   AFE_APLL_TUNER_CFG1_MASK, 0x374);
			regmap_update_bits(afe->regmap, AFE_APLL_TUNER_CFG1,
					   AFE_APLL_TUNER_CFG1_EN_MASK, 0x1);
		}
	}
	mutex_unlock(&afe_priv->afe_clk_mutex);
	return 0;
}

int mt8519_afe_disable_apll_tuner_cfg(struct mtk_base_afe *afe,
				      unsigned int apll)
{
	struct mt8519_afe_private *afe_priv = afe->platform_priv;

	mutex_lock(&afe_priv->afe_clk_mutex);
	afe_priv->apll_tuner_ref_cnt[apll]--;
	if (afe_priv->apll_tuner_ref_cnt[apll] == 0) {
		if (apll == MT8519_AFE_APLL1)
			regmap_update_bits(afe->regmap, AFE_APLL_TUNER_CFG,
					   AFE_APLL_TUNER_CFG_EN_MASK, 0x0);
		else
			regmap_update_bits(afe->regmap, AFE_APLL_TUNER_CFG1,
					   AFE_APLL_TUNER_CFG1_EN_MASK, 0x0);
	} else if (afe_priv->apll_tuner_ref_cnt[apll] < 0) {
		afe_priv->apll_tuner_ref_cnt[apll] = 0;
	}
	mutex_unlock(&afe_priv->afe_clk_mutex);
	return 0;
}

int mt8519_afe_enable_apll_associated_cfg(struct mtk_base_afe *afe,
					  unsigned int apll)
{
	struct mt8519_afe_private *afe_priv = afe->platform_priv;

	if (apll == MT8519_AFE_APLL1) {
		clk_prepare_enable(afe_priv->clocks[MT8519_CLK_FAPLL1]);
		mt8519_afe_enable_top_cg(afe, MT8519_TOP_CG_APLL);
		mt8519_afe_enable_top_cg(afe, MT8519_TOP_CG_APLL_TUNER);
		mt8519_afe_enable_apll_tuner_cfg(afe, MT8519_AFE_APLL1);
	} else {
		clk_prepare_enable(afe_priv->clocks[MT8519_CLK_FAPLL2]);
		mt8519_afe_enable_top_cg(afe, MT8519_TOP_CG_APLL2);
		mt8519_afe_enable_top_cg(afe, MT8519_TOP_CG_APLL2_TUNER);
		mt8519_afe_enable_apll_tuner_cfg(afe, MT8519_AFE_APLL2);
	}

	return 0;
}

int mt8519_afe_disable_apll_associated_cfg(struct mtk_base_afe *afe,
					   unsigned int apll)
{
	struct mt8519_afe_private *afe_priv = afe->platform_priv;

	if (apll == MT8519_AFE_APLL1) {
		mt8519_afe_disable_apll_tuner_cfg(afe, MT8519_AFE_APLL1);
		mt8519_afe_disable_top_cg(afe, MT8519_TOP_CG_APLL_TUNER);
		mt8519_afe_disable_top_cg(afe, MT8519_TOP_CG_APLL);
		clk_disable_unprepare(afe_priv->clocks[MT8519_CLK_FAPLL1]);
	} else {
		mt8519_afe_disable_apll_tuner_cfg(afe, MT8519_AFE_APLL2);
		mt8519_afe_disable_top_cg(afe, MT8519_TOP_CG_APLL2_TUNER);
		mt8519_afe_disable_top_cg(afe, MT8519_TOP_CG_APLL2);
		clk_disable_unprepare(afe_priv->clocks[MT8519_CLK_FAPLL2]);
	}

	return 0;
}
