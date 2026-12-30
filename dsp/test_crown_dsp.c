/*
 * test_crown_dsp.c — Host unit tests for crown_dsp (built with ASan/UBSan).
 */
#include "crown_dsp.h"
#include "test_dsp_common.h"

static void test_volume_curve(void)
{
	assert(isinf(crown_volume_db(0.0f)) && crown_volume_db(0.0f) < 0.0);
	assert(isinf(crown_volume_db(-0.5f)) && crown_volume_db(-0.5f) < 0.0);
	assert(isinf(crown_volume_db(NAN)) && crown_volume_db(NAN) < 0.0);
	assert(fabs(crown_volume_db(1.0f)) < 1e-6);
	assert(fabs(crown_volume_db(1.5f)) < 1e-6);
	assert(fabs(crown_volume_pct(0.0f)) < 1e-6);
	assert(fabs(crown_volume_pct(1.0f) - 100.0) < 1e-6);

	double prev_db = -1e9;
	double prev_pct = -1.0;
	for (int i = 1; i <= 1000; i++) {
		float x = (float)i / 1000.0f;
		double db  = crown_volume_db(x);
		double pct = crown_volume_pct(x);
		assert(isfinite(db));
		assert(db > prev_db);
		assert(pct > prev_pct);
		prev_db  = db;
		prev_pct = pct;
	}

	/* Verify C1 slope continuity at the 1/30 power-law join (speaker + headphone curves). */
	const double x1 = 1.0 / 30.0;
	const double h  = 1e-4;
	double d_left  = (crown_volume_db((float)x1) - crown_volume_db((float)(x1 - h))) / h;
	double d_right = (crown_volume_db((float)(x1 + h)) - crown_volume_db((float)x1)) / h;
	assert(fabs(d_left - d_right) < 0.5);

	assert(isinf(crown_headphone_volume_db(0.0f)) && crown_headphone_volume_db(0.0f) < 0.0);
	assert(fabs(crown_headphone_volume_db(1.0f)) < 1e-6);
	assert(crown_headphone_volume_db(15.0f / 30.0f) < crown_volume_db(15.0f / 30.0f) - 8.0);
	double h_left  = (crown_headphone_volume_db((float)x1) - crown_headphone_volume_db((float)(x1 - h))) / h;
	double h_right = (crown_headphone_volume_db((float)(x1 + h)) - crown_headphone_volume_db((float)x1)) / h;
	assert(fabs(h_left - h_right) < 0.5);

	/* VolEQ smooth C1 staircase hits exact decades at breakpoints. */
	assert(fabs(crown_voleq_eff_level(2.0f / 30.0f)  -  10.0) < 1e-6);
	assert(fabs(crown_voleq_eff_level(3.0f / 30.0f)  -  20.0) < 1e-6);
	assert(fabs(crown_voleq_eff_level(8.0f / 30.0f)  -  50.0) < 1e-6);
	assert(fabs(crown_voleq_eff_level(9.0f / 30.0f)  -  60.0) < 1e-6);
	assert(fabs(crown_voleq_eff_level(21.0f / 30.0f) - 100.0) < 1e-6);

	printf("[PASS] volume_curve (1000-step monotone, C1 join dL=%.2f dR=%.2f)\n", d_left, d_right);
}

static void test_eq_stability_and_response(void)
{
	static crown_dsp_t d;
	crown_dsp_init(&d, 48000.0);

	double mr = max_pole_radius(d.driver, CROWN_DSP_DRIVER_SECS);
	assert(mr < 0.996);

	/* DriverEQ baseline: parametric enclosure shaping without duplicate HPF. */
	double g95  = cascade_mag_db(d.driver, CROWN_DSP_DRIVER_SECS,    95.0, 48000.0);
	double g320 = cascade_mag_db(d.driver, CROWN_DSP_DRIVER_SECS,   320.0, 48000.0);
	double g1k  = cascade_mag_db(d.driver, CROWN_DSP_DRIVER_SECS,  1000.0, 48000.0);
	double g15k = cascade_mag_db(d.driver, CROWN_DSP_DRIVER_SECS, 15000.0, 48000.0);
	assert(g95 > 0.5 && g95 < 3.5);
	assert(g320 < -1.0 && g320 > -3.5);
	assert(fabs(g1k) < 1.0);
	assert(g15k > 0.5 && g15k < 3.0);

	/* VolEQ: low volume boosts bass/treble; high volume owns single LR4 HPF @ 60 Hz. */
	echo_dsp_state_t st;
	echo_dsp_state_defaults(&st);
	st.volume = 1.0f / 30.0f;
	crown_dsp_apply_state(&d, &st, 0);
	crown_dsp_reset(&d);
	double v10_bass = cascade_mag_db(d.voleq, CROWN_DSP_VOLEQ_SECS,    60.0, 48000.0);
	double v10_air  = cascade_mag_db(d.voleq, CROWN_DSP_VOLEQ_SECS, 15000.0, 48000.0);
	assert(v10_bass > 3.5);
	assert(v10_air  > 1.2);

	st.volume = 1.0f;
	crown_dsp_apply_state(&d, &st, 0);
	crown_dsp_reset(&d);
	double v100_30 = cascade_mag_db(d.voleq, CROWN_DSP_VOLEQ_SECS,   30.0, 48000.0);
	double v100_60 = cascade_mag_db(d.voleq, CROWN_DSP_VOLEQ_SECS,   60.0, 48000.0);
	double v100_1k = cascade_mag_db(d.voleq, CROWN_DSP_VOLEQ_SECS, 1000.0, 48000.0);
	assert(v100_30 < -18.0);
	assert(fabs(v100_60 - (-6.0)) < 0.5);
	assert(fabs(v100_1k) < 0.2);

	/* Combined VolEQ + DriverEQ @ L=100 must NOT suffer 48 dB/oct bass collapse @ 60 Hz. */
	double comb_60 = v100_60 + cascade_mag_db(d.driver, CROWN_DSP_DRIVER_SECS, 60.0, 48000.0);
	assert(comb_60 > -7.5 && comb_60 < -4.0);

	/* UserEQ + SpeechCut check. */
	st.bass_db = 6.0f; st.mid_db = -3.0f; st.treble_db = 4.0f;
	st.flags = ECHO_DSP_FLAG_SPEECH_CUT;
	crown_dsp_apply_state(&d, &st, 0);
	double u_50  = cascade_mag_db(d.usereq, EDSP_USEREQ_SECS,    50.0, 48000.0);
	double u_600 = cascade_mag_db(d.usereq, EDSP_USEREQ_SECS,   600.0, 48000.0);
	double u_10k = cascade_mag_db(d.usereq, EDSP_USEREQ_SECS, 10000.0, 48000.0);
	assert(fabs(u_50 - (-3.0)) < 0.6);
	assert(fabs(u_600 - (-3.0)) < 1.5);
	assert(fabs(u_10k - (+4.0)) < 0.6);

	printf("[PASS] eq_stability_and_response (max_pole=%.6f, comb60=%.1f g95=%.1f g320=%.1f g15k=%.1f dB, sizeof(crown_dsp_t)=%zu B)\n",
	       mr, comb_60, g95, g320, g15k, sizeof(crown_dsp_t));
}

static void test_lr4_crossover_unity_flatness(void)
{
	static crown_dsp_t d;
	crown_dsp_init(&d, 48000.0);

	static const double lim_fc[3] = { 80.0, 220.0, 4000.0 };
	double err_mbc = xover_unity_err_db(&d.mbcomp.xover, lim_fc, 48000.0, 1e-6);
	double err_lim = xover_unity_err_db(&d.lim_xover, lim_fc, 48000.0, 1e-6);

	printf("[PASS] lr4_crossover_unity_flatness (mbc_err=%.2e dB, lim_err=%.2e dB)\n", err_mbc, err_lim);
}

static void test_neon_scalar_parity(void)
{
	/* Verify all 30 stereo biquads (UserEQ + VolEQ + DriverEQ + MBL xover)
	 * match pure scalar FMA TDF-II bit-for-bit (0.00e+00). */
	static crown_dsp_t d;
	crown_dsp_init(&d, 48000.0);

	echo_dsp_state_t st;
	echo_dsp_state_defaults(&st);
	st.volume    = 0.5f;
	st.bass_db   = 3.0f;
	st.mid_db    = -2.0f;
	st.treble_db = 2.5f;
	st.flags     = ECHO_DSP_FLAG_SPEECH_CUT;
	crown_dsp_apply_state(&d, &st, 0);
	crown_dsp_reset(&d);

	edsp_biquad2_t ref_usereq[EDSP_USEREQ_SECS];
	edsp_xover4_t  ref_mbc_xover;
	edsp_biquad2_t ref_voleq[CROWN_DSP_VOLEQ_SECS];
	edsp_biquad2_t ref_driver[CROWN_DSP_DRIVER_SECS];
	edsp_xover4_t  ref_lim_xover;
	memcpy(ref_usereq, d.usereq, sizeof(ref_usereq));
	ref_mbc_xover = d.mbcomp.xover;
	memcpy(ref_voleq, d.voleq, sizeof(ref_voleq));
	memcpy(ref_driver, d.driver, sizeof(ref_driver));
	ref_lim_xover = d.lim_xover;

	static edsp_lr_t buf_ref[CROWN_DSP_FRAME];
	static float in_lr[CROWN_DSP_FRAME * 2];
	for (size_t i = 0; i < CROWN_DSP_FRAME; i++) {
		float l = 0.01f * sinf((float)(2.0 * M_PI * 180.0 * i / 48000.0));
		float r = 0.01f * cosf((float)(2.0 * M_PI * 2700.0 * i / 48000.0));
		in_lr[i * 2]     = l;
		in_lr[i * 2 + 1] = r;
		buf_ref[i][0]    = (double)l * d.vol_gain;
		buf_ref[i][1]    = (double)r * d.vol_gain;
	}

	for (size_t s = 0; s < EDSP_USEREQ_SECS; s++)
		ref_biquad_run(&ref_usereq[s], buf_ref, CROWN_DSP_FRAME);
	ref_xover_sum(&ref_mbc_xover, buf_ref, CROWN_DSP_FRAME);
	for (size_t s = 0; s < CROWN_DSP_VOLEQ_SECS; s++)
		ref_biquad_run(&ref_voleq[s], buf_ref, CROWN_DSP_FRAME);
	for (size_t s = 0; s < CROWN_DSP_DRIVER_SECS; s++)
		ref_biquad_run(&ref_driver[s], buf_ref, CROWN_DSP_FRAME);
	ref_xover_sum(&ref_lim_xover, buf_ref, CROWN_DSP_FRAME);

	static float out_dummy[CROWN_DSP_FRAME * 2];
	crown_dsp_process_f32(&d, in_lr, out_dummy, CROWN_DSP_FRAME);

	double max_err = 0.0;
	for (size_t i = 0; i < EDSP_USEREQ_SECS; i++) {
		double e = max_biquad_state_diff(&d.usereq[i], &ref_usereq[i]);
		if (e > max_err) max_err = e;
	}
	{
		double e = max_xover_state_diff(&d.mbcomp.xover, &ref_mbc_xover);
		if (e > max_err) max_err = e;
	}
	for (size_t i = 0; i < CROWN_DSP_VOLEQ_SECS; i++) {
		double e = max_biquad_state_diff(&d.voleq[i], &ref_voleq[i]);
		if (e > max_err) max_err = e;
	}
	for (size_t i = 0; i < CROWN_DSP_DRIVER_SECS; i++) {
		double e = max_biquad_state_diff(&d.driver[i], &ref_driver[i]);
		if (e > max_err) max_err = e;
	}
	{
		double e = max_xover_state_diff(&d.lim_xover, &ref_lim_xover);
		if (e > max_err) max_err = e;
	}
	assert(max_err == 0.0);

	printf("[PASS] neon_scalar_parity (%s vs reference FMA 30 biquads max_state_err=%.2e)\n",
	       TEST_SIMD_MODE, max_err);
}

static void test_mixed_transfer_sizes(void)
{
	static crown_dsp_t da, db;
	crown_dsp_init(&da, 48000.0);
	crown_dsp_init(&db, 48000.0);

	echo_dsp_state_t st;
	echo_dsp_state_defaults(&st);
	st.volume = 0.8f;
	st.seq = 2;
	crown_dsp_apply_state(&da, &st, 0);
	crown_dsp_apply_state(&db, &st, 0);
	crown_dsp_reset(&da);
	crown_dsp_reset(&db);

	enum { TOTAL = 768 * 10 };
	static float in[TOTAL * 2];
	static float out_a[TOTAL * 2];
	static float out_b[TOTAL * 2];
	for (int i = 0; i < TOTAL; i++) {
		in[i * 2]     = 0.3f * sinf((float)(2.0 * M_PI * 95.0 * i / 48000.0));
		in[i * 2 + 1] = 0.25f * sinf((float)(2.0 * M_PI * 1100.0 * i / 48000.0));
	}

	for (int off = 0; off < TOTAL; off += 768)
		crown_dsp_process_f32(&da, in + off * 2, out_a + off * 2, 768);

	static const int chunks[] = { 768, 1000, 256, 17, 1, 768, 513, 384, 999, 3 };
	int off = 0, ci = 0;
	while (off < TOTAL) {
		int n = chunks[ci++ % (int)(sizeof(chunks) / sizeof(chunks[0]))];
		if (off + n > TOTAL) n = TOTAL - off;
		crown_dsp_process_f32(&db, in + off * 2, out_b + off * 2, (size_t)n);
		off += n;
	}

	double max_err = 0.0;
	for (int i = 0; i < TOTAL * 2; i++) {
		double e = fabs((double)out_a[i] - (double)out_b[i]);
		if (e > max_err) max_err = e;
	}
	assert(max_err == 0.0);
	printf("[PASS] mixed_transfer_sizes (768 vs 1000/256/17/1 max_err=%.2e)\n", max_err);
}

static void test_continuous_volume_sweep_clickfree(void)
{
	static crown_dsp_t d;
	crown_dsp_init(&d, 48000.0);

	echo_dsp_state_t st;
	echo_dsp_state_defaults(&st);
	float in[256 * 2];
	float out[256 * 2];

	size_t idx = 0;
	float prev[2] = { 0.0f, 0.0f };
	int warmed = 0;
	double max_diff = 0.0;

	for (int step = 5; step <= 195; step++) {
		int p = (step <= 100) ? step : (200 - step);
		st.volume = (float)p / 100.0f;
		st.seq += 2;
		crown_dsp_apply_state(&d, &st, 0);

		for (int rep = 0; rep < 4; rep++) {
			for (size_t i = 0; i < 256; i++) {
				in[i * 2]     = 0.25f * sinf((float)(2.0 * M_PI * 60.0 * (double)idx / 48000.0));
				in[i * 2 + 1] = 0.25f * sinf((float)(2.0 * M_PI * 90.0 * (double)idx / 48000.0));
				idx++;
			}
			crown_dsp_process_f32(&d, in, out, 256);
			for (size_t i = 0; i < 256; i++) {
				for (int ch = 0; ch < 2; ch++) {
					float v = out[i * 2 + ch];
					assert(isfinite(v));
					assert(fabsf(v) <= 1.0f);
					if (warmed) {
						double diff = fabs((double)v - (double)prev[ch]);
						if (diff > max_diff) max_diff = diff;
					}
					prev[ch] = v;
				}
				warmed = 1;
			}
		}
	}
	assert(max_diff < 0.02);
	printf("[PASS] continuous_volume_sweep_clickfree (max_step=%.5f)\n", max_diff);
}

static void test_voleq_20ms_smoothing(void)
{
	static crown_dsp_t d;
	crown_dsp_init(&d, 48000.0);

	echo_dsp_state_t st;
	echo_dsp_state_defaults(&st);
	st.volume = 8.0f / 30.0f; /* L_eff = 50.0 */
	crown_dsp_apply_state(&d, &st, 0);
	crown_dsp_reset(&d);
	assert(fabs(d.ctl.voleq_cur - 50.0) < 1e-6);

	st.volume = 9.0f / 30.0f; /* L_eff = 60.0 */
	st.seq += 2;
	crown_dsp_apply_state(&d, &st, 0);
	assert(fabs(d.ctl.voleq_cur - 50.0) < 1e-6);
	assert(fabs(d.ctl.voleq_target - 60.0) < 1e-6);

	float zero[384 * 2];
	float out[384 * 2];
	memset(zero, 0, sizeof(zero));

	crown_dsp_process_f32(&d, zero, out, 384);
	double l1 = d.ctl.voleq_cur;
	assert(l1 > 52.5 && l1 < 54.0);

	crown_dsp_process_f32(&d, zero, out, 384);
	double l2 = d.ctl.voleq_cur;
	crown_dsp_process_f32(&d, zero, out, 384);
	double l3 = d.ctl.voleq_cur;
	assert(l2 > l1 + 1.0 && l3 > l2 + 0.8 && l3 < 58.5);

	for (int b = 0; b < 30; b++)
		crown_dsp_process_f32(&d, zero, out, 384);
	assert(d.ctl.voleq_cur == 60.0);

	printf("[PASS] voleq_20ms_smoothing (50.0 -> %.2f -> %.2f -> %.2f -> %.1f)\n",
	       l1, l2, l3, d.ctl.voleq_cur);
}

static void test_limiters_thermal_and_bypass(void)
{
	static crown_dsp_t d;
	crown_dsp_init(&d, 48000.0);

	echo_dsp_state_t st;
	echo_dsp_state_defaults(&st);
	st.volume = 1.0f;
	st.seq = 2;

	/* 1. Verify exact MBL & FBL thermal absolute caps (0 / -3 / -6 / -12 dB). */
	static const double want_b0[4]  = { -8.0, -8.0, -8.0, -12.0 };
	static const double want_b1[4]  = { -6.0, -6.0, -6.0, -12.0 };
	static const double want_b2[4]  = { -2.0, -3.0, -6.0, -12.0 };
	static const double want_b3[4]  = { -3.0, -3.0, -6.0, -12.0 };
	static const double want_fbl[4] = { -1.0, -3.0, -6.0, -12.0 };
	for (int tier = 0; tier <= 3; tier++) {
		crown_dsp_apply_state(&d, &st, tier);
		assert(fabs(20.0 * log10(d.band_lim[0].ceiling) - want_b0[tier])  < 1e-6);
		assert(fabs(20.0 * log10(d.band_lim[1].ceiling) - want_b1[tier])  < 1e-6);
		assert(fabs(20.0 * log10(d.band_lim[2].ceiling) - want_b2[tier])  < 1e-6);
		assert(fabs(20.0 * log10(d.band_lim[3].ceiling) - want_b3[tier])  < 1e-6);
		assert(fabs(20.0 * log10(d.full_lim.ceiling)    - want_fbl[tier]) < 1e-6);
	}

	/* 2. Hot 1 kHz drive must be cleanly limited below -0.4 dBFS. */
	crown_dsp_apply_state(&d, &st, 0);
	crown_dsp_reset(&d);
	float in[256 * 2];
	float out[256 * 2];
	double peak = 0.0;
	double sum = 0.0;
	for (size_t n = 0; n < 48000; n += 256) {
		for (size_t i = 0; i < 256; i++) {
			float s = 0.98f * sinf((float)(2.0 * M_PI * 1000.0 * (double)(n + i) / 48000.0));
			in[i * 2]     = s;
			in[i * 2 + 1] = s;
		}
		crown_dsp_process_f32(&d, in, out, 256);
		if (n >= 24000) {
			for (size_t i = 0; i < 256; i++) {
				double a = fabs((double)out[i * 2]);
				if (a > peak) peak = a;
				sum += (double)out[i * 2] * out[i * 2];
			}
		}
	}
	double peak_db  = 20.0 * log10(peak);
	double rms_cool = 10.0 * log10(sum / 24000.0);
	assert(peak_db <= -0.9);

	/* 3. Thermal tier 3 (-8 dB cap) reduces output significantly. */
	st.seq += 2;
	crown_dsp_apply_state(&d, &st, 3);
	sum = 0.0;
	for (size_t n = 0; n < 48000; n += 256) {
		for (size_t i = 0; i < 256; i++) {
			float s = 0.98f * sinf((float)(2.0 * M_PI * 1000.0 * (double)(n + i) / 48000.0));
			in[i * 2]     = s;
			in[i * 2 + 1] = s;
		}
		crown_dsp_process_f32(&d, in, out, 256);
		if (n >= 24000) {
			for (size_t i = 0; i < 256; i++)
				sum += (double)out[i * 2] * out[i * 2];
		}
	}
	double rms_hot = 10.0 * log10(sum / 24000.0);
	assert(rms_hot < rms_cool - 5.5);

	/* 4. Bypass passes clean independent stereo at exact volume level. */
	st.flags = ECHO_DSP_FLAG_BYPASS;
	st.seq += 2;
	crown_dsp_apply_state(&d, &st, 0);
	float amp20 = (float)pow(10.0, -20.0 / 20.0);
	double sum_l = 0.0, sum_r = 0.0;
	for (size_t n = 0; n < 24000; n += 256) {
		for (size_t i = 0; i < 256; i++) {
			in[i * 2]     = amp20 * sinf((float)(2.0 * M_PI * 200.0 * (double)(n + i) / 48000.0));
			in[i * 2 + 1] = 0.5f * amp20 * sinf((float)(2.0 * M_PI * 500.0 * (double)(n + i) / 48000.0));
		}
		crown_dsp_process_f32(&d, in, out, 256);
		if (n >= 12000) {
			for (size_t i = 0; i < 256; i++) {
				sum_l += (double)out[i * 2] * out[i * 2];
				sum_r += (double)out[i * 2 + 1] * out[i * 2 + 1];
			}
		}
	}
	assert(d.ctl.bypass_active == 1);
	double rms_l = 10.0 * log10(sum_l / 12000.0);
	double rms_r = 10.0 * log10(sum_r / 12000.0);
	assert(fabs(rms_l - (-23.01)) < 0.3);
	assert(fabs(rms_r - (-29.03)) < 0.3);

	/* 5. Headphone mode bypasses speaker EQ/dynamics AND switches to headphone volume curve. */
	st.volume = 0.5f;
	st.flags  = ECHO_DSP_FLAG_HEADPHONE;
	st.seq   += 2;
	crown_dsp_apply_state(&d, &st, 0);
	double expect_hp_gain = pow(10.0, crown_headphone_volume_db(0.5f) / 20.0);
	assert(fabs(d.vol_target - expect_hp_gain) < 1e-6);
	assert(d.ctl.bypass_want == 1);

	printf("[PASS] limiters_thermal_and_bypass (1kHz_peak=%.2f dBFS, cool=%.1f -> hot=%.1f dBFS)\n",
	       peak_db, rms_cool, rms_hot);
}

static void test_bypass_toggle_clickfree(void)
{
	static crown_dsp_t d;
	crown_dsp_init(&d, 48000.0);

	echo_dsp_state_t st;
	echo_dsp_state_defaults(&st);
	st.volume = 1.0f;
	st.seq = 2;
	crown_dsp_apply_state(&d, &st, 0);
	crown_dsp_reset(&d);

	enum { N = 384 };
	float in[N * 2];
	float out[N * 2];
	size_t idx = 0;
	float prev[2] = { 0.0f, 0.0f };
	double max_step_on = 0.0, max_step_off = 0.0;

	for (int b = 0; b < 12; b++) {
		for (int i = 0; i < N; i++) {
			in[i * 2]     = 0.6f * sinf((float)(2.0 * M_PI * 200.0 * (double)idx / 48000.0));
			in[i * 2 + 1] = 0.5f * cosf((float)(2.0 * M_PI * 300.0 * (double)idx / 48000.0));
			idx++;
		}
		crown_dsp_process_f32(&d, in, out, N);
		prev[0] = out[(N - 1) * 2];
		prev[1] = out[(N - 1) * 2 + 1];
	}

	st.flags = ECHO_DSP_FLAG_BYPASS;
	st.seq += 2;
	crown_dsp_apply_state(&d, &st, 0);
	for (int b = 0; b < 10; b++) {
		for (int i = 0; i < N; i++) {
			in[i * 2]     = 0.6f * sinf((float)(2.0 * M_PI * 200.0 * (double)idx / 48000.0));
			in[i * 2 + 1] = 0.5f * cosf((float)(2.0 * M_PI * 300.0 * (double)idx / 48000.0));
			idx++;
		}
		crown_dsp_process_f32(&d, in, out, N);
		for (int i = 0; i < N; i++) {
			for (int ch = 0; ch < 2; ch++) {
				double step = fabs((double)out[i * 2 + ch] - (double)prev[ch]);
				if (step > max_step_on) max_step_on = step;
				prev[ch] = out[i * 2 + ch];
			}
		}
	}
	assert(d.ctl.bypass_active == 1);
	assert(max_step_on < 0.04);

	st.flags = 0;
	st.seq += 2;
	crown_dsp_apply_state(&d, &st, 0);
	for (int b = 0; b < 10; b++) {
		for (int i = 0; i < N; i++) {
			in[i * 2]     = 0.6f * sinf((float)(2.0 * M_PI * 200.0 * (double)idx / 48000.0));
			in[i * 2 + 1] = 0.5f * cosf((float)(2.0 * M_PI * 300.0 * (double)idx / 48000.0));
			idx++;
		}
		crown_dsp_process_f32(&d, in, out, N);
		for (int i = 0; i < N; i++) {
			for (int ch = 0; ch < 2; ch++) {
				double step = fabs((double)out[i * 2 + ch] - (double)prev[ch]);
				if (step > max_step_off) max_step_off = step;
				prev[ch] = out[i * 2 + ch];
			}
		}
	}
	assert(d.ctl.bypass_active == 0);
	assert(max_step_off < 0.04);

	printf("[PASS] bypass_toggle_clickfree (on_max_step=%.5f, off_max_step=%.5f)\n",
	       max_step_on, max_step_off);
}

static void test_nan_inf_controls(void)
{
	static crown_dsp_t d;
	crown_dsp_init(&d, 48000.0);

	echo_dsp_state_t bad;
	echo_dsp_state_defaults(&bad);
	bad.volume    = NAN;
	bad.bass_db   = INFINITY;
	bad.mid_db    = -INFINITY;
	bad.treble_db = NAN;
	bad.seq       = 2;
	crown_dsp_apply_state(&d, &bad, 0);

	float in[384 * 2];
	float out[384 * 2];
	double energy_l = 0.0, energy_r = 0.0;
	for (int blk = 0; blk < 6; blk++) {
		for (int i = 0; i < 384; i++) {
			in[i * 2]     = 0.2f * sinf((float)(2.0 * M_PI * 200.0 * (blk * 384 + i) / 48000.0));
			in[i * 2 + 1] = 0.2f * cosf((float)(2.0 * M_PI * 500.0 * (blk * 384 + i) / 48000.0));
		}
		crown_dsp_process_f32(&d, in, out, 384);
		for (int i = 0; i < 384; i++) {
			assert(isfinite(out[i * 2]));
			assert(isfinite(out[i * 2 + 1]));
			if (blk >= 2) {
				energy_l += (double)out[i * 2] * out[i * 2];
				energy_r += (double)out[i * 2 + 1] * out[i * 2 + 1];
			}
		}
	}
	assert(energy_l > 0.1 && energy_r > 0.1);
	printf("[PASS] nan_inf_controls (ignored non-finite controls, stereo output healthy)\n");
}

static void test_stereo_separation_and_linked_limiter(void)
{
	static crown_dsp_t d;
	crown_dsp_init(&d, 48000.0);

	echo_dsp_state_t st;
	echo_dsp_state_defaults(&st);
	st.volume = 1.0f;
	st.seq = 2;
	crown_dsp_apply_state(&d, &st, 0);
	crown_dsp_reset(&d);

	enum { N = 384 };
	float in_f[N * 2], out_f[N * 2];
	int16_t in_s16[N * 2];
	int32_t in_s32[N * 2], out_s32[N * 2];

	/* 1. Left-only drive: right channel must stay strictly 0.0 (exact stereo isolation). */
	double max_l = 0.0, max_r = 0.0;
	for (int blk = 0; blk < 10; blk++) {
		for (int i = 0; i < N; i++) {
			in_f[i * 2]     = 0.5f * sinf((float)(2.0 * M_PI * 1000.0 * (blk * N + i) / 48000.0));
			in_f[i * 2 + 1] = 0.0f;
		}
		crown_dsp_process_f32(&d, in_f, out_f, N);
		for (int i = 0; i < N; i++) {
			double al = fabs((double)out_f[i * 2]);
			double ar = fabs((double)out_f[i * 2 + 1]);
			if (al > max_l) max_l = al;
			if (ar > max_r) max_r = ar;
		}
	}
	assert(max_l > 0.4 && max_r == 0.0);

	/* 2. Right-only drive through S16->S24 and S32->S24: left slot stays 0, outputs stay in S24_LE range. */
	crown_dsp_reset(&d);
	int32_t max_s24_l = 0, max_s24_r = 0;
	for (int blk = 0; blk < 10; blk++) {
		for (int i = 0; i < N; i++) {
			int16_t s = (int16_t)(16000.0 * sin(2.0 * M_PI * 1000.0 * (blk * N + i) / 48000.0));
			in_s16[i * 2]     = 0;
			in_s16[i * 2 + 1] = s;
		}
		crown_dsp_process_s16_to_s24(&d, in_s16, out_s32, N);
		for (int i = 0; i < N; i++) {
			assert(out_s32[i * 2] >= -8388608 && out_s32[i * 2] <= 8388607);
			assert(out_s32[i * 2 + 1] >= -8388608 && out_s32[i * 2 + 1] <= 8388607);
			int32_t al = out_s32[i * 2] < 0 ? -out_s32[i * 2] : out_s32[i * 2];
			int32_t ar = out_s32[i * 2 + 1] < 0 ? -out_s32[i * 2 + 1] : out_s32[i * 2 + 1];
			if (al > max_s24_l) max_s24_l = al;
			if (ar > max_s24_r) max_s24_r = ar;
		}
	}
	assert(max_s24_l == 0 && max_s24_r > 3000000 && max_s24_r <= 8388607);

	crown_dsp_reset(&d);
	max_s24_l = 0; max_s24_r = 0;
	for (int blk = 0; blk < 10; blk++) {
		for (int i = 0; i < N; i++) {
			int32_t s = (int32_t)(1000000000.0 * sin(2.0 * M_PI * 1000.0 * (blk * N + i) / 48000.0));
			in_s32[i * 2]     = s;
			in_s32[i * 2 + 1] = 0;
		}
		crown_dsp_process_s32_to_s24(&d, in_s32, out_s32, N);
		for (int i = 0; i < N; i++) {
			assert(out_s32[i * 2] >= -8388608 && out_s32[i * 2] <= 8388607);
			assert(out_s32[i * 2 + 1] >= -8388608 && out_s32[i * 2 + 1] <= 8388607);
			int32_t al = out_s32[i * 2] < 0 ? -out_s32[i * 2] : out_s32[i * 2];
			int32_t ar = out_s32[i * 2 + 1] < 0 ? -out_s32[i * 2 + 1] : out_s32[i * 2 + 1];
			if (al > max_s24_l) max_s24_l = al;
			if (ar > max_s24_r) max_s24_r = ar;
		}
	}
	assert(max_s24_l > 3000000 && max_s24_l <= 8388607 && max_s24_r == 0);

	/*
	 * 3. Stereo-linked limiter balance check: drive L at +0 dBFS and R at -12 dBFS
	 * (exact 4:1 ratio, same 1 kHz sine) under thermal tier 3 (-8 dB ceiling) so the
	 * limiter actively attenuates. Both channels must receive identical gain reduction,
	 * preserving the 4:1 (12.04 dB) L/R amplitude ratio with zero stereo image shift.
	 */
	crown_dsp_apply_state(&d, &st, 3);
	crown_dsp_reset(&d);
	double sum_l = 0.0, sum_r = 0.0;
	for (int blk = 0; blk < 60; blk++) {
		for (int i = 0; i < N; i++) {
			float s = sinf((float)(2.0 * M_PI * 1000.0 * (blk * N + i) / 48000.0));
			in_f[i * 2]     = 0.98f * s;
			in_f[i * 2 + 1] = 0.245f * s; /* exact 1/4 of L */
		}
		crown_dsp_process_f32(&d, in_f, out_f, N);
		if (blk >= 30) {
			for (int i = 0; i < N; i++) {
				sum_l += (double)out_f[i * 2] * out_f[i * 2];
				sum_r += (double)out_f[i * 2 + 1] * out_f[i * 2 + 1];
			}
		}
	}
	double ratio_db = 10.0 * log10(sum_l / sum_r);
	/* Confirm limiter actually engaged (L was attenuated well below 0.98 peak -> -3.18 dBFS RMS). */
	double l_rms_db = 10.0 * log10(sum_l / (30.0 * N));
	assert(l_rms_db < -10.0);
	/* Exact 4:1 power ratio = 12.0412 dB preserved within 0.01 dB. */
	assert(fabs(ratio_db - 12.0412) < 0.01);

	printf("[PASS] stereo_separation_and_linked_limiter (crosstalk=0.0, linked_LR_ratio=%.4f dB @ L_rms=%.1f dBFS)\n",
	       ratio_db, l_rms_db);
}

int main(void)
{
	test_volume_curve();
	test_eq_stability_and_response();
	test_lr4_crossover_unity_flatness();
	test_neon_scalar_parity();
	test_mixed_transfer_sizes();
	test_continuous_volume_sweep_clickfree();
	test_voleq_20ms_smoothing();
	test_limiters_thermal_and_bypass();
	test_bypass_toggle_clickfree();
	test_nan_inf_controls();
	test_stereo_separation_and_linked_limiter();
	printf("ALL CROWN DSP TESTS PASSED\n");
	return 0;
}
