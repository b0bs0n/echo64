/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * echo_mic_flushlock.c — Single-TU in-process FlushLock v2 wrapper for echo-micd.
 *
 * Compiles the full FlushLock v2 core (with quiet-room 1-MWW / noisy 8-9-MWW idle gate
 * and ARMv8 NEON AEC/FFT/TFLite kernels) with MAX_MICS=3 and runtime cannoli/churro
 * board geometry & leveler floor selection.
 */
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#elif defined(__linux__)
#define _GNU_SOURCE
#endif
#define _POSIX_C_SOURCE 200809L

#ifndef MAX_MICS
#define MAX_MICS 3
#endif
#ifndef ASP_DAEMON_ONLY
#define ASP_DAEMON_ONLY 1
#endif

#include "echo_mic_flushlock.h"

#include <assert.h>

#if defined(__clang__) || defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wsign-compare"
#endif

#include "flushlock/common.h"
#include "flushlock/fft.c"
#include "flushlock/linalg.c"
#include "flushlock/geometry.c"
#include "flushlock/filters.c"
#include "flushlock/aec.c"
#include "flushlock/wpe.c"
#include "flushlock/beamformer.c"
#include "flushlock/mww_frontend.c"
#include "flushlock/mww_tflite.c"
#include "flushlock/wakeword.c"
#include "flushlock/pipeline.c"
#include "flushlock/async_pipeline.c"

#if defined(__clang__) || defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

/* Static BSS state (~8.5 MB at MAX_MICS=3; zero heap allocations in steady state). */
static VoiceIsolationPipeline g_fl_pipe;
static AsyncPipelineContext   g_fl_async;

static int      g_fl_initialized = 0;
static double   g_in_mics_q[(STFT_H + ECHO_MIC_CLEAN_BLOCK) * MAX_MICS];
static double   g_in_ref_q[STFT_H + ECHO_MIC_CLEAN_BLOCK];
static int      g_in_q_len = 0;
static float    g_out_q[STFT_H * 2 + ECHO_MIC_CLEAN_BLOCK];
static int      g_out_q_len = 0;
static int      g_ref_hold_samples = 0;
static int      g_hops_since_wake = 1000000;
static bool     g_was_muted = false;
static uint32_t g_loaded_model_gen = 0;
static uint32_t g_err_model_gen = 0;
static bool     g_model_parse_err = false;

static void reset_ola_queues_locked(void)
{
	g_in_q_len = 0;
	memset(g_out_q, 0, sizeof(g_out_q));
	/* 192-sample (12 ms) prefill ensures every 320-sample exchange yields >= 320 samples. */
	g_out_q_len = STFT_H - (ECHO_MIC_CLEAN_BLOCK - STFT_H);
	hpf2_reset(&g_fl_pipe.hp_mics);
	hpf2_reset(&g_fl_pipe.hp_ref);
	hpf2_reset(&g_fl_pipe.out_hp);
	memset(g_fl_pipe.spatial.in_buf, 0, sizeof(g_fl_pipe.spatial.in_buf));
	memset(g_fl_pipe.spatial.echo_in_buf, 0, sizeof(g_fl_pipe.spatial.echo_in_buf));
	memset(g_fl_pipe.spatial.out_ola, 0, sizeof(g_fl_pipe.spatial.out_ola));
}

int echo_mic_fl_init(uint32_t board_id)
{
	if (g_fl_initialized)
		echo_mic_fl_deinit();

	ArrayGeometry geom;
	if (board_id == ECHO_MIC_BOARD_CHURRO)
		geometry_init_churro(&geom);
	else
		geometry_init_dot5(&geom);

	PipelineConfig cfg = pipeline_default_config();
	cfg.enable_output_agc = true;
	cfg.wakeword.instant_trigger = true;
	cfg.wakeword.refractory_s = 1.0;

	if (pipeline_init_inplace(&g_fl_pipe, &geom, NULL, cfg) != 0)
		return -1;
	if (async_pipeline_start(&g_fl_async, &g_fl_pipe) != 0) {
		pipeline_deinit(&g_fl_pipe);
		return -1;
	}

	g_ref_hold_samples = 0;
	g_hops_since_wake = 1000000;
	g_was_muted = false;
	g_loaded_model_gen = 0;
	g_err_model_gen = 0;
	g_model_parse_err = false;
	reset_ola_queues_locked();
	g_fl_initialized = 1;
	return 0;
}

void echo_mic_fl_deinit(void)
{
	if (!g_fl_initialized)
		return;
	async_pipeline_stop(&g_fl_async);
	pipeline_deinit(&g_fl_pipe);
	g_fl_initialized = 0;
}

void echo_mic_fl_reset_queues(void)
{
	if (!g_fl_initialized)
		return;
	reset_ola_queues_locked();
	async_pipeline_clear_triggers(&g_fl_async);
}

void echo_mic_fl_unload_model(void)
{
	if (!g_fl_initialized)
		return;
	g_loaded_model_gen = 0;
	g_model_parse_err = false;
	g_err_model_gen = 0;
	async_pipeline_set_model_error(&g_fl_async, false);
	async_pipeline_clear_triggers(&g_fl_async);
}

void echo_mic_fl_load_model(uint32_t model_gen, uint8_t *owned_buf, uint32_t len,
			    uint32_t sliding_window)
{
	if (!g_fl_initialized || model_gen == 0 || !owned_buf || len == 0) {
		free(owned_buf);
		echo_mic_fl_unload_model();
		return;
	}

	g_loaded_model_gen = model_gen;
	g_model_parse_err = false;
	g_err_model_gen = 0;

	MWWModel *nm = (MWWModel *)calloc(1, sizeof(MWWModel));
	if (!nm) {
		free(owned_buf);
		g_model_parse_err = true;
		g_err_model_gen = model_gen;
		async_pipeline_set_model_error(&g_fl_async, true);
		return;
	}
	/* Takes ownership of owned_buf; frees it on parse failure or later mww_model_free(). */
	if (mww_model_load_owned_buffer(nm, owned_buf, len) != 0) {
		free(nm);
		g_model_parse_err = true;
		g_err_model_gen = model_gen;
		async_pipeline_set_model_error(&g_fl_async, true);
		return;
	}
	int sw = (sliding_window >= 1u && sliding_window <= 32u) ? (int)sliding_window : 0;
	async_pipeline_swap_model(&g_fl_async, nm, sw);
}

void echo_mic_fl_process(const double mics_320[ECHO_MIC_CLEAN_BLOCK * ECHO_MIC_RAW_MICS],
			 const double ref_320[ECHO_MIC_CLEAN_BLOCK],
			 int ref_valid,
			 const echo_mic_fl_ctrl_t *ctrl,
			 int16_t out_s16[ECHO_MIC_CLEAN_BLOCK],
			 echo_mic_fl_out_t *out_meta)
{
	memset(out_meta, 0, sizeof(*out_meta));
	if (!g_fl_initialized) {
		memset(out_s16, 0, ECHO_MIC_CLEAN_BLOCK * sizeof(int16_t));
		return;
	}

	/* Normalize live ADC PGA gain back to the 0 dB (~-91 dBFS floor) operating point
	 * so quiet-room linear bypass (nr_wet), wake AGC, SRP, and echo gates match offline tuning. */
	int eff_db = ctrl->mic_gain_db;
	if (eff_db < 0) eff_db = 0;
	if (eff_db > 59) eff_db = 59;
	double mic_norm = pow(10.0, -(double)eff_db / 20.0);
	double inv_mic_norm = 1.0 / mic_norm;

	g_fl_pipe.aec.freeze_adapt = !ctrl->aec_adapt;
	g_fl_pipe.cfg.enable_output_agc = (ctrl->leveling != 0);

	bool want_muted = ctrl->muted != 0;
	bool wake_en = ctrl->enable_wake && !want_muted && g_loaded_model_gen > 0 && !g_model_parse_err;
	async_pipeline_set_ctrl(&g_fl_async, wake_en, ctrl->wake_threshold);

	/* Track playback reference presence (1 s holdover). */
	double ref_eff[ECHO_MIC_CLEAN_BLOCK];
	double ref_sum2 = 0.0;
	if (ref_valid) {
		memcpy(ref_eff, ref_320, sizeof(ref_eff));
		for (uint32_t i = 0; i < ECHO_MIC_CLEAN_BLOCK; i++)
			ref_sum2 += ref_eff[i] * ref_eff[i];
	} else {
		memset(ref_eff, 0, sizeof(ref_eff));
	}
	if ((ref_sum2 / (double)ECHO_MIC_CLEAN_BLOCK) > 0.25e-7) {
		g_ref_hold_samples = 16000;
	} else if (g_ref_hold_samples > 0) {
		g_ref_hold_samples -= (int)ECHO_MIC_CLEAN_BLOCK;
		if (g_ref_hold_samples < 0)
			g_ref_hold_samples = 0;
	}
	bool canceling = (g_ref_hold_samples > 0);

	/* Fast-path mute + clean OLA resume without wiping learned background covariance R_bg. */
	if (want_muted && !g_was_muted) {
		async_pipeline_clear_triggers(&g_fl_async);
	} else if (g_was_muted && !want_muted) {
		reset_ola_queues_locked();
		async_pipeline_clear_triggers(&g_fl_async);
	}
	g_was_muted = want_muted;

	bool any_wake = false;
	LockedTrigger last_trig;
	memset(&last_trig, 0, sizeof(last_trig));
	float gain_db = 0.0f;

	if (want_muted) {
		memset(out_s16, 0, ECHO_MIC_CLEAN_BLOCK * sizeof(int16_t));
	} else {
		double *dst_m = g_in_mics_q + g_in_q_len * MAX_MICS;
		for (uint32_t i = 0; i < ECHO_MIC_CLEAN_BLOCK * MAX_MICS; i++)
			dst_m[i] = mics_320[i] * mic_norm;
		memcpy(g_in_ref_q + g_in_q_len, ref_eff, ECHO_MIC_CLEAN_BLOCK * sizeof(double));
		g_in_q_len += (int)ECHO_MIC_CLEAN_BLOCK;

		bool hop_force_lock = (ctrl->force_lock != 0);
		if (hop_force_lock)
			g_hops_since_wake = 0;

		while (g_in_q_len >= STFT_H) {
			float hop_out[STFT_H];
			LockedTrigger tr;
			bool fired = async_pipeline_process_hop(&g_fl_async, g_in_mics_q, g_in_ref_q,
								hop_force_lock, hop_out, &tr);
			hop_force_lock = false;
			if (g_hops_since_wake < 1000000)
				g_hops_since_wake++;
			if (fired) {
				any_wake = true;
				last_trig = tr;
				g_hops_since_wake = 0;
			}
			if (ctrl->leveling == 0 && inv_mic_norm != 1.0) {
				for (int i = 0; i < STFT_H; i++)
					hop_out[i] = (float)((double)hop_out[i] * inv_mic_norm);
			}
			memcpy(g_out_q + g_out_q_len, hop_out, STFT_H * sizeof(float));
			g_out_q_len += STFT_H;

			g_in_q_len -= STFT_H;
			if (g_in_q_len > 0) {
				memmove(g_in_mics_q, g_in_mics_q + STFT_H * MAX_MICS,
					(size_t)(g_in_q_len * MAX_MICS) * sizeof(double));
				memmove(g_in_ref_q, g_in_ref_q + STFT_H,
					(size_t)g_in_q_len * sizeof(double));
			}
		}

		assert(g_out_q_len >= (int)ECHO_MIC_CLEAN_BLOCK);
		for (uint32_t i = 0; i < ECHO_MIC_CLEAN_BLOCK; i++) {
			double v = (double)g_out_q[i] * 32767.0;
			if (v > 32767.0) v = 32767.0;
			if (v < -32768.0) v = -32768.0;
			out_s16[i] = (int16_t)lrint(v);
		}
		g_out_q_len -= (int)ECHO_MIC_CLEAN_BLOCK;
		if (g_out_q_len > 0)
			memmove(g_out_q, g_out_q + ECHO_MIC_CLEAN_BLOCK,
				(size_t)g_out_q_len * sizeof(float));

		if (ctrl->leveling != 0) {
			double net_g = g_fl_pipe.out_agc.gain * mic_norm;
			gain_db = (float)(20.0 * log10(net_g > 1e-6 ? net_g : 1e-6));
		}
	}

	bool eff_model_err = g_model_parse_err ||
			     atomic_load_explicit(&g_fl_async.ctrl_model_error, memory_order_relaxed);
	if (eff_model_err) {
		any_wake = false;
		if (g_loaded_model_gen > 0)
			g_err_model_gen = g_loaded_model_gen;
	}

	uint32_t cf = 0;
	if (any_wake) {
		cf |= ECHO_MIC_CLN_FIRED;
		if (last_trig.winning_beam_idx < 0)
			cf |= ECHO_MIC_CLN_LOCKED_BEAM;
		if (last_trig.from_flush)
			cf |= ECHO_MIC_CLN_FLUSH;
	}
	if (g_fl_pipe.spatial.is_locked)
		cf |= ECHO_MIC_CLN_LOCKED;
	if (canceling)
		cf |= ECHO_MIC_CLN_CANCELING;
	if (want_muted)
		cf |= ECHO_MIC_CLN_CUT;
	if (eff_model_err)
		cf |= ECHO_MIC_CLN_MODEL_ERR;

	float score = 0.0f;
	if (!want_muted && !eff_model_err) {
		score = any_wake ? (float)last_trig.wake_score
				 : async_pipeline_latest_ww_score(&g_fl_async);
		if (!isfinite(score))
			score = 0.0f;
	}

	float doa = 0.0f;
	if (any_wake) {
		doa = (float)last_trig.est_azimuth_deg;
		if (isfinite(doa))
			cf |= ECHO_MIC_CLN_HAS_DOA;
		else
			doa = 0.0f;
	} else if (!want_muted && g_fl_pipe.spatial.is_locked &&
		   (g_hops_since_wake < 938 || g_fl_pipe.spatial.on_axis_hangover > 0)) {
		doa = (float)g_fl_pipe.spatial.last_doa.azimuth_deg;
		if (isfinite(doa))
			cf |= ECHO_MIC_CLN_HAS_DOA;
		else
			doa = 0.0f;
	} else if (!want_muted && g_fl_async.rt_passive_doa_valid) {
		doa = (float)g_fl_async.rt_passive_doa_deg;
		if (isfinite(doa))
			cf |= ECHO_MIC_CLN_HAS_DOA;
		else
			doa = 0.0f;
	}

	out_meta->clean_flags = cf;
	out_meta->score = score;
	out_meta->doa_deg = doa;
	out_meta->gain_db = isfinite(gain_db) ? gain_db : 0.0f;
	out_meta->model_err_gen = eff_model_err ? g_err_model_gen : 0u;
}
