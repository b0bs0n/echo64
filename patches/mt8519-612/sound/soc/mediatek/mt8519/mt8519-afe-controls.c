// SPDX-License-Identifier: GPL-2.0
/*
 * Mediatek 8519 audio controls
 *
 * Copyright (c) 2021 MediaTek Inc.
 * Author: Jia Zeng <jia.zeng@mediatek.com>
 */

#include <linux/ktime.h>
#include <linux/math64.h>
#include <sound/pcm.h>
#include <sound/soc.h>
#include "mt8519-afe-controls.h"
#include "mt8519-afe-common.h"
#include "mt8519-reg.h"
#include "mt8519-afe-utils.h"
#include "../common/mtk-base-afe.h"
#include "../common/mtk-afe-platform-driver.h"



#define ENUM_TO_STR(enum) #enum

enum mixer_control_func {
	CTRL_SINEGEN_LOOPBACK_MODE = 0,
	CTRL_SINEGEN_TIMING,
	CTRL_ETDM_IN_DATA_SRC,
	CTRL_ETDM_IN_SLAVE_MODE_SRC,
	CTRL_MULTI_IN_BCK_SEL,
	CTRL_MULTI_IN_LRCK_SEL,
	CTRL_MULTI_IN_SDATA0_SEL,
	CTRL_MULTI_IN_SDATA1_SEL,
	CTRL_MULTI_IN_SDATA2_SEL,
	CTRL_MULTI_IN_SDATA3_SEL,
	CTRL_SPDIF_IN_PORT_SEL,
	CTRL_CM1_START_CH_SEL,
	CTRL_ETDM_OUT2_SYNC_MODE_SRC,
};

enum sinegen_loopback_mode {
	SINEGEN_I00_I01 = 0,
	SINEGEN_I02_I03,
	SINEGEN_I04_I11,
	SINEGEN_I12_I19,
	SINEGEN_I20_I21,
	SINEGEN_I22_I29,
	SINEGEN_I30_I33,
	SINEGEN_I34_I35,
	SINEGEN_I36_I37,
	SINEGEN_I38_I39,
	SINEGEN_I40_I41,
	SINEGEN_I42_I57,
	SINEGEN_O00_O01,
	SINEGEN_O02_O03,
	SINEGEN_O04_O11,
	SINEGEN_O12_O13,
	SINEGEN_O14_O15,
	SINEGEN_O16_O17,
	SINEGEN_O20_O21,
	SINEGEN_O42_O43,
	SINEGEN_O44_O45,
	SINEGEN_O46_O47,
	SINEGEN_O48_O49,
	SINEGEN_O26_O41,
	SINEGEN_UL9,
	SINEGEN_UL2,
	SINEGEN_I60_I61 = 28,
	SINEGEN_I58_I59,
	SINEGEN_NONE,
};

enum sinegen_timing {
	SINEGEN_8K = 0,
	SINEGEN_12K,
	SINEGEN_16K,
	SINEGEN_24K,
	SINEGEN_32K,
	SINEGEN_48K,
	SINEGEN_96K,
	SINEGEN_192K,
	SINEGEN_384K,
	SINEGEN_7P35K,
	SINEGEN_11P025K,
	SINEGEN_14P7K,
	SINEGEN_22P05K,
	SINEGEN_29P4K,
	SINEGEN_44P1K,
	SINEGEN_88P2K,
	SINEGEN_176P4K,
	SINEGEN_352P8K,
	SINEGEN_DL_1X_EN,
	SINEGEN_SGEN_EN,
};

enum etdm_in_data_src {
	ETDM_IN_FROM_PAD = 0,
	ETDM_IN_FROM_ETDM_OUT2,
};

enum etdm_in_slave_mode_src {
	ETDM_IN_SLAVE_FROM_SELF = 0,
	ETDM_IN_SLAVE_FROM_ETDM_OUT2,
};

enum etdm_out2_sync_mode_src {
	ETDM_OUT2_SYNC_FROM_IN1 = 0,
	ETDM_OUT2_SYNC_FROM_IN2,
};

enum cm1_start_ch {
	CM1_START_8CH = 0,
	CM1_START_9CH,
	CM1_START_10CH,
	CM1_START_11CH,
	CM1_START_12CH,
};

static const char *const sinegen_loopback_mode_func[] = {
	ENUM_TO_STR(SINEGEN_I00_I01),
	ENUM_TO_STR(SINEGEN_I02_I03),
	ENUM_TO_STR(SINEGEN_I04_I11),
	ENUM_TO_STR(SINEGEN_I12_I19),
	ENUM_TO_STR(SINEGEN_I20_I21),
	ENUM_TO_STR(SINEGEN_I22_I29),
	ENUM_TO_STR(SINEGEN_I30_I33),
	ENUM_TO_STR(SINEGEN_I34_I35),
	ENUM_TO_STR(SINEGEN_I36_I37),
	ENUM_TO_STR(SINEGEN_I38_I39),
	ENUM_TO_STR(SINEGEN_I40_I41),
	ENUM_TO_STR(SINEGEN_I42_I57),
	ENUM_TO_STR(SINEGEN_O00_O01),
	ENUM_TO_STR(SINEGEN_O02_O03),
	ENUM_TO_STR(SINEGEN_O04_O11),
	ENUM_TO_STR(SINEGEN_O12_O13),
	ENUM_TO_STR(SINEGEN_O14_O15),
	ENUM_TO_STR(SINEGEN_O16_O17),
	ENUM_TO_STR(SINEGEN_O20_O21),
	ENUM_TO_STR(SINEGEN_O42_O43),
	ENUM_TO_STR(SINEGEN_O44_O45),
	ENUM_TO_STR(SINEGEN_O46_O47),
	ENUM_TO_STR(SINEGEN_O48_O49),
	ENUM_TO_STR(SINEGEN_O26_O41),
	ENUM_TO_STR(SINEGEN_UL9),
	ENUM_TO_STR(SINEGEN_UL2),
	ENUM_TO_STR(SINEGEN_I60_I61),
	ENUM_TO_STR(SINEGEN_I58_I59),
	ENUM_TO_STR(SINEGEN_NONE),
};

static const char *const sinegen_timing_func[] = {
	ENUM_TO_STR(SINEGEN_8K),
	ENUM_TO_STR(SINEGEN_12K),
	ENUM_TO_STR(SINEGEN_16K),
	ENUM_TO_STR(SINEGEN_24K),
	ENUM_TO_STR(SINEGEN_32K),
	ENUM_TO_STR(SINEGEN_48K),
	ENUM_TO_STR(SINEGEN_96K),
	ENUM_TO_STR(SINEGEN_192K),
	ENUM_TO_STR(SINEGEN_384K),
	ENUM_TO_STR(SINEGEN_7P35K),
	ENUM_TO_STR(SINEGEN_11P025K),
	ENUM_TO_STR(SINEGEN_14P7K),
	ENUM_TO_STR(SINEGEN_22P05K),
	ENUM_TO_STR(SINEGEN_29P4K),
	ENUM_TO_STR(SINEGEN_44P1K),
	ENUM_TO_STR(SINEGEN_88P2K),
	ENUM_TO_STR(SINEGEN_176P4K),
	ENUM_TO_STR(SINEGEN_352P8K),
	ENUM_TO_STR(SINEGEN_DL_1X_EN),
	ENUM_TO_STR(SINEGEN_SGEN_EN),
};

static const char *const etdm_in_data_src_func[] = {
	ENUM_TO_STR(ETDM_IN_FROM_PAD),
	ENUM_TO_STR(ETDM_IN_FROM_ETDM_OUT2),
};

static const char *const etdm_in_slave_mode_src_func[] = {
	ENUM_TO_STR(ETDM_IN_SLAVE_FROM_SELF),
	ENUM_TO_STR(ETDM_IN_SLAVE_FROM_ETDM_OUT2),
};

static const char *const cm1_start_ch_func[] = {
	ENUM_TO_STR(CM1_START_8CH),
	ENUM_TO_STR(CM1_START_9CH),
	ENUM_TO_STR(CM1_START_10CH),
	ENUM_TO_STR(CM1_START_11CH),
	ENUM_TO_STR(CM1_START_12CH),
};

static const char *const etdm_out2_sync_mode_src_func[] = {
	ENUM_TO_STR(ETDM_OUT2_SYNC_FROM_IN1),
	ENUM_TO_STR(ETDM_OUT2_SYNC_FROM_IN2),
};

static const char *const multi_in_bck_sel_func[] = {
	"SPLIN_BCK",
	"I2S_IN_SLAVE_BCK",
	"I2S_OUT_SLAVE_BCK",
	"TDM_IN_SLAVE_BCK",
	"TDM_OUT_SLAVE_BCK",
	"I2S_IN_MASTER_BCK",
	"I2S_OUT_MASTER_BCK",
	"TDM_IN_MASTER_BCK",
	"TDM_OUT_MASTER_BCK",
	"NO_BCK",
	"NO_BCK",
	"NO_BCK",
	"NO_BCK",
	"NO_BCK",
	"NO_BCK",
	"NO_BCK",
};

static const char *const multi_in_lrck_sel_func[] = {
	"SPLIN_LRCK",
	"I2S_IN_SLAVE_LRCK",
	"I2S_OUT_SLAVE_LRCK",
	"TDM_IN_SLAVE_LRCK",
	"TDM_OUT_SLAVE_LRCK",
	"I2S_IN_MASTER_LRCK",
	"I2S_OUT_MASTER_LRCK",
	"TDM_IN_MASTER_LRCK",
	"TDM_OUT_MASTER_LRCK",
	"NO_LRCK",
	"NO_LRCK",
	"NO_LRCK",
	"NO_LRCK",
	"NO_LRCK",
	"NO_LRCK",
	"NO_LRCK",
};

static const char *const multi_in_sdata_sel_func[] = {
	"SPLIN_SDATA",
	"I2S_OUT_DATA",
	"NO_DATA",
	"I2S_IN_DATA",
};

static const char *const spdif_in_port_sel_func[] = {
	ENUM_TO_STR(SPDIF_IN_PORT_NONE),
	ENUM_TO_STR(SPDIF_IN_PORT_OPT),
	ENUM_TO_STR(SPDIF_IN_PORT_COAXIAL),
	ENUM_TO_STR(SPDIF_IN_PORT_ARC),
};

static const struct soc_enum mt8519_afe_soc_enums[] = {
	[CTRL_SINEGEN_LOOPBACK_MODE] =
		SOC_ENUM_SINGLE_EXT(ARRAY_SIZE(sinegen_loopback_mode_func),
				    sinegen_loopback_mode_func),
	[CTRL_SINEGEN_TIMING] =
		SOC_ENUM_SINGLE_EXT(ARRAY_SIZE(sinegen_timing_func),
				    sinegen_timing_func),
	[CTRL_ETDM_IN_DATA_SRC] =
		SOC_ENUM_SINGLE_EXT(ARRAY_SIZE(etdm_in_data_src_func),
				    etdm_in_data_src_func),
	[CTRL_ETDM_IN_SLAVE_MODE_SRC] =
		SOC_ENUM_SINGLE_EXT(ARRAY_SIZE(etdm_in_slave_mode_src_func),
				    etdm_in_slave_mode_src_func),
	[CTRL_MULTI_IN_BCK_SEL] =
		SOC_ENUM_SINGLE(AFE_LOOPBACK_CFG0, 0,
			ARRAY_SIZE(multi_in_bck_sel_func),
			multi_in_bck_sel_func),
	[CTRL_MULTI_IN_LRCK_SEL] =
		SOC_ENUM_SINGLE(AFE_LOOPBACK_CFG0, 4,
			ARRAY_SIZE(multi_in_lrck_sel_func),
			multi_in_lrck_sel_func),
	[CTRL_MULTI_IN_SDATA0_SEL] =
		SOC_ENUM_SINGLE(AFE_LOOPBACK_CFG0, 8,
			ARRAY_SIZE(multi_in_sdata_sel_func),
			multi_in_sdata_sel_func),
	[CTRL_MULTI_IN_SDATA1_SEL] =
		SOC_ENUM_SINGLE(AFE_LOOPBACK_CFG0, 10,
			ARRAY_SIZE(multi_in_sdata_sel_func),
			multi_in_sdata_sel_func),
	[CTRL_MULTI_IN_SDATA2_SEL] =
		SOC_ENUM_SINGLE(AFE_LOOPBACK_CFG0, 12,
			ARRAY_SIZE(multi_in_sdata_sel_func),
			multi_in_sdata_sel_func),
	[CTRL_MULTI_IN_SDATA3_SEL] =
		SOC_ENUM_SINGLE(AFE_LOOPBACK_CFG0, 14,
			ARRAY_SIZE(multi_in_sdata_sel_func),
			multi_in_sdata_sel_func),
	[CTRL_SPDIF_IN_PORT_SEL] =
		SOC_ENUM_SINGLE_EXT(ARRAY_SIZE(spdif_in_port_sel_func),
				    spdif_in_port_sel_func),
	[CTRL_CM1_START_CH_SEL] =
		SOC_ENUM_SINGLE_EXT(ARRAY_SIZE(cm1_start_ch_func),
					cm1_start_ch_func),
	[CTRL_ETDM_OUT2_SYNC_MODE_SRC] =
		SOC_ENUM_SINGLE_EXT(ARRAY_SIZE(etdm_out2_sync_mode_src_func),
					etdm_out2_sync_mode_src_func),
};

struct gnt_memif_info {
	int dai_id;
	char dai_name[32];
	unsigned int pbuf_size_reg;
	unsigned int pbuf_size_shift;
	unsigned int pbuf_size_mask;
	unsigned int pbuf_size_unit;
	unsigned int pbuf_mon_reg;
	unsigned int pbuf_mon_shift;
	unsigned int pbuf_mon_mask;
	unsigned int pbuf_mon_unit;
	int cur_tolerance;
};

static const struct gnt_memif_info gnt_memif_data[] = {
	{
		.dai_id = MT8519_AFE_MEMIF_DLM,
		.dai_name = "DLM",
		.pbuf_size_reg = AFE_DL10_CON0,
		.pbuf_size_shift = 16,
		.pbuf_size_mask = 0x3,
		.pbuf_size_unit = 64,
		.pbuf_mon_reg = AFE_MEMIF_BUF_MON5,
		.pbuf_mon_shift = 16,
		.pbuf_mon_mask = 0x7f,
		.pbuf_mon_unit = 8,
		.cur_tolerance = 1,
	},
	{
		.dai_id = MT8519_AFE_MEMIF_DL3,
		.dai_name = "DL3",
		.pbuf_size_reg = AFE_DL3_CON0,
		.pbuf_size_shift = 16,
		.pbuf_size_mask = 0x3,
		.pbuf_size_unit = 32,
		.pbuf_mon_reg = AFE_MEMIF_BUF_MON1,
		.pbuf_mon_shift = 0,
		.pbuf_mon_mask = 0x3f,
		.pbuf_mon_unit = 8,
		.cur_tolerance = 1,
	},
};


static int mt8519_afe_cm_bypass_get(struct snd_kcontrol *kcontrol,
				    struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *cmpnt = snd_soc_kcontrol_component(kcontrol);
	struct mtk_base_afe *afe = snd_soc_component_get_drvdata(cmpnt);
	struct mt8519_afe_private *afe_priv = afe->platform_priv;
	struct mt8519_control_data *data = &afe_priv->ctrl_data;

	if (!strcmp(kcontrol->id.name, "CM0_Bypass_Switch"))
		ucontrol->value.integer.value[0] = data->bypass_cm0;
	else if (!strcmp(kcontrol->id.name, "CM1_Bypass_Switch"))
		ucontrol->value.integer.value[0] = data->bypass_cm1;

	return 0;
}

static int mt8519_afe_cm_bypass_put(struct snd_kcontrol *kcontrol,
				    struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *cmpnt = snd_soc_kcontrol_component(kcontrol);
	struct mtk_base_afe *afe = snd_soc_component_get_drvdata(cmpnt);
	struct mt8519_afe_private *afe_priv = afe->platform_priv;
	struct mt8519_control_data *data = &afe_priv->ctrl_data;

	if (!strcmp(kcontrol->id.name, "CM0_Bypass_Switch"))
		data->bypass_cm0 = (ucontrol->value.integer.value[0]) ?
				   true : false;
	else if (!strcmp(kcontrol->id.name, "CM1_Bypass_Switch"))
		data->bypass_cm1 = (ucontrol->value.integer.value[0]) ?
				   true : false;

	return 0;
}

static int mt8519_afe_singen_enable_get(struct snd_kcontrol *kcontrol,
					struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *cmpnt = snd_soc_kcontrol_component(kcontrol);
	struct mtk_base_afe *afe = snd_soc_component_get_drvdata(cmpnt);
	unsigned int val = 0;

	mt8519_afe_enable_main_clk(afe);

	regmap_read(afe->regmap, AFE_SINEGEN_CON0, &val);

	mt8519_afe_disable_main_clk(afe);

	ucontrol->value.integer.value[0] = (val & AFE_SINEGEN_CON0_EN);

	return 0;
}

static int mt8519_afe_singen_enable_put(struct snd_kcontrol *kcontrol,
					struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *cmpnt = snd_soc_kcontrol_component(kcontrol);
	struct mtk_base_afe *afe = snd_soc_component_get_drvdata(cmpnt);

	mt8519_afe_enable_main_clk(afe);

	if (ucontrol->value.integer.value[0]) {
		mt8519_afe_enable_top_cg(afe, MT8519_TOP_CG_TML);

		regmap_update_bits(afe->regmap, AFE_SINEGEN_CON0,
				   AFE_SINEGEN_CON0_EN,
				   AFE_SINEGEN_CON0_EN);
	} else {
		regmap_update_bits(afe->regmap, AFE_SINEGEN_CON0,
				   AFE_SINEGEN_CON0_EN,
				   0x0);

		mt8519_afe_disable_top_cg(afe, MT8519_TOP_CG_TML);
	}

	mt8519_afe_disable_main_clk(afe);

	return 0;
}

static int mt8519_afe_sinegen_loopback_mode_get(struct snd_kcontrol *kcontrol,
	struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *cmpnt = snd_soc_kcontrol_component(kcontrol);
	struct mtk_base_afe *afe = snd_soc_component_get_drvdata(cmpnt);
	unsigned int mode;
	unsigned int val;

	mt8519_afe_enable_main_clk(afe);

	regmap_read(afe->regmap, AFE_SINEGEN_CON0, &val);

	mt8519_afe_disable_main_clk(afe);

	mode = (val & AFE_SINEGEN_CON0_MODE_MASK) >> 27;

	if (mode >= SINEGEN_NONE)
		mode = SINEGEN_NONE;

	ucontrol->value.integer.value[0] = mode;

	return 0;
}

static int mt8519_afe_sinegen_loopback_mode_put(struct snd_kcontrol *kcontrol,
	struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *cmpnt = snd_soc_kcontrol_component(kcontrol);
	struct mtk_base_afe *afe = snd_soc_component_get_drvdata(cmpnt);
	unsigned int mode;
	unsigned int val;

	mode = ucontrol->value.integer.value[0];

	val = (mode << 27) & AFE_SINEGEN_CON0_MODE_MASK;

	mt8519_afe_enable_main_clk(afe);

	regmap_update_bits(afe->regmap, AFE_SINEGEN_CON0,
			   AFE_SINEGEN_CON0_MODE_MASK, val);

	mt8519_afe_disable_main_clk(afe);

	return 0;
}

static int mt8519_afe_cm1_start_ch_get(struct snd_kcontrol *kcontrol,
				    struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *cmpnt = snd_soc_kcontrol_component(kcontrol);
	struct mtk_base_afe *afe = snd_soc_component_get_drvdata(cmpnt);
	struct mt8519_afe_private *afe_priv = afe->platform_priv;
	struct mt8519_control_data *data = &afe_priv->ctrl_data;

	ucontrol->value.integer.value[0] = data->cm1_start_ch;

	return 0;
}

static int mt8519_afe_cm1_start_ch_put(struct snd_kcontrol *kcontrol,
	struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *cmpnt = snd_soc_kcontrol_component(kcontrol);
	struct mtk_base_afe *afe = snd_soc_component_get_drvdata(cmpnt);
	struct mt8519_afe_private *afe_priv = afe->platform_priv;
	struct mt8519_control_data *data = &afe_priv->ctrl_data;

	data->cm1_start_ch = ucontrol->value.integer.value[0];

	return 0;
}

static int mt8519_afe_sinegen_timing_get(struct snd_kcontrol *kcontrol,
	struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *cmpnt = snd_soc_kcontrol_component(kcontrol);
	struct mtk_base_afe *afe = snd_soc_component_get_drvdata(cmpnt);
	unsigned int timing;
	unsigned int val;

	mt8519_afe_enable_main_clk(afe);

	regmap_read(afe->regmap, AFE_SINEGEN_CON1, &val);

	mt8519_afe_disable_main_clk(afe);

	val = (val & AFE_SINEGEN_CON1_TIMING_CH1_MASK) >> 16;

	switch (val) {
	case AFE_SINEGEN_CON1_TIMING_8K:
		timing = SINEGEN_8K;
		break;
	case AFE_SINEGEN_CON1_TIMING_12K:
		timing = SINEGEN_12K;
		break;
	case AFE_SINEGEN_CON1_TIMING_16K:
		timing = SINEGEN_16K;
		break;
	case AFE_SINEGEN_CON1_TIMING_24K:
		timing = SINEGEN_24K;
		break;
	case AFE_SINEGEN_CON1_TIMING_32K:
		timing = SINEGEN_32K;
		break;
	case AFE_SINEGEN_CON1_TIMING_48K:
		timing = SINEGEN_48K;
		break;
	case AFE_SINEGEN_CON1_TIMING_96K:
		timing = SINEGEN_96K;
		break;
	case AFE_SINEGEN_CON1_TIMING_192K:
		timing = SINEGEN_192K;
		break;
	case AFE_SINEGEN_CON1_TIMING_384K:
		timing = SINEGEN_384K;
		break;
	case AFE_SINEGEN_CON1_TIMING_7P35K:
		timing = SINEGEN_7P35K;
		break;
	case AFE_SINEGEN_CON1_TIMING_11P025K:
		timing = SINEGEN_11P025K;
		break;
	case AFE_SINEGEN_CON1_TIMING_14P7K:
		timing = SINEGEN_14P7K;
		break;
	case AFE_SINEGEN_CON1_TIMING_22P05K:
		timing = SINEGEN_22P05K;
		break;
	case AFE_SINEGEN_CON1_TIMING_29P4K:
		timing = SINEGEN_29P4K;
		break;
	case AFE_SINEGEN_CON1_TIMING_44P1K:
		timing = SINEGEN_44P1K;
		break;
	case AFE_SINEGEN_CON1_TIMING_88P2K:
		timing = SINEGEN_88P2K;
		break;
	case AFE_SINEGEN_CON1_TIMING_176P4K:
		timing = SINEGEN_176P4K;
		break;
	case AFE_SINEGEN_CON1_TIMING_352P8K:
		timing = SINEGEN_352P8K;
		break;
	case AFE_SINEGEN_CON1_TIMING_DL_1X_EN:
		timing = SINEGEN_DL_1X_EN;
		break;
	case AFE_SINEGEN_CON1_TIMING_SGEN_EN:
		timing = SINEGEN_SGEN_EN;
		break;
	default:
		timing = SINEGEN_8K;
		break;
	}

	ucontrol->value.integer.value[0] = timing;

	return 0;
}

static int mt8519_afe_sinegen_timing_put(struct snd_kcontrol *kcontrol,
	struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *cmpnt = snd_soc_kcontrol_component(kcontrol);
	struct mtk_base_afe *afe = snd_soc_component_get_drvdata(cmpnt);
	unsigned int timing;
	unsigned int val;

	timing = ucontrol->value.integer.value[0];

	switch (timing) {
	case SINEGEN_8K:
		val = AFE_SINEGEN_CON1_TIMING_8K;
		break;
	case SINEGEN_12K:
		val = AFE_SINEGEN_CON1_TIMING_12K;
		break;
	case SINEGEN_16K:
		val = AFE_SINEGEN_CON1_TIMING_16K;
		break;
	case SINEGEN_24K:
		val = AFE_SINEGEN_CON1_TIMING_24K;
		break;
	case SINEGEN_32K:
		val = AFE_SINEGEN_CON1_TIMING_32K;
		break;
	case SINEGEN_48K:
		val = AFE_SINEGEN_CON1_TIMING_48K;
		break;
	case SINEGEN_96K:
		val = AFE_SINEGEN_CON1_TIMING_96K;
		break;
	case SINEGEN_192K:
		val = AFE_SINEGEN_CON1_TIMING_192K;
		break;
	case SINEGEN_384K:
		val = AFE_SINEGEN_CON1_TIMING_384K;
		break;
	case SINEGEN_7P35K:
		val = AFE_SINEGEN_CON1_TIMING_7P35K;
		break;
	case SINEGEN_11P025K:
		val = AFE_SINEGEN_CON1_TIMING_11P025K;
		break;
	case SINEGEN_14P7K:
		val = AFE_SINEGEN_CON1_TIMING_14P7K;
		break;
	case SINEGEN_22P05K:
		val = AFE_SINEGEN_CON1_TIMING_22P05K;
		break;
	case SINEGEN_29P4K:
		val = AFE_SINEGEN_CON1_TIMING_29P4K;
		break;
	case SINEGEN_44P1K:
		val = AFE_SINEGEN_CON1_TIMING_44P1K;
		break;
	case SINEGEN_88P2K:
		val = AFE_SINEGEN_CON1_TIMING_88P2K;
		break;
	case SINEGEN_176P4K:
		val = AFE_SINEGEN_CON1_TIMING_176P4K;
		break;
	case SINEGEN_352P8K:
		val = AFE_SINEGEN_CON1_TIMING_352P8K;
		break;
	case SINEGEN_DL_1X_EN:
		val = AFE_SINEGEN_CON1_TIMING_DL_1X_EN;
		break;
	case SINEGEN_SGEN_EN:
		val = AFE_SINEGEN_CON1_TIMING_SGEN_EN;
		break;
	default:
		val = AFE_SINEGEN_CON1_TIMING_8K;
		break;
	}

	mt8519_afe_enable_main_clk(afe);

	regmap_update_bits(afe->regmap, AFE_SINEGEN_CON1,
			   AFE_SINEGEN_CON1_TIMING_CH1_MASK |
			   AFE_SINEGEN_CON1_TIMING_CH2_MASK,
			   AFE_SINEGEN_CON1_TIMING_CH1(val) |
			   AFE_SINEGEN_CON1_TIMING_CH2(val));

	mt8519_afe_disable_main_clk(afe);

	return 0;
}

static int mt8519_afe_ul8_sinegen_get(struct snd_kcontrol *kcontrol,
				      struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *cmpnt = snd_soc_kcontrol_component(kcontrol);
	struct mtk_base_afe *afe = snd_soc_component_get_drvdata(cmpnt);
	unsigned int val = 0;

	mt8519_afe_enable_main_clk(afe);

	regmap_read(afe->regmap, ASYS_TOP_CON, &val);

	mt8519_afe_disable_main_clk(afe);

	ucontrol->value.integer.value[0] = (val & ASYS_TCON_UL8_USE_SINEGEN);

	return 0;
}

static int mt8519_afe_ul8_sinegen_put(struct snd_kcontrol *kcontrol,
				      struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *cmpnt = snd_soc_kcontrol_component(kcontrol);
	struct mtk_base_afe *afe = snd_soc_component_get_drvdata(cmpnt);

	mt8519_afe_enable_main_clk(afe);

	if (ucontrol->value.integer.value[0])
		regmap_update_bits(afe->regmap, ASYS_TOP_CON,
				   ASYS_TCON_UL8_USE_SINEGEN,
				   ASYS_TCON_UL8_USE_SINEGEN);
	else
		regmap_update_bits(afe->regmap, ASYS_TOP_CON,
				   ASYS_TCON_UL8_USE_SINEGEN,
				   0x0);

	mt8519_afe_disable_main_clk(afe);

	return 0;
}

static int mt8519_afe_etdm_in_data_source_get(struct snd_kcontrol *kcontrol,
	struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *cmpnt = snd_soc_kcontrol_component(kcontrol);
	struct mtk_base_afe *afe = snd_soc_component_get_drvdata(cmpnt);
	unsigned int src = ETDM_IN_FROM_PAD;
	unsigned int val;

	mt8519_afe_enable_main_clk(afe);

	regmap_read(afe->regmap, ETDM_COWORK_CON1, &val);

	mt8519_afe_disable_main_clk(afe);

	if (!strcmp(kcontrol->id.name, "ETDM_IN1_Data_Source_Select")) {
		val = val & ETDM_COWORK_CON1_TDM_IN1_DAT0_SEL_MASK;

		if (val == ETDM_COWORK_CON1_TDM_IN1_DAT0_SEL_PAD)
			src = ETDM_IN_FROM_PAD;
		else if (val == ETDM_COWORK_CON1_TDM_IN1_DAT0_SEL_OUT2)
			src = ETDM_IN_FROM_ETDM_OUT2;
	} else if (!strcmp(kcontrol->id.name, "ETDM_IN2_Data_Source_Select")) {
		val = val & ETDM_COWORK_CON1_TDM_IN2_DAT0_SEL_MASK;

		if (val == ETDM_COWORK_CON1_TDM_IN2_DAT0_SEL_PAD)
			src = ETDM_IN_FROM_PAD;
		else if (val == ETDM_COWORK_CON1_TDM_IN2_DAT0_SEL_OUT2)
			src = ETDM_IN_FROM_ETDM_OUT2;
	}

	ucontrol->value.integer.value[0] = src;

	return 0;
}

static int mt8519_afe_etdm_in_data_source_put(struct snd_kcontrol *kcontrol,
	struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *cmpnt = snd_soc_kcontrol_component(kcontrol);
	struct mtk_base_afe *afe = snd_soc_component_get_drvdata(cmpnt);
	unsigned int src;

	src = ucontrol->value.integer.value[0];

	mt8519_afe_enable_main_clk(afe);

	if (!strcmp(kcontrol->id.name, "ETDM_IN1_Data_Source_Select")) {
		if (src == ETDM_IN_FROM_PAD)
			regmap_update_bits(afe->regmap, ETDM_COWORK_CON1,
				   ETDM_COWORK_CON1_TDM_IN1_DAT0_SEL_MASK |
				   ETDM_COWORK_CON1_TDM_IN1_DAT1_3_SEL_MASK,
				   ETDM_COWORK_CON1_TDM_IN1_DAT0_SEL_PAD |
				   ETDM_COWORK_CON1_TDM_IN1_DAT1_3_SEL_PAD);
		else if (src == ETDM_IN_FROM_ETDM_OUT2)
			regmap_update_bits(afe->regmap, ETDM_COWORK_CON1,
				   ETDM_COWORK_CON1_TDM_IN1_DAT0_SEL_MASK |
				   ETDM_COWORK_CON1_TDM_IN1_DAT1_3_SEL_MASK,
				   ETDM_COWORK_CON1_TDM_IN1_DAT0_SEL_OUT2 |
				   ETDM_COWORK_CON1_TDM_IN1_DAT1_3_SEL_OUT2);
	} else if (!strcmp(kcontrol->id.name, "ETDM_IN2_Data_Source_Select")) {
		if (src == ETDM_IN_FROM_PAD)
			regmap_update_bits(afe->regmap, ETDM_COWORK_CON1,
				   ETDM_COWORK_CON1_TDM_IN2_DAT0_SEL_MASK |
				   ETDM_COWORK_CON1_TDM_IN2_DAT1_3_SEL_MASK,
				   ETDM_COWORK_CON1_TDM_IN2_DAT0_SEL_PAD |
				   ETDM_COWORK_CON1_TDM_IN2_DAT1_3_SEL_PAD);
		else if (src == ETDM_IN_FROM_ETDM_OUT2)
			regmap_update_bits(afe->regmap, ETDM_COWORK_CON1,
				   ETDM_COWORK_CON1_TDM_IN2_DAT0_SEL_MASK |
				   ETDM_COWORK_CON1_TDM_IN2_DAT1_3_SEL_MASK,
				   ETDM_COWORK_CON1_TDM_IN2_DAT0_SEL_OUT2 |
				   ETDM_COWORK_CON1_TDM_IN2_DAT1_3_SEL_OUT2);
	}

	mt8519_afe_disable_main_clk(afe);

	return 0;
}

static int mt8519_afe_etdm_in_slave_mode_src_get(struct snd_kcontrol *kcontrol,
	struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *cmpnt = snd_soc_kcontrol_component(kcontrol);
	struct mtk_base_afe *afe = snd_soc_component_get_drvdata(cmpnt);
	unsigned int src = ETDM_IN_SLAVE_FROM_SELF;
	unsigned int val0, val1;

	mt8519_afe_enable_main_clk(afe);

	regmap_read(afe->regmap, ETDM_COWORK_CON0, &val0);
	regmap_read(afe->regmap, ETDM_COWORK_CON1, &val1);

	mt8519_afe_disable_main_clk(afe);

	if (!strcmp(kcontrol->id.name, "ETDM_IN1_Slave_Mode_Source_Select")) {
		val0 = val0 & ETDM_COWORK_CON0_TDM_IN1_SLV_SEL_MASK;

		if (val0 == ETDM_COWORK_CON0_TDM_IN1_SLV_SEL_IN1_SLV)
			src = ETDM_IN_SLAVE_FROM_SELF;
		else if (val0 == ETDM_COWORK_CON0_TDM_IN1_SLV_SEL_OUT2_MAS)
			src = ETDM_IN_SLAVE_FROM_ETDM_OUT2;
	} else if (!strcmp(kcontrol->id.name,
			   "ETDM_IN2_Slave_Mode_Source_Select")) {
		val1 = val1 & ETDM_COWORK_CON1_TDM_IN2_SLV_SEL_MASK;

		if (val1 == ETDM_COWORK_CON1_TDM_IN2_SLV_SEL_IN2_SLV)
			src = ETDM_IN_SLAVE_FROM_SELF;
		else if (val1 == ETDM_COWORK_CON1_TDM_IN2_SLV_SEL_OUT2_MAS)
			src = ETDM_IN_SLAVE_FROM_ETDM_OUT2;
	}

	ucontrol->value.integer.value[0] = src;

	return 0;
}

static int mt8519_afe_etdm_in_slave_mode_src_put(struct snd_kcontrol *kcontrol,
	struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *cmpnt = snd_soc_kcontrol_component(kcontrol);
	struct mtk_base_afe *afe = snd_soc_component_get_drvdata(cmpnt);
	unsigned int src;

	src = ucontrol->value.integer.value[0];

	mt8519_afe_enable_main_clk(afe);

	if (!strcmp(kcontrol->id.name, "ETDM_IN1_Slave_Mode_Source_Select")) {
		if (src == ETDM_IN_SLAVE_FROM_SELF)
			regmap_update_bits(afe->regmap, ETDM_COWORK_CON0,
				   ETDM_COWORK_CON0_TDM_IN1_SLV_SEL_MASK,
				   ETDM_COWORK_CON0_TDM_IN1_SLV_SEL_IN1_SLV);
		else if (src == ETDM_IN_SLAVE_FROM_ETDM_OUT2)
			regmap_update_bits(afe->regmap, ETDM_COWORK_CON0,
				   ETDM_COWORK_CON0_TDM_IN1_SLV_SEL_MASK,
				   ETDM_COWORK_CON0_TDM_IN1_SLV_SEL_OUT2_MAS);
	} else if (!strcmp(kcontrol->id.name,
			   "ETDM_IN2_Slave_Mode_Source_Select")) {
		if (src == ETDM_IN_SLAVE_FROM_SELF)
			regmap_update_bits(afe->regmap, ETDM_COWORK_CON1,
				   ETDM_COWORK_CON1_TDM_IN2_SLV_SEL_MASK,
				   ETDM_COWORK_CON1_TDM_IN2_SLV_SEL_IN2_SLV);
		else if (src == ETDM_IN_SLAVE_FROM_ETDM_OUT2)
			regmap_update_bits(afe->regmap, ETDM_COWORK_CON1,
				   ETDM_COWORK_CON1_TDM_IN2_SLV_SEL_MASK,
				   ETDM_COWORK_CON1_TDM_IN2_SLV_SEL_OUT2_MAS);
	}

	mt8519_afe_disable_main_clk(afe);

	return 0;
}


static int mt8519_afe_etdm_out2_sync_mode_src_get(struct snd_kcontrol *kcontrol,
	struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *cmpnt = snd_soc_kcontrol_component(kcontrol);
	struct mtk_base_afe *afe = snd_soc_component_get_drvdata(cmpnt);
	unsigned int src = ETDM_IN_SLAVE_FROM_SELF;
	unsigned int val;

	mt8519_afe_enable_main_clk(afe);

	regmap_read(afe->regmap, ETDM_COWORK_CON0, &val);

	mt8519_afe_disable_main_clk(afe);

	val = val & ETDM_COWORK_CON0_TDM_OUT2_SYNC_SEL_MASK;

	if (val == ETDM_COWORK_CON0_TDM_OUT2_SYNC_SEL_IN1)
		src = ETDM_OUT2_SYNC_FROM_IN1;
	else if (val == ETDM_COWORK_CON0_TDM_OUT2_SYNC_SEL_IN2)
		src = ETDM_OUT2_SYNC_FROM_IN2;

	ucontrol->value.integer.value[0] = src;

	return 0;
}

static int mt8519_afe_etdm_out2_sync_mode_src_put(struct snd_kcontrol *kcontrol,
	struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *cmpnt = snd_soc_kcontrol_component(kcontrol);
	struct mtk_base_afe *afe = snd_soc_component_get_drvdata(cmpnt);
	unsigned int src;

	src = ucontrol->value.integer.value[0];

	mt8519_afe_enable_main_clk(afe);

	if (src == ETDM_OUT2_SYNC_FROM_IN1)
		regmap_update_bits(afe->regmap, ETDM_COWORK_CON0,
			   ETDM_COWORK_CON0_TDM_OUT2_SYNC_SEL_MASK,
			   ETDM_COWORK_CON0_TDM_OUT2_SYNC_SEL_IN1);
	else if (src == ETDM_OUT2_SYNC_FROM_IN2)
		regmap_update_bits(afe->regmap, ETDM_COWORK_CON0,
			   ETDM_COWORK_CON0_TDM_OUT2_SYNC_SEL_MASK,
			   ETDM_COWORK_CON0_TDM_OUT2_SYNC_SEL_IN2);

	mt8519_afe_disable_main_clk(afe);

	return 0;
}


static int mt8519_afe_pcm_loopback_get(struct snd_kcontrol *kcontrol,
				       struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *cmpnt = snd_soc_kcontrol_component(kcontrol);
	struct mtk_base_afe *afe = snd_soc_component_get_drvdata(cmpnt);
	unsigned int val = 0;

	mt8519_afe_enable_main_clk(afe);

	regmap_read(afe->regmap, PCM_INTF_CON2, &val);

	mt8519_afe_disable_main_clk(afe);

	ucontrol->value.integer.value[0] = (val & PCM_INTF_CON2_LPBK_EN);

	return 0;
}

static int mt8519_afe_pcm_loopback_put(struct snd_kcontrol *kcontrol,
				       struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *cmpnt = snd_soc_kcontrol_component(kcontrol);
	struct mtk_base_afe *afe = snd_soc_component_get_drvdata(cmpnt);

	mt8519_afe_enable_main_clk(afe);

	if (ucontrol->value.integer.value[0])
		regmap_update_bits(afe->regmap, PCM_INTF_CON2,
				   PCM_INTF_CON2_LPBK_EN,
				   PCM_INTF_CON2_LPBK_EN);
	else
		regmap_update_bits(afe->regmap, PCM_INTF_CON2,
				   PCM_INTF_CON2_LPBK_EN,
				   0x0);

	mt8519_afe_disable_main_clk(afe);

	return 0;
}

static int mt8519_afe_dmic_sinegen_enable_get(struct snd_kcontrol *kcontrol,
	struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *cmpnt = snd_soc_kcontrol_component(kcontrol);
	struct mtk_base_afe *afe = snd_soc_component_get_drvdata(cmpnt);
	unsigned int val = 0;

	mt8519_afe_enable_main_clk(afe);

	regmap_read(afe->regmap, AFE_DMIC0_UL_SRC_CON1, &val);

	mt8519_afe_disable_main_clk(afe);

	ucontrol->value.integer.value[0] =
		(val & DMIC_UL_CON1_SGEN_EN) ? 1 : 0;

	return 0;
}

static int mt8519_afe_dmic_sinegen_enable_put(struct snd_kcontrol *kcontrol,
	struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *cmpnt = snd_soc_kcontrol_component(kcontrol);
	struct mtk_base_afe *afe = snd_soc_component_get_drvdata(cmpnt);
	unsigned int val_cfg = 0;
	unsigned int val_en = 0;
	unsigned int read_val = 0;
	unsigned int regs[] = {
		AFE_DMIC0_UL_SRC_CON1,
		AFE_DMIC1_UL_SRC_CON1,
		AFE_DMIC2_UL_SRC_CON1,
		AFE_DMIC3_UL_SRC_CON1,
	};
	int i;

	mt8519_afe_enable_main_clk(afe);

	val_cfg |= DMIC_UL_CON1_SGEN_CH2_AMP_DIV(6) |
		   DMIC_UL_CON1_SGEN_CH2_FREQ_DIV(1) |
		   DMIC_UL_CON1_SGEN_CH1_AMP_DIV(6) |
		   DMIC_UL_CON1_SGEN_CH1_FREQ_DIV(1);

	regmap_read(afe->regmap, AFE_DMIC0_UL_SRC_CON0, &read_val);

	switch (read_val & (0x7 << 17)) {
	case DMIC_UL_CON0_VOCIE_MODE_8K:
		val_cfg |= DMIC_UL_CON1_SGEN_CH2_SINE_MODE(0) |
			   DMIC_UL_CON1_SGEN_CH1_SINE_MODE(0);
		break;
	case DMIC_UL_CON0_VOCIE_MODE_16K:
		val_cfg |= DMIC_UL_CON1_SGEN_CH2_SINE_MODE(3) |
			   DMIC_UL_CON1_SGEN_CH1_SINE_MODE(3);
		break;
	case DMIC_UL_CON0_VOCIE_MODE_32K:
		val_cfg |= DMIC_UL_CON1_SGEN_CH2_SINE_MODE(6) |
			   DMIC_UL_CON1_SGEN_CH1_SINE_MODE(6);
		break;
	case DMIC_UL_CON0_VOCIE_MODE_48K:
		val_cfg |= DMIC_UL_CON1_SGEN_CH2_SINE_MODE(8) |
			   DMIC_UL_CON1_SGEN_CH1_SINE_MODE(8);
		break;
	default:
		val_cfg |= DMIC_UL_CON1_SGEN_CH2_SINE_MODE(0) |
			   DMIC_UL_CON1_SGEN_CH1_SINE_MODE(0);
		break;
	}

	val_en |= DMIC_UL_CON1_SGEN_EN;

	if (ucontrol->value.integer.value[0]) {
		for (i = 0; i < ARRAY_SIZE(regs); i++)
			regmap_update_bits(afe->regmap, regs[i],
					   val_cfg | val_en,
					   val_cfg | val_en);
	} else {
		for (i = 0; i < ARRAY_SIZE(regs); i++)
			regmap_update_bits(afe->regmap, regs[i],
					   val_en,
					   0x0);
	}

	mt8519_afe_disable_main_clk(afe);

	return 0;
}

static int mt8519_afe_gasrc_in_sinegen_get(struct snd_kcontrol *kcontrol,
	struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *cmpnt = snd_soc_kcontrol_component(kcontrol);
	struct mtk_base_afe *afe = snd_soc_component_get_drvdata(cmpnt);
	unsigned int val = 0;

	mt8519_afe_enable_main_clk(afe);

	regmap_read(afe->regmap, AFE_SINEGEN_CON1, &val);

	mt8519_afe_disable_main_clk(afe);

	ucontrol->value.integer.value[0] =
		(val & AFE_SINEGEN_CON1_GASRC_IN_SGEN);

	return 0;
}

static int mt8519_afe_gasrc_in_sinegen_put(struct snd_kcontrol *kcontrol,
	struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *cmpnt = snd_soc_kcontrol_component(kcontrol);
	struct mtk_base_afe *afe = snd_soc_component_get_drvdata(cmpnt);

	mt8519_afe_enable_main_clk(afe);

	if (ucontrol->value.integer.value[0])
		regmap_update_bits(afe->regmap, AFE_SINEGEN_CON1,
				   AFE_SINEGEN_CON1_GASRC_IN_SGEN,
				   AFE_SINEGEN_CON1_GASRC_IN_SGEN);
	else
		regmap_update_bits(afe->regmap, AFE_SINEGEN_CON1,
				   AFE_SINEGEN_CON1_GASRC_IN_SGEN,
				   0x0);

	mt8519_afe_disable_main_clk(afe);

	return 0;
}

static int mt8519_afe_gasrc_out_sinegen_get(struct snd_kcontrol *kcontrol,
	struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *cmpnt = snd_soc_kcontrol_component(kcontrol);
	struct mtk_base_afe *afe = snd_soc_component_get_drvdata(cmpnt);
	unsigned int val = 0;

	mt8519_afe_enable_main_clk(afe);

	regmap_read(afe->regmap, AFE_SINEGEN_CON1, &val);

	mt8519_afe_disable_main_clk(afe);

	ucontrol->value.integer.value[0] =
		(val & AFE_SINEGEN_CON1_GASRC_OUT_SGEN);

	return 0;
}

static int mt8519_afe_gasrc_out_sinegen_put(struct snd_kcontrol *kcontrol,
	struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *cmpnt = snd_soc_kcontrol_component(kcontrol);
	struct mtk_base_afe *afe = snd_soc_component_get_drvdata(cmpnt);

	mt8519_afe_enable_main_clk(afe);

	if (ucontrol->value.integer.value[0])
		regmap_update_bits(afe->regmap, AFE_SINEGEN_CON1,
				   AFE_SINEGEN_CON1_GASRC_OUT_SGEN,
				   AFE_SINEGEN_CON1_GASRC_OUT_SGEN);
	else
		regmap_update_bits(afe->regmap, AFE_SINEGEN_CON1,
				   AFE_SINEGEN_CON1_GASRC_OUT_SGEN,
				   0x0);

	mt8519_afe_disable_main_clk(afe);

	return 0;
}

static int mt8519_afe_spdif_in_port_get(struct snd_kcontrol *kcontrol,
	struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *cmpnt = snd_soc_kcontrol_component(kcontrol);
	struct mtk_base_afe *afe = snd_soc_component_get_drvdata(cmpnt);
	struct mt8519_afe_private *afe_priv = afe->platform_priv;

	ucontrol->value.integer.value[0] = afe_priv->spdif_in_data.port;

	return 0;
}

static int mt8519_afe_spdif_in_port_put(struct snd_kcontrol *kcontrol,
	struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *cmpnt = snd_soc_kcontrol_component(kcontrol);
	struct mtk_base_afe *afe = snd_soc_component_get_drvdata(cmpnt);
	unsigned int port = ucontrol->value.integer.value[0];

	mt8519_afe_handle_spdif_in_port_change(afe, port);

	return 0;
}

static int mt8519_afe_spdif_in_chs_data_info(struct snd_kcontrol *kcontrol,
	struct snd_ctl_elem_info *uinfo)
{
	uinfo->type = SNDRV_CTL_ELEM_TYPE_BYTES;
	uinfo->count = 24;
	return 0;
}

static int mt8519_afe_spdif_in_chs_data_get(struct snd_kcontrol *kcontrol,
	struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *cmpnt = snd_soc_kcontrol_component(kcontrol);
	struct mtk_base_afe *afe = snd_soc_component_get_drvdata(cmpnt);
	struct mt8519_afe_private *afe_priv = afe->platform_priv;
	struct mt8519_spdif_in_data *spdif_in = &afe_priv->spdif_in_data;
	int i;

	if (spdif_in->port != SPDIF_IN_PORT_NONE) {
		mt8519_afe_enable_main_clk(afe);

		for (i = 0; i < 6; i++)
			regmap_read(afe->regmap,
				    AFE_SPDIFIN_CHSTS1 + i * 4,
				    &spdif_in->ch_status[i]);

		mt8519_afe_disable_main_clk(afe);
	} else {
		memset((void *)spdif_in->ch_status,
		       0xff, sizeof(spdif_in->ch_status));
	}

	memcpy((void *)ucontrol->value.bytes.data,
	       spdif_in->ch_status,
	       sizeof(spdif_in->ch_status));

	return 0;
}

static int mt8519_afe_spdif_in_rate_info(struct snd_kcontrol *kcontrol,
	struct snd_ctl_elem_info *uinfo)
{
	uinfo->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	uinfo->count = 1;
	return 0;
}

static int mt8519_afe_spdif_in_rate_get(struct snd_kcontrol *kcontrol,
	struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *cmpnt = snd_soc_kcontrol_component(kcontrol);
	struct mtk_base_afe *afe = snd_soc_component_get_drvdata(cmpnt);
	struct mt8519_afe_private *afe_priv = afe->platform_priv;
	struct mt8519_spdif_in_data *spdif_in = &afe_priv->spdif_in_data;

	if (spdif_in->port != SPDIF_IN_PORT_NONE)
		ucontrol->value.integer.value[0] = spdif_in->rate;
	else
		ucontrol->value.integer.value[0] = 0;

	return 0;
}

static int mt8519_afe_spdif_in_iec958_info(struct snd_kcontrol *kcontrol,
	struct snd_ctl_elem_info *uinfo)
{
	uinfo->type = SNDRV_CTL_ELEM_TYPE_IEC958;
	uinfo->count = 1;
	return 0;
}

static int mt8519_afe_spdif_in_iec958_get(struct snd_kcontrol *kcontrol,
	struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *cmpnt = snd_soc_kcontrol_component(kcontrol);
	struct mtk_base_afe *afe = snd_soc_component_get_drvdata(cmpnt);
	struct mt8519_afe_private *afe_priv = afe->platform_priv;
	struct mt8519_spdif_in_data *spdif_in = &afe_priv->spdif_in_data;
	int i;

	if (spdif_in->port != SPDIF_IN_PORT_NONE) {
		mt8519_afe_enable_main_clk(afe);

		for (i = 0; i < 6; i++)
			regmap_read(afe->regmap,
				    AFE_SPDIFIN_CHSTS1 + i * 4,
				    &spdif_in->ch_status[i]);

		mt8519_afe_disable_main_clk(afe);
	} else {
		memset((void *)spdif_in->ch_status,
		       0xff, sizeof(spdif_in->ch_status));
	}

	memcpy((void *)ucontrol->value.iec958.status,
	       spdif_in->ch_status,
	       sizeof(spdif_in->ch_status));

	return 0;
}

/*
 * Estimate when the next written frame leaves the memif, in CLOCK_MONOTONIC
 * nanoseconds: now plus the frames still queued in the ring buffer and in
 * the memif prefetch buffer. The stock driver used a vendor GPT counter
 * (13 MHz) and the core-internal snd_pcm_update_hw_ptr(); here the hardware
 * read position comes straight from the memif current-address register, so
 * the runtime state is left untouched.
 */
static s64 mt8519_afe_get_next_write_timestamp(struct snd_soc_card *card,
					       const struct gnt_memif_info *info)
{
	static s64 last_valid_ts = -1;
	struct snd_soc_pcm_runtime *rtd;
	struct snd_pcm_substream *substream = NULL;
	struct snd_pcm_runtime *runtime;
	struct snd_soc_dai *cpu_dai = NULL;
	struct mtk_base_afe *afe;
	struct mtk_base_afe_memif *memif;
	unsigned int pbuf_size = 0, pbuf_count = 0, cur = 0, base = 0;
	snd_pcm_sframes_t queued = 0, real, prefetch, hw_pos, old_pos;
	unsigned long flags;
	unsigned int rate = 0;
	s64 ts;

	for_each_card_rtds(card, rtd) {
		cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
		if (rtd->pcm && !strcmp(cpu_dai->name, info->dai_name)) {
			substream =
			   rtd->pcm->streams[SNDRV_PCM_STREAM_PLAYBACK].substream;
			break;
		}
	}

	if (!substream || !cpu_dai)
		return last_valid_ts;

	afe = snd_soc_component_get_drvdata(cpu_dai->component);
	memif = &afe->memif[cpu_dai->id];

	snd_pcm_stream_lock_irqsave(substream, flags);
	runtime = substream->runtime;
	ts = ktime_get_ns();

	if (!runtime ||
	    runtime->state == SNDRV_PCM_STATE_OPEN ||
	    runtime->state == SNDRV_PCM_STATE_DISCONNECTED ||
	    runtime->state == SNDRV_PCM_STATE_SUSPENDED) {
		snd_pcm_stream_unlock_irqrestore(substream, flags);
		goto out;
	}

	rate = runtime->rate;

	if (runtime->state == SNDRV_PCM_STATE_XRUN) {
		queued = 0;
	} else if (!snd_pcm_running(substream)) {
		queued = runtime->buffer_size -
			 snd_pcm_playback_avail(runtime) + runtime->delay;
	} else {
		regmap_read(afe->regmap, info->pbuf_size_reg, &pbuf_size);
		pbuf_size = info->pbuf_size_unit <<
			((pbuf_size >> info->pbuf_size_shift) &
			 info->pbuf_size_mask);
		prefetch = bytes_to_frames(runtime, pbuf_size);

		regmap_read(afe->regmap, info->pbuf_mon_reg, &pbuf_count);
		pbuf_count = ((pbuf_count >> info->pbuf_mon_shift) &
			      info->pbuf_mon_mask) * info->pbuf_mon_unit;

		regmap_read(afe->regmap, memif->data->reg_ofs_cur, &cur);
		regmap_read(afe->regmap, memif->data->reg_ofs_base, &base);

		queued = runtime->buffer_size -
			 snd_pcm_playback_avail(runtime) + runtime->delay;

		/* frames consumed since the last period interrupt */
		if (cur >= base) {
			hw_pos = bytes_to_frames(runtime, cur - base) %
				 runtime->buffer_size;
			old_pos = runtime->status->hw_ptr %
				  runtime->buffer_size;
			if (hw_pos < old_pos)
				hw_pos += runtime->buffer_size;
			queued -= hw_pos - old_pos;
		}

		real = queued + bytes_to_frames(runtime, pbuf_count);
		if (real <= queued + prefetch + info->cur_tolerance &&
		    real >= queued - info->cur_tolerance)
			queued = real;
	}
	snd_pcm_stream_unlock_irqrestore(substream, flags);

	if (queued > 0 && rate)
		ts += div_u64((u64)queued * NSEC_PER_SEC, rate);
out:
	last_valid_ts = ts;
	return ts;
}

static int mt8519_afe_dlm_timestamp_get(struct snd_kcontrol *kcontrol,
				     struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *component = snd_soc_kcontrol_component(kcontrol);

	ucontrol->value.integer64.value[0] =
	    mt8519_afe_get_next_write_timestamp(component->card,
						&gnt_memif_data[0]);
	return 0;
}

static int mt8519_afe_dl3_timestamp_get(struct snd_kcontrol *kcontrol,
				     struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *component = snd_soc_kcontrol_component(kcontrol);

	ucontrol->value.integer64.value[0] =
	    mt8519_afe_get_next_write_timestamp(component->card,
						&gnt_memif_data[1]);
	return 0;
}

static int mt8519_afe_apll1_clk_diff_get(struct snd_kcontrol *kcontrol,
	struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *cmpnt = snd_soc_kcontrol_component(kcontrol);
	struct mtk_base_afe *afe = snd_soc_component_get_drvdata(cmpnt);
	unsigned int val = 0;

	mt8519_afe_enable_main_clk(afe);

	regmap_read(afe->regmap, AFE_APLL_TUNER_CFG, &val);

	mt8519_afe_disable_main_clk(afe);

	ucontrol->value.integer.value[0] = val;

	return 0;
}

static int mt8519_afe_apll2_clk_diff_get(struct snd_kcontrol *kcontrol,
	struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *cmpnt = snd_soc_kcontrol_component(kcontrol);
	struct mtk_base_afe *afe = snd_soc_component_get_drvdata(cmpnt);
	unsigned int val = 0;

	mt8519_afe_enable_main_clk(afe);

	regmap_read(afe->regmap, AFE_APLL_TUNER_CFG1, &val);

	mt8519_afe_disable_main_clk(afe);

	ucontrol->value.integer.value[0] = val;

	return 0;
}

#define SND_SOC_CTL_RO(xname, xhandler_info, xhandler_get) \
{	.iface = SNDRV_CTL_ELEM_IFACE_MIXER, .name = xname, \
	.access = SNDRV_CTL_ELEM_ACCESS_READ | \
		  SNDRV_CTL_ELEM_ACCESS_VOLATILE, \
	.info = xhandler_info, .get = xhandler_get }

static const struct snd_kcontrol_new mt8519_afe_controls[] = {
	SOC_SINGLE_BOOL_EXT("CM0_Bypass_Switch",
			    0,
			    mt8519_afe_cm_bypass_get,
			    mt8519_afe_cm_bypass_put),
	SOC_SINGLE_BOOL_EXT("CM1_Bypass_Switch",
			    0,
			    mt8519_afe_cm_bypass_get,
			    mt8519_afe_cm_bypass_put),
	SOC_SINGLE_BOOL_EXT("SineGen_Enable_Switch",
			    0,
			    mt8519_afe_singen_enable_get,
			    mt8519_afe_singen_enable_put),
	SOC_ENUM_EXT("SineGen_Loopback_Mode_Select",
		     mt8519_afe_soc_enums[CTRL_SINEGEN_LOOPBACK_MODE],
		     mt8519_afe_sinegen_loopback_mode_get,
		     mt8519_afe_sinegen_loopback_mode_put),
	SOC_ENUM_EXT("SineGen_Timing_Select",
		     mt8519_afe_soc_enums[CTRL_SINEGEN_TIMING],
		     mt8519_afe_sinegen_timing_get,
		     mt8519_afe_sinegen_timing_put),
	SOC_SINGLE_RANGE("SineGen_Amp_Div_Ch1",
			 AFE_SINEGEN_CON0, 5, 0, 7, 0),
	SOC_SINGLE_RANGE("SineGen_Amp_Div_Ch2",
			 AFE_SINEGEN_CON0, 17, 0, 7, 0),
	SOC_SINGLE_RANGE("SineGen_Freq_Div_Ch1",
			 AFE_SINEGEN_CON0, 0, 0, 31, 0),
	SOC_SINGLE_RANGE("SineGen_Freq_Div_Ch2",
			 AFE_SINEGEN_CON0, 12, 0, 31, 0),
	SOC_SINGLE_BOOL_EXT("UL8_SineGen_Select",
			    0,
			    mt8519_afe_ul8_sinegen_get,
			    mt8519_afe_ul8_sinegen_put),
	SOC_ENUM_EXT("ETDM_IN1_Data_Source_Select",
		     mt8519_afe_soc_enums[CTRL_ETDM_IN_DATA_SRC],
		     mt8519_afe_etdm_in_data_source_get,
		     mt8519_afe_etdm_in_data_source_put),
	SOC_ENUM_EXT("ETDM_IN2_Data_Source_Select",
		     mt8519_afe_soc_enums[CTRL_ETDM_IN_DATA_SRC],
		     mt8519_afe_etdm_in_data_source_get,
		     mt8519_afe_etdm_in_data_source_put),
	SOC_ENUM_EXT("ETDM_IN1_Slave_Mode_Source_Select",
		     mt8519_afe_soc_enums[CTRL_ETDM_IN_SLAVE_MODE_SRC],
		     mt8519_afe_etdm_in_slave_mode_src_get,
		     mt8519_afe_etdm_in_slave_mode_src_put),
	SOC_ENUM_EXT("ETDM_IN2_Slave_Mode_Source_Select",
		     mt8519_afe_soc_enums[CTRL_ETDM_IN_SLAVE_MODE_SRC],
		     mt8519_afe_etdm_in_slave_mode_src_get,
		     mt8519_afe_etdm_in_slave_mode_src_put),
	SOC_SINGLE_BOOL_EXT("PCM_Tx2Rx_Loopback_Switch",
			    0,
			    mt8519_afe_pcm_loopback_get,
			    mt8519_afe_pcm_loopback_put),
	SOC_SINGLE_BOOL_EXT("DMIC_SineGen_Enable_Switch",
		     0,
		     mt8519_afe_dmic_sinegen_enable_get,
		     mt8519_afe_dmic_sinegen_enable_put),
	SOC_SINGLE_BOOL_EXT("GASRC_In_SineGen_Select",
			    0,
			    mt8519_afe_gasrc_in_sinegen_get,
			    mt8519_afe_gasrc_in_sinegen_put),
	SOC_SINGLE_BOOL_EXT("GASRC_Out_SineGen_Select",
			    0,
			    mt8519_afe_gasrc_out_sinegen_get,
			    mt8519_afe_gasrc_out_sinegen_put),
	SOC_ENUM("Multi_In_Bck_Select",
		 mt8519_afe_soc_enums[CTRL_MULTI_IN_BCK_SEL]),
	SOC_ENUM("Multi_In_Lrck_Select",
		 mt8519_afe_soc_enums[CTRL_MULTI_IN_LRCK_SEL]),
	SOC_ENUM("Multi_In_Sdata0_Select",
		 mt8519_afe_soc_enums[CTRL_MULTI_IN_SDATA0_SEL]),
	SOC_ENUM("Multi_In_Sdata1_Select",
		 mt8519_afe_soc_enums[CTRL_MULTI_IN_SDATA1_SEL]),
	SOC_ENUM("Multi_In_Sdata2_Select",
		 mt8519_afe_soc_enums[CTRL_MULTI_IN_SDATA2_SEL]),
	SOC_ENUM("Multi_In_Sdata3_Select",
		 mt8519_afe_soc_enums[CTRL_MULTI_IN_SDATA3_SEL]),
	SOC_ENUM_EXT("Spdif_In_Port_Select",
		     mt8519_afe_soc_enums[CTRL_SPDIF_IN_PORT_SEL],
		     mt8519_afe_spdif_in_port_get,
		     mt8519_afe_spdif_in_port_put),
	SND_SOC_CTL_RO("Spdif_In_Channel_Status_Data",
		       mt8519_afe_spdif_in_chs_data_info,
		       mt8519_afe_spdif_in_chs_data_get),
	SND_SOC_CTL_RO(SNDRV_CTL_NAME_IEC958("", CAPTURE, DEFAULT),
		       mt8519_afe_spdif_in_iec958_info,
		       mt8519_afe_spdif_in_iec958_get),
	SND_SOC_CTL_RO("Spdif_In_Rate",
		       mt8519_afe_spdif_in_rate_info,
		       mt8519_afe_spdif_in_rate_get),
	SOC_SINGLE("Spdif_Out_to_Spdif_In_Loopback_Switch",
		   AFE_SPDIFIN_CFG1, 14, 1, 0),
	SND_SOC_BYTES_EXT("DLM Timestamp",
				8,
				mt8519_afe_dlm_timestamp_get,
				NULL),
	SND_SOC_BYTES_EXT("DL3 Timestamp",
				8,
				mt8519_afe_dl3_timestamp_get,
				NULL),
	SND_SOC_BYTES_EXT("APLL1_CLK_DIFF",
				4,
				mt8519_afe_apll1_clk_diff_get,
				NULL),
	SND_SOC_BYTES_EXT("APLL2_CLK_DIFF",
				4,
				mt8519_afe_apll2_clk_diff_get,
				NULL),
	SOC_ENUM_EXT("CM1_Start_Ch_Select",
			mt8519_afe_soc_enums[CTRL_CM1_START_CH_SEL],
			mt8519_afe_cm1_start_ch_get,
			mt8519_afe_cm1_start_ch_put),
	SOC_ENUM_EXT("ETDM_OUT2_Sync_Mode_Source_Select",
			 mt8519_afe_soc_enums[CTRL_ETDM_OUT2_SYNC_MODE_SRC],
			 mt8519_afe_etdm_out2_sync_mode_src_get,
			 mt8519_afe_etdm_out2_sync_mode_src_put),
};

int mt8519_afe_add_controls(struct snd_soc_component *component)
{
	return snd_soc_add_component_controls(component, mt8519_afe_controls,
					     ARRAY_SIZE(mt8519_afe_controls));
}

