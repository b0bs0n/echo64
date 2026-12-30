/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_echo_mic_dsp.c — High-stopband Kaiser decimator + in-process FlushLock v2 tests
 *                       (Kalman AEC ERLE, frozen AEC, ForceLock DOA on cannoli & churro,
 *                       and multi-slot invalid .lkww error reporting).
 */
#include "echo_mic_dsp.h"
#include "echo_mic_flushlock.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static double measure_decim_gain_db(uint32_t raw_rate, double freq_hz)
{
	echo_mic_decim_t dec;
	echo_mic_decim_init(&dec, raw_rate);

	const uint32_t bf = raw_rate / 50u;
	int32_t raw[1920 * 5];
	double mics[ECHO_MIC_CLEAN_BLOCK * 3];
	double ref[ECHO_MIC_CLEAN_BLOCK];

	double in_sq = 0.0, out_sq = 0.0;
	uint64_t sample = 0;
	for (int blk = 0; blk < 12; blk++) {
		for (uint32_t i = 0; i < bf; i++) {
			double s = 0.5 * sin(2.0 * M_PI * freq_hz * (double)(sample++) / (double)raw_rate);
			int32_t q = (int32_t)llround(s * 2147483647.0);
			raw[i * 5 + 0] = q;
			raw[i * 5 + 1] = q;
			raw[i * 5 + 2] = q;
			raw[i * 5 + 3] = 0;
			raw[i * 5 + 4] = 0;
			if (blk >= 4)
				in_sq += s * s;
		}
		echo_mic_decim_process(&dec, raw, bf, mics, ref);
		if (blk >= 4) {
			for (uint32_t i = 0; i < ECHO_MIC_CLEAN_BLOCK; i++)
				out_sq += mics[i * 3] * mics[i * 3];
		}
	}
	double in_rms = sqrt(in_sq / (8.0 * bf));
	double out_rms = sqrt(out_sq / (8.0 * ECHO_MIC_CLEAN_BLOCK));
	return 20.0 * log10((out_rms + 1e-12) / (in_rms + 1e-12));
}

static void test_decimator(void)
{
	double g96_1k  = measure_decim_gain_db(96000, 1000.0);
	double g96_4k  = measure_decim_gain_db(96000, 4000.0);
	double g96_66k = measure_decim_gain_db(96000, 6600.0);
	double g96_9k  = measure_decim_gain_db(96000, 9000.0);
	double g96_32k = measure_decim_gain_db(96000, 32000.0);
	printf("decim 96k->16k: 1kHz=%.2fdB 4kHz=%.2fdB 6.6kHz=%.2fdB 9kHz=%.2fdB 32kHz=%.2fdB\n",
	       g96_1k, g96_4k, g96_66k, g96_9k, g96_32k);
	assert(fabs(g96_1k) < 0.10);
	assert(fabs(g96_4k) < 0.15);
	assert(g96_66k > -0.50);
	assert(g96_9k < -90.0);
	assert(g96_32k < -120.0);

	double g48_1k  = measure_decim_gain_db(48000, 1000.0);
	double g48_66k = measure_decim_gain_db(48000, 6600.0);
	double g48_9k  = measure_decim_gain_db(48000, 9000.0);
	double g48_18k = measure_decim_gain_db(48000, 18000.0);
	printf("decim 48k->16k: 1kHz=%.2fdB 6.6kHz=%.2fdB 9kHz=%.2fdB 18kHz=%.2fdB\n",
	       g48_1k, g48_66k, g48_9k, g48_18k);
	assert(fabs(g48_1k) < 0.10);
	assert(g48_66k > -0.50);
	assert(g48_9k < -90.0);
	assert(g48_18k < -120.0);
}

static void test_flushlock_aec_and_model_err(uint32_t board_id, const char *name, int reflections)
{
	assert(echo_mic_fl_init(board_id) == 0);

	static const double rir[12] = {
		0.0, 0.0, 0.0, 0.0, 0.0,
		0.45, -0.22, 0.14, -0.08, 0.05, -0.03, 0.02
	};
	enum { HISTORY = 4096 };
	double ref_hist[HISTORY] = { 0 };
	unsigned pos = 0;
	uint32_t rng = 0x12345678u;

	double mics[ECHO_MIC_CLEAN_BLOCK * 3];
	double ref[ECHO_MIC_CLEAN_BLOCK];
	int16_t out_s16[ECHO_MIC_CLEAN_BLOCK];
	echo_mic_fl_out_t meta;

	double mic_sq = 0.0, res_sq = 0.0;
	double mic_frz = 0.0, res_frz = 0.0;

	for (int blk = 0; blk < 140; blk++) {
		for (uint32_t i = 0; i < ECHO_MIC_CLEAN_BLOCK; i++) {
			rng = rng * 1664525u + 1013904223u;
			double x = 0.25 * (((double)(int32_t)rng) / 2147483648.0);
			pos = (pos - 1) & (HISTORY - 1);
			ref_hist[pos] = x;
			double echo = 0.0;
			for (int k = 0; k < 12; k++)
				echo += rir[k] * ref_hist[(pos + k) & (HISTORY - 1)];
			if (reflections) {
				/* Exercise late partitions beyond the startup prior's strongest taps. */
				echo += 0.08 * ref_hist[(pos + 832) & (HISTORY - 1)]
				      - 0.025 * ref_hist[(pos + 1963) & (HISTORY - 1)]
				      + 0.0075 * ref_hist[(pos + 3317) & (HISTORY - 1)];
			}
			mics[i * 3 + 0] = echo;
			mics[i * 3 + 1] = echo;
			mics[i * 3 + 2] = echo;
			ref[i] = x;
		}
		echo_mic_fl_ctrl_t ctrl;
		memset(&ctrl, 0, sizeof(ctrl));
		ctrl.aec_adapt = (blk < 100) ? 1 : 0;
		ctrl.leveling = 0;
		ctrl.mic_gain_db = 20;
		echo_mic_fl_process(mics, ref, 1, &ctrl, out_s16, &meta);
		assert((meta.clean_flags & ECHO_MIC_CLN_CANCELING) != 0);

		if (blk >= 65 && blk < 100) {
			for (uint32_t i = 0; i < ECHO_MIC_CLEAN_BLOCK; i++) {
				double m = mics[i * 3];
				double r = (double)out_s16[i] / 32767.0;
				mic_sq += m * m;
				res_sq += r * r;
			}
		} else if (blk >= 105) {
			for (uint32_t i = 0; i < ECHO_MIC_CLEAN_BLOCK; i++) {
				double m = mics[i * 3];
				double r = (double)out_s16[i] / 32767.0;
				mic_frz += m * m;
				res_frz += r * r;
			}
		}
	}

	double erle_db = 10.0 * log10((mic_sq + 1e-12) / (res_sq + 1e-12));
	double erle_frz = 10.0 * log10((mic_frz + 1e-12) / (res_frz + 1e-12));
	printf("FlushLock v2 (%s): active ERLE=%.2f dB, frozen ERLE=%.2f dB\n",
	       name, erle_db, erle_frz);
	double minimum = reflections ? 40.0 : 25.0;
	assert(erle_db > minimum);
	assert(erle_frz > minimum);

	/* Invalid .lkww must cleanly set per-slot error bit and slot_err_gen across reloads. */
	static const uint8_t bad_model[] = "NOT_A_VALID_LKWW";
	uint8_t *b7 = malloc(sizeof(bad_model));
	assert(b7 != NULL);
	memcpy(b7, bad_model, sizeof(bad_model));
	echo_mic_fl_load_model(0u, 7u, b7, sizeof(bad_model));

	echo_mic_fl_ctrl_t bad_ctrl;
	memset(&bad_ctrl, 0, sizeof(bad_ctrl));
	bad_ctrl.enable_wake = 1;
	bad_ctrl.aec_adapt = 1;
	bad_ctrl.mic_gain_db = 20;
	echo_mic_fl_process(mics, ref, 1, &bad_ctrl, out_s16, &meta);
	assert(meta.slot_err_gen[0] == 7u && (meta.slot_mask & ECHO_MIC_SLOT_ERR_BIT(0u)) != 0u);

	/* Second invalid model must advance slot_err_gen[0] from 7 to 8. */
	uint8_t *b8 = malloc(sizeof(bad_model));
	assert(b8 != NULL);
	memcpy(b8, bad_model, sizeof(bad_model));
	echo_mic_fl_load_model(0u, 8u, b8, sizeof(bad_model));
	echo_mic_fl_process(mics, ref, 1, &bad_ctrl, out_s16, &meta);
	assert(meta.slot_err_gen[0] == 8u && (meta.slot_mask & ECHO_MIC_SLOT_ERR_BIT(0u)) != 0u);

	/* Invalid model in slot 2 sets its own error bit and slot_err_gen[2] independently. */
	uint8_t *b9 = malloc(sizeof(bad_model));
	assert(b9 != NULL);
	memcpy(b9, bad_model, sizeof(bad_model));
	echo_mic_fl_load_model(2u, 9u, b9, sizeof(bad_model));
	echo_mic_fl_process(mics, ref, 1, &bad_ctrl, out_s16, &meta);
	assert((meta.slot_mask & (ECHO_MIC_SLOT_ERR_BIT(0u) | ECHO_MIC_SLOT_ERR_BIT(2u))) ==
	       (ECHO_MIC_SLOT_ERR_BIT(0u) | ECHO_MIC_SLOT_ERR_BIT(2u)));
	assert(meta.slot_err_gen[0] == 8u && meta.slot_err_gen[1] == 0u &&
	       meta.slot_err_gen[2] == 9u && meta.slot_err_gen[3] == 0u);

	/* Unload slot 0 clears slot 0 error while leaving slot 2 intact. */
	echo_mic_fl_unload_model(0u);
	echo_mic_fl_process(mics, ref, 1, &bad_ctrl, out_s16, &meta);
	assert((meta.slot_mask & ECHO_MIC_SLOT_ERR_BIT(0u)) == 0u && meta.slot_err_gen[0] == 0u);
	assert((meta.slot_mask & ECHO_MIC_SLOT_ERR_BIT(2u)) != 0u && meta.slot_err_gen[2] == 9u);

	echo_mic_fl_unload_model(ECHO_MIC_SLOT_ALL);
	echo_mic_fl_process(mics, ref, 1, &bad_ctrl, out_s16, &meta);
	assert((meta.slot_mask & ECHO_MIC_SLOT_ERR_BIT(2u)) == 0u && meta.slot_err_gen[2] == 0u);

	echo_mic_fl_deinit();
}

/* With the action button there need not be a wake or a bearing. After
 * adapting to coherent room noise, preserve low-band speech at the array. */
static void test_cannoli_undirected_speech(void)
{
	double mics[ECHO_MIC_CLEAN_BLOCK * 3], ref[ECHO_MIC_CLEAN_BLOCK] = { 0 };
	int16_t out_s16[ECHO_MIC_CLEAN_BLOCK];
	echo_mic_fl_out_t meta;
	echo_mic_fl_ctrl_t ctrl;
	uint32_t rng = 0x2468aceu;
	double in = 0.0, out = 0.0, lp = 0.0, bp = 0.0, room = 0.0;

	assert(echo_mic_fl_init(ECHO_MIC_BOARD_CANNOLI) == 0);
	memset(&ctrl, 0, sizeof(ctrl));
	ctrl.mic_gain_db = 20;
	for (int blk = 0; blk < 400; blk++) {
		/* 5 s of room and capsule noise, then 200 ms syllables with pauses. The low room
		 * noise is common to all mics, which is what made the old beam cancel speech. */
		int talk = blk >= 250 && blk % 20 < 10;
		for (uint32_t i = 0; i < ECHO_MIC_CLEAN_BLOCK; i++) {
			double v[5];
			for (int k = 0; k < 5; k++) {
				rng = rng * 1664525u + 1013904223u;
				v[k] = (double)(int32_t)rng / 2147483648.0;
			}
			lp += 0.30 * (v[3] - lp);       /* below about 900 Hz */
			bp += 0.08 * (lp - bp);         /* minus rumble below 200 Hz */
			room += 0.30 * (v[4] - room);
			double s = talk ? 0.02 * (lp - bp) : 0.0;
			for (int m = 0; m < 3; m++)
				mics[i * 3 + m] = s + 3e-4 * room + 2e-5 * v[m];
			if (talk)
				in += s * s;
		}
		echo_mic_fl_process(mics, ref, 1, &ctrl, out_s16, &meta);
		assert((meta.clean_flags & ECHO_MIC_CLN_HAS_DOA) == 0);
		if (blk >= 250)
			for (uint32_t i = 0; i < ECHO_MIC_CLEAN_BLOCK; i++)
				out += (out_s16[i] / 32767.0) * (out_s16[i] / 32767.0);
	}
	double kept = 10.0 * log10((out + 1e-12) / (in + 1e-12));
	printf("Undirected speech (cannoli): %.2f dB\n", kept);
	assert(kept > -3.0 && kept < 3.0);
	echo_mic_fl_deinit();
}

int main(void)
{
	test_decimator();
	test_flushlock_aec_and_model_err(ECHO_MIC_BOARD_CANNOLI, "cannoli", 0);
	test_flushlock_aec_and_model_err(ECHO_MIC_BOARD_CHURRO, "churro", 0);
	test_flushlock_aec_and_model_err(ECHO_MIC_BOARD_CANNOLI, "cannoli with reflections", 1);
	test_flushlock_aec_and_model_err(ECHO_MIC_BOARD_CHURRO, "churro with reflections", 1);
	test_cannoli_undirected_speech();
	printf("test_echo_mic_dsp: ALL PASSED\n");
	return 0;
}
