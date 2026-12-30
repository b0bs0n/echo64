/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_echo_mic_dsp.c — High-stopband Kaiser decimator + in-process FlushLock v2 tests
 *                       (Kalman AEC ERLE, frozen AEC, ForceLock DOA on cannoli & churro,
 *                       and multi-slot invalid .lkww error reporting).
 */
#define _POSIX_C_SOURCE 200809L

#include "echo_mic_dsp.h"
#include "echo_mic_flushlock.h"
#include "echo_mic_hw.h"

#include <assert.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static double measure_decim_gain_db_ch(uint32_t raw_rate, uint32_t n_mics, double freq_hz)
{
	echo_mic_decim_t dec;
	echo_mic_decim_init_ch(&dec, raw_rate, n_mics);

	const uint32_t raw_ch = n_mics + ECHO_MIC_RAW_REFS;
	const uint32_t bf = raw_rate / 50u;
	static int32_t raw[ECHO_MIC_RAW_MAX_BLOCK * ECHO_MIC_RAW_MAX_CHANNELS];
	double mics[ECHO_MIC_CLEAN_BLOCK * ECHO_MIC_RAW_MAX_MICS];
	double ref[ECHO_MIC_CLEAN_BLOCK];

	double in_sq = 0.0, out_sq[ECHO_MIC_RAW_MAX_MICS] = { 0.0 }, ref_sq = 0.0;
	uint64_t sample = 0;
	for (int blk = 0; blk < 12; blk++) {
		for (uint32_t i = 0; i < bf; i++) {
			double s = 0.5 * sin(2.0 * M_PI * freq_hz * (double)(sample++) / (double)raw_rate);
			int32_t q = (int32_t)llround(s * 2147483647.0);
			int32_t *f = raw + (size_t)i * raw_ch;
			for (uint32_t m = 0; m < n_mics; m++)
				f[m] = q;
			f[n_mics] = q;
			f[n_mics + 1u] = q;
			if (blk >= 4)
				in_sq += s * s;
		}
		echo_mic_decim_process(&dec, raw, bf, mics, ref);
		if (blk >= 4) {
			for (uint32_t i = 0; i < ECHO_MIC_CLEAN_BLOCK; i++) {
				for (uint32_t m = 0; m < n_mics; m++)
					out_sq[m] += mics[i * n_mics + m] * mics[i * n_mics + m];
				ref_sq += ref[i] * ref[i];
			}
		}
	}
	double in_rms = sqrt(in_sq / (8.0 * bf));
	double g0 = 20.0 * log10((sqrt(out_sq[0] / (8.0 * ECHO_MIC_CLEAN_BLOCK)) + 1e-12) / (in_rms + 1e-12));
	for (uint32_t m = 1; m < n_mics; m++) {
		double gm = 20.0 * log10((sqrt(out_sq[m] / (8.0 * ECHO_MIC_CLEAN_BLOCK)) + 1e-12) / (in_rms + 1e-12));
		assert(fabs(gm - g0) < 1e-4);
	}
	double gr = 20.0 * log10((sqrt(ref_sq / (8.0 * ECHO_MIC_CLEAN_BLOCK)) + 1e-12) / (in_rms + 1e-12));
	assert(fabs(gr - g0) < 1e-3);
	return g0;
}

static double measure_decim_gain_db(uint32_t raw_rate, double freq_hz)
{
	return measure_decim_gain_db_ch(raw_rate, 3u, freq_hz);
}

static void test_decimator(void)
{
	double g96_1k  = measure_decim_gain_db(96000, 1000.0);
	double g96_4k  = measure_decim_gain_db(96000, 4000.0);
	double g96_66k = measure_decim_gain_db(96000, 6600.0);
	double g96_9k  = measure_decim_gain_db(96000, 9000.0);
	double g96_32k = measure_decim_gain_db(96000, 32000.0);
	printf("decim 96k->16k (3-mic): 1kHz=%.2fdB 4kHz=%.2fdB 6.6kHz=%.2fdB 9kHz=%.2fdB 32kHz=%.2fdB\n",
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
	printf("decim 48k->16k (3-mic): 1kHz=%.2fdB 6.6kHz=%.2fdB 9kHz=%.2fdB 18kHz=%.2fdB\n",
	       g48_1k, g48_66k, g48_9k, g48_18k);
	assert(fabs(g48_1k) < 0.10);
	assert(g48_66k > -0.50);
	assert(g48_9k < -90.0);
	assert(g48_18k < -120.0);

	/* 4-mic 16 kHz zero-FIR passthrough (crown native SPI FPGA rate). */
	double g16_1k = measure_decim_gain_db_ch(16000, 4u, 1000.0);
	double g16_6k = measure_decim_gain_db_ch(16000, 4u, 6000.0);
	printf("decim 16k->16k (4-mic passthrough): 1kHz=%.4fdB 6kHz=%.4fdB\n", g16_1k, g16_6k);
	assert(fabs(g16_1k) < 1e-4);
	assert(fabs(g16_6k) < 1e-4);

	/* 4-mic 48 kHz -> 16 kHz decimation (exercises 5-accumulator NEON / scalar path). */
	double g48_4m_1k  = measure_decim_gain_db_ch(48000, 4u, 1000.0);
	double g48_4m_66k = measure_decim_gain_db_ch(48000, 4u, 6600.0);
	double g48_4m_9k  = measure_decim_gain_db_ch(48000, 4u, 9000.0);
	double g48_4m_18k = measure_decim_gain_db_ch(48000, 4u, 18000.0);
	printf("decim 48k->16k (4-mic): 1kHz=%.2fdB 6.6kHz=%.2fdB 9kHz=%.2fdB 18kHz=%.2fdB\n",
	       g48_4m_1k, g48_4m_66k, g48_4m_9k, g48_4m_18k);
	assert(fabs(g48_4m_1k) < 0.10);
	assert(g48_4m_66k > -0.50);
	assert(g48_4m_9k < -90.0);
	assert(g48_4m_18k < -120.0);
}

static void test_flushlock_aec_and_model_err(uint32_t board_id, const char *name, int reflections)
{
	assert(echo_mic_fl_init(board_id) == 0);
	const uint32_t n_mics = echo_mic_board_mics(board_id);

	static const double rir[12] = {
		0.0, 0.0, 0.0, 0.0, 0.0,
		0.45, -0.22, 0.14, -0.08, 0.05, -0.03, 0.02
	};
	enum { HISTORY = 4096 };
	double ref_hist[HISTORY] = { 0 };
	unsigned pos = 0;
	uint32_t rng = 0x12345678u;

	double mics[ECHO_MIC_CLEAN_BLOCK * ECHO_MIC_RAW_MAX_MICS];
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
			for (uint32_t m = 0; m < n_mics; m++)
				mics[i * n_mics + m] = echo;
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
				double m = mics[i * n_mics];
				double r = (double)out_s16[i] / 32767.0;
				mic_sq += m * m;
				res_sq += r * r;
			}
		} else if (blk >= 105) {
			for (uint32_t i = 0; i < ECHO_MIC_CLEAN_BLOCK; i++) {
				double m = mics[i * n_mics];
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

static void write_str_file(const char *path, const char *s)
{
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	assert(fd >= 0);
	size_t n = strlen(s);
	if (n > 0)
		assert(write(fd, s, n) == (ssize_t)n);
	close(fd);
}

static void test_mute_sysfs(void)
{
	int m = 1;
	assert(echo_mic_mute_sysfs_open("/nonexistent/echo_mic_mute_state", &m) < 0);
	assert(m == 0);
	assert(echo_mic_mute_sysfs_read(-1, &m) < 0);

	char tmpl[] = "/tmp/echo_mic_mute_XXXXXX";
	int tfd = mkstemp(tmpl);
	assert(tfd >= 0);
	close(tfd);

	write_str_file(tmpl, "0\n");
	int fd = echo_mic_mute_sysfs_open(tmpl, &m);
	assert(fd >= 0 && m == 0);

	write_str_file(tmpl, "1\n");
	assert(echo_mic_mute_sysfs_read(fd, &m) == 0 && m == 1);

	write_str_file(tmpl, "2\n");
	assert(echo_mic_mute_sysfs_read(fd, &m) == 0 && m == 1);

	write_str_file(tmpl, "0\n");
	assert(echo_mic_mute_sysfs_read(fd, &m) == 0 && m == 0);

	write_str_file(tmpl, "bad\n");
	assert(echo_mic_mute_sysfs_read(fd, &m) < 0);
	close(fd);

	/* End-to-end echo_mic_hw_open + echo_mic_hw_read_mute via sysfs fallback path. */
	write_str_file(tmpl, "1\n");
	echo_mic_hw_cfg_t cfg;
	memset(&cfg, 0, sizeof(cfg));
	cfg.board_id = ECHO_MIC_BOARD_CROWN;
	cfg.mock_mode = 1;
	cfg.mock_rate = 16000u;
	cfg.mock_fast = 1;
	cfg.mute_sysfs_path = tmpl;
	char err[128] = "";
	echo_mic_hw_t *hw = echo_mic_hw_open(&cfg, err, sizeof(err));
	assert(hw != NULL);
	assert(echo_mic_hw_mute_sysfs_fd(hw) >= 0);
	assert(echo_mic_hw_read_mute(hw, &m) == 0 && m == 1);

	write_str_file(tmpl, "0\n");
	assert(echo_mic_hw_read_mute(hw, &m) == 0 && m == 0);

	write_str_file(tmpl, "2\n");
	assert(echo_mic_hw_read_mute(hw, &m) == 0 && m == 1);

	echo_mic_hw_close(hw);
	unlink(tmpl);
	printf("sysfs mute fallback: OK\n");
}

/* With the action button there need not be a wake or a bearing. After
 * adapting to coherent room noise, preserve low-band speech at the array. */
static void test_undirected_speech(uint32_t board_id, const char *name)
{
	const uint32_t n_mics = echo_mic_board_mics(board_id);
	double mics[ECHO_MIC_CLEAN_BLOCK * ECHO_MIC_RAW_MAX_MICS], ref[ECHO_MIC_CLEAN_BLOCK] = { 0 };
	int16_t out_s16[ECHO_MIC_CLEAN_BLOCK];
	echo_mic_fl_out_t meta;
	echo_mic_fl_ctrl_t ctrl;
	uint32_t rng = 0x2468aceu;
	double in = 0.0, out = 0.0, lp = 0.0, bp = 0.0, room = 0.0;

	assert(echo_mic_fl_init(board_id) == 0);
	memset(&ctrl, 0, sizeof(ctrl));
	ctrl.mic_gain_db = 20;
	for (int blk = 0; blk < 400; blk++) {
		/* 5 s of room and capsule noise, then 200 ms syllables with pauses. The low room
		 * noise is common to all mics, which is what made the old beam cancel speech. */
		int talk = blk >= 250 && blk % 20 < 10;
		for (uint32_t i = 0; i < ECHO_MIC_CLEAN_BLOCK; i++) {
			double v[6];
			for (int k = 0; k < 6; k++) {
				rng = rng * 1664525u + 1013904223u;
				v[k] = (double)(int32_t)rng / 2147483648.0;
			}
			lp += 0.30 * (v[4] - lp);       /* below about 900 Hz */
			bp += 0.08 * (lp - bp);         /* minus rumble below 200 Hz */
			room += 0.30 * (v[5] - room);
			double s = talk ? 0.02 * (lp - bp) : 0.0;
			for (uint32_t m = 0; m < n_mics; m++)
				mics[i * n_mics + m] = s + 3e-4 * room + 2e-5 * v[m];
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
	printf("Undirected speech (%s): %.2f dB\n", name, kept);
	assert(kept > -3.0 && kept < 3.0);
	echo_mic_fl_deinit();
}

/* Strong speaker-to-mic coupling (> 1x gain) and sudden echo-path polarity reversal
 * on crown: must converge without P_cov saturation, bypass excess energy while frozen,
 * and relearn cleanly when adapting. */
static void test_crown_high_coupling_and_path_change(void)
{
	const uint32_t M = 4u;
	double mics[ECHO_MIC_CLEAN_BLOCK * 4], ref[ECHO_MIC_CLEAN_BLOCK];
	int16_t out_s16[ECHO_MIC_CLEAN_BLOCK];
	echo_mic_fl_out_t meta;
	echo_mic_fl_ctrl_t ctrl;
	double hist[2048] = { 0 };
	uint32_t hpos = 0, rng = 0x13579bdfu;

	assert(echo_mic_fl_init(ECHO_MIC_BOARD_CROWN) == 0);
	memset(&ctrl, 0, sizeof(ctrl));
	ctrl.aec_adapt = 1;
	ctrl.mic_gain_db = 20;

	/* Phase 1: converge on strong 1.8x direct + 0.35x reflected coupling. */
	double mic_sq = 0.0, res_sq = 0.0;
	for (int blk = 0; blk < 120; blk++) {
		for (uint32_t i = 0; i < ECHO_MIC_CLEAN_BLOCK; i++) {
			rng = rng * 1664525u + 1013904223u;
			double r = 0.12 * ((double)(int32_t)rng / 2147483648.0);
			ref[i] = r;
			hist[hpos] = r;
			for (uint32_t m = 0; m < M; m++) {
				double d1 = hist[(hpos + 2048u - (72u + m)) & 2047u];
				double d2 = hist[(hpos + 2048u - (410u + m)) & 2047u];
				mics[i * M + m] = 1.8 * d1 + 0.35 * d2;
			}
			hpos = (hpos + 1u) & 2047u;
		}
		echo_mic_fl_process(mics, ref, 1, &ctrl, out_s16, &meta);
		if (blk >= 80) {
			for (uint32_t i = 0; i < ECHO_MIC_CLEAN_BLOCK; i++) {
				double m0 = mics[i * M];
				double o = (double)out_s16[i] / 32767.0;
				mic_sq += m0 * m0;
				res_sq += o * o;
			}
		}
	}
	double erle_hi = 10.0 * log10((mic_sq + 1e-12) / (res_sq + 1e-12));

	/* Phase 2: frozen polarity reversal must bypass excess energy without wiping the path. */
	ctrl.aec_adapt = 0;
	double rev_in = 0.0, rev_out = 0.0;
	for (int blk = 0; blk < 6; blk++) {
		for (uint32_t i = 0; i < ECHO_MIC_CLEAN_BLOCK; i++) {
			rng = rng * 1664525u + 1013904223u;
			double r = 0.12 * ((double)(int32_t)rng / 2147483648.0);
			ref[i] = r;
			hist[hpos] = r;
			for (uint32_t m = 0; m < M; m++) {
				double d1 = hist[(hpos + 2048u - (72u + m)) & 2047u];
				double d2 = hist[(hpos + 2048u - (410u + m)) & 2047u];
				mics[i * M + m] = -(1.8 * d1 + 0.35 * d2);
			}
			hpos = (hpos + 1u) & 2047u;
		}
		echo_mic_fl_process(mics, ref, 1, &ctrl, out_s16, &meta);
		for (uint32_t i = 0; i < ECHO_MIC_CLEAN_BLOCK; i++) {
			double m0 = mics[i * M];
			double o = (double)out_s16[i] / 32767.0;
			rev_in += m0 * m0;
			rev_out += o * o;
		}
	}
	/* Bypass keeps output bounded near input power rather than 4x (+6 dB) echo doubling. */
	assert(rev_out < 1.5 * rev_in);

	/* Return to original polarity while still frozen: learned path must still cancel strongly. */
	double ret_in = 0.0, ret_out = 0.0;
	for (int blk = 0; blk < 10; blk++) {
		for (uint32_t i = 0; i < ECHO_MIC_CLEAN_BLOCK; i++) {
			rng = rng * 1664525u + 1013904223u;
			double r = 0.12 * ((double)(int32_t)rng / 2147483648.0);
			ref[i] = r;
			hist[hpos] = r;
			for (uint32_t m = 0; m < M; m++) {
				double d1 = hist[(hpos + 2048u - (72u + m)) & 2047u];
				double d2 = hist[(hpos + 2048u - (410u + m)) & 2047u];
				mics[i * M + m] = 1.8 * d1 + 0.35 * d2;
			}
			hpos = (hpos + 1u) & 2047u;
		}
		echo_mic_fl_process(mics, ref, 1, &ctrl, out_s16, &meta);
		if (blk >= 2) {
			for (uint32_t i = 0; i < ECHO_MIC_CLEAN_BLOCK; i++) {
				double m0 = mics[i * M];
				double o = (double)out_s16[i] / 32767.0;
				ret_in += m0 * m0;
				ret_out += o * o;
			}
		}
	}
	double erle_kept = 10.0 * log10((ret_in + 1e-12) / (ret_out + 1e-12));

	/* Phase 3: sustained reversed polarity while adapting must reset and re-converge. */
	ctrl.aec_adapt = 1;
	double re_in = 0.0, re_out = 0.0;
	for (int blk = 0; blk < 100; blk++) {
		for (uint32_t i = 0; i < ECHO_MIC_CLEAN_BLOCK; i++) {
			rng = rng * 1664525u + 1013904223u;
			double r = 0.12 * ((double)(int32_t)rng / 2147483648.0);
			ref[i] = r;
			hist[hpos] = r;
			for (uint32_t m = 0; m < M; m++) {
				double d1 = hist[(hpos + 2048u - (72u + m)) & 2047u];
				double d2 = hist[(hpos + 2048u - (410u + m)) & 2047u];
				mics[i * M + m] = -(1.8 * d1 + 0.35 * d2);
			}
			hpos = (hpos + 1u) & 2047u;
		}
		echo_mic_fl_process(mics, ref, 1, &ctrl, out_s16, &meta);
		if (blk >= 60) {
			for (uint32_t i = 0; i < ECHO_MIC_CLEAN_BLOCK; i++) {
				double m0 = mics[i * M];
				double o = (double)out_s16[i] / 32767.0;
				re_in += m0 * m0;
				re_out += o * o;
			}
		}
	}
	double erle_re = 10.0 * log10((re_in + 1e-12) / (re_out + 1e-12));
	printf("High-coupling & path change (crown): initial=%.2f dB, frozen-kept=%.2f dB, relearn=%.2f dB\n",
	       erle_hi, erle_kept, erle_re);
	assert(erle_hi > 25.0);
	assert(erle_kept > 25.0);
	assert(erle_re > 25.0);
	echo_mic_fl_deinit();
}

int main(void)
{
	test_mute_sysfs();
	test_decimator();
	test_flushlock_aec_and_model_err(ECHO_MIC_BOARD_CANNOLI, "cannoli", 0);
	test_flushlock_aec_and_model_err(ECHO_MIC_BOARD_CHURRO, "churro", 0);
	test_flushlock_aec_and_model_err(ECHO_MIC_BOARD_CROWN, "crown", 0);
	test_flushlock_aec_and_model_err(ECHO_MIC_BOARD_CANNOLI, "cannoli with reflections", 1);
	test_flushlock_aec_and_model_err(ECHO_MIC_BOARD_CHURRO, "churro with reflections", 1);
	test_flushlock_aec_and_model_err(ECHO_MIC_BOARD_CROWN, "crown with reflections", 1);
	test_undirected_speech(ECHO_MIC_BOARD_CANNOLI, "cannoli");
	test_undirected_speech(ECHO_MIC_BOARD_CROWN, "crown");
	test_crown_high_coupling_and_path_change();
	printf("test_echo_mic_dsp: ALL PASSED\n");
	return 0;
}
