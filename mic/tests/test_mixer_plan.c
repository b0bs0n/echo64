/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_mixer_plan.c — Golden mixer write plans for every codec SKU.
 *
 * Builds echo_mic_hw.c with -DECHO_MIC_USE_ALSA against the header-only fake in
 * tests/alsa_shim, drives open -> set_gain sweep -> codec cut on/off -> close for each
 * SKU and start_cut value, checks hard ordering/ownership invariants, and prints
 * "GOLDEN mixer_plan_<sku>_cut<0|1> <sha256>" over the recorded write sequence.
 */
#include "../echo_mic_hw.c" /* unity build: shares the shim's static state */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_failures;

#define CHECK(cond, ...)                                                    \
	do {                                                                \
		if (!(cond)) {                                              \
			fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
			fprintf(stderr, __VA_ARGS__);                       \
			fputc('\n', stderr);                                \
			g_failures++;                                       \
		}                                                           \
	} while (0)

/* ---- SHA-256 (FIPS 180-4) ---- */

typedef struct {
	uint32_t h[8];
	uint64_t len;
	uint8_t  buf[64];
	uint32_t fill;
} sha256_t;

static const uint32_t sha_k[64] = {
	0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
	0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
	0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
	0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
	0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
	0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
	0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
	0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

#define ROR32(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void sha256_block(sha256_t *s, const uint8_t *p)
{
	uint32_t w[64];
	for (int i = 0; i < 16; i++)
		w[i] = ((uint32_t)p[4 * i] << 24) | ((uint32_t)p[4 * i + 1] << 16) |
		       ((uint32_t)p[4 * i + 2] << 8) | (uint32_t)p[4 * i + 3];
	for (int i = 16; i < 64; i++) {
		uint32_t s0 = ROR32(w[i - 15], 7) ^ ROR32(w[i - 15], 18) ^ (w[i - 15] >> 3);
		uint32_t s1 = ROR32(w[i - 2], 17) ^ ROR32(w[i - 2], 19) ^ (w[i - 2] >> 10);
		w[i] = w[i - 16] + s0 + w[i - 7] + s1;
	}
	uint32_t a = s->h[0], b = s->h[1], c = s->h[2], d = s->h[3];
	uint32_t e = s->h[4], f = s->h[5], g = s->h[6], h = s->h[7];
	for (int i = 0; i < 64; i++) {
		uint32_t t1 = h + (ROR32(e, 6) ^ ROR32(e, 11) ^ ROR32(e, 25)) + ((e & f) ^ (~e & g)) + sha_k[i] + w[i];
		uint32_t t2 = (ROR32(a, 2) ^ ROR32(a, 13) ^ ROR32(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
		h = g; g = f; f = e; e = d + t1;
		d = c; c = b; b = a; a = t1 + t2;
	}
	s->h[0] += a; s->h[1] += b; s->h[2] += c; s->h[3] += d;
	s->h[4] += e; s->h[5] += f; s->h[6] += g; s->h[7] += h;
}

static void sha256_init(sha256_t *s)
{
	static const uint32_t iv[8] = {
		0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19,
	};
	memcpy(s->h, iv, sizeof(iv));
	s->len = 0;
	s->fill = 0;
}

static void sha256_update(sha256_t *s, const void *data, size_t n)
{
	const uint8_t *p = (const uint8_t *)data;
	s->len += (uint64_t)n;
	while (n > 0) {
		uint32_t take = 64u - s->fill;
		if ((size_t)take > n)
			take = (uint32_t)n;
		memcpy(s->buf + s->fill, p, take);
		s->fill += take;
		p += take;
		n -= take;
		if (s->fill == 64u) {
			sha256_block(s, s->buf);
			s->fill = 0;
		}
	}
}

static void sha256_hex(sha256_t *s, char out[65])
{
	uint64_t bits = s->len * 8u;
	uint8_t pad = 0x80;
	sha256_update(s, &pad, 1);
	pad = 0;
	while (s->fill != 56u)
		sha256_update(s, &pad, 1);
	uint8_t lenb[8];
	for (int i = 0; i < 8; i++)
		lenb[i] = (uint8_t)(bits >> (56 - 8 * i));
	sha256_update(s, lenb, 8);
	for (int i = 0; i < 8; i++)
		snprintf(out + 8 * i, 9, "%08x", s->h[i]);
}

/* ---- Simulated codec control tables ---- */

#define B_SW(n)        { n, SND_CTL_ELEM_TYPE_BOOLEAN, 0, 1, 1 }
#define INT_C(n, lo, hi, c) { n, SND_CTL_ELEM_TYPE_INTEGER, lo, hi, c }
#define ENUM_C(n, items) { n, SND_CTL_ELEM_TYPE_ENUMERATED, 0, (items) - 1, 1 }

/* UL9 memif crossbar present on every SKU (plus unused decoys that must stay untouched). */
#define UL9_CROSSBAR \
	B_SW("O26 I42 Switch"), B_SW("O26 I43 Switch"), B_SW("O26 I44 Switch"), B_SW("O26 I45 Switch"), \
	B_SW("O27 I42 Switch"), B_SW("O27 I43 Switch"), B_SW("O27 I44 Switch"), B_SW("O27 I45 Switch"), \
	B_SW("O28 I42 Switch"), B_SW("O28 I43 Switch"), B_SW("O28 I44 Switch"), B_SW("O28 I45 Switch"), \
	B_SW("O29 I42 Switch"), B_SW("O29 I43 Switch"), B_SW("O29 I44 Switch"), B_SW("O29 I45 Switch"), \
	B_SW("O30 I40 Switch"), B_SW("O31 I41 Switch"), \
	B_SW("O30 I41 Switch"), B_SW("O31 I40 Switch"), B_SW("O26 I40 Switch")

static const alsa_shim_ctl_def_t ctls_ak5704[] = {
	UL9_CROSSBAR,
	B_SW("AK5704 Pull-down Disable bits PSW0N"),
	B_SW("AK5704 Pull-down Disable bits PSW1N"),
	B_SW("AK5704 Pull-down Disable bits PSW2N"),
	ENUM_C("AK5704 Clock Mode Select", 4),
	ENUM_C("AK5704 SDTO Data Length", 4),
	ENUM_C("AK5704 TDM Mode Select", 4),
	B_SW("AK5704 ADC1A Enable"), B_SW("AK5704 ADC1B Enable"),
	B_SW("AK5704 ADC2A Enable"), B_SW("AK5704 ADC2B Enable"),
	ENUM_C("AK5704 SDTO1 MUX", 4),
	ENUM_C("AK5704 SDTO2 MUX", 4),
	INT_C("AK5704 MIC Amp Gain 1A", 0, 15, 1), INT_C("AK5704 MIC Amp Gain 1B", 0, 15, 1),
	INT_C("AK5704 MIC Amp Gain 2A", 0, 15, 1), INT_C("AK5704 MIC Amp Gain 2B", 0, 15, 1),
	INT_C("AK5704 Input Digital Volume 1A", 0, 255, 1), INT_C("AK5704 Input Digital Volume 1B", 0, 255, 1),
	INT_C("AK5704 Input Digital Volume 2A", 0, 255, 1), INT_C("AK5704 Input Digital Volume 2B", 0, 255, 1),
};

static const alsa_shim_ctl_def_t ctls_tlv5140[] = {
	UL9_CROSSBAR,
	B_SW("CH1_ASI_EN Switch"), B_SW("CH2_ASI_EN Switch"),
	B_SW("CH3_ASI_EN Switch"), B_SW("CH4_ASI_EN Switch"),
	INT_C("Digital CH1 Out Volume", 0, 255, 1), INT_C("Digital CH2 Out Volume", 0, 255, 1),
	INT_C("Digital CH3 Out Volume", 0, 255, 1), INT_C("Digital CH4 Out Volume", 0, 255, 1),
	INT_C("Analog CH1 Mic Gain Volume", 0, 42, 1), INT_C("Analog CH2 Mic Gain Volume", 0, 42, 1),
	INT_C("Analog CH3 Mic Gain Volume", 0, 42, 1), INT_C("Analog CH4 Mic Gain Volume", 0, 42, 1),
};

static const alsa_shim_ctl_def_t ctls_es7243l[] = {
	UL9_CROSSBAR,
	INT_C("ADC0 PGA1 Gain", 0, 14, 1), INT_C("ADC0 PGA2 Gain", 0, 14, 1),
	INT_C("ADC1 PGA1 Gain", 0, 14, 1), INT_C("ADC1 PGA2 Gain", 0, 14, 1),
	INT_C("ADC0 ADC Capture Volume", 0, 255, 2), INT_C("ADC1 ADC Capture Volume", 0, 255, 2),
	/* Owned by the codec driver's mute_stream; the daemon must never touch these. */
	B_SW("ADC0 ADC Mute Switch"), B_SW("ADC1 ADC Mute Switch"),
};

static const alsa_shim_ctl_def_t ctls_tlv5120[] = {
	UL9_CROSSBAR,
	B_SW("ADC0 CH1_ASI_EN Switch"), B_SW("ADC0 CH2_ASI_EN Switch"),
	B_SW("ADC1 CH1_ASI_EN Switch"), B_SW("ADC1 CH2_ASI_EN Switch"),
	INT_C("ADC0 Digital CH1 Out Volume", 0, 255, 1), INT_C("ADC0 Digital CH2 Out Volume", 0, 255, 1),
	INT_C("ADC1 Digital CH1 Out Volume", 0, 255, 1), INT_C("ADC1 Digital CH2 Out Volume", 0, 255, 1),
	INT_C("ADC0 Analog CH1 Mic Gain Volume", 0, 42, 1), INT_C("ADC0 Analog CH2 Mic Gain Volume", 0, 42, 1),
	INT_C("ADC1 Analog CH1 Mic Gain Volume", 0, 42, 1), INT_C("ADC1 Analog CH2 Mic Gain Volume", 0, 42, 1),
};

static const alsa_shim_ctl_def_t ctls_crown_fpga[] = {
	INT_C("ADC_A MICPGA Volume Ctrl", 0, 119, 2),
	INT_C("ADC_B MICPGA Volume Ctrl", 0, 119, 2),
};

typedef struct {
	const char                *name;
	uint32_t                   sku;
	uint32_t                   board;
	uint32_t                   rate;
	const char                *pcm;
	uint32_t                   n_mics;
	uint32_t                   raw_channels;
	int                        has_mt8519_xbar;
	const alsa_shim_ctl_def_t *ctls;
	size_t                     n_ctls;
	int                        has_asi_en;
	int                        route_in[4]; /* I4x feeding O26..O29 */
} sku_case_t;

#define N_OF(a) (sizeof(a) / sizeof((a)[0]))

static const sku_case_t sku_cases[] = {
	{ "ak5704", ECHO_MIC_SKU_AK5704, ECHO_MIC_BOARD_CANNOLI, 96000u, "hw:0,9", 3u, 5u, 1,
	  ctls_ak5704, N_OF(ctls_ak5704), 0, { 45, 44, 43, 42 } },
	{ "tlv320adc5140", ECHO_MIC_SKU_TLV320ADC5140, ECHO_MIC_BOARD_CANNOLI, 96000u, "hw:0,9", 3u, 5u, 1,
	  ctls_tlv5140, N_OF(ctls_tlv5140), 1, { 42, 43, 44, 45 } },
	{ "es7243l", ECHO_MIC_SKU_ES7243L, ECHO_MIC_BOARD_CHURRO, 48000u, "hw:0,9", 3u, 5u, 1,
	  ctls_es7243l, N_OF(ctls_es7243l), 0, { 42, 43, 45, 44 } },
	{ "tlv320adc5120", ECHO_MIC_SKU_TLV320ADC5120, ECHO_MIC_BOARD_CHURRO, 48000u, "hw:0,9", 3u, 5u, 1,
	  ctls_tlv5120, N_OF(ctls_tlv5120), 1, { 42, 43, 45, 44 } },
	{ "crown_fpga", ECHO_MIC_SKU_CROWN_FPGA, ECHO_MIC_BOARD_CROWN, 16000u, "plughw:0,1", 4u, 6u, 0,
	  ctls_crown_fpga, N_OF(ctls_crown_fpga), 0, { 0, 0, 0, 0 } },
};

static const int gains[] = { 0, 1, 10, 20, 35, 59 };

/* ---- Invariants over the recorded write log ---- */

static int parse_xbar(const char *name, int *o, int *in)
{
	char tail[16];
	if (sscanf(name, "O%d I%d %15s", o, in, tail) != 3)
		return 0;
	return strcmp(tail, "Switch") == 0;
}

static void check_plan(const sku_case_t *sc, int cut)
{
	const size_t n = alsa_shim.n_log;
	const alsa_shim_write_t *log = alsa_shim.log;

	CHECK(alsa_shim.overflow == 0, "%s: shim log overflow", sc->name);
	CHECK(alsa_shim.range_errors == 0, "%s: out-of-range value written", sc->name);
	for (size_t i = 0; i < alsa_shim.n_miss; i++) {
		/* Lookups before the first write are SKU detection probes; later ones are bad writes. */
		CHECK(alsa_shim.miss[i].at_write == 0, "%s cut%d: write to missing control '%s'",
		      sc->name, cut, alsa_shim.miss[i].name);
	}

	if (sc->has_mt8519_xbar) {
		/* 1. The 16 O26..O29 x I42..I45 clears come first, before any route is enabled. */
		CHECK(n >= 16, "%s: too few writes (%zu)", sc->name, n);
		for (size_t i = 0; i < 16 && i < n; i++) {
			int o = 0, in = 0;
			int ok = parse_xbar(log[i].name, &o, &in);
			CHECK(ok && o == 26 + (int)(i / 4) && in == 42 + (int)(i % 4) && log[i].value == 0,
			      "%s: write %zu is '%s'=%ld, expected crossbar clear", sc->name, i, log[i].name, log[i].value);
		}

		/* 2. Mic routes: exactly four O26..O29 enables in SKU slot order, after the clears. */
		int routes = 0;
		size_t last_route = 0, lb0 = 0, lb1 = 0;
		for (size_t i = 0; i < n; i++) {
			int o = 0, in = 0;
			if (!parse_xbar(log[i].name, &o, &in))
				continue;
			if (o >= 26 && o <= 29 && log[i].value == 1) {
				CHECK(i >= 16, "%s: route '%s' enabled before crossbar clear", sc->name, log[i].name);
				CHECK(routes < 4 && o == 26 + routes && in == sc->route_in[routes],
				      "%s: route #%d is '%s', expected O%d I%d", sc->name, routes, log[i].name,
				      26 + routes, routes < 4 ? sc->route_in[routes] : -1);
				routes++;
				last_route = i;
			}
			if (o == 30 && in == 40 && log[i].value == 1)
				lb0 = i;
			if (o == 31 && in == 41 && log[i].value == 1)
				lb1 = i;
			CHECK(!(o == 30 && in == 41) && !(o == 31 && in == 40) && !(o == 26 && in == 40),
			      "%s: decoy crossbar '%s' written", sc->name, log[i].name);
		}
		CHECK(routes == 4, "%s: %d mic routes enabled, expected 4", sc->name, routes);

		/* 3. Hardware AEC loopback O30<-I40 then O31<-I41 after the mic routes. */
		CHECK(lb0 > last_route && lb1 == lb0 + 1, "%s: loopback O30 I40/O31 I41 missing or misordered",
		      sc->name);
	} else {
		/* Non-MT8519 SKU (crown FPGA): zero MT8519 crossbar writes, exact 0.5 dB MICPGA writes. */
		for (size_t i = 0; i < n; i++) {
			int o = 0, in = 0;
			CHECK(!parse_xbar(log[i].name, &o, &in), "%s: unexpected MT8519 crossbar write '%s'",
			      sc->name, log[i].name);
		}
		/* init(20dB) + 6 sweep values = 7 gain steps * 2 stereo ADCs * 2 channels = 28 writes. */
		CHECK(n == 28, "%s: expected 28 MICPGA writes, got %zu", sc->name, n);
		if (n == 28) {
			CHECK(log[0].value == 40 && log[27].value == 118,
			      "%s: MICPGA 0.5 dB scaling mismatch (first=%ld last=%ld)",
			      sc->name, log[0].value, log[27].value);
		}
	}

	/* 4. ES7243L ADC mute belongs to the codec driver: no daemon writes at all. */
	for (size_t i = 0; i < n; i++) {
		CHECK(strstr(log[i].name, "Mute") == NULL, "%s: wrote mute control '%s'", sc->name, log[i].name);
	}

	/* 5. ASI_EN writes only on TI SKUs, with the expected cut/uncut values. */
	int asi = 0, asi_init_bad = 0;
	long asi_last = -1;
	for (size_t i = 0; i < n; i++) {
		if (strstr(log[i].name, "ASI_EN") == NULL)
			continue;
		if (asi < 4 && log[i].value != (cut ? 0 : 1))
			asi_init_bad++;
		asi++;
		asi_last = log[i].value;
	}
	if (sc->has_asi_en) {
		/* 4 at open, 4 on set_codec_cut(1), 4 on set_codec_cut(0). */
		CHECK(asi == 12, "%s: %d ASI_EN writes, expected 12", sc->name, asi);
		CHECK(asi_init_bad == 0, "%s cut%d: initial ASI_EN value mismatch", sc->name, cut);
		CHECK(asi_last == 1, "%s: ASI_EN not re-enabled after uncut", sc->name);
	} else {
		CHECK(asi == 0, "%s: %d ASI_EN writes on a non-TI SKU", sc->name, asi);
	}
}

static void run_case(const sku_case_t *sc, int cut)
{
	alsa_shim_reset(sc->ctls, sc->n_ctls);

	echo_mic_hw_cfg_t cfg;
	memset(&cfg, 0, sizeof(cfg));
	cfg.board_id = sc->board;
	cfg.alsa_card = "hw:0";
	cfg.alsa_pcm = NULL;
	cfg.init_gain_db = 20;
	cfg.start_cut = cut;

	char err[160] = "";
	echo_mic_hw_t *hw = echo_mic_hw_open(&cfg, err, sizeof(err));
	CHECK(hw != NULL, "%s: echo_mic_hw_open failed: %s", sc->name, err);
	if (!hw)
		return;
	CHECK(hw->hw_muted == 0, "%s: host exposes a SW_MUTE_DEVICE input; plan would be skewed", sc->name);
	CHECK(hw->sku == sc->sku, "%s: detected SKU %u, expected %u", sc->name, hw->sku, sc->sku);
	CHECK(echo_mic_hw_ref_valid(hw) == 1, "%s: hardware reference not marked valid", sc->name);
	CHECK(echo_mic_hw_rate(hw) == sc->rate, "%s: rate %u", sc->name, echo_mic_hw_rate(hw));
	CHECK(echo_mic_hw_mics(hw) == sc->n_mics, "%s: mics %u", sc->name, echo_mic_hw_mics(hw));
	CHECK(echo_mic_hw_channels(hw) == sc->raw_channels, "%s: channels %u", sc->name,
	      echo_mic_hw_channels(hw));

	const snd_pcm_hw_params_t *pp = &alsa_shim.pcm.params;
	CHECK(alsa_shim.pcm.open && alsa_shim.pcm.prepared, "%s: PCM not opened/prepared", sc->name);
	CHECK(strcmp(alsa_shim.pcm.name, sc->pcm) == 0 && alsa_shim.pcm.stream == SND_PCM_STREAM_CAPTURE,
	      "%s: wrong PCM device '%s' (expected '%s')", sc->name, alsa_shim.pcm.name, sc->pcm);
	CHECK(pp->access == SND_PCM_ACCESS_RW_INTERLEAVED && pp->format == SND_PCM_FORMAT_S32_LE &&
	      pp->channels == 6u && pp->rate == sc->rate,
	      "%s: hw_params access/format/channels/rate mismatch", sc->name);
	CHECK(pp->period == sc->rate / 100u && pp->buffer == 8u * (sc->rate / 100u),
	      "%s: period %lu buffer %lu", sc->name, (unsigned long)pp->period, (unsigned long)pp->buffer);

	for (size_t g = 0; g < N_OF(gains); g++)
		(void)echo_mic_hw_set_gain(hw, gains[g]);
	echo_mic_hw_set_codec_cut(hw, 1);
	echo_mic_hw_set_codec_cut(hw, 0);
	echo_mic_hw_close(hw);
	CHECK(!alsa_shim.ctl.open && !alsa_shim.pcm.open, "%s: handles left open", sc->name);

	check_plan(sc, cut);

	sha256_t sh;
	sha256_init(&sh);
	char line[ALSA_SHIM_NAME_MAX + 48];
	for (size_t i = 0; i < alsa_shim.n_log; i++) {
		int len = snprintf(line, sizeof(line), "%s\t%u\t%ld\n",
				   alsa_shim.log[i].name, alsa_shim.log[i].index, alsa_shim.log[i].value);
		sha256_update(&sh, line, (size_t)len);
		if (getenv("MIXER_PLAN_DUMP"))
			fprintf(stderr, "%s_cut%d %s", sc->name, cut, line);
	}
	char hex[65];
	sha256_hex(&sh, hex);
	printf("GOLDEN mixer_plan_%s_cut%d %s\n", sc->name, cut, hex);
	printf("# mixer_plan_%s_cut%d: %zu writes\n", sc->name, cut, alsa_shim.n_log);
}

int main(void)
{
	for (size_t s = 0; s < N_OF(sku_cases); s++) {
		run_case(&sku_cases[s], 0);
		run_case(&sku_cases[s], 1);
	}
	if (g_failures) {
		fprintf(stderr, "test_mixer_plan: %d FAILURE(S)\n", g_failures);
		return 1;
	}
	printf("test_mixer_plan: ALL PASSED\n");
	return 0;
}
