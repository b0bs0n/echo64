// SPDX-License-Identifier: GPL-2.0-only
/*
 * ALSA SoC ES7243L 2-channel microphone ADC driver
 *
 * Clean per-instance regmap driver supporting single or dual-chip (4-channel
 * TDM DSP-A) microphone arrays.
 */

#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/regmap.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>
#include <sound/tlv.h>

#include "es7243l.h"

struct es7243l_priv {
	struct regmap *regmap;
	unsigned int sysclk;
	unsigned int dai_id;
};

struct es7243l_coeff {
	u32 mclk;
	u32 rate;
	u8 osr;
	u8 prediv;
	u8 cf_dsp_div;
	u8 scale;
	u8 lrck_h;
	u8 lrck_l;
	u8 bclk_div;
};

static const struct es7243l_coeff es7243l_coeffs[] = {
	/* 12.288 MHz */
	{ 12288000,  8000, 0x20, 0x20, 0x00, 0x00, 0x05, 0xff, 0x17 },
	{ 12288000, 12000, 0x20, 0x10, 0x00, 0x00, 0x03, 0xff, 0x0f },
	{ 12288000, 16000, 0x20, 0x21, 0x00, 0x00, 0x02, 0xff, 0x0b },
	{ 12288000, 24000, 0x20, 0x00, 0x00, 0x00, 0x01, 0xff, 0x07 },
	{ 12288000, 32000, 0x20, 0x22, 0x00, 0x00, 0x01, 0x7f, 0x05 },
	{ 12288000, 48000, 0x20, 0x01, 0x00, 0x00, 0x00, 0xff, 0x03 },
	/* 6.144 MHz */
	{  6144000,  8000, 0x20, 0x21, 0x00, 0x00, 0x02, 0xff, 0x0b },
	{  6144000, 12000, 0x20, 0x00, 0x00, 0x00, 0x01, 0xff, 0x07 },
	{  6144000, 16000, 0x20, 0x22, 0x00, 0x00, 0x01, 0x7f, 0x05 },
	{  6144000, 24000, 0x20, 0x01, 0x00, 0x00, 0x00, 0xff, 0x03 },
	{  6144000, 32000, 0x20, 0x23, 0x00, 0x00, 0x00, 0xbf, 0x02 },
	{  6144000, 48000, 0x20, 0x02, 0x00, 0x00, 0x00, 0x7f, 0x01 },
	/* 4.096 MHz */
	{  4096000,  8000, 0x20, 0x00, 0x00, 0x00, 0x01, 0xff, 0x07 },
	{  4096000, 16000, 0x20, 0x01, 0x00, 0x00, 0x00, 0xff, 0x03 },
	{  4096000, 32000, 0x20, 0x02, 0x00, 0x00, 0x00, 0x7f, 0x01 },
	/* 3.072 MHz */
	{  3072000,  8000, 0x20, 0x22, 0x00, 0x00, 0x01, 0x7f, 0x05 },
	{  3072000, 12000, 0x20, 0x01, 0x00, 0x00, 0x00, 0xff, 0x03 },
	{  3072000, 16000, 0x20, 0x23, 0x00, 0x00, 0x00, 0xbf, 0x02 },
	{  3072000, 24000, 0x20, 0x02, 0x00, 0x00, 0x00, 0x7f, 0x01 },
	{  3072000, 32000, 0x10, 0x03, 0x20, 0x04, 0x00, 0x5f, 0x02 },
	{  3072000, 48000, 0x20, 0x03, 0x00, 0x00, 0x00, 0x3f, 0x00 },
	/* 2.048 MHz */
	{  2048000,  8000, 0x20, 0x01, 0x00, 0x00, 0x00, 0xff, 0x03 },
	{  2048000, 16000, 0x20, 0x02, 0x00, 0x00, 0x00, 0x7f, 0x01 },
	{  2048000, 32000, 0x20, 0x03, 0x00, 0x00, 0x00, 0x3f, 0x00 },
	/* 1.536 MHz */
	{  1536000,  8000, 0x20, 0x23, 0x00, 0x00, 0x00, 0xbf, 0x02 },
	{  1536000, 12000, 0x20, 0x02, 0x00, 0x00, 0x00, 0x7f, 0x01 },
	{  1536000, 16000, 0x10, 0x03, 0x20, 0x04, 0x00, 0x5f, 0x00 },
	{  1536000, 24000, 0x20, 0x03, 0x00, 0x00, 0x00, 0x3f, 0x00 },
	/* 11.2896 MHz */
	{ 11289600, 11025, 0x20, 0x10, 0x00, 0x00, 0x03, 0xff, 0x0f },
	{ 11289600, 22050, 0x20, 0x00, 0x00, 0x00, 0x01, 0xff, 0x07 },
	{ 11289600, 44100, 0x20, 0x01, 0x00, 0x00, 0x00, 0xff, 0x03 },
};

static const struct es7243l_coeff *es7243l_find_coeff(u32 mclk, u32 rate)
{
	size_t i;

	for (i = 0; i < ARRAY_SIZE(es7243l_coeffs); i++) {
		if (es7243l_coeffs[i].mclk == mclk &&
		    es7243l_coeffs[i].rate == rate)
			return &es7243l_coeffs[i];
	}

	return NULL;
}

static const DECLARE_TLV_DB_SCALE(es7243l_pga_tlv, 0, 300, 0);
static const DECLARE_TLV_DB_SCALE(es7243l_dig_vol_tlv, -9550, 50, 1);

static const struct snd_kcontrol_new es7243l_snd_controls[] = {
	SOC_SINGLE_TLV("PGA1 Gain", ES7243L_PGA1, 0, 0x0e, 0, es7243l_pga_tlv),
	SOC_SINGLE_TLV("PGA2 Gain", ES7243L_PGA2, 0, 0x0e, 0, es7243l_pga_tlv),
	SOC_SINGLE_TLV("ADC Capture Volume", ES7243L_ADC_VOL, 0, 0xff, 0,
		       es7243l_dig_vol_tlv),
	SOC_SINGLE("ADC1 Mute Switch", ES7243L_SDP_FORMAT, 6, 1, 0),
	SOC_SINGLE("ADC2 Mute Switch", ES7243L_SDP_FORMAT, 7, 1, 0),
};

static const struct snd_soc_dapm_widget es7243l_dapm_widgets[] = {
	SND_SOC_DAPM_INPUT("MIC1"),
	SND_SOC_DAPM_INPUT("MIC2"),
	SND_SOC_DAPM_ADC("ADC", NULL, SND_SOC_NOPM, 0, 0),
	SND_SOC_DAPM_AIF_OUT("SDOUT", "Capture", 0, SND_SOC_NOPM, 0, 0),
};

static const struct snd_soc_dapm_route es7243l_dapm_routes[] = {
	{ "ADC", NULL, "MIC1" },
	{ "ADC", NULL, "MIC2" },
	{ "SDOUT", NULL, "ADC" },
};

static int es7243l_set_dai_sysclk(struct snd_soc_dai *dai, int clk_id,
				  unsigned int freq, int dir)
{
	struct es7243l_priv *priv = snd_soc_component_get_drvdata(dai->component);

	priv->sysclk = freq;
	return 0;
}

static int es7243l_set_dai_fmt(struct snd_soc_dai *dai, unsigned int fmt)
{
	struct snd_soc_component *component = dai->component;
	u8 iface = 0, adciface = 0, clksel = 0;
	u8 iface_mask = BIT(6);
	u8 adciface_mask = 0;
	u8 clksel_mask = BIT(0);

	switch (fmt & SND_SOC_DAIFMT_CLOCK_PROVIDER_MASK) {
	case SND_SOC_DAIFMT_CBP_CFP:
		iface |= BIT(6);
		break;
	case SND_SOC_DAIFMT_CBC_CFC:
		break;
	default:
		return -EINVAL;
	}

	adciface_mask = 0x23;
	switch (fmt & SND_SOC_DAIFMT_FORMAT_MASK) {
	case SND_SOC_DAIFMT_I2S:
		break;
	case SND_SOC_DAIFMT_LEFT_J:
		adciface |= 0x01;
		break;
	case SND_SOC_DAIFMT_DSP_A:
		adciface |= 0x03;
		break;
	case SND_SOC_DAIFMT_DSP_B:
		adciface |= 0x23;
		break;
	default:
		return -EINVAL;
	}

	/* Preserve DSP_B flag bit when updating LRCK inversion only for non-DSP */
	switch (fmt & SND_SOC_DAIFMT_INV_MASK) {
	case SND_SOC_DAIFMT_NB_NF:
		break;
	case SND_SOC_DAIFMT_IB_IF:
		adciface |= BIT(5);
		clksel |= BIT(0);
		break;
	case SND_SOC_DAIFMT_IB_NF:
		clksel |= BIT(0);
		break;
	case SND_SOC_DAIFMT_NB_IF:
		adciface |= BIT(5);
		break;
	default:
		return -EINVAL;
	}

	snd_soc_component_update_bits(component, ES7243L_RESET, iface_mask, iface);
	snd_soc_component_update_bits(component, ES7243L_CLK2, clksel_mask, clksel);
	snd_soc_component_update_bits(component, ES7243L_SDP_FORMAT, adciface_mask, adciface);

	return 0;
}

static int es7243l_hw_params(struct snd_pcm_substream *substream,
			     struct snd_pcm_hw_params *params,
			     struct snd_soc_dai *dai)
{
	struct snd_soc_component *component = dai->component;
	struct es7243l_priv *priv = snd_soc_component_get_drvdata(component);
	const struct es7243l_coeff *c;
	u32 rate = params_rate(params);
	u32 mclk = priv->sysclk ?: rate * 128;
	u8 sdp_len;

	c = es7243l_find_coeff(mclk, rate);
	if (!c) {
		dev_err(component->dev, "unsupported rate %u Hz (MCLK %u Hz)\n",
			rate, mclk);
		return -EINVAL;
	}

	snd_soc_component_write(component, ES7243L_ADC_OSR, c->osr);
	snd_soc_component_write(component, ES7243L_PREDIV, c->prediv);
	snd_soc_component_write(component, ES7243L_CLK_DIV, c->cf_dsp_div);
	snd_soc_component_write(component, ES7243L_ADCCTL1, c->scale);
	snd_soc_component_update_bits(component, ES7243L_CLK_TRI, 0x0f, c->lrck_h & 0x0f);
	snd_soc_component_write(component, ES7243L_LRCK_DIV, c->lrck_l);
	snd_soc_component_write(component, ES7243L_BCLK_DIV, c->bclk_div);

	switch (params_format(params)) {
	case SNDRV_PCM_FORMAT_S16_LE:
		sdp_len = 0x0c;
		break;
	case SNDRV_PCM_FORMAT_S20_3LE:
		sdp_len = 0x04;
		break;
	case SNDRV_PCM_FORMAT_S24_LE:
		sdp_len = 0x00;
		break;
	case SNDRV_PCM_FORMAT_S32_LE:
	default:
		sdp_len = 0x10;
		break;
	}

	snd_soc_component_update_bits(component, ES7243L_SDP_FORMAT, 0x1c, sdp_len);
	msleep(20);
	snd_soc_component_update_bits(component, ES7243L_SDP_FORMAT, 0xc0, 0x00);

	return 0;
}

static int es7243l_mute(struct snd_soc_dai *dai, int mute, int direction)
{
	return snd_soc_component_update_bits(dai->component, ES7243L_SDP_FORMAT,
					     0xc0, mute ? 0xc0 : 0x00);
}

static int es7243l_set_tdm_slot(struct snd_soc_dai *dai, unsigned int tx_mask,
				unsigned int rx_mask, int slots, int slot_width)
{
	struct snd_soc_component *component = dai->component;

	if (!tx_mask)
		return snd_soc_component_update_bits(component, ES7243L_TDM, 0x3f, 0x00);

	return snd_soc_component_update_bits(component, ES7243L_TDM, 0x3f, 0x08);
}

static const struct snd_soc_dai_ops es7243l_dai_ops = {
	.hw_params = es7243l_hw_params,
	.set_fmt = es7243l_set_dai_fmt,
	.set_sysclk = es7243l_set_dai_sysclk,
	.set_tdm_slot = es7243l_set_tdm_slot,
	.mute_stream = es7243l_mute,
	.no_capture_mute = 0,
};

#define ES7243L_RATES	(SNDRV_PCM_RATE_8000 | SNDRV_PCM_RATE_16000 | \
			 SNDRV_PCM_RATE_32000 | SNDRV_PCM_RATE_44100 | \
			 SNDRV_PCM_RATE_48000)

#define ES7243L_FORMATS (SNDRV_PCM_FMTBIT_S16_LE | SNDRV_PCM_FMTBIT_S20_3LE | \
			 SNDRV_PCM_FMTBIT_S24_LE | SNDRV_PCM_FMTBIT_S32_LE)

static struct snd_soc_dai_driver es7243l_dai[] = {
	{
		.name = "es7243l-hifi",
		.capture = {
			.stream_name = "Capture",
			.channels_min = 1,
			.channels_max = 4,
			.rates = ES7243L_RATES,
			.formats = ES7243L_FORMATS,
		},
		.ops = &es7243l_dai_ops,
		.symmetric_rate = 1,
	},
};

static int es7243l_component_probe(struct snd_soc_component *component)
{
	unsigned int chip_id = 0;

	snd_soc_component_write(component, ES7243L_RESET, 0x1e);
	snd_soc_component_update_bits(component, ES7243L_CLK2, 0xa1, 0x00);
	snd_soc_component_write(component, ES7243L_SDP_FORMAT, 0x13); /* 32-bit DSP-A */
	snd_soc_component_write(component, ES7243L_TDM, 0x08);        /* TDM_A */

	snd_soc_component_write(component, ES7243L_S1_SEL, 0xe0);
	snd_soc_component_write(component, ES7243L_S3_SEL, 0xa0);
	snd_soc_component_write(component, ES7243L_ADC_VOL, 0xbf);    /* 0 dB */
	snd_soc_component_write(component, ES7243L_ADCCTL2, 0x80);
	snd_soc_component_write(component, ES7243L_ADC_HPF1, 0x0c);
	snd_soc_component_write(component, ES7243L_ADC_HPF2, 0x0c);
	snd_soc_component_write(component, ES7243L_ADCCTL3, 0x16);
	snd_soc_component_write(component, ES7243L_ADCCTL4, 0x15);

	chip_id = snd_soc_component_read(component, ES7243L_CHIPID1);
	snd_soc_component_write(component, ES7243L_ANALOG_PDN, 0x00);
	if (chip_id == 0x72) {
		snd_soc_component_write(component, ES7243L_ADC_BIAS, 0x24);
		snd_soc_component_write(component, ES7243L_VMIDSEL, 0x02);
		snd_soc_component_write(component, ES7243L_PGA_BIAS, 0x88);
		snd_soc_component_write(component, ES7243L_ADC_IBIAS, 0x84);
		snd_soc_component_write(component, ES7243L_ADC_MICBIAS, 0x66);
		snd_soc_component_write(component, ES7243L_ADC_VRPBIAS, 0x44);
		snd_soc_component_write(component, ES7243L_ADC_LP, 0xf0);
		snd_soc_component_write(component, ES7243L_ADC_PGA_LP, 0x0f);
		snd_soc_component_write(component, ES7243L_ADC_VMID, 0x07);
	} else {
		snd_soc_component_write(component, ES7243L_ADC_BIAS, 0x26);
		snd_soc_component_write(component, ES7243L_VMIDSEL, 0x02);
		snd_soc_component_write(component, ES7243L_PGA_BIAS, 0x66);
		snd_soc_component_write(component, ES7243L_ADC_IBIAS, 0x44);
		snd_soc_component_write(component, ES7243L_ADC_MICBIAS, 0x44);
		snd_soc_component_write(component, ES7243L_ADC_VRPBIAS, 0x44);
		snd_soc_component_write(component, ES7243L_ADC_LP, 0x3c);
		snd_soc_component_write(component, ES7243L_ADC_PGA_LP, 0x0f);
		snd_soc_component_write(component, ES7243L_ADC_VMID, 0x07);
	}

	snd_soc_component_write(component, ES7243L_RESET, 0x80);
	snd_soc_component_write(component, ES7243L_CLK1, 0x3a);
	snd_soc_component_write(component, ES7243L_ANALOG_PDN, 0x00);
	snd_soc_component_write(component, ES7243L_PGA1, 0x10);
	snd_soc_component_write(component, ES7243L_PGA2, 0x10);

	msleep(50);
	snd_soc_component_write(component, ES7243L_ANALOG_PDN, 0x03);
	msleep(50);
	snd_soc_component_write(component, ES7243L_ANALOG_PDN, 0x00);

	return 0;
}

static int es7243l_suspend(struct snd_soc_component *component)
{
	snd_soc_component_write(component, ES7243L_TESTMOD_F7, 0x30);
	snd_soc_component_write(component, ES7243L_DLL_PDN, 0x01);
	snd_soc_component_write(component, ES7243L_ANALOG_PDN, 0xff);
	snd_soc_component_write(component, ES7243L_VMIDSEL, 0x00);
	snd_soc_component_write(component, ES7243L_CLK1, 0x30);
	return 0;
}

static int es7243l_resume(struct snd_soc_component *component)
{
	snd_soc_component_write(component, ES7243L_CLK1, 0x3a);
	snd_soc_component_write(component, ES7243L_RESET, 0x80);
	snd_soc_component_write(component, ES7243L_ANALOG_PDN, 0x00);
	snd_soc_component_write(component, ES7243L_VMIDSEL, 0x02);
	return 0;
}

static const struct snd_soc_component_driver soc_codec_dev_es7243l = {
	.probe = es7243l_component_probe,
	.suspend = es7243l_suspend,
	.resume = es7243l_resume,
	.controls = es7243l_snd_controls,
	.num_controls = ARRAY_SIZE(es7243l_snd_controls),
	.dapm_widgets = es7243l_dapm_widgets,
	.num_dapm_widgets = ARRAY_SIZE(es7243l_dapm_widgets),
	.dapm_routes = es7243l_dapm_routes,
	.num_dapm_routes = ARRAY_SIZE(es7243l_dapm_routes),
	.endianness = 1,
};

static const struct regmap_config es7243l_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = ES7243L_CHIPID1,
	.cache_type = REGCACHE_NONE,
};

static int es7243l_i2c_probe(struct i2c_client *i2c)
{
	struct es7243l_priv *priv;

	priv = devm_kzalloc(&i2c->dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->regmap = devm_regmap_init_i2c(i2c, &es7243l_regmap_config);
	if (IS_ERR(priv->regmap))
		return PTR_ERR(priv->regmap);

	dev_set_drvdata(&i2c->dev, priv);

	return devm_snd_soc_register_component(&i2c->dev,
					       &soc_codec_dev_es7243l,
					       es7243l_dai,
					       ARRAY_SIZE(es7243l_dai));
}

static const struct i2c_device_id es7243l_i2c_id[] = {
	{ "es7243l", 0 },
	{ "MicArray_0", 0 },
	{ "MicArray_1", 1 },
	{}
};
MODULE_DEVICE_TABLE(i2c, es7243l_i2c_id);

static const struct of_device_id es7243l_dt_ids[] = {
	{ .compatible = "everest,es7243l" },
	{ .compatible = "MicArray_0" },
	{ .compatible = "MicArray_1" },
	{},
};
MODULE_DEVICE_TABLE(of, es7243l_dt_ids);

static struct i2c_driver es7243l_i2c_driver = {
	.driver = {
		.name = "es7243l",
		.of_match_table = es7243l_dt_ids,
	},
	.probe = es7243l_i2c_probe,
	.id_table = es7243l_i2c_id,
};
module_i2c_driver(es7243l_i2c_driver);

MODULE_DESCRIPTION("ASoC ES7243L audio ADC driver");
MODULE_LICENSE("GPL");
