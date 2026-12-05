// SPDX-License-Identifier: GPL-2.0
/*
 * MT8519 "mendocino" machine driver
 *
 * Copyright (c) 2021 MediaTek Inc.
 *
 * Direct AFE topology only: memif front ends routed through DPCM to the
 * ETDM, PCM, DMIC, GASRC, SPDIF-in and multi-in back ends. The speaker amp
 * (max98396/tas2764) sits on ETDM2_OUT and the microphone ADC
 * (ak5704/tlv320adcx140) on ETDM1_IN; both are bound from the device tree.
 */

#include <linux/module.h>
#include <linux/of.h>
#include <linux/pinctrl/consumer.h>
#include <linux/platform_device.h>
#include <linux/string.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>

#define PREFIX "mediatek,"

/* AFE ETDM sets; must match the CPU DAI layout of mt8519-afe-pcm */
enum {
	MENDOCINO_ETDM1 = 0,
	MENDOCINO_ETDM2,
	MENDOCINO_ETDM_SETS,
};

/* the TI ADC needs at least this MCLK whatever the sample rate */
#define MENDOCINO_MIN_ADC_MCLK 12288000

struct mendocino_etdm_data {
	unsigned int mck_multp_in;
	unsigned int mck_multp_out;
	unsigned int lrck_width_in;
	unsigned int lrck_width_out;
	unsigned int fix_rate_in;
	unsigned int fix_rate_out;
	unsigned int fix_bit_width_in;
	unsigned int fix_bit_width_out;
	unsigned int fix_channels_in;
	unsigned int fix_channels_out;
};

struct mendocino_fix_data {
	unsigned int fix_rate;
	unsigned int fix_channels;
	unsigned int fix_bit_width;
};

struct mendocino_priv {
	struct mendocino_etdm_data etdm_data[MENDOCINO_ETDM_SETS];
	struct mendocino_fix_data dmic_data;
	struct mendocino_fix_data multi_in_data;
	struct device_node *platform_node;
};

enum {
	/* FE: order fixes the PCM device numbers (DL2 = 1, UL9 = 9) */
	DAI_LINK_DLM_PLAYBACK = 0,
	DAI_LINK_DL2_PLAYBACK,
	DAI_LINK_DL3_PLAYBACK,
	DAI_LINK_DL6_PLAYBACK,
	DAI_LINK_UL2_CAPTURE,
	DAI_LINK_UL3_CAPTURE,
	DAI_LINK_UL4_CAPTURE,
	DAI_LINK_UL5_CAPTURE,
	DAI_LINK_UL8_CAPTURE,
	DAI_LINK_UL9_CAPTURE,
	DAI_LINK_UL10_CAPTURE,
	DAI_LINK_UL1_CAPTURE,
	/* BE */
	DAI_LINK_ETDM1_IN,
	DAI_LINK_ETDM2_OUT,
	DAI_LINK_ETDM2_IN,
	DAI_LINK_PCM_INTF,
	DAI_LINK_VIRTUAL_DL_SOURCE,
	DAI_LINK_DMIC,
	DAI_LINK_INT_ADDA,
	DAI_LINK_GASRC0,
	DAI_LINK_GASRC1,
	DAI_LINK_GASRC2,
	DAI_LINK_VIRTUAL_GASRC2,
	DAI_LINK_GASRC3,
	DAI_LINK_SPDIF_IN,
	DAI_LINK_MULTI_IN,
	DAI_LINK_NUM
};

static const struct snd_soc_dapm_widget mendocino_widgets[] = {
	SND_SOC_DAPM_OUTPUT("HFP Out"),
	SND_SOC_DAPM_INPUT("HFP In"),
};

static const struct snd_soc_dapm_route mendocino_routes[] = {
	{ "HFP Out", NULL, "PCM1 Playback" },
	{ "PCM1 Capture", NULL, "HFP In" },
};

/*
 * Codec DAI names used by the stock device tree, mapped to the names the
 * mainline drivers register.
 */
static const struct {
	const char *stock;
	const char *mainline;
} mendocino_dai_name_map[] = {
	{ "max98396-aif1-a", "max98396-aif1" },
	{ "tas2764-amplifier-a", "tas2764 ASI1" },
	{ "tas5805m-amplifier-a", "tas5805m-amplifier" },
	{ "tlv320adc5140-codec-a", "tlv320adcx140-codec" },
	{ "tlv320adc5120-codec-a", "tlv320adcx140-codec" },
	{ "tlv320adc5120-codec-b", "tlv320adcx140-codec" },
	{ "ES7243l HiFi 0", "es7243l-hifi" },
	{ "ES7243l HiFi 1", "es7243l-hifi" },
};

static const char *mendocino_map_dai_name(const char *name)
{
	size_t i;

	for (i = 0; i < ARRAY_SIZE(mendocino_dai_name_map); i++)
		if (!strcmp(name, mendocino_dai_name_map[i].stock))
			return mendocino_dai_name_map[i].mainline;

	return name;
}

static int mendocino_etdm_hw_params(struct snd_pcm_substream *substream,
				    struct snd_pcm_hw_params *params)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct mendocino_priv *priv = snd_soc_card_get_drvdata(rtd->card);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	struct mendocino_etdm_data *etdm;
	struct snd_soc_dai *codec_dai;
	unsigned int mclk_multiplier, lrck_width, mclk;
	int id = rtd->dai_link->id;
	int ret, i;

	switch (id) {
	case DAI_LINK_ETDM1_IN:
		etdm = &priv->etdm_data[MENDOCINO_ETDM1];
		mclk_multiplier = etdm->mck_multp_in;
		lrck_width = etdm->lrck_width_in;
		break;
	case DAI_LINK_ETDM2_OUT:
		etdm = &priv->etdm_data[MENDOCINO_ETDM2];
		mclk_multiplier = etdm->mck_multp_out;
		lrck_width = etdm->lrck_width_out;
		break;
	case DAI_LINK_ETDM2_IN:
		etdm = &priv->etdm_data[MENDOCINO_ETDM2];
		mclk_multiplier = etdm->mck_multp_in;
		lrck_width = etdm->lrck_width_in;
		break;
	default:
		return 0;
	}

	if (mclk_multiplier) {
		mclk = mclk_multiplier * params_rate(params);
		if (id == DAI_LINK_ETDM1_IN && mclk < MENDOCINO_MIN_ADC_MCLK)
			mclk = MENDOCINO_MIN_ADC_MCLK;

		ret = snd_soc_dai_set_sysclk(cpu_dai, 0, mclk,
					     SND_SOC_CLOCK_OUT);
		if (ret)
			return ret;

		if (id == DAI_LINK_ETDM1_IN) {
			for_each_rtd_codec_dais(rtd, i, codec_dai) {
				ret = snd_soc_dai_set_sysclk(codec_dai, 0, mclk,
							     SND_SOC_CLOCK_IN);
				if (ret && ret != -ENOTSUPP)
					return ret;
			}
		}
	}

	if (lrck_width) {
		unsigned int slots = params_channels(params);
		unsigned int mask = GENMASK(slots - 1, 0);

		ret = snd_soc_dai_set_tdm_slot(cpu_dai, mask, mask, slots,
					       lrck_width);
		if (ret)
			return ret;
	}

	if (id == DAI_LINK_ETDM1_IN && rtd->dai_link->num_codecs > 1) {
		unsigned int slots = params_channels(params);
		unsigned int width = lrck_width ?: params_physical_width(params);

		for_each_rtd_codec_dais(rtd, i, codec_dai) {
			unsigned int tx_mask = 0x3U << (i * 2);

			ret = snd_soc_dai_set_tdm_slot(codec_dai, tx_mask, 0,
						       slots, width);
			if (ret && ret != -ENOTSUPP)
				return ret;
		}
	}

	/*
	 * Mainline tlv320adcx140 inverts BCLK once internally for DSP_A/DSP_B
	 * formats and again for IB_NF (cancelling to BCLKINV=0), matching the
	 * stock hardware edge, so ASoC's link dai_fmt is used directly.
	 */
	return 0;
}

static const struct snd_soc_ops mendocino_etdm_ops = {
	.hw_params = mendocino_etdm_hw_params,
};

static int mendocino_be_hw_params_fixup(struct snd_soc_pcm_runtime *rtd,
					struct snd_pcm_hw_params *params)
{
	struct mendocino_priv *priv = snd_soc_card_get_drvdata(rtd->card);
	unsigned int fix_rate = 0, fix_bit_width = 0, fix_channels = 0;
	struct mendocino_etdm_data *etdm;

	switch (rtd->dai_link->id) {
	case DAI_LINK_ETDM1_IN:
		etdm = &priv->etdm_data[MENDOCINO_ETDM1];
		fix_rate = etdm->fix_rate_in;
		fix_bit_width = etdm->fix_bit_width_in;
		fix_channels = etdm->fix_channels_in;
		break;
	case DAI_LINK_ETDM2_OUT:
		etdm = &priv->etdm_data[MENDOCINO_ETDM2];
		fix_rate = etdm->fix_rate_out;
		fix_bit_width = etdm->fix_bit_width_out;
		fix_channels = etdm->fix_channels_out;
		break;
	case DAI_LINK_ETDM2_IN:
		etdm = &priv->etdm_data[MENDOCINO_ETDM2];
		fix_rate = etdm->fix_rate_in;
		fix_bit_width = etdm->fix_bit_width_in;
		fix_channels = etdm->fix_channels_in;
		break;
	case DAI_LINK_DMIC:
		fix_rate = priv->dmic_data.fix_rate;
		fix_bit_width = priv->dmic_data.fix_bit_width;
		fix_channels = priv->dmic_data.fix_channels;
		break;
	case DAI_LINK_MULTI_IN:
		fix_bit_width = priv->multi_in_data.fix_bit_width;
		break;
	default:
		break;
	}

	if (fix_rate) {
		struct snd_interval *rate =
			hw_param_interval(params, SNDRV_PCM_HW_PARAM_RATE);

		rate->min = fix_rate;
		rate->max = fix_rate;
	}

	if (fix_bit_width) {
		struct snd_mask *mask =
			hw_param_mask(params, SNDRV_PCM_HW_PARAM_FORMAT);

		snd_mask_none(mask);
		snd_mask_set_format(mask, fix_bit_width == 32 ?
				    SNDRV_PCM_FORMAT_S32_LE :
				    SNDRV_PCM_FORMAT_S16_LE);
	}

	if (fix_channels) {
		struct snd_interval *channels =
			hw_param_interval(params, SNDRV_PCM_HW_PARAM_CHANNELS);

		channels->min = fix_channels;
		channels->max = fix_channels;
	}

	return 0;
}

/* FE: memory interfaces, platform filled in from "mediatek,platform" */
#define MENDOCINO_FE_DEFS(_name, _cpu)					\
	SND_SOC_DAILINK_DEFS(_name,					\
			     DAILINK_COMP_ARRAY(COMP_CPU(_cpu)),	\
			     DAILINK_COMP_ARRAY(COMP_DUMMY()),		\
			     DAILINK_COMP_ARRAY(COMP_EMPTY()))

MENDOCINO_FE_DEFS(dlm_playback, "DLM");
MENDOCINO_FE_DEFS(dl2_playback, "DL2");
MENDOCINO_FE_DEFS(dl3_playback, "DL3");
MENDOCINO_FE_DEFS(dl6_playback, "DL6");
MENDOCINO_FE_DEFS(ul2_capture, "UL2");
MENDOCINO_FE_DEFS(ul3_capture, "UL3");
MENDOCINO_FE_DEFS(ul4_capture, "UL4");
MENDOCINO_FE_DEFS(ul5_capture, "UL5");
MENDOCINO_FE_DEFS(ul8_capture, "UL8");
MENDOCINO_FE_DEFS(ul9_capture, "UL9");
MENDOCINO_FE_DEFS(ul10_capture, "UL10");
MENDOCINO_FE_DEFS(ul1_capture, "UL1");

/* BE whose codec may be replaced from the device tree: one real slot */
#define MENDOCINO_BE_CODEC_DEFS(_name, _cpu)				\
	SND_SOC_DAILINK_DEFS(_name,					\
		DAILINK_COMP_ARRAY(COMP_CPU(_cpu)),			\
		DAILINK_COMP_ARRAY(COMP_CODEC("snd-soc-dummy",		\
					      "snd-soc-dummy-dai")),	\
		DAILINK_COMP_ARRAY(COMP_EMPTY()))

/* BE without an external codec */
#define MENDOCINO_BE_DEFS(_name, _cpu) MENDOCINO_FE_DEFS(_name, _cpu)

MENDOCINO_BE_CODEC_DEFS(etdm1_in, "ETDM1_IN");
MENDOCINO_BE_CODEC_DEFS(etdm2_out, "ETDM2_OUT");
MENDOCINO_BE_CODEC_DEFS(etdm2_in, "ETDM2_IN");
MENDOCINO_BE_DEFS(pcm1, "PCM1");
MENDOCINO_BE_DEFS(virtual_dl_src, "VIRTUAL_DL_SRC");
MENDOCINO_BE_DEFS(dmic, "DMIC");
MENDOCINO_BE_DEFS(adda, "INT ADDA");
MENDOCINO_BE_DEFS(gasrc0, "GASRC0");
MENDOCINO_BE_DEFS(gasrc1, "GASRC1");
MENDOCINO_BE_DEFS(gasrc2, "GASRC2");
MENDOCINO_BE_DEFS(gasrc2_virtual, "GASRC2_VIRTUAL");
MENDOCINO_BE_DEFS(gasrc3, "GASRC3");
MENDOCINO_BE_DEFS(spdif_in, "SPDIF_IN");
MENDOCINO_BE_DEFS(multi_in, "MULTI_IN");

#define MENDOCINO_FE_LINK(_id, _name, _stream, _dir, _defs)		\
	[_id] = {							\
		.name = _name,						\
		.stream_name = _stream,					\
		.id = _id,						\
		.trigger = { SND_SOC_DPCM_TRIGGER_POST,			\
			     SND_SOC_DPCM_TRIGGER_POST },		\
		.dynamic = 1,						\
		._dir = 1,						\
		SND_SOC_DAILINK_REG(_defs),				\
	}

#define MENDOCINO_BE_LINK(_id, _name, _defs)				\
	[_id] = {							\
		.name = _name,						\
		.id = _id,						\
		.no_pcm = 1,						\
		SND_SOC_DAILINK_REG(_defs),				\
	}

/*
 * dai_fmt is from the codec's point of view (CBC_CFC: AFE drives BCLK and
 * LRCK); the core hands the CPU DAI the flipped, direct spec.
 */
#define MENDOCINO_ETDM_LINK(_id, _name, _dir, _defs)			\
	[_id] = {							\
		.name = _name,						\
		.id = _id,						\
		.no_pcm = 1,						\
		.dai_fmt = SND_SOC_DAIFMT_I2S |				\
			   SND_SOC_DAIFMT_NB_NF |			\
			   SND_SOC_DAIFMT_CBC_CFC,			\
		.ops = &mendocino_etdm_ops,				\
		._dir = 1,						\
		SND_SOC_DAILINK_REG(_defs),				\
	}

static struct snd_soc_dai_link mendocino_dai_links[DAI_LINK_NUM] = {
	MENDOCINO_FE_LINK(DAI_LINK_DLM_PLAYBACK, "DLM_FE", "DLM Playback",
			  playback_only, dlm_playback),
	MENDOCINO_FE_LINK(DAI_LINK_DL2_PLAYBACK, "DL2_FE", "DL2 Playback",
			  playback_only, dl2_playback),
	MENDOCINO_FE_LINK(DAI_LINK_DL3_PLAYBACK, "DL3_FE", "DL3 Playback",
			  playback_only, dl3_playback),
	MENDOCINO_FE_LINK(DAI_LINK_DL6_PLAYBACK, "DL6_FE", "DL6 Playback",
			  playback_only, dl6_playback),
	MENDOCINO_FE_LINK(DAI_LINK_UL2_CAPTURE, "UL2_FE", "UL2 Capture",
			  capture_only, ul2_capture),
	MENDOCINO_FE_LINK(DAI_LINK_UL3_CAPTURE, "UL3_FE", "UL3 Capture",
			  capture_only, ul3_capture),
	MENDOCINO_FE_LINK(DAI_LINK_UL4_CAPTURE, "UL4_FE", "UL4 Capture",
			  capture_only, ul4_capture),
	MENDOCINO_FE_LINK(DAI_LINK_UL5_CAPTURE, "UL5_FE", "UL5 Capture",
			  capture_only, ul5_capture),
	MENDOCINO_FE_LINK(DAI_LINK_UL8_CAPTURE, "UL8_FE", "UL8 Capture",
			  capture_only, ul8_capture),
	MENDOCINO_FE_LINK(DAI_LINK_UL9_CAPTURE, "UL9_FE", "UL9 Capture",
			  capture_only, ul9_capture),
	MENDOCINO_FE_LINK(DAI_LINK_UL10_CAPTURE, "UL10_FE", "UL10 Capture",
			  capture_only, ul10_capture),
	MENDOCINO_FE_LINK(DAI_LINK_UL1_CAPTURE, "UL1_FE", "UL1 Capture",
			  capture_only, ul1_capture),

	MENDOCINO_ETDM_LINK(DAI_LINK_ETDM1_IN, "ETDM1_IN BE",
			    capture_only, etdm1_in),
	MENDOCINO_ETDM_LINK(DAI_LINK_ETDM2_OUT, "ETDM2_OUT BE",
			    playback_only, etdm2_out),
	MENDOCINO_ETDM_LINK(DAI_LINK_ETDM2_IN, "ETDM2_IN BE",
			    capture_only, etdm2_in),
	[DAI_LINK_PCM_INTF] = {
		.name = "PCM1 BE",
		.id = DAI_LINK_PCM_INTF,
		.no_pcm = 1,
		.dai_fmt = SND_SOC_DAIFMT_I2S | SND_SOC_DAIFMT_NB_NF |
			   SND_SOC_DAIFMT_CBC_CFC,
		SND_SOC_DAILINK_REG(pcm1),
	},
	MENDOCINO_BE_LINK(DAI_LINK_VIRTUAL_DL_SOURCE, "VIRTUAL_DL_SRC BE",
			  virtual_dl_src),
	MENDOCINO_BE_LINK(DAI_LINK_DMIC, "DMIC BE", dmic),
	MENDOCINO_BE_LINK(DAI_LINK_INT_ADDA, "MTK Codec", adda),
	MENDOCINO_BE_LINK(DAI_LINK_GASRC0, "GASRC0 BE", gasrc0),
	MENDOCINO_BE_LINK(DAI_LINK_GASRC1, "GASRC1 BE", gasrc1),
	MENDOCINO_BE_LINK(DAI_LINK_GASRC2, "GASRC2 BE", gasrc2),
	MENDOCINO_BE_LINK(DAI_LINK_VIRTUAL_GASRC2, "GASRC2_VIRTUAL BE",
			  gasrc2_virtual),
	MENDOCINO_BE_LINK(DAI_LINK_GASRC3, "GASRC3 BE", gasrc3),
	MENDOCINO_BE_LINK(DAI_LINK_SPDIF_IN, "SPDIF_IN BE", spdif_in),
	[DAI_LINK_MULTI_IN] = {
		.name = "MULTI_IN BE",
		.id = DAI_LINK_MULTI_IN,
		.no_pcm = 1,
		/* the external source drives the multi-in clocks */
		.dai_fmt = SND_SOC_DAIFMT_I2S | SND_SOC_DAIFMT_NB_NF |
			   SND_SOC_DAIFMT_CBP_CFP,
		SND_SOC_DAILINK_REG(multi_in),
	},
};

static void mendocino_parse_of_codec(struct device *dev,
				     struct device_node *np,
				     struct snd_soc_dai_link *dai_link,
				     const char *name)
{
	struct snd_soc_dai_link_component *codec = dai_link->codecs;
	struct device_node *codec_node;
	const char *dai_name;
	u32 num_codecs = 0;
	char prop[64];

	snprintf(prop, sizeof(prop), PREFIX "%s-audio-codec-num", name);
	if (!of_property_read_u32(np, prop, &num_codecs) && num_codecs > 0) {
		struct snd_soc_dai_link_component *codecs;
		unsigned int i, avail = 0;

		codecs = devm_kcalloc(dev, num_codecs, sizeof(*codecs),
				      GFP_KERNEL);
		if (!codecs)
			return;

		for (i = 0; i < num_codecs; i++) {
			snprintf(prop, sizeof(prop), PREFIX "%s-audio-codec%u",
				 name, i);
			codec_node = of_parse_phandle(np, prop, 0);
			if (!codec_node)
				continue;
			if (!of_device_is_available(codec_node)) {
				dev_info(dev, "%s: codec%u %pOF disabled, skipping\n",
					 name, i, codec_node);
				of_node_put(codec_node);
				continue;
			}
			codecs[avail].of_node = codec_node;
			snprintf(prop, sizeof(prop), PREFIX "%s-codec-dai-name%u",
				 name, i);
			if (!of_property_read_string(np, prop, &dai_name))
				codecs[avail].dai_name = mendocino_map_dai_name(dai_name);
			avail++;
		}

		if (avail) {
			dai_link->codecs = codecs;
			dai_link->num_codecs = avail;
		}
		return;
	}

	snprintf(prop, sizeof(prop), PREFIX "%s-audio-codec", name);
	codec_node = of_parse_phandle(np, prop, 0);
	if (!codec_node)
		return;

	if (!of_device_is_available(codec_node)) {
		dev_info(dev, "%s: codec %pOF disabled, using dummy\n",
			 name, codec_node);
		of_node_put(codec_node);
		return;
	}

	codec->of_node = codec_node;
	codec->name = NULL;
	codec->dai_name = NULL;

	snprintf(prop, sizeof(prop), PREFIX "%s-codec-dai-name", name);
	if (!of_property_read_string(np, prop, &dai_name))
		codec->dai_name = mendocino_map_dai_name(dai_name);
}

static bool mendocino_rate_ok(unsigned int rate)
{
	return rate >= 8000 && rate <= 384000;
}

static bool mendocino_channels_ok(unsigned int channels)
{
	return channels >= 1 && channels <= 16;
}

static bool mendocino_bit_width_ok(unsigned int width)
{
	return width == 16 || width == 32;
}

static void mendocino_parse_of(struct snd_soc_card *card,
			       struct device_node *np)
{
	struct mendocino_priv *priv = snd_soc_card_get_drvdata(card);
	static const struct {
		const char *name;
		unsigned int link_id;
	} fmt_links[] = {
		{ "etdm1-in", DAI_LINK_ETDM1_IN },
		{ "etdm2-out", DAI_LINK_ETDM2_OUT },
		{ "etdm2-in", DAI_LINK_ETDM2_IN },
		{ "pcm-intf", DAI_LINK_PCM_INTF },
		{ "multi-in", DAI_LINK_MULTI_IN },
	};
	static const struct {
		const char *name;
		unsigned int val;
	} fmt_table[] = {
		{ "i2s", SND_SOC_DAIFMT_I2S },
		{ "right_j", SND_SOC_DAIFMT_RIGHT_J },
		{ "left_j", SND_SOC_DAIFMT_LEFT_J },
		{ "dsp_a", SND_SOC_DAIFMT_DSP_A },
		{ "dsp_b", SND_SOC_DAIFMT_DSP_B },
		{ "pdm", SND_SOC_DAIFMT_PDM },
	};
	static const struct {
		const char *name;
		unsigned int link_id;
		unsigned int set;
		bool out;
	} etdm_links[] = {
		{ "etdm1-in", DAI_LINK_ETDM1_IN, MENDOCINO_ETDM1, false },
		{ "etdm2-out", DAI_LINK_ETDM2_OUT, MENDOCINO_ETDM2, true },
		{ "etdm2-in", DAI_LINK_ETDM2_IN, MENDOCINO_ETDM2, false },
	};
	struct snd_soc_dai_link *dai_link;
	const char *str;
	char prop[64];
	unsigned int val;
	size_t i, j;

	snd_soc_of_parse_card_name(card, PREFIX "card-name");

	for (i = 0; i < ARRAY_SIZE(fmt_links); i++) {
		unsigned int bck_inverse = 0;
		bool lrck_inverse;

		dai_link = &mendocino_dai_links[fmt_links[i].link_id];

		snprintf(prop, sizeof(prop), PREFIX "%s-format",
			 fmt_links[i].name);
		if (!of_property_read_string(np, prop, &str)) {
			for (j = 0; j < ARRAY_SIZE(fmt_table); j++) {
				if (strcmp(str, fmt_table[j].name))
					continue;
				dai_link->dai_fmt &= ~SND_SOC_DAIFMT_FORMAT_MASK;
				dai_link->dai_fmt |= fmt_table[j].val;
				break;
			}
		}

		/* 1: the AFE drives the clocks, 0: the codec does */
		snprintf(prop, sizeof(prop), PREFIX "%s-master-clock",
			 fmt_links[i].name);
		if (!of_property_read_u32(np, prop, &val)) {
			dai_link->dai_fmt &= ~SND_SOC_DAIFMT_CLOCK_PROVIDER_MASK;
			dai_link->dai_fmt |= val ? SND_SOC_DAIFMT_CBC_CFC :
						   SND_SOC_DAIFMT_CBP_CFP;
		}

		snprintf(prop, sizeof(prop), PREFIX "%s-lrck-inverse",
			 fmt_links[i].name);
		lrck_inverse = of_property_read_bool(np, prop);

		snprintf(prop, sizeof(prop), PREFIX "%s-bck-inverse",
			 fmt_links[i].name);
		of_property_read_u32(np, prop, &bck_inverse);

		dai_link->dai_fmt &= ~SND_SOC_DAIFMT_INV_MASK;
		if (lrck_inverse && bck_inverse)
			dai_link->dai_fmt |= SND_SOC_DAIFMT_IB_IF;
		else if (lrck_inverse)
			dai_link->dai_fmt |= SND_SOC_DAIFMT_NB_IF;
		else if (bck_inverse)
			dai_link->dai_fmt |= SND_SOC_DAIFMT_IB_NF;
		else
			dai_link->dai_fmt |= SND_SOC_DAIFMT_NB_NF;
	}

	for (i = 0; i < ARRAY_SIZE(etdm_links); i++) {
		struct mendocino_etdm_data *etdm =
			&priv->etdm_data[etdm_links[i].set];
		const char *name = etdm_links[i].name;
		bool out = etdm_links[i].out;

		dai_link = &mendocino_dai_links[etdm_links[i].link_id];

		snprintf(prop, sizeof(prop), PREFIX "%s-mclk-multiplier", name);
		if (!of_property_read_u32(np, prop, &val)) {
			if (out)
				etdm->mck_multp_out = val;
			else
				etdm->mck_multp_in = val;
		}

		snprintf(prop, sizeof(prop), PREFIX "%s-lrck-width", name);
		if (!of_property_read_u32(np, prop, &val)) {
			if (out)
				etdm->lrck_width_out = val;
			else
				etdm->lrck_width_in = val;
		}

		snprintf(prop, sizeof(prop), PREFIX "%s-fix-rate", name);
		if (!of_property_read_u32(np, prop, &val) &&
		    mendocino_rate_ok(val)) {
			if (out)
				etdm->fix_rate_out = val;
			else
				etdm->fix_rate_in = val;
			dai_link->be_hw_params_fixup =
				mendocino_be_hw_params_fixup;
		}

		snprintf(prop, sizeof(prop), PREFIX "%s-fix-bit-width", name);
		if (!of_property_read_u32(np, prop, &val) &&
		    mendocino_bit_width_ok(val)) {
			if (out)
				etdm->fix_bit_width_out = val;
			else
				etdm->fix_bit_width_in = val;
			dai_link->be_hw_params_fixup =
				mendocino_be_hw_params_fixup;
		}

		snprintf(prop, sizeof(prop), PREFIX "%s-fix-channels", name);
		if (!of_property_read_u32(np, prop, &val) &&
		    mendocino_channels_ok(val)) {
			if (out)
				etdm->fix_channels_out = val;
			else
				etdm->fix_channels_in = val;
			dai_link->be_hw_params_fixup =
				mendocino_be_hw_params_fixup;
		}

		mendocino_parse_of_codec(card->dev, np, dai_link, name);

		snprintf(prop, sizeof(prop), PREFIX "%s-ignore-pmdown-time",
			 name);
		if (of_property_read_bool(np, prop))
			dai_link->ignore_pmdown_time = 1;

		snprintf(prop, sizeof(prop), PREFIX "%s-ignore-suspend", name);
		if (of_property_read_bool(np, prop))
			dai_link->ignore_suspend = 1;
	}

	dai_link = &mendocino_dai_links[DAI_LINK_DMIC];
	if (!of_property_read_u32(np, PREFIX "dmic-fix-rate", &val) &&
	    val >= 8000 && val <= 48000) {
		priv->dmic_data.fix_rate = val;
		dai_link->be_hw_params_fixup = mendocino_be_hw_params_fixup;
	}
	if (!of_property_read_u32(np, PREFIX "dmic-fix-bit-width", &val) &&
	    mendocino_bit_width_ok(val)) {
		priv->dmic_data.fix_bit_width = val;
		dai_link->be_hw_params_fixup = mendocino_be_hw_params_fixup;
	}
	if (!of_property_read_u32(np, PREFIX "dmic-fix-channels", &val) &&
	    val >= 1 && val <= 8) {
		priv->dmic_data.fix_channels = val;
		dai_link->be_hw_params_fixup = mendocino_be_hw_params_fixup;
	}

	if (!of_property_read_u32(np, PREFIX "multi-in-fix-bit-width", &val) &&
	    mendocino_bit_width_ok(val)) {
		priv->multi_in_data.fix_bit_width = val;
		mendocino_dai_links[DAI_LINK_MULTI_IN].be_hw_params_fixup =
			mendocino_be_hw_params_fixup;
	}
}

static struct snd_soc_card mendocino_card = {
	.name = "mt-snd-card",
	.owner = THIS_MODULE,
	.dai_link = mendocino_dai_links,
	.num_links = ARRAY_SIZE(mendocino_dai_links),
	.dapm_widgets = mendocino_widgets,
	.num_dapm_widgets = ARRAY_SIZE(mendocino_widgets),
	.dapm_routes = mendocino_routes,
	.num_dapm_routes = ARRAY_SIZE(mendocino_routes),
};

static void mendocino_put_of_nodes(void *data)
{
	struct snd_soc_card *card = data;
	struct mendocino_priv *priv = snd_soc_card_get_drvdata(card);
	struct snd_soc_dai_link *dai_link;
	unsigned int j;
	int i;

	for_each_card_prelinks(card, i, dai_link) {
		if (dai_link->platforms)
			dai_link->platforms->of_node = NULL;
		for (j = 0; j < dai_link->num_codecs; j++) {
			if (dai_link->codecs[j].of_node) {
				of_node_put(dai_link->codecs[j].of_node);
				dai_link->codecs[j].of_node = NULL;
				dai_link->codecs[j].name = "snd-soc-dummy";
				dai_link->codecs[j].dai_name = "snd-soc-dummy-dai";
			}
		}
		if (dai_link->id == DAI_LINK_ETDM1_IN &&
		    dai_link->codecs != etdm1_in_codecs) {
			dai_link->codecs = etdm1_in_codecs;
			dai_link->num_codecs = ARRAY_SIZE(etdm1_in_codecs);
		}
	}

	of_node_put(priv->platform_node);
}

static int mendocino_dev_probe(struct platform_device *pdev)
{
	struct snd_soc_card *card = &mendocino_card;
	struct device *dev = &pdev->dev;
	struct snd_soc_dai_link *dai_link;
	struct mendocino_priv *priv;
	struct pinctrl *pinctrl;
	struct pinctrl_state *amp_on;
	int i, ret;

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	pinctrl = devm_pinctrl_get(dev);
	if (!IS_ERR(pinctrl)) {
		amp_on = pinctrl_lookup_state(pinctrl, "ext_spk_amp_on");
		if (!IS_ERR(amp_on))
			pinctrl_select_state(pinctrl, amp_on);
	}

	priv->platform_node = of_parse_phandle(dev->of_node,
					       PREFIX "platform", 0);
	if (!priv->platform_node)
		return dev_err_probe(dev, -EINVAL,
				     "property 'mediatek,platform' missing\n");

	card->dev = dev;
	snd_soc_card_set_drvdata(card, priv);

	for_each_card_prelinks(card, i, dai_link) {
		if (dai_link->num_platforms && !dai_link->platforms->name)
			dai_link->platforms->of_node = priv->platform_node;
	}

	mendocino_parse_of(card, dev->of_node);

	ret = devm_add_action_or_reset(dev, mendocino_put_of_nodes, card);
	if (ret)
		return ret;

	ret = devm_snd_soc_register_card(dev, card);
	if (ret)
		return dev_err_probe(dev, ret, "failed to register card\n");

	return 0;
}

static const struct of_device_id mendocino_dt_match[] = {
	{ .compatible = "mediatek,mt8519-mendocino", },
	{ }
};
MODULE_DEVICE_TABLE(of, mendocino_dt_match);

static struct platform_driver mendocino_driver = {
	.driver = {
		.name = "mt8519-mendocino",
		.of_match_table = mendocino_dt_match,
		.pm = &snd_soc_pm_ops,
	},
	.probe = mendocino_dev_probe,
};
module_platform_driver(mendocino_driver);

MODULE_DESCRIPTION("MT8519 mendocino ALSA SoC machine driver");
MODULE_LICENSE("GPL");
MODULE_ALIAS("platform:mt8519-mendocino");
