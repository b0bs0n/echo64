/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * echo_mic_dsp.c — Zero-malloc direct-form Kaiser FIR decimator (96/48 kHz -> 16 kHz).
 */
#include "echo_mic_dsp.h"

#include <math.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static double bessel_i0(double x)
{
	double sum = 1.0;
	double term = 1.0;
	double half = 0.5 * x;
	for (int k = 1; k <= 25; k++) {
		term *= (half / (double)k) * (half / (double)k);
		sum += term;
		if (term < 1e-16 * sum)
			break;
	}
	return sum;
}

void echo_mic_decim_init(echo_mic_decim_t *dec, uint32_t raw_rate)
{
	memset(dec, 0, sizeof(*dec));
	dec->raw_rate = (raw_rate == 96000u || raw_rate == 48000u || raw_rate == 16000u) ? raw_rate : 48000u;
	uint32_t ratio = dec->raw_rate / ECHO_MIC_CLEAN_RATE;
	if (ratio < 1u) ratio = 1u;
	if (ratio > ECHO_MIC_DECIM_MAX_RATIO) ratio = ECHO_MIC_DECIM_MAX_RATIO;
	dec->ratio = ratio;

	if (ratio == 1u) {
		dec->taps = 1u;
		dec->coeff[0] = 1.0f;
		return;
	}

	dec->taps = ratio * ECHO_MIC_DECIM_PHASE_LEN; /* 240 @ 96 kHz, 120 @ 48 kHz */

	/* Flat through 6.6 kHz (-0.1 dB, -2.4 dB at 7.05 kHz) to preserve top microWakeWord
	 * mel bands; stopband at 9 kHz is ~97 dB (48 kHz) / ~105 dB (96 kHz). */
	const double beta = 7.5;
	const double inv_i0 = 1.0 / bessel_i0(beta);
	const double fc = 7300.0 / (double)dec->raw_rate;
	const double mid = 0.5 * (double)(dec->taps - 1u);

	double gain_sum = 0.0;
	for (uint32_t n = 0; n < dec->taps; n++) {
		double m = (double)n - mid;
		double sinc = (fabs(m) < 1e-12) ? (2.0 * fc) : (sin(2.0 * M_PI * fc * m) / (M_PI * m));
		double r = (2.0 * (double)n / (double)(dec->taps - 1u)) - 1.0;
		double arg = 1.0 - r * r;
		double w = bessel_i0(beta * sqrt(arg > 0.0 ? arg : 0.0)) * inv_i0;
		double c = sinc * w;
		dec->coeff[n] = (float)c;
		gain_sum += c;
	}
	if (gain_sum > 0.0) {
		for (uint32_t n = 0; n < dec->taps; n++)
			dec->coeff[n] = (float)((double)dec->coeff[n] / gain_sum);
	}
}

void echo_mic_decim_reset(echo_mic_decim_t *dec)
{
	if (!dec)
		return;
	memset(dec->hist, 0, sizeof(dec->hist));
	dec->pos = 0;
}

void echo_mic_decim_process(echo_mic_decim_t *dec, const int32_t *raw_5ch, uint32_t raw_frames,
			    double mics_320[ECHO_MIC_CLEAN_BLOCK * ECHO_MIC_RAW_MICS],
			    double ref_320[ECHO_MIC_CLEAN_BLOCK])
{
	const uint32_t ratio = dec->ratio;
	const uint32_t taps = dec->taps;
	const uint32_t n_out = raw_frames / ratio;
	const uint32_t limit = (n_out < ECHO_MIC_CLEAN_BLOCK) ? n_out : ECHO_MIC_CLEAN_BLOCK;
	const double inv_s32 = 1.0 / 2147483648.0;

	if (ratio == 1u) {
		for (uint32_t i = 0; i < limit; i++) {
			const int32_t *f = raw_5ch + (size_t)i * ECHO_MIC_RAW_CHANNELS;
			mics_320[i * 3u + 0] = (double)f[0] * inv_s32;
			mics_320[i * 3u + 1] = (double)f[1] * inv_s32;
			mics_320[i * 3u + 2] = (double)f[2] * inv_s32;
			ref_320[i] = 0.5 * ((double)f[3] + (double)f[4]) * inv_s32;
		}
		for (uint32_t i = limit; i < ECHO_MIC_CLEAN_BLOCK; i++) {
			mics_320[i * 3u + 0] = 0.0;
			mics_320[i * 3u + 1] = 0.0;
			mics_320[i * 3u + 2] = 0.0;
			ref_320[i] = 0.0;
		}
		return;
	}

	/* taps is a multiple of ratio, so pos + k never wraps inside one output step. */
	uint32_t pos = dec->pos;
	for (uint32_t i = 0; i < limit; i++) {
		for (uint32_t c = 0; c < ECHO_MIC_DECIM_CH; c++) {
			float *h = dec->hist[c];
			/* The ratio oldest samples (logical pos .. pos + ratio - 1) become the newest. */
			for (uint32_t k = 0; k < ratio; k++) {
				const int32_t *f = raw_5ch + (size_t)(i * ratio + k) * ECHO_MIC_RAW_CHANNELS;
				float v = (c < 3u) ? (float)((double)f[c] * inv_s32)
						   : (float)(0.5 * ((double)f[3] + (double)f[4]) * inv_s32);
				h[pos + k] = v;
				h[pos + k + taps] = v;
			}
			const float *w = h + pos + ratio;
			const float *cf = dec->coeff;
			float acc = 0.0f;
			for (uint32_t t = 0; t < taps; t++)
				acc += w[t] * cf[t];
			if (c < 3u)
				mics_320[i * 3u + c] = (double)acc;
			else
				ref_320[i] = (double)acc;
		}
		pos += ratio;
		if (pos == taps)
			pos = 0;
	}
	dec->pos = pos;
	for (uint32_t i = limit; i < ECHO_MIC_CLEAN_BLOCK; i++) {
		mics_320[i * 3u + 0] = 0.0;
		mics_320[i * 3u + 1] = 0.0;
		mics_320[i * 3u + 2] = 0.0;
		ref_320[i] = 0.0;
	}
}
