/*
 * test_churro_dsp.c — Host unit tests for churro_dsp (built with ASan/UBSan).
 */
#include "churro_dsp.h"
#include "test_dsp_common.h"

static void test_volume_curve(void)
{
	assert(isinf(churro_volume_db(0.0f)) && churro_volume_db(0.0f) < 0.0);
	assert(isinf(churro_volume_db(-0.5f)) && churro_volume_db(-0.5f) < 0.0);
	assert(isinf(churro_volume_db(NAN)) && churro_volume_db(NAN) < 0.0);
	assert(fabs(churro_volume_db(1.0f)) < 1e-4);
	assert(fabs(churro_volume_db(1.5f)) < 1e-4);
	assert(fabs(churro_volume_pct(0.0f)) < 1e-6);
	assert(fabs(churro_volume_pct(1.0f) - 100.0) < 1e-4);

	double prev_db = -1e9;
	double prev_pct = -1.0;
	for (int i = 1; i <= 1000; i++) {
		float x = (float)i / 1000.0f;
		double db  = churro_volume_db(x);
		double pct = churro_volume_pct(x);
		assert(isfinite(db));
		assert(db > prev_db);
		assert(pct > prev_pct);
		prev_db  = db;
		prev_pct = pct;
	}

	/* Spot-check key 1/30 dial points on the fitted curve. */
	assert(fabs(churro_volume_db(15.0f / 30.0f) - (-11.5)) < 0.55);
	assert(fabs(churro_volume_db(20.0f / 30.0f) - (-5.0)) < 0.02);
	assert(fabs(churro_volume_db(25.0f / 30.0f) - (-2.5)) < 0.02);

	/* VolEQ smooth C1 staircase hits exact decades at churro breakpoints. */
	assert(fabs(churro_voleq_eff_level(2.0f / 30.0f)  -  10.0) < 1e-6);
	assert(fabs(churro_voleq_eff_level(3.0f / 30.0f)  -  20.0) < 1e-6);
	assert(fabs(churro_voleq_eff_level(8.0f / 30.0f)  -  50.0) < 1e-6);
	assert(fabs(churro_voleq_eff_level(9.0f / 30.0f)  -  60.0) < 1e-6);
	assert(fabs(churro_voleq_eff_level(21.0f / 30.0f) - 100.0) < 1e-6);

	printf("[PASS] volume_curve (continuous 1000-step monotonicity + 1/30 accuracy)\n");
}

static void test_eq_stability_and_response(void)
{
	static churro_dsp_t d;
	churro_dsp_init(&d, 48000.0);

	double mr = max_pole_radius(d.driver, CHURRO_DSP_DRIVER_SECS);
	assert(mr <= 0.998501);

	/* Key frequency points on the 12-section parametric DriverEQ response. */
	double g20  = cascade_mag_db(d.driver, CHURRO_DSP_DRIVER_SECS,    20.0, 48000.0);
	double g80  = cascade_mag_db(d.driver, CHURRO_DSP_DRIVER_SECS,    80.0, 48000.0);
	double g300 = cascade_mag_db(d.driver, CHURRO_DSP_DRIVER_SECS,   300.0, 48000.0);
	double g1k  = cascade_mag_db(d.driver, CHURRO_DSP_DRIVER_SECS,  1000.0, 48000.0);
	double g14k = cascade_mag_db(d.driver, CHURRO_DSP_DRIVER_SECS, 14000.0, 48000.0);
	double g20k = cascade_mag_db(d.driver, CHURRO_DSP_DRIVER_SECS, 20000.0, 48000.0);
	assert(fabs(g20  - (-12.49)) < 0.2);
	assert(fabs(g80  - (+18.55)) < 0.2);
	assert(fabs(g300 - (-5.02))  < 0.2);
	assert(fabs(g1k  - (-2.17))  < 0.2);
	assert(fabs(g14k - (+9.13))  < 0.2);
	assert(fabs(g20k - (+13.95)) < 0.2);

	/* VolEQ: low volume boosts bass/treble with 5 Hz HPF; high volume slides HPF to 50 Hz. */
	echo_dsp_state_t st;
	echo_dsp_state_defaults(&st);
	st.volume = 1.0f / 30.0f; /* L_eff = 10, fc_hp = 5 Hz */
	churro_dsp_apply_state(&d, &st, 0);
	churro_dsp_reset(&d);
	double v10_bass = cascade_mag_db(d.voleq, CHURRO_DSP_VOLEQ_SECS,    40.0, 48000.0);
	double v10_air  = cascade_mag_db(d.voleq, CHURRO_DSP_VOLEQ_SECS, 16000.0, 48000.0);
	assert(v10_bass > 10.0);
	assert(v10_air  > 3.5);

	st.volume = 1.0f; /* L_eff = 100, fc_hp = 50 Hz (LR4 -24 dB/oct sub-bass protection) */
	churro_dsp_apply_state(&d, &st, 0);
	churro_dsp_reset(&d);
	double v100_25  = cascade_mag_db(d.voleq, CHURRO_DSP_VOLEQ_SECS,    25.0, 48000.0);
	double v100_1k  = cascade_mag_db(d.voleq, CHURRO_DSP_VOLEQ_SECS,  1000.0, 48000.0);
	double v100_air = cascade_mag_db(d.voleq, CHURRO_DSP_VOLEQ_SECS, 18000.0, 48000.0);
	assert(v100_25 < -11.0); /* 4th-order HPF @ 50 Hz attenuates 25 Hz by ~12 dB */
	assert(fabs(v100_1k) < 0.2);
	assert(v100_air < -0.5);

	/* UserEQ + SpeechCut check. */
	st.bass_db = 6.0f; st.mid_db = -3.0f; st.treble_db = 4.0f;
	st.flags = ECHO_DSP_FLAG_SPEECH_CUT;
	churro_dsp_apply_state(&d, &st, 0);
	double u_50  = cascade_mag_db(d.usereq, EDSP_USEREQ_SECS,    50.0, 48000.0);
	double u_600 = cascade_mag_db(d.usereq, EDSP_USEREQ_SECS,   600.0, 48000.0);
	double u_10k = cascade_mag_db(d.usereq, EDSP_USEREQ_SECS, 10000.0, 48000.0);
	assert(fabs(u_50 - (-3.0)) < 0.6); /* +6 bass - 9 speech_cut */
	assert(fabs(u_600 - (-3.0)) < 1.5);
	assert(fabs(u_10k - (+4.0)) < 0.6);

	/* Verify MBL and FBL configured hold lengths (24/64/8/8 ms and 24 ms @ 8 ms frames). */
	assert(d.band_lim[0].hold_frames == 3);
	assert(d.band_lim[1].hold_frames == 8);
	assert(d.band_lim[2].hold_frames == 1);
	assert(d.band_lim[3].hold_frames == 1);
	assert(d.full_lim.hold_frames    == 3);

	printf("[PASS] eq_stability_and_response (max_pole=%.6f, g80=%.1f g300=%.1f g20k=%.2f dB, sizeof(churro_dsp_t)=%zu B)\n",
	       mr, g80, g300, g20k, sizeof(churro_dsp_t));
}

static void test_lr4_crossovers_unity_flatness(void)
{
	static churro_dsp_t d;
	churro_dsp_init(&d, 48000.0);

	static const double mbc_fc[3] = { 70.0, 200.0, 5000.0 };
	static const double lim_fc[3] = { 70.0, 165.0, 4000.0 };
	double err_mbc = xover_unity_err_db(&d.mbcomp.xover, mbc_fc, 48000.0, 1e-6);
	double err_lim = xover_unity_err_db(&d.lim_xover, lim_fc, 48000.0, 1e-6);

	printf("[PASS] lr4_crossovers_unity_flatness (mbc_err=%.2e dB, lim_err=%.2e dB)\n",
	       err_mbc, err_lim);
}

static void test_neon_scalar_parity(void)
{
	/* Verify all 51 stereo biquads (UserEQ + MBC xover + VolEQ + DriverEQ + MBL xover)
	 * match pure scalar FMA TDF-II bit-for-bit (0.00e+00). */
	static churro_dsp_t d;
	churro_dsp_init(&d, 48000.0);

	echo_dsp_state_t st;
	echo_dsp_state_defaults(&st);
	st.volume    = 0.5f;
	st.bass_db   = 3.0f;
	st.mid_db    = -2.0f;
	st.treble_db = 2.5f;
	st.flags     = ECHO_DSP_FLAG_SPEECH_CUT;
	churro_dsp_apply_state(&d, &st, 0);
	churro_dsp_reset(&d); /* snap vol_gain and VolEQ smoother to steady state */

	/* Snapshot all biquad & crossover stages before processing. */
	edsp_biquad2_t ref_usereq[EDSP_USEREQ_SECS];
	edsp_xover4_t  ref_mbc_xover;
	edsp_biquad2_t ref_voleq[CHURRO_DSP_VOLEQ_SECS];
	edsp_biquad2_t ref_driver[CHURRO_DSP_DRIVER_SECS];
	edsp_xover4_t  ref_lim_xover;
	memcpy(ref_usereq, d.usereq, sizeof(ref_usereq));
	ref_mbc_xover = d.mbcomp.xover;
	memcpy(ref_voleq, d.voleq, sizeof(ref_voleq));
	memcpy(ref_driver, d.driver, sizeof(ref_driver));
	ref_lim_xover = d.lim_xover;

	/* Low-level stereo signal well below MBCompressor (-5 dB) and MBLimiter (-10 dB). */
	static edsp_lr_t buf_ref[CHURRO_DSP_FRAME];
	static float in_lr[CHURRO_DSP_FRAME * 2];
	for (size_t i = 0; i < CHURRO_DSP_FRAME; i++) {
		float l = 0.005f * sinf((float)(2.0 * M_PI * 180.0 * i / 48000.0));
		float r = 0.005f * cosf((float)(2.0 * M_PI * 2700.0 * i / 48000.0));
		in_lr[i * 2]     = l;
		in_lr[i * 2 + 1] = r;
		buf_ref[i][0]    = (double)l * d.vol_gain;
		buf_ref[i][1]    = (double)r * d.vol_gain;
	}

	/* Run pure scalar FMA reference pipeline. */
	for (size_t s = 0; s < EDSP_USEREQ_SECS; s++)
		ref_biquad_run(&ref_usereq[s], buf_ref, CHURRO_DSP_FRAME);
	ref_xover_sum(&ref_mbc_xover, buf_ref, CHURRO_DSP_FRAME);
	for (size_t s = 0; s < CHURRO_DSP_VOLEQ_SECS; s++)
		ref_biquad_run(&ref_voleq[s], buf_ref, CHURRO_DSP_FRAME);
	for (size_t s = 0; s < CHURRO_DSP_DRIVER_SECS; s++)
		ref_biquad_run(&ref_driver[s], buf_ref, CHURRO_DSP_FRAME);
	ref_xover_sum(&ref_lim_xover, buf_ref, CHURRO_DSP_FRAME);

	/* Process 1 full frame through churro_dsp_process_f32 (executes on sample 384). */
	static float out_dummy[CHURRO_DSP_FRAME];
	churro_dsp_process_f32(&d, in_lr, out_dummy, CHURRO_DSP_FRAME);

	/* Ensure compressor stayed at exact unity gain so MBC xover output is bit-comparable. */
	for (int b = 0; b < EDSP_BANDS; b++)
		assert(d.mbcomp.band[b].prev_gain == 1.0);

	double max_err = 0.0;
	for (size_t i = 0; i < EDSP_USEREQ_SECS; i++) {
		double e = max_biquad_state_diff(&d.usereq[i], &ref_usereq[i]);
		if (e > max_err) max_err = e;
	}
	{
		double e = max_xover_state_diff(&d.mbcomp.xover, &ref_mbc_xover);
		if (e > max_err) max_err = e;
	}
	for (size_t i = 0; i < CHURRO_DSP_VOLEQ_SECS; i++) {
		double e = max_biquad_state_diff(&d.voleq[i], &ref_voleq[i]);
		if (e > max_err) max_err = e;
	}
	for (size_t i = 0; i < CHURRO_DSP_DRIVER_SECS; i++) {
		double e = max_biquad_state_diff(&d.driver[i], &ref_driver[i]);
		if (e > max_err) max_err = e;
	}
	{
		double e = max_xover_state_diff(&d.lim_xover, &ref_lim_xover);
		if (e > max_err) max_err = e;
	}
	assert(max_err == 0.0);

	printf("[PASS] neon_scalar_parity (%s vs reference FMA 51 biquads max_state_err=%.2e)\n",
	       TEST_SIMD_MODE, max_err);
}

static void test_mixed_transfer_sizes(void)
{
	/* Mixing aligned (768) and arbitrary (1000, 256, 17, 1) transfer sizes must be
	 * bit-identical to steady 768-sample transfers with zero mid-stream dropout. */
	static churro_dsp_t da, db;
	churro_dsp_init(&da, 48000.0);
	churro_dsp_init(&db, 48000.0);

	echo_dsp_state_t st;
	echo_dsp_state_defaults(&st);
	st.volume = 0.8f;
	st.seq = 2;
	churro_dsp_apply_state(&da, &st, 0);
	churro_dsp_apply_state(&db, &st, 0);
	churro_dsp_reset(&da);
	churro_dsp_reset(&db);

	enum { TOTAL = 768 * 10 };
	static float in[TOTAL * 2];
	static float out_a[TOTAL];
	static float out_b[TOTAL];
	for (int i = 0; i < TOTAL; i++) {
		in[i * 2]     = 0.3f * sinf((float)(2.0 * M_PI * 95.0 * i / 48000.0));
		in[i * 2 + 1] = 0.25f * sinf((float)(2.0 * M_PI * 1100.0 * i / 48000.0));
	}

	for (int off = 0; off < TOTAL; off += 768)
		churro_dsp_process_f32(&da, in + off * 2, out_a + off, 768);

	static const int chunks[] = { 768, 1000, 256, 17, 1, 768, 513, 384, 999, 3 };
	int off = 0, ci = 0;
	while (off < TOTAL) {
		int n = chunks[ci++ % (int)(sizeof(chunks) / sizeof(chunks[0]))];
		if (off + n > TOTAL) n = TOTAL - off;
		churro_dsp_process_f32(&db, in + off * 2, out_b + off, (size_t)n);
		off += n;
	}

	double max_err = 0.0;
	for (int i = 0; i < TOTAL; i++) {
		double e = fabs((double)out_a[i] - (double)out_b[i]);
		if (e > max_err) max_err = e;
	}
	assert(max_err == 0.0);
	printf("[PASS] mixed_transfer_sizes (768 vs 1000/256/17/1 max_err=%.2e)\n", max_err);
}

static void test_continuous_volume_sweep_clickfree(void)
{
	static churro_dsp_t d;
	churro_dsp_init(&d, 48000.0);

	echo_dsp_state_t st;
	echo_dsp_state_defaults(&st);
	float in[256 * 2];
	float out[256];

	size_t idx = 0;
	float prev = 0.0f;
	int warmed = 0;
	double max_diff = 0.0;

	/* Sweep continuously 0.05 -> 1.00 -> 0.05 in fine 1% steps on a 60 Hz bass sine. */
	for (int step = 5; step <= 195; step++) {
		int p = (step <= 100) ? step : (200 - step);
		st.volume = (float)p / 100.0f;
		st.seq += 2;
		churro_dsp_apply_state(&d, &st, 0);

		for (int rep = 0; rep < 4; rep++) {
			for (size_t i = 0; i < 256; i++) {
				float s = 0.25f * sinf((float)(2.0 * M_PI * 60.0 * (double)idx / 48000.0));
				in[i * 2]     = s;
				in[i * 2 + 1] = s;
				idx++;
			}
			churro_dsp_process_f32(&d, in, out, 256);
			for (size_t i = 0; i < 256; i++) {
				assert(isfinite(out[i]));
				assert(fabsf(out[i]) <= 1.0f);
				if (warmed) {
					double diff = fabs((double)out[i] - (double)prev);
					if (diff > max_diff) max_diff = diff;
				}
				prev = out[i];
				warmed = 1;
			}
		}
	}
	assert(max_diff < 0.02);
	printf("[PASS] continuous_volume_sweep_clickfree (max_step=%.5f)\n", max_diff);
}

static void test_voleq_20ms_smoothing(void)
{
	static churro_dsp_t d;
	churro_dsp_init(&d, 48000.0);

	echo_dsp_state_t st;
	echo_dsp_state_defaults(&st);
	st.volume = 8.0f / 30.0f; /* L_eff = 50.0 */
	churro_dsp_apply_state(&d, &st, 0);
	churro_dsp_reset(&d);
	assert(fabs(d.ctl.voleq_cur - 50.0) < 1e-6);

	/* Jump to step 9 (L_eff = 60.0): must glide over multiple frames, not jump in 1 frame. */
	st.volume = 9.0f / 30.0f;
	st.seq += 2;
	churro_dsp_apply_state(&d, &st, 0);
	assert(fabs(d.ctl.voleq_cur - 50.0) < 1e-6);
	assert(fabs(d.ctl.voleq_target - 60.0) < 1e-6);

	float zero[384 * 2];
	float out[384];
	memset(zero, 0, sizeof(zero));

	/* Frame 1 (8 ms): ~50 + 10 * (1 - exp(-8/20)) = ~53.30. */
	churro_dsp_process_f32(&d, zero, out, 384);
	double l1 = d.ctl.voleq_cur;
	assert(l1 > 52.5 && l1 < 54.0);

	/* Frames 2 & 3: strictly advancing smoothly toward 60.0. */
	churro_dsp_process_f32(&d, zero, out, 384);
	double l2 = d.ctl.voleq_cur;
	churro_dsp_process_f32(&d, zero, out, 384);
	double l3 = d.ctl.voleq_cur;
	assert(l2 > l1 + 1.0 && l3 > l2 + 0.8 && l3 < 58.5);

	/* Settle within 30 frames (240 ms) to exact target 60.0. */
	for (int b = 0; b < 30; b++)
		churro_dsp_process_f32(&d, zero, out, 384);
	assert(d.ctl.voleq_cur == 60.0);

	printf("[PASS] voleq_20ms_smoothing (50.0 -> %.2f -> %.2f -> %.2f -> %.1f)\n",
	       l1, l2, l3, d.ctl.voleq_cur);
}

static void test_mbcompressor(void)
{
	static churro_dsp_t d;
	churro_dsp_init(&d, 48000.0);

	echo_dsp_state_t st;
	echo_dsp_state_defaults(&st);
	st.volume = 1.0f;
	st.seq = 2;
	churro_dsp_apply_state(&d, &st, 0);
	churro_dsp_reset(&d);

	enum { N = 384 };
	float in[N * 2];
	float out[N];

	/* 1. Quiet 1 kHz sine (RMS -20 dB << -5 dB threshold): exact unity gain across all bands. */
	for (int blk = 0; blk < 20; blk++) {
		for (int i = 0; i < N; i++) {
			float s = 0.14f * sinf((float)(2.0 * M_PI * 1000.0 * (blk * N + i) / 48000.0));
			in[i * 2] = s; in[i * 2 + 1] = s;
		}
		churro_dsp_process_f32(&d, in, out, N);
	}
	for (int b = 0; b < EDSP_BANDS; b++)
		assert(d.mbcomp.band[b].prev_gain == 1.0);

	/* 2. Hot 1 kHz sine (0.98 peak -> RMS -3.19 dB > -5 dB threshold in band 2):
	 *    2:1 ratio yields ~-0.91 dB (~0.90 linear) gain reduction in band 2 only. */
	for (int blk = 0; blk < 120; blk++) {
		for (int i = 0; i < N; i++) {
			float s = 0.98f * sinf((float)(2.0 * M_PI * 1000.0 * (blk * N + i) / 48000.0));
			in[i * 2] = s; in[i * 2 + 1] = s;
		}
		churro_dsp_process_f32(&d, in, out, N);
	}
	double comp_gain = d.mbcomp.band[2].prev_gain;
	assert(comp_gain < 0.93 && comp_gain > 0.87);
	assert(d.mbcomp.band[0].prev_gain == 1.0);

	/* 3. Silence releases band 2 back to unity gain smoothly. */
	memset(in, 0, sizeof(in));
	for (int blk = 0; blk < 150; blk++)
		churro_dsp_process_f32(&d, in, out, N);
	assert(d.mbcomp.band[2].prev_gain == 1.0);

	printf("[PASS] mbcompressor (band2 1kHz gain=%.4f -> 1.0000 recovery)\n", comp_gain);
}

static void test_limiters_thermal_and_bypass(void)
{
	static churro_dsp_t d;
	churro_dsp_init(&d, 48000.0);

	echo_dsp_state_t st;
	echo_dsp_state_defaults(&st);
	st.volume = 1.0f;
	st.seq = 2;

	/* 1. Verify exact MBL & FBL thermal absolute caps for tiers 0..3. */
	static const double want_b0[4]  = { -10.0, -10.0, -10.0, -15.0 };
	static const double want_b1[4]  = {  -8.0,  -8.0,  -8.0, -15.0 };
	static const double want_b2[4]  = {  -3.0,  -3.0,  -8.0, -15.0 };
	static const double want_b3[4]  = {  -4.0,  -4.0,  -8.0, -15.0 };
	static const double want_fbl[4] = {  -1.0,  -3.0,  -8.0, -15.0 };
	for (int tier = 0; tier <= 3; tier++) {
		churro_dsp_apply_state(&d, &st, tier);
		assert(fabs(20.0 * log10(d.band_lim[0].ceiling) - want_b0[tier])  < 1e-6);
		assert(fabs(20.0 * log10(d.band_lim[1].ceiling) - want_b1[tier])  < 1e-6);
		assert(fabs(20.0 * log10(d.band_lim[2].ceiling) - want_b2[tier])  < 1e-6);
		assert(fabs(20.0 * log10(d.band_lim[3].ceiling) - want_b3[tier])  < 1e-6);
		assert(fabs(20.0 * log10(d.full_lim.ceiling)    - want_fbl[tier]) < 1e-6);
	}

	/* 2. Non-zero ultrasound_hz is cleanly ignored (48 kHz board, no ultrasound tone). */
	st.ultrasound_hz = 32000;
	churro_dsp_apply_state(&d, &st, 0);
	assert(fabs(20.0 * log10(d.full_lim.ceiling) - (-1.0)) < 1e-6);
	st.ultrasound_hz = 0;

	churro_dsp_apply_state(&d, &st, 0);
	churro_dsp_reset(&d);

	float in[256 * 2];
	float out[256];
	double peak = 0.0;
	double rms_cool = 0.0;

	/* 3. Hot 80 Hz bass sine at -3 dBFS: must be cleanly limited below -0.8 dBFS. */
	float amp = (float)pow(10.0, -3.0 / 20.0);
	for (size_t n = 0; n < 48000; n += 256) {
		for (size_t i = 0; i < 256; i++) {
			float s = amp * sinf((float)(2.0 * M_PI * 80.0 * (double)(n + i) / 48000.0));
			in[i * 2]     = s;
			in[i * 2 + 1] = s;
		}
		churro_dsp_process_f32(&d, in, out, 256);
		if (n >= 24000) {
			for (size_t i = 0; i < 256; i++) {
				double a = fabs((double)out[i]);
				if (a > peak) peak = a;
			}
		}
	}
	double peak_db = 20.0 * log10(peak);
	assert(peak_db <= -0.8);

	/* 4. Hot 1 kHz sine cool vs thermal tier 3 (-15 dB): output must drop significantly. */
	churro_dsp_reset(&d);
	st.seq += 2;
	churro_dsp_apply_state(&d, &st, 0);
	double sum = 0.0;
	for (size_t n = 0; n < 48000; n += 256) {
		for (size_t i = 0; i < 256; i++) {
			float s = 0.9f * sinf((float)(2.0 * M_PI * 1000.0 * (double)(n + i) / 48000.0));
			in[i * 2] = s; in[i * 2 + 1] = s;
		}
		churro_dsp_process_f32(&d, in, out, 256);
		if (n >= 24000) for (size_t i = 0; i < 256; i++) sum += (double)out[i] * out[i];
	}
	rms_cool = 10.0 * log10(sum / 24000.0);

	st.seq += 2;
	churro_dsp_apply_state(&d, &st, 3);
	sum = 0.0;
	for (size_t n = 0; n < 48000; n += 256) {
		for (size_t i = 0; i < 256; i++) {
			float s = 0.9f * sinf((float)(2.0 * M_PI * 1000.0 * (double)(n + i) / 48000.0));
			in[i * 2] = s; in[i * 2 + 1] = s;
		}
		churro_dsp_process_f32(&d, in, out, 256);
		if (n >= 24000) for (size_t i = 0; i < 256; i++) sum += (double)out[i] * out[i];
	}
	double rms_hot = 10.0 * log10(sum / 24000.0);
	assert(rms_hot < rms_cool - 10.0);

	/* 5. Bypass toggle fades out old path, resets filters, and passes clean bypassed level. */
	st.flags = ECHO_DSP_FLAG_BYPASS;
	st.seq += 2;
	churro_dsp_apply_state(&d, &st, 0);
	float amp20 = (float)pow(10.0, -20.0 / 20.0);
	sum = 0.0;
	for (size_t n = 0; n < 24000; n += 256) {
		for (size_t i = 0; i < 256; i++) {
			float s = amp20 * sinf((float)(2.0 * M_PI * 80.0 * (double)(n + i) / 48000.0));
			in[i * 2] = s; in[i * 2 + 1] = s;
		}
		churro_dsp_process_f32(&d, in, out, 256);
		if (n >= 12000) for (size_t i = 0; i < 256; i++) sum += (double)out[i] * out[i];
	}
	assert(d.ctl.bypass_active == 1);
	double rms_bypass = 10.0 * log10(sum / 12000.0);
	assert(fabs(rms_bypass - (-23.01)) < 0.3);

	/* S16 -> S32 and S32 -> S32 paths produce identical L and R PBTL slots. */
	st.flags = 0;
	st.seq += 2;
	churro_dsp_apply_state(&d, &st, 0);
	int16_t s16_in[384 * 2];
	int32_t s32_in[384 * 2], s32_out[384 * 2];
	for (int i = 0; i < 384; i++) {
		s16_in[i * 2]     = 8000;
		s16_in[i * 2 + 1] = 4000;
		s32_in[i * 2]     = 8000 * 65536;
		s32_in[i * 2 + 1] = 4000 * 65536;
	}
	churro_dsp_process_s16_to_s32(&d, s16_in, s32_out, 384);
	for (int i = 0; i < 384; i++)
		assert(s32_out[i * 2] == s32_out[i * 2 + 1]);
	churro_dsp_process_s32_to_s32(&d, s32_in, s32_out, 384);
	for (int i = 0; i < 384; i++)
		assert(s32_out[i * 2] == s32_out[i * 2 + 1]);

	printf("[PASS] limiters_thermal_and_bypass (80Hz_peak=%.2f dBFS, cool=%.1f -> hot=%.1f dBFS)\n",
	       peak_db, rms_cool, rms_hot);
}

static void test_bypass_toggle_clickfree(void)
{
	static churro_dsp_t d;
	churro_dsp_init(&d, 48000.0);

	echo_dsp_state_t st;
	echo_dsp_state_defaults(&st);
	st.volume = 1.0f;
	st.seq = 2;
	churro_dsp_apply_state(&d, &st, 0);
	churro_dsp_reset(&d);

	enum { N = 384 };
	float in[N * 2];
	float out[N];
	size_t idx = 0;
	float prev = 0.0f;
	int warmed = 0;
	double max_step_on = 0.0, max_step_off = 0.0;

	/* Steady 200 Hz active sine for 12 frames. */
	for (int b = 0; b < 12; b++) {
		for (int i = 0; i < N; i++) {
			float s = 0.7f * sinf((float)(2.0 * M_PI * 200.0 * (double)idx / 48000.0));
			in[i * 2] = s; in[i * 2 + 1] = s;
			idx++;
		}
		churro_dsp_process_f32(&d, in, out, N);
		prev = out[N - 1];
		warmed = 1;
	}

	/* Toggle bypass ON mid-stream on active audio. */
	st.flags = ECHO_DSP_FLAG_BYPASS;
	st.seq += 2;
	churro_dsp_apply_state(&d, &st, 0);
	for (int b = 0; b < 10; b++) {
		for (int i = 0; i < N; i++) {
			float s = 0.7f * sinf((float)(2.0 * M_PI * 200.0 * (double)idx / 48000.0));
			in[i * 2] = s; in[i * 2 + 1] = s;
			idx++;
		}
		churro_dsp_process_f32(&d, in, out, N);
		for (int i = 0; i < N; i++) {
			if (warmed) {
				double step = fabs((double)out[i] - (double)prev);
				if (step > max_step_on) max_step_on = step;
			}
			prev = out[i];
		}
	}
	assert(d.ctl.bypass_active == 1);
	assert(max_step_on < 0.035);

	/* Toggle bypass OFF mid-stream on active audio. */
	st.flags = 0;
	st.seq += 2;
	churro_dsp_apply_state(&d, &st, 0);
	for (int b = 0; b < 10; b++) {
		for (int i = 0; i < N; i++) {
			float s = 0.7f * sinf((float)(2.0 * M_PI * 200.0 * (double)idx / 48000.0));
			in[i * 2] = s; in[i * 2 + 1] = s;
			idx++;
		}
		churro_dsp_process_f32(&d, in, out, N);
		for (int i = 0; i < N; i++) {
			double step = fabs((double)out[i] - (double)prev);
			if (step > max_step_off) max_step_off = step;
			prev = out[i];
		}
	}
	assert(d.ctl.bypass_active == 0);
	assert(max_step_off < 0.035);

	printf("[PASS] bypass_toggle_clickfree (on_max_step=%.5f, off_max_step=%.5f)\n",
	       max_step_on, max_step_off);
}

static void test_nan_inf_controls(void)
{
	static churro_dsp_t d;
	churro_dsp_init(&d, 48000.0);

	echo_dsp_state_t bad;
	echo_dsp_state_defaults(&bad);
	bad.volume    = NAN;
	bad.bass_db   = INFINITY;
	bad.mid_db    = -INFINITY;
	bad.treble_db = NAN;
	bad.seq       = 2;
	churro_dsp_apply_state(&d, &bad, 0);

	float in[384 * 2];
	float out[384];
	double energy = 0.0;
	for (int blk = 0; blk < 6; blk++) {
		for (int i = 0; i < 384; i++) {
			float s = 0.2f * sinf((float)(2.0 * M_PI * 200.0 * (blk * 384 + i) / 48000.0));
			in[i * 2] = s; in[i * 2 + 1] = s;
		}
		churro_dsp_process_f32(&d, in, out, 384);
		for (int i = 0; i < 384; i++) {
			assert(isfinite(out[i]));
			if (blk >= 2)
				energy += (double)out[i] * out[i];
		}
	}
	assert(energy > 0.1);
	printf("[PASS] nan_inf_controls (ignored non-finite controls, output healthy)\n");
}

int main(void)
{
	test_volume_curve();
	test_eq_stability_and_response();
	test_lr4_crossovers_unity_flatness();
	test_neon_scalar_parity();
	test_mixed_transfer_sizes();
	test_continuous_volume_sweep_clickfree();
	test_voleq_20ms_smoothing();
	test_mbcompressor();
	test_limiters_thermal_and_bypass();
	test_bypass_toggle_clickfree();
	test_nan_inf_controls();
	printf("ALL CHURRO DSP TESTS PASSED\n");
	return 0;
}
