/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * echo_mic_dsp.c — Zero-malloc direct-form Kaiser FIR decimator (96/48 kHz -> 16 kHz).
 */
#include "echo_mic_dsp.h"

#include <math.h>
#include <string.h>
#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif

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

void echo_mic_decim_init_ch(echo_mic_decim_t *dec, uint32_t raw_rate, uint32_t n_mics)
{
	memset(dec, 0, sizeof(*dec));
	if (n_mics < ECHO_MIC_RAW_MICS)
		n_mics = ECHO_MIC_RAW_MICS;
	if (n_mics > ECHO_MIC_RAW_MAX_MICS)
		n_mics = ECHO_MIC_RAW_MAX_MICS;
	dec->n_mics = n_mics;
	dec->raw_channels = n_mics + ECHO_MIC_RAW_REFS;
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

	/* Flat through 6.6 kHz (-0.1 dB, -2.4 dB at 7.05 kHz) to preserve upper mel bands;
	 * stopband at 9 kHz is ~97 dB (48 kHz) / ~105 dB (96 kHz). */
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

void echo_mic_decim_init(echo_mic_decim_t *dec, uint32_t raw_rate)
{
	echo_mic_decim_init_ch(dec, raw_rate, ECHO_MIC_RAW_MICS);
}

void echo_mic_decim_reset(echo_mic_decim_t *dec)
{
	if (!dec)
		return;
	memset(dec->hist, 0, sizeof(dec->hist));
	dec->pos = 0;
}

void echo_mic_decim_process(echo_mic_decim_t *dec, const int32_t *raw_in, uint32_t raw_frames,
			    double *mics_320, double ref_320[ECHO_MIC_CLEAN_BLOCK])
{
	const uint32_t n_mics = dec->n_mics ? dec->n_mics : ECHO_MIC_RAW_MICS;
	const uint32_t raw_ch = dec->raw_channels ? dec->raw_channels : (n_mics + ECHO_MIC_RAW_REFS);
	const uint32_t ratio = dec->ratio;
	const uint32_t taps = dec->taps;
	const uint32_t n_out = raw_frames / ratio;
	const uint32_t limit = (n_out < ECHO_MIC_CLEAN_BLOCK) ? n_out : ECHO_MIC_CLEAN_BLOCK;
	const double inv_s32 = 1.0 / 2147483648.0;

	if (ratio == 1u) {
		for (uint32_t i = 0; i < limit; i++) {
			const int32_t *f = raw_in + (size_t)i * raw_ch;
			for (uint32_t m = 0; m < n_mics; m++)
				mics_320[i * n_mics + m] = (double)f[m] * inv_s32;
			ref_320[i] = 0.5 * ((double)f[n_mics] + (double)f[n_mics + 1u]) * inv_s32;
		}
		for (uint32_t i = limit; i < ECHO_MIC_CLEAN_BLOCK; i++) {
			for (uint32_t m = 0; m < n_mics; m++)
				mics_320[i * n_mics + m] = 0.0;
			ref_320[i] = 0.0;
		}
		return;
	}

	/* taps is a multiple of ratio, so pos + k never wraps inside one output step. */
	uint32_t pos = dec->pos;
	for (uint32_t i = 0; i < limit; i++) {
		for (uint32_t k = 0; k < ratio; k++) {
			const int32_t *f = raw_in + (size_t)(i * ratio + k) * raw_ch;
			for (uint32_t m = 0; m < n_mics; m++) {
				float vm = (float)((double)f[m] * inv_s32);
				dec->hist[m][pos + k] = dec->hist[m][pos + k + taps] = vm;
			}
			float vr = (float)(0.5 * ((double)f[n_mics] + (double)f[n_mics + 1u]) * inv_s32);
			dec->hist[n_mics][pos + k] = dec->hist[n_mics][pos + k + taps] = vr;
		}
#if defined(__aarch64__) && defined(__ARM_NEON)
		if (n_mics == 3u) {
			const float *w0 = dec->hist[0] + pos + ratio;
			const float *w1 = dec->hist[1] + pos + ratio;
			const float *w2 = dec->hist[2] + pos + ratio;
			const float *w3 = dec->hist[3] + pos + ratio;
			const float *cf = dec->coeff;
			float32x4_t a0 = vdupq_n_f32(0.0f);
			float32x4_t a1 = vdupq_n_f32(0.0f);
			float32x4_t a2 = vdupq_n_f32(0.0f);
			float32x4_t a3 = vdupq_n_f32(0.0f);
			uint32_t t = 0;
			for (; t + 4u <= taps; t += 4u) {
				float32x4_t cv = vld1q_f32(cf + t);
				a0 = vfmaq_f32(a0, vld1q_f32(w0 + t), cv);
				a1 = vfmaq_f32(a1, vld1q_f32(w1 + t), cv);
				a2 = vfmaq_f32(a2, vld1q_f32(w2 + t), cv);
				a3 = vfmaq_f32(a3, vld1q_f32(w3 + t), cv);
			}
			float s0 = vaddvq_f32(a0);
			float s1 = vaddvq_f32(a1);
			float s2 = vaddvq_f32(a2);
			float s3 = vaddvq_f32(a3);
			for (; t < taps; t++) {
				s0 += w0[t] * cf[t];
				s1 += w1[t] * cf[t];
				s2 += w2[t] * cf[t];
				s3 += w3[t] * cf[t];
			}
			mics_320[i * 3u + 0] = (double)s0;
			mics_320[i * 3u + 1] = (double)s1;
			mics_320[i * 3u + 2] = (double)s2;
			ref_320[i] = (double)s3;
		} else {
			const float *w0 = dec->hist[0] + pos + ratio;
			const float *w1 = dec->hist[1] + pos + ratio;
			const float *w2 = dec->hist[2] + pos + ratio;
			const float *w3 = dec->hist[3] + pos + ratio;
			const float *w4 = dec->hist[4] + pos + ratio;
			const float *cf = dec->coeff;
			float32x4_t a0 = vdupq_n_f32(0.0f);
			float32x4_t a1 = vdupq_n_f32(0.0f);
			float32x4_t a2 = vdupq_n_f32(0.0f);
			float32x4_t a3 = vdupq_n_f32(0.0f);
			float32x4_t a4 = vdupq_n_f32(0.0f);
			uint32_t t = 0;
			for (; t + 4u <= taps; t += 4u) {
				float32x4_t cv = vld1q_f32(cf + t);
				a0 = vfmaq_f32(a0, vld1q_f32(w0 + t), cv);
				a1 = vfmaq_f32(a1, vld1q_f32(w1 + t), cv);
				a2 = vfmaq_f32(a2, vld1q_f32(w2 + t), cv);
				a3 = vfmaq_f32(a3, vld1q_f32(w3 + t), cv);
				a4 = vfmaq_f32(a4, vld1q_f32(w4 + t), cv);
			}
			float s0 = vaddvq_f32(a0);
			float s1 = vaddvq_f32(a1);
			float s2 = vaddvq_f32(a2);
			float s3 = vaddvq_f32(a3);
			float s4 = vaddvq_f32(a4);
			for (; t < taps; t++) {
				s0 += w0[t] * cf[t];
				s1 += w1[t] * cf[t];
				s2 += w2[t] * cf[t];
				s3 += w3[t] * cf[t];
				s4 += w4[t] * cf[t];
			}
			mics_320[i * 4u + 0] = (double)s0;
			mics_320[i * 4u + 1] = (double)s1;
			mics_320[i * 4u + 2] = (double)s2;
			mics_320[i * 4u + 3] = (double)s3;
			ref_320[i] = (double)s4;
		}
#else
		for (uint32_t c = 0; c <= n_mics; c++) {
			const float *w = dec->hist[c] + pos + ratio;
			const float *cf = dec->coeff;
			float acc = 0.0f;
			for (uint32_t t = 0; t < taps; t++)
				acc += w[t] * cf[t];
			if (c < n_mics)
				mics_320[i * n_mics + c] = (double)acc;
			else
				ref_320[i] = (double)acc;
		}
#endif
		pos += ratio;
		if (pos == taps)
			pos = 0;
	}
	dec->pos = pos;
	for (uint32_t i = limit; i < ECHO_MIC_CLEAN_BLOCK; i++) {
		for (uint32_t m = 0; m < n_mics; m++)
			mics_320[i * n_mics + m] = 0.0;
		ref_320[i] = 0.0;
	}
}
