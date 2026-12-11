// SPDX-License-Identifier: GPL-2.0-only
/*
 * ASoC driver for the AKM AK5704 4-channel microphone ADC
 *
 * Copyright (C) 2019 Asahi Kasei Microdevices Corporation
 */

#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>
#include <sound/soc-dapm.h>
#include <sound/tlv.h>
#include "ak5704.h"

struct ak5704_priv {
	struct regmap *regmap;
	struct regulator *reset_supply;
	unsigned int sysclk;
	unsigned int tdm_mode;
	unsigned int pll_mode;
	unsigned int cm_mode;
	unsigned int bclk_mode;
	u32 adc_num;
	bool disable_suspend;
	bool supply_on;
};

static const struct reg_default ak5704_reg_defaults[] = {
	{ 0x00, 0x00 }, { 0x01, 0x00 }, { 0x02, 0x00 }, { 0x03, 0x00 },
	{ 0x04, 0x00 }, { 0x05, 0x66 }, { 0x06, 0x66 }, { 0x07, 0x00 },
	{ 0x08, 0x0a }, { 0x09, 0x00 }, { 0x0a, 0x00 }, { 0x0b, 0x00 },
	{ 0x0c, 0x00 }, { 0x0d, 0x00 }, { 0x0e, 0x00 }, { 0x0f, 0x00 },
	{ 0x10, 0x00 }, { 0x11, 0x00 }, { 0x12, 0x00 }, { 0x13, 0x00 },
	{ 0x14, 0x00 }, { 0x15, 0x80 }, { 0x16, 0x80 }, { 0x17, 0x80 },
	{ 0x18, 0x80 }, { 0x19, 0x00 }, { 0x1a, 0x00 }, { 0x1b, 0x00 },
	{ 0x1c, 0x07 }, { 0x1d, 0x01 }, { 0x1e, 0x01 }, { 0x1f, 0x01 },
	{ 0x20, 0x72 }, { 0x21, 0x00 }, { 0x22, 0x01 }, { 0x23, 0x0f },
	{ 0x24, 0x00 }, { 0x25, 0x00 }, { 0x26, 0x40 }, { 0x27, 0x91 },
	{ 0x28, 0x91 }, { 0x29, 0xe1 }, { 0x2a, 0x80 }, { 0x2b, 0x91 },
	{ 0x2c, 0x91 }, { 0x2d, 0xe1 }, { 0x2e, 0x80 }, { 0x2f, 0x7e },
	{ 0x30, 0xc1 }, { 0x31, 0x82 }, { 0x32, 0x7d }, { 0x33, 0x00 },
	{ 0x34, 0x00 }, { 0x35, 0x00 }, { 0x36, 0x00 }, { 0x37, 0x7e },
	{ 0x38, 0xc1 }, { 0x39, 0x82 }, { 0x3a, 0x7d }, { 0x3b, 0x00 },
	{ 0x3c, 0x00 }, { 0x3d, 0x00 }, { 0x3e, 0x00 }, { 0x3f, 0x78 },
	{ 0x40, 0xdf }, { 0x41, 0x8e }, { 0x42, 0x42 }, { 0x43, 0x00 },
	{ 0x44, 0x00 }, { 0x45, 0x00 }, { 0x46, 0x00 },
};

static const DECLARE_TLV_DB_SCALE(ak5704_mgain_tlv, 0, 300, 0);
static const DECLARE_TLV_DB_SCALE(ak5704_ivol_tlv, -5437, 37, 0);

static const char * const ak5704_micpw_texts[] = { "2.8V", "2.5V", "1.8V", "AVDD" };
static SOC_ENUM_SINGLE_DECL(ak5704_micpw_enum, AK5704_04_MIC_INPUT_MIC_POWER, 0,
			    ak5704_micpw_texts);

static const char * const ak5704_dlc_texts[] = {
	"24-bit Linear", "16-bit Linear", "32-bit Linear",
};
static SOC_ENUM_SINGLE_DECL(ak5704_dlc_enum, AK5704_0E_AUDIO_IF_FORMAT, 4,
			    ak5704_dlc_texts);

static const char * const ak5704_tdm_texts[] = {
	"Stereo", "TDM128", "TDM256", "TDM512",
};
static const char * const ak5704_cm_texts[] = {
	"256fs", "512fs", "1028fs", "128fs",
};
static const char * const ak5704_clk_mode_texts[] = {
	"EXT", "BCLK PLL Mode", "MKCI PLL Mode",
};

static const struct soc_enum ak5704_tdm_enum =
	SOC_ENUM_SINGLE_EXT(ARRAY_SIZE(ak5704_tdm_texts), ak5704_tdm_texts);
static const struct soc_enum ak5704_cm_enum =
	SOC_ENUM_SINGLE_EXT(ARRAY_SIZE(ak5704_cm_texts), ak5704_cm_texts);
static const struct soc_enum ak5704_clk_mode_enum =
	SOC_ENUM_SINGLE_EXT(ARRAY_SIZE(ak5704_clk_mode_texts), ak5704_clk_mode_texts);

static int ak5704_tdm_get(struct snd_kcontrol *kcontrol,
			  struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *comp = snd_soc_kcontrol_component(kcontrol);
	struct ak5704_priv *ak = snd_soc_component_get_drvdata(comp);

	ucontrol->value.enumerated.item[0] = ak->tdm_mode;
	return 0;
}

static int ak5704_tdm_put(struct snd_kcontrol *kcontrol,
			  struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *comp = snd_soc_kcontrol_component(kcontrol);
	struct ak5704_priv *ak = snd_soc_component_get_drvdata(comp);
	unsigned int val = ucontrol->value.enumerated.item[0];

	if (val >= ARRAY_SIZE(ak5704_tdm_texts))
		return -EINVAL;
	ak->tdm_mode = val;
	snd_soc_component_update_bits(comp, AK5704_0E_AUDIO_IF_FORMAT,
				      AK5704_TDM_MASK, val << AK5704_TDM_SHIFT);
	return 0;
}

static int ak5704_cm_get(struct snd_kcontrol *kcontrol,
			 struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *comp = snd_soc_kcontrol_component(kcontrol);
	struct ak5704_priv *ak = snd_soc_component_get_drvdata(comp);

	ucontrol->value.enumerated.item[0] = ak->cm_mode;
	return 0;
}

static int ak5704_cm_put(struct snd_kcontrol *kcontrol,
			 struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *comp = snd_soc_kcontrol_component(kcontrol);
	struct ak5704_priv *ak = snd_soc_component_get_drvdata(comp);
	unsigned int val = ucontrol->value.enumerated.item[0];

	if (val >= ARRAY_SIZE(ak5704_cm_texts))
		return -EINVAL;
	ak->cm_mode = val;
	snd_soc_component_update_bits(comp, AK5704_08_CLOCK_MODE_SELECT,
				      AK5704_CM_MASK, val << 4);
	return 0;
}

static int ak5704_clk_mode_get(struct snd_kcontrol *kcontrol,
			       struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *comp = snd_soc_kcontrol_component(kcontrol);
	struct ak5704_priv *ak = snd_soc_component_get_drvdata(comp);

	ucontrol->value.enumerated.item[0] = ak->pll_mode;
	return 0;
}

static int ak5704_clk_mode_put(struct snd_kcontrol *kcontrol,
			       struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *comp = snd_soc_kcontrol_component(kcontrol);
	struct ak5704_priv *ak = snd_soc_component_get_drvdata(comp);
	unsigned int val = ucontrol->value.enumerated.item[0];

	if (val >= ARRAY_SIZE(ak5704_clk_mode_texts))
		return -EINVAL;
	ak->pll_mode = val;
	return 0;
}

static const struct snd_kcontrol_new ak5704_snd_controls[] = {
	SOC_SINGLE_TLV("AK5704 MIC Amp Gain 1A", AK5704_05_MIC_AMP_1_GAIN,
		       0, 0x0f, 0, ak5704_mgain_tlv),
	SOC_SINGLE_TLV("AK5704 MIC Amp Gain 1B", AK5704_05_MIC_AMP_1_GAIN,
		       4, 0x0f, 0, ak5704_mgain_tlv),
	SOC_SINGLE_TLV("AK5704 MIC Amp Gain 2A", AK5704_06_MIC_AMP_2_GAIN,
		       0, 0x0f, 0, ak5704_mgain_tlv),
	SOC_SINGLE_TLV("AK5704 MIC Amp Gain 2B", AK5704_06_MIC_AMP_2_GAIN,
		       4, 0x0f, 0, ak5704_mgain_tlv),

	SOC_SINGLE_TLV("AK5704 Input Digital Volume 1A", AK5704_27_INPUT_VOL_1A,
		       0, 0xff, 0, ak5704_ivol_tlv),
	SOC_SINGLE_TLV("AK5704 Input Digital Volume 1B", AK5704_28_INPUT_VOL_1B,
		       0, 0xff, 0, ak5704_ivol_tlv),
	SOC_SINGLE_TLV("AK5704 Input Digital Volume 2A", AK5704_2B_INPUT_VOL_2A,
		       0, 0xff, 0, ak5704_ivol_tlv),
	SOC_SINGLE_TLV("AK5704 Input Digital Volume 2B", AK5704_2C_INPUT_VOL_2B,
		       0, 0xff, 0, ak5704_ivol_tlv),

	SOC_ENUM("AK5704 Mic Power Output Voltage", ak5704_micpw_enum),
	SOC_ENUM("AK5704 SDTO Data Length", ak5704_dlc_enum),
	SOC_SINGLE("AK5704 Pull-down Disable bits PSW0N", AK5704_00_FLOW_CONTROL, 0, 1, 0),
	SOC_SINGLE("AK5704 Pull-down Disable bits PSW1N", AK5704_00_FLOW_CONTROL, 1, 1, 0),
	SOC_SINGLE("AK5704 Pull-down Disable bits PSW2N", AK5704_00_FLOW_CONTROL, 2, 1, 0),
	SOC_SINGLE("AK5704 HPF Control for ADC1", AK5704_14_DIGITAL_FILTER_SELECT, 0, 1, 0),
	SOC_SINGLE("AK5704 HPF Control for ADC2", AK5704_14_DIGITAL_FILTER_SELECT, 1, 1, 0),

	SOC_ENUM_EXT("AK5704 TDM Mode Select", ak5704_tdm_enum,
		     ak5704_tdm_get, ak5704_tdm_put),
	SOC_ENUM_EXT("AK5704 CODEC MCLK Frequency", ak5704_cm_enum,
		     ak5704_cm_get, ak5704_cm_put),
	SOC_ENUM_EXT("AK5704 Clock Mode Select", ak5704_clk_mode_enum,
		     ak5704_clk_mode_get, ak5704_clk_mode_put),
};

static const char * const ak5704_off_on_texts[] = { "Off", "On" };
static SOC_ENUM_SINGLE_VIRT_DECL(ak5704_adc1a_en_enum, ak5704_off_on_texts);
static SOC_ENUM_SINGLE_VIRT_DECL(ak5704_adc1b_en_enum, ak5704_off_on_texts);
static SOC_ENUM_SINGLE_VIRT_DECL(ak5704_adc2a_en_enum, ak5704_off_on_texts);
static SOC_ENUM_SINGLE_VIRT_DECL(ak5704_adc2b_en_enum, ak5704_off_on_texts);

static const struct snd_kcontrol_new ak5704_adc1a_en_ctl =
	SOC_DAPM_ENUM("ADCA1 Switch", ak5704_adc1a_en_enum);
static const struct snd_kcontrol_new ak5704_adc1b_en_ctl =
	SOC_DAPM_ENUM("ADCB1 Switch", ak5704_adc1b_en_enum);
static const struct snd_kcontrol_new ak5704_adc2a_en_ctl =
	SOC_DAPM_ENUM("ADCA2 Switch", ak5704_adc2a_en_enum);
static const struct snd_kcontrol_new ak5704_adc2b_en_ctl =
	SOC_DAPM_ENUM("ADCB2 Switch", ak5704_adc2b_en_enum);

static const char * const ak5704_pfsdo1_texts[] = { "ADC1", "ALC1_VADO" };
static const char * const ak5704_pfsdo2_texts[] = { "ADC2", "ALC2" };
static SOC_ENUM_SINGLE_DECL(ak5704_pfsdo1_enum, AK5704_03_POWER_MANAGEMENT_3, 2,
			    ak5704_pfsdo1_texts);
static SOC_ENUM_SINGLE_DECL(ak5704_pfsdo2_enum, AK5704_03_POWER_MANAGEMENT_3, 3,
			    ak5704_pfsdo2_texts);
static const struct snd_kcontrol_new ak5704_sdto1_mux_ctl =
	SOC_DAPM_ENUM("SDTO1 Select", ak5704_pfsdo1_enum);
static const struct snd_kcontrol_new ak5704_sdto2_mux_ctl =
	SOC_DAPM_ENUM("SDTO2 Select", ak5704_pfsdo2_enum);

static const struct snd_soc_dapm_widget ak5704_dapm_widgets[] = {
	SND_SOC_DAPM_INPUT("AIN1"),
	SND_SOC_DAPM_INPUT("AIN2"),

	SND_SOC_DAPM_MUX("AK5704 ADC1A Enable", SND_SOC_NOPM, 0, 0, &ak5704_adc1a_en_ctl),
	SND_SOC_DAPM_MUX("AK5704 ADC1B Enable", SND_SOC_NOPM, 0, 0, &ak5704_adc1b_en_ctl),
	SND_SOC_DAPM_MUX("AK5704 ADC2A Enable", SND_SOC_NOPM, 0, 0, &ak5704_adc2a_en_ctl),
	SND_SOC_DAPM_MUX("AK5704 ADC2B Enable", SND_SOC_NOPM, 0, 0, &ak5704_adc2b_en_ctl),

	SND_SOC_DAPM_ADC("ADC1A", NULL, SND_SOC_NOPM, 0, 0),
	SND_SOC_DAPM_ADC("ADC1B", NULL, SND_SOC_NOPM, 0, 0),
	SND_SOC_DAPM_ADC("ADC2A", NULL, SND_SOC_NOPM, 0, 0),
	SND_SOC_DAPM_ADC("ADC2B", NULL, SND_SOC_NOPM, 0, 0),

	SND_SOC_DAPM_PGA("ALC1", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_PGA("ALC2", SND_SOC_NOPM, 0, 0, NULL, 0),

	SND_SOC_DAPM_MUX("AK5704 SDTO1 MUX", SND_SOC_NOPM, 0, 0, &ak5704_sdto1_mux_ctl),
	SND_SOC_DAPM_MUX("AK5704 SDTO2 MUX", SND_SOC_NOPM, 0, 0, &ak5704_sdto2_mux_ctl),

	SND_SOC_DAPM_AIF_OUT("SDTO1", "Capture", 0, SND_SOC_NOPM, 0, 0),
	SND_SOC_DAPM_AIF_OUT("SDTO2", "Capture", 0, SND_SOC_NOPM, 0, 0),
};

static const struct snd_soc_dapm_route ak5704_dapm_routes[] = {
	{ "AK5704 ADC1A Enable", "On", "AIN1" },
	{ "AK5704 ADC1B Enable", "On", "AIN1" },
	{ "AK5704 ADC2A Enable", "On", "AIN2" },
	{ "AK5704 ADC2B Enable", "On", "AIN2" },

	{ "ADC1A", NULL, "AK5704 ADC1A Enable" },
	{ "ADC1B", NULL, "AK5704 ADC1B Enable" },
	{ "ADC2A", NULL, "AK5704 ADC2A Enable" },
	{ "ADC2B", NULL, "AK5704 ADC2B Enable" },

	{ "ALC1", NULL, "ADC1A" },
	{ "ALC1", NULL, "ADC1B" },
	{ "ALC2", NULL, "ADC2A" },
	{ "ALC2", NULL, "ADC2B" },

	{ "AK5704 SDTO1 MUX", "ADC1", "ADC1A" },
	{ "AK5704 SDTO1 MUX", "ADC1", "ADC1B" },
	{ "AK5704 SDTO1 MUX", "ALC1_VADO", "ALC1" },
	{ "AK5704 SDTO2 MUX", "ADC2", "ADC2A" },
	{ "AK5704 SDTO2 MUX", "ADC2", "ADC2B" },
	{ "AK5704 SDTO2 MUX", "ALC2", "ALC2" },

	{ "SDTO1", NULL, "AK5704 SDTO1 MUX" },
	{ "SDTO2", NULL, "AK5704 SDTO2 MUX" },
};

static int ak5704_rate_to_fs_bits(unsigned int rate)
{
	switch (rate) {
	case 8000:   return 0;
	case 11025:  return 1;
	case 12000:  return 2;
	case 16000:  return 4;
	case 22050:  return 5;
	case 24000:  return 6;
	case 32000:  return 8;
	case 44100:  return 9;
	case 48000:  return 10;
	case 88200:  return 12;
	case 96000:  return 13;
	case 176400: return 14;
	case 192000: return 15;
	default:     return -EINVAL;
	}
}

static int ak5704_configure_pll(struct snd_soc_component *comp, unsigned int fs)
{
	struct ak5704_priv *ak = snd_soc_component_get_drvdata(comp);
	unsigned int pll_out = (fs % 4000 == 0) ? AK5704_PLL_OUT_48K : AK5704_PLL_OUT_44K1;
	unsigned int pll_in, pld = 1, plm = 1, ref;
	bool use_bclk;

	if (ak->pll_mode == 1) {
		use_bclk = true;
		pll_in = (ak->tdm_mode == 0) ? ((32U << ak->bclk_mode) * fs)
					     : ((32U << (ak->tdm_mode + 1)) * fs);
	} else if (ak->pll_mode == 2) {
		if (!ak->sysclk)
			return -EINVAL;
		use_bclk = false;
		pll_in = ak->sysclk;
	} else {
		/* EXT clock mode: still power up mic bias, ADCs, and filter blocks */
		snd_soc_component_update_bits(comp, AK5704_01_POWER_MANAGEMENT_1,
					      AK5704_PM_ALL_CH_MASK, AK5704_PM_ALL_CH_MASK);
		snd_soc_component_update_bits(comp, AK5704_02_POWER_MANAGEMENT_2,
					      AK5704_PM_ALL_CH_MASK, AK5704_PM_ALL_CH_MASK);
		snd_soc_component_update_bits(comp, AK5704_03_POWER_MANAGEMENT_3,
					      AK5704_PM_ALL_CH_MASK, AK5704_PM_ALL_CH_MASK);
		return 0;
	}

	if (pll_in == 13000000) {
		pld = (fs % 4000 == 0) ? 0x54 : 0x26;
		plm = (fs % 4000 == 0) ? 0x18d : 0xa5;
	} else if (pll_in == 26000000 && (fs % 4000) != 0) {
		pld = 0x4c;
		plm = 0xa5;
	} else if (pll_in == 13500000 && (fs % 4000) != 0) {
		pld = 0xb6;
		plm = 0x2f9;
	} else if (pll_in == 27000000 && (fs % 4000) != 0) {
		pld = 0x182;
		plm = 0x327;
	} else {
		bool found = false;

		for (pld = 1; pld <= 65536; pld++) {
			ref = pll_in / pld;
			if (ref < 64000)
				break;
			if (ref > 640000 || (pll_in % pld) != 0 || (pll_out % ref) != 0)
				continue;
			plm = pll_out / ref;
			if (!use_bclk || plm == 0x78 || plm == 0xa0 || plm == 0xf0) {
				found = true;
				break;
			}
		}
		if (!found)
			return -EINVAL;
	}

	pld--;
	plm--;
	snd_soc_component_write(comp, AK5704_0A_PLL_REF_DIV_1, (pld >> 8) & 0xff);
	snd_soc_component_write(comp, AK5704_0C_PLL_FB_DIV_1, use_bclk ? ((plm >> 8) & 0xff) : 0);
	if (use_bclk) {
		snd_soc_component_write(comp, AK5704_0B_PLL_REF_DIV_2, 0x13);
		snd_soc_component_write(comp, AK5704_0D_PLL_FB_DIV_2, 0x63);
	} else {
		snd_soc_component_write(comp, AK5704_0B_PLL_REF_DIV_2,
					pll_in == 12288000 ? 0x13 : 0x27);
		snd_soc_component_write(comp, AK5704_0D_PLL_FB_DIV_2, 0x63);
	}
	snd_soc_component_update_bits(comp, AK5704_09_PLL_CLK_SOURCE,
				      AK5704_PLS_BCLK, use_bclk ? AK5704_PLS_BCLK : 0);

	snd_soc_component_update_bits(comp, AK5704_01_POWER_MANAGEMENT_1,
				      AK5704_PM_ALL_CH_MASK, AK5704_PM_ALL_CH_MASK);
	snd_soc_component_update_bits(comp, AK5704_02_POWER_MANAGEMENT_2,
				      AK5704_PM_ALL_CH_MASK, AK5704_PM_ALL_CH_MASK);
	snd_soc_component_update_bits(comp, AK5704_03_POWER_MANAGEMENT_3,
				      AK5704_PM_ALL_CH_MASK, AK5704_PM_ALL_CH_MASK);
	msleep(5);
	snd_soc_component_update_bits(comp, AK5704_01_POWER_MANAGEMENT_1,
				      AK5704_PMPLL, AK5704_PMPLL);
	msleep(3);
	return 0;
}

static int ak5704_check_cm_mode(unsigned int cm_mode, unsigned int fs)
{
	switch (cm_mode) {
	case 0: return fs <= 96000 ? 0 : -EINVAL;
	case 1: return (fs != 32000 && fs <= 48000) ? 0 : -EINVAL;
	case 2: return (fs != 16000 && fs <= 24000) ? 0 : -EINVAL;
	case 3: return (fs >= 176400 && fs <= 192000) ? 0 : -EINVAL;
	default: return -EINVAL;
	}
}

static int ak5704_hw_params(struct snd_pcm_substream *substream,
			    struct snd_pcm_hw_params *params,
			    struct snd_soc_dai *dai)
{
	struct snd_soc_component *comp = dai->component;
	struct ak5704_priv *ak = snd_soc_component_get_drvdata(comp);
	unsigned int fs = params_rate(params);
	int fs_bits = ak5704_rate_to_fs_bits(fs);
	unsigned int dlc;
	int ret;

	if (fs_bits < 0)
		return fs_bits;
	ret = ak5704_check_cm_mode(ak->cm_mode, fs);
	if (ret)
		return ret;

	switch (params_width(params)) {
	case 16: dlc = AK5704_DLC_16BIT; break;
	case 24: dlc = AK5704_DLC_24BIT; break;
	case 32: dlc = AK5704_DLC_32BIT; break;
	default: return -EINVAL;
	}
	snd_soc_component_update_bits(comp, AK5704_0E_AUDIO_IF_FORMAT, AK5704_DLC_MASK, dlc);
	snd_soc_component_update_bits(comp, AK5704_08_CLOCK_MODE_SELECT,
				      AK5704_FS_MASK, (unsigned int)fs_bits);

	return ak5704_configure_pll(comp, fs);
}

static int ak5704_set_dai_sysclk(struct snd_soc_dai *dai, int clk_id,
				 unsigned int freq, int dir)
{
	struct ak5704_priv *ak = snd_soc_component_get_drvdata(dai->component);

	ak->sysclk = freq;
	return 0;
}

static int ak5704_set_dai_fmt(struct snd_soc_dai *dai, unsigned int fmt)
{
	struct snd_soc_component *comp = dai->component;
	struct ak5704_priv *ak = snd_soc_component_get_drvdata(comp);
	unsigned int msn = 0, iface = 0;

	switch (fmt & SND_SOC_DAIFMT_CLOCK_PROVIDER_MASK) {
	case SND_SOC_DAIFMT_CBC_CFC:
		msn = 0;
		break;
	case SND_SOC_DAIFMT_CBP_CFP:
		msn = AK5704_MSN;
		if (ak->pll_mode == 0)
			ak->pll_mode = 2; /* default master mode to MCKI PLL */
		break;
	default:
		return -EINVAL;
	}

	switch (fmt & SND_SOC_DAIFMT_INV_MASK) {
	case SND_SOC_DAIFMT_NB_NF:
		break;
	case SND_SOC_DAIFMT_IB_NF:
		iface |= AK5704_BCKP_RISE;
		break;
	default:
		return -EINVAL;
	}

	switch (fmt & SND_SOC_DAIFMT_FORMAT_MASK) {
	case SND_SOC_DAIFMT_I2S:
		iface |= AK5704_DIF_I2S | (ak->tdm_mode << AK5704_TDM_SHIFT);
		break;
	case SND_SOC_DAIFMT_LEFT_J:
		iface |= AK5704_DIF_MSB | (ak->tdm_mode << AK5704_TDM_SHIFT);
		break;
	case SND_SOC_DAIFMT_DSP_A:
		if (ak->tdm_mode == 0)
			ak->tdm_mode = 1;
		iface |= AK5704_DIF_PCM_SHORT | (ak->tdm_mode << AK5704_TDM_SHIFT);
		break;
	case SND_SOC_DAIFMT_DSP_B:
		if (ak->tdm_mode == 0)
			ak->tdm_mode = 1;
		iface |= AK5704_DIF_MSB | (ak->tdm_mode << AK5704_TDM_SHIFT);
		break;
	default:
		return -EINVAL;
	}

	snd_soc_component_update_bits(comp, AK5704_00_FLOW_CONTROL, AK5704_MSN, msn);
	snd_soc_component_update_bits(comp, AK5704_0E_AUDIO_IF_FORMAT,
				      AK5704_TDM_MASK | AK5704_DIF_MASK | AK5704_BCKP_RISE,
				      iface);
	return 0;
}

static const struct snd_soc_dai_ops ak5704_dai_ops = {
	.hw_params	= ak5704_hw_params,
	.set_sysclk	= ak5704_set_dai_sysclk,
	.set_fmt	= ak5704_set_dai_fmt,
};

#define AK5704_FORMATS (SNDRV_PCM_FMTBIT_S16_LE | SNDRV_PCM_FMTBIT_S24_LE | \
			SNDRV_PCM_FMTBIT_S32_LE)

static struct snd_soc_dai_driver ak5704_dai_a = {
	.name = "ak5704-aif-a",
	.capture = {
		.stream_name = "Capture",
		.channels_min = 1,
		.channels_max = 4,
		.rates = SNDRV_PCM_RATE_8000_192000,
		.formats = AK5704_FORMATS,
	},
	.ops = &ak5704_dai_ops,
};

static struct snd_soc_dai_driver ak5704_dai_b = {
	.name = "ak5704-aif-b",
	.capture = {
		.stream_name = "Capture",
		.channels_min = 1,
		.channels_max = 4,
		.rates = SNDRV_PCM_RATE_8000_192000,
		.formats = AK5704_FORMATS,
	},
	.ops = &ak5704_dai_ops,
};

static int ak5704_component_probe(struct snd_soc_component *comp)
{
	snd_soc_component_write(comp, AK5704_2A_ALC_1_CONTROL, 0x80);
	snd_soc_component_write(comp, AK5704_2E_ALC_2_CONTROL, 0x80);
	snd_soc_component_update_bits(comp, AK5704_26_ALC_CONTROL_1, 0xdf, 0x00);
	snd_soc_component_update_bits(comp, AK5704_13_ADC_HPF, 0x7f, 0x70);
	snd_soc_component_write(comp, AK5704_41_VAHPF_COEFF_B1, 0xdf);
	snd_soc_component_write(comp, AK5704_42_VAHPF_COEFF_B2, 0x8e);
	snd_soc_component_update_bits(comp, AK5704_01_POWER_MANAGEMENT_1,
				      AK5704_PMVCOM, AK5704_PMVCOM);
	snd_soc_component_update_bits(comp, AK5704_04_MIC_INPUT_MIC_POWER,
				      AK5704_DIFF_INPUT_ALL_MASK,
				      AK5704_DIFF_INPUT_ALL_MASK);
	return 0;
}

static int ak5704_supply_enable(struct ak5704_priv *ak)
{
	int ret;

	if (ak->supply_on)
		return 0;
	ret = regulator_enable(ak->reset_supply);
	if (ret)
		return ret;
	ak->supply_on = true;
	return 0;
}

static void ak5704_supply_disable(struct ak5704_priv *ak)
{
	if (!ak->supply_on)
		return;
	regulator_disable(ak->reset_supply);
	ak->supply_on = false;
}

static void ak5704_supply_disable_action(void *data)
{
	ak5704_supply_disable(data);
}

static int ak5704_component_suspend(struct snd_soc_component *comp)
{
	struct ak5704_priv *ak = snd_soc_component_get_drvdata(comp);

	if (ak->disable_suspend)
		return 0;
	regcache_cache_only(ak->regmap, true);
	regcache_mark_dirty(ak->regmap);
	ak5704_supply_disable(ak);
	return 0;
}

static int ak5704_component_resume(struct snd_soc_component *comp)
{
	struct ak5704_priv *ak = snd_soc_component_get_drvdata(comp);
	int ret;

	if (ak->disable_suspend)
		return 0;
	ret = ak5704_supply_enable(ak);
	if (ret)
		return ret;
	regcache_cache_only(ak->regmap, false);
	return regcache_sync(ak->regmap);
}

static const struct snd_soc_component_driver ak5704_component_a = {
	.name			= "ak5704-codec-a",
	.probe			= ak5704_component_probe,
	.suspend		= ak5704_component_suspend,
	.resume			= ak5704_component_resume,
	.controls		= ak5704_snd_controls,
	.num_controls		= ARRAY_SIZE(ak5704_snd_controls),
	.dapm_widgets		= ak5704_dapm_widgets,
	.num_dapm_widgets	= ARRAY_SIZE(ak5704_dapm_widgets),
	.dapm_routes		= ak5704_dapm_routes,
	.num_dapm_routes	= ARRAY_SIZE(ak5704_dapm_routes),
	.endianness		= 1,
};

static const struct snd_soc_component_driver ak5704_component_b = {
	.name			= "ak5704-codec-b",
	.probe			= ak5704_component_probe,
	.suspend		= ak5704_component_suspend,
	.resume			= ak5704_component_resume,
	.controls		= ak5704_snd_controls,
	.num_controls		= ARRAY_SIZE(ak5704_snd_controls),
	.dapm_widgets		= ak5704_dapm_widgets,
	.num_dapm_widgets	= ARRAY_SIZE(ak5704_dapm_widgets),
	.dapm_routes		= ak5704_dapm_routes,
	.num_dapm_routes	= ARRAY_SIZE(ak5704_dapm_routes),
	.endianness		= 1,
};

static const struct regmap_config ak5704_regmap_cfg = {
	.reg_bits		= 8,
	.val_bits		= 8,
	.max_register		= AK5704_MAX_REGISTER,
	.reg_defaults		= ak5704_reg_defaults,
	.num_reg_defaults	= ARRAY_SIZE(ak5704_reg_defaults),
	.cache_type		= REGCACHE_RBTREE,
};

static int ak5704_i2c_probe(struct i2c_client *i2c)
{
	struct device *dev = &i2c->dev;
	struct ak5704_priv *ak;
	int ret;

	ak = devm_kzalloc(dev, sizeof(*ak), GFP_KERNEL);
	if (!ak)
		return -ENOMEM;

	ak->regmap = devm_regmap_init_i2c(i2c, &ak5704_regmap_cfg);
	if (IS_ERR(ak->regmap))
		return PTR_ERR(ak->regmap);

	ak->reset_supply = devm_regulator_get(dev, "reset-adc-regulator");
	if (IS_ERR(ak->reset_supply))
		return dev_err_probe(dev, PTR_ERR(ak->reset_supply),
				     "failed to get reset regulator\n");

	device_property_read_u32(dev, "adc-num", &ak->adc_num);
	ak->disable_suspend = device_property_read_bool(dev, "disable-suspend");
	i2c_set_clientdata(i2c, ak);

	ret = ak5704_supply_enable(ak);
	if (ret)
		return dev_err_probe(dev, ret, "failed to enable reset supply\n");

	ret = devm_add_action_or_reset(dev, ak5704_supply_disable_action, ak);
	if (ret)
		return ret;

	if (ak->adc_num == 1)
		return devm_snd_soc_register_component(dev, &ak5704_component_b,
						       &ak5704_dai_b, 1);

	return devm_snd_soc_register_component(dev, &ak5704_component_a,
					       &ak5704_dai_a, 1);
}

static void ak5704_i2c_shutdown(struct i2c_client *i2c)
{
	ak5704_supply_disable(i2c_get_clientdata(i2c));
}

static const struct of_device_id ak5704_of_match[] = {
	{ .compatible = "akm,ak5704" },
	{ }
};
MODULE_DEVICE_TABLE(of, ak5704_of_match);

static const struct i2c_device_id ak5704_i2c_id[] = {
	{ "ak5704" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, ak5704_i2c_id);

static struct i2c_driver ak5704_i2c_driver = {
	.driver = {
		.name = "ak5704",
		.of_match_table = ak5704_of_match,
	},
	.probe = ak5704_i2c_probe,
	.shutdown = ak5704_i2c_shutdown,
	.id_table = ak5704_i2c_id,
};
module_i2c_driver(ak5704_i2c_driver);

MODULE_DESCRIPTION("ASoC AKM AK5704 4-channel ADC driver");
MODULE_LICENSE("GPL");
