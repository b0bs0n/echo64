/*
 * test_cannoli_dsp.c — Host unit tests for cannoli_dsp (built with ASan/UBSan).
 */
#include "cannoli_dsp.h"

#undef NDEBUG
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static double cascade_mag_db(const cannoli_biquad2_t *secs, size_t n, double hz, double fs)
{
	double w  = 2.0 * M_PI * hz / fs;
	double c1 = cos(w), s1 = -sin(w);
	double c2 = cos(2.0 * w), s2 = -sin(2.0 * w);
	double hr = 1.0, hi = 0.0;

	for (size_t i = 0; i < n; i++) {
		double nr  = secs[i].b0 + secs[i].b1 * c1 + secs[i].b2 * c2;
		double ni  = secs[i].b1 * s1 + secs[i].b2 * s2;
		double dr  = 1.0 + secs[i].a1 * c1 + secs[i].a2 * c2;
		double di  = secs[i].a1 * s1 + secs[i].a2 * s2;
		double den = dr * dr + di * di;
		double qr  = (nr * dr + ni * di) / den;
		double qi  = (ni * dr - nr * di) / den;
		double nhr = hr * qr - hi * qi;
		double nhi = hr * qi + hi * qr;
		hr = nhr;
		hi = nhi;
	}
	return 20.0 * log10(hypot(hr, hi));
}

static double max_pole_radius(const cannoli_biquad2_t *secs, size_t n)
{
	double mr = 0.0;
	for (size_t i = 0; i < n; i++) {
		double a1 = secs[i].a1, a2 = secs[i].a2;
		double disc = a1 * a1 - 4.0 * a2;
		double r;
		if (disc < 0.0) {
			r = sqrt(a2);
		} else {
			double sd = sqrt(disc);
			double r1 = fabs((-a1 + sd) * 0.5);
			double r2 = fabs((-a1 - sd) * 0.5);
			r = (r1 > r2) ? r1 : r2;
		}
		if (r > mr) mr = r;
	}
	return mr;
}

/* Measure single-frequency tone amplitude (peak of cosine/sine component) via DFT. */
static double dft_tone_amp(const float *x, size_t n, double hz, double fs)
{
	double re = 0.0, im = 0.0;
	for (size_t i = 0; i < n; i++) {
		double ph = 2.0 * M_PI * hz * (double)i / fs;
		re += (double)x[i] * cos(ph);
		im += (double)x[i] * sin(ph);
	}
	return 2.0 * hypot(re, im) / (double)n;
}

static void test_volume_curve(void)
{
	static const double expect_pct[31] = {
		 0,  5,  8, 15, 20, 26, 32, 40, 45, 51, 56,
		60, 65, 68, 70, 73, 78, 82, 87, 89, 90,
		91, 92, 93, 94, 95, 96, 97, 98, 99, 100
	};

	assert(isinf(cannoli_volume_db(0.0f)) && cannoli_volume_db(0.0f) < 0.0);
	assert(isinf(cannoli_volume_db(-0.5f)) && cannoli_volume_db(-0.5f) < 0.0);
	assert(isinf(cannoli_volume_db(NAN)) && cannoli_volume_db(NAN) < 0.0);
	assert(cannoli_volume_db(1.0f) == 0.0);
	assert(cannoli_volume_db(1.5f) == 0.0);
	assert(cannoli_volume_pct(0.0f) == 0.0);
	assert(cannoli_volume_pct(1.0f) == 100.0);

	/* Exactness at all 31 steps (<= 1e-4 dB). */
	double max_step_err = 0.0;
	for (int k = 1; k <= 30; k++) {
		float x = (float)k / 30.0f;
		double want_db = (expect_pct[k] - 100.0) * 0.5;
		double got_db  = cannoli_volume_db(x);
		double err     = fabs(got_db - want_db);
		if (err > max_step_err) max_step_err = err;
		assert(err < 1e-4);
		assert(fabs(cannoli_volume_pct(x) - expect_pct[k]) < 1e-3);
	}

	/* Strict monotonicity across 1000 fine points. */
	double prev_db = -1e9;
	double prev_pct = -1.0;
	for (int i = 1; i <= 1000; i++) {
		float x = (float)i / 1000.0f;
		double db  = cannoli_volume_db(x);
		double pct = cannoli_volume_pct(x);
		assert(isfinite(db));
		assert(db > prev_db);
		assert(pct > prev_pct);
		prev_db  = db;
		prev_pct = pct;
	}

	/* C1 continuity across x1 = 1/30 join (left and right derivatives match). */
	const double x1 = 1.0 / 30.0;
	const double h  = 1e-5;
	double dl = (cannoli_volume_db((float)x1) - cannoli_volume_db((float)(x1 - h))) / h;
	double dr = (cannoli_volume_db((float)(x1 + h)) - cannoli_volume_db((float)x1)) / h;
	assert(fabs(dl - dr) < 0.5);

	/* VolEQ smooth C1 staircase hits exact decades at cannoli breakpoints. */
	assert(fabs(cannoli_voleq_eff_level(2.0f / 30.0f)  -  10.0) < 1e-6);
	assert(fabs(cannoli_voleq_eff_level(3.0f / 30.0f)  -  20.0) < 1e-6);
	assert(fabs(cannoli_voleq_eff_level(5.0f / 30.0f)  -  30.0) < 1e-6);
	assert(fabs(cannoli_voleq_eff_level(6.0f / 30.0f)  -  40.0) < 1e-6);
	assert(fabs(cannoli_voleq_eff_level(8.0f / 30.0f)  -  50.0) < 1e-6);
	assert(fabs(cannoli_voleq_eff_level(9.0f / 30.0f)  -  60.0) < 1e-6);
	assert(fabs(cannoli_voleq_eff_level(12.0f / 30.0f) -  70.0) < 1e-6);
	assert(fabs(cannoli_voleq_eff_level(21.0f / 30.0f) - 100.0) < 1e-6);

	printf("[PASS] volume_curve (31-step max_err=%.2e dB, C1 join dL=%.1f dR=%.1f, 1000-step monotone)\n",
	       max_step_err, dl, dr);
}

static void test_eq_stability_and_response(void)
{
	static cannoli_dsp_t d;
	cannoli_dsp_init(&d, 96000.0);

	double mr = max_pole_radius(d.driver, CANNOLI_DSP_DRIVER_SECS);
	assert(mr <= 0.9986);

	/* DriverEQ key response points (96 kHz native 10-section RBJ fit). */
	double g20   = cascade_mag_db(d.driver, CANNOLI_DSP_DRIVER_SECS,    20.0, 96000.0);
	double g100  = cascade_mag_db(d.driver, CANNOLI_DSP_DRIVER_SECS,   100.0, 96000.0);
	double g120  = cascade_mag_db(d.driver, CANNOLI_DSP_DRIVER_SECS,   120.0, 96000.0);
	double g1k   = cascade_mag_db(d.driver, CANNOLI_DSP_DRIVER_SECS,  1000.0, 96000.0);
	double g3k   = cascade_mag_db(d.driver, CANNOLI_DSP_DRIVER_SECS,  3135.0, 96000.0);
	double g7k7  = cascade_mag_db(d.driver, CANNOLI_DSP_DRIVER_SECS,  7680.0, 96000.0);
	double g20k  = cascade_mag_db(d.driver, CANNOLI_DSP_DRIVER_SECS, 20000.0, 96000.0);
	double g40k  = cascade_mag_db(d.driver, CANNOLI_DSP_DRIVER_SECS, 40000.0, 96000.0);
	assert(fabs(g20  - (-2.65)) < 0.05);
	assert(fabs(g100 - (+18.69)) < 0.05);
	assert(fabs(g120 - (+17.81)) < 0.05);
	assert(fabs(g1k  - (+1.68)) < 0.05);
	assert(fabs(g3k  - (-5.88)) < 0.05);
	assert(fabs(g7k7 - (+5.03)) < 0.05);
	assert(fabs(g20k - (+0.52)) < 0.05);
	assert(g40k <= g20k + 0.5);

	/* VolEQ: low volume boosts bass/treble; level 60 (~9/30) is near flat; max volume cuts treble. */
	echo_dsp_state_t st;
	echo_dsp_state_defaults(&st);
	st.volume = 1.0f / 30.0f;
	cannoli_dsp_apply_state(&d, &st, 0);
	cannoli_dsp_reset(&d); /* snap 20 ms smoother to steady state for static EQ response check */
	double v10_bass = cascade_mag_db(d.voleq, CANNOLI_DSP_VOLEQ_SECS,    20.0, 96000.0);
	double v10_air  = cascade_mag_db(d.voleq, CANNOLI_DSP_VOLEQ_SECS, 18000.0, 96000.0);
	assert(fabs(v10_bass - 14.49) < 0.05);
	assert(fabs(v10_air  -  5.33) < 0.05);

	st.volume = 9.0f / 30.0f; /* L_eff = 60 */
	cannoli_dsp_apply_state(&d, &st, 0);
	cannoli_dsp_reset(&d);
	assert(fabs(cascade_mag_db(d.voleq, CANNOLI_DSP_VOLEQ_SECS, 100.0, 96000.0)) < 0.05);
	assert(fabs(cascade_mag_db(d.voleq, CANNOLI_DSP_VOLEQ_SECS, 1000.0, 96000.0)) < 0.05);

	st.volume = 1.0f; /* L_eff = 100 */
	cannoli_dsp_apply_state(&d, &st, 0);
	cannoli_dsp_reset(&d);
	double v100_air = cascade_mag_db(d.voleq, CANNOLI_DSP_VOLEQ_SECS, 20000.0, 96000.0);
	assert(fabs(v100_air - (-1.07)) < 0.05);

	/* UserEQ + SpeechCut check. */
	st.bass_db = 6.0f; st.mid_db = -3.0f; st.treble_db = 4.0f;
	st.flags = ECHO_DSP_FLAG_SPEECH_CUT;
	cannoli_dsp_apply_state(&d, &st, 0);
	double u_50  = cascade_mag_db(d.usereq, CANNOLI_DSP_USEREQ_SECS,    50.0, 96000.0);
	double u_600 = cascade_mag_db(d.usereq, CANNOLI_DSP_USEREQ_SECS,   600.0, 96000.0);
	double u_10k = cascade_mag_db(d.usereq, CANNOLI_DSP_USEREQ_SECS, 10000.0, 96000.0);
	assert(fabs(u_50 - (-3.0)) < 0.6); /* +6 bass - 9 speech_cut */
	assert(fabs(u_600 - (-3.0)) < 1.5);
	assert(fabs(u_10k - (+4.0)) < 0.6);

	/* Verify MBL and FBL configured parameters match verified spec. */
	assert(d.band_lim[0].la_samples == 192);
	assert(d.band_lim[0].hold_frames == 0);
	assert(d.full_lim.la_samples == 96);
	assert(d.full_lim.hold_frames == 3);

	printf("[PASS] eq_stability_and_response (max_pole=%.6f, g120=%.1f g3k=%.1f g20k=%.2f dB, sizeof(cannoli_dsp_t)=%zu B)\n",
	       mr, g120, g3k, g20k, sizeof(cannoli_dsp_t));
}

static void test_neon_scalar_parity(void)
{
	/* Verify stereo biquad cascade matches reference scalar FMA TDF-II bit-for-bit. */
	static cannoli_dsp_t d;
	cannoli_dsp_init(&d, 96000.0);

	echo_dsp_state_t st;
	echo_dsp_state_defaults(&st);
	st.volume = 0.5f;
	st.bass_db = 3.0f;
	st.mid_db = -2.0f;
	st.treble_db = 2.5f;
	cannoli_dsp_apply_state(&d, &st, 0);
	cannoli_dsp_reset(&d); /* snap vol_gain and VolEQ smoother to steady state before parity check */

	/* Mirror UserEQ + VolEQ + DriverEQ coefficients into a pure scalar FMA reference. */
	enum { NALL = CANNOLI_DSP_USEREQ_SECS + CANNOLI_DSP_VOLEQ_SECS + CANNOLI_DSP_DRIVER_SECS };
	cannoli_biquad2_t ref[NALL];
	size_t idx = 0;
	for (size_t i = 0; i < CANNOLI_DSP_USEREQ_SECS; i++) ref[idx++] = d.usereq[i];
	for (size_t i = 0; i < CANNOLI_DSP_VOLEQ_SECS;  i++) ref[idx++] = d.voleq[i];
	for (size_t i = 0; i < CANNOLI_DSP_DRIVER_SECS; i++) ref[idx++] = d.driver[i];

	/* Feed a low-level stereo test signal (well below all limiter thresholds) and compare
	 * the EQ section directly against scalar FMA. */
	static double buf_ref[CANNOLI_DSP_FRAME][2];
	static float in_lr[CANNOLI_DSP_FRAME * 2];
	for (size_t i = 0; i < CANNOLI_DSP_FRAME; i++) {
		float l = 0.01f * sinf((float)(2.0 * M_PI * 180.0 * i / 96000.0));
		float r = 0.01f * cosf((float)(2.0 * M_PI * 2700.0 * i / 96000.0));
		in_lr[i * 2]     = l;
		in_lr[i * 2 + 1] = r;
		buf_ref[i][0]    = (double)l * d.vol_gain;
		buf_ref[i][1]    = (double)r * d.vol_gain;
	}

	/* Run scalar reference cascade. */
	for (size_t s = 0; s < NALL; s++) {
		double b0 = ref[s].b0, b1 = ref[s].b1, b2 = ref[s].b2;
		double na1 = -ref[s].a1, na2 = -ref[s].a2;
		double z1l = 0.0, z1r = 0.0, z2l = 0.0, z2r = 0.0;
		for (size_t i = 0; i < CANNOLI_DSP_FRAME; i++) {
			double xl = buf_ref[i][0], xr = buf_ref[i][1];
			double yl = fma(b0, xl, z1l);
			double yr = fma(b0, xr, z1r);
			z1l = fma(na1, yl, fma(b1, xl, z2l));
			z1r = fma(na1, yr, fma(b1, xr, z2r));
			z2l = fma(na2, yl, b2 * xl);
			z2r = fma(na2, yr, b2 * xr);
			buf_ref[i][0] = yl;
			buf_ref[i][1] = yr;
		}
		ref[s].z1[0] = z1l; ref[s].z1[1] = z1r;
		ref[s].z2[0] = z2l; ref[s].z2[1] = z2r;
	}

	/* Process 1 full frame through cannoli_dsp_process_f32 (frame executes on sample 768)
	 * and compare final DriverEQ biquad states z1/z2 bit-for-bit! */
	static float out_dummy[CANNOLI_DSP_FRAME];
	cannoli_dsp_process_f32(&d, in_lr, out_dummy, CANNOLI_DSP_FRAME);

	double max_state_err = 0.0;
	for (size_t i = 0; i < CANNOLI_DSP_DRIVER_SECS; i++) {
		size_t ridx = CANNOLI_DSP_USEREQ_SECS + CANNOLI_DSP_VOLEQ_SECS + i;
		for (int ch = 0; ch < 2; ch++) {
			double e1 = fabs(d.driver[i].z1[ch] - ref[ridx].z1[ch]);
			double e2 = fabs(d.driver[i].z2[ch] - ref[ridx].z2[ch]);
			if (e1 > max_state_err) max_state_err = e1;
			if (e2 > max_state_err) max_state_err = e2;
		}
	}
	assert(max_state_err == 0.0);

#if defined(__aarch64__) && !defined(CANNOLI_DSP_NO_NEON)
	const char *mode = "NEON float64x2_t";
#else
	const char *mode = "scalar FMA";
#endif
	printf("[PASS] neon_scalar_parity (%s vs reference FMA max_state_err=%.2e)\n", mode, max_state_err);
}

static void test_mixed_transfer_sizes(void)
{
	static cannoli_dsp_t da, db;
	cannoli_dsp_init(&da, 96000.0);
	cannoli_dsp_init(&db, 96000.0);

	echo_dsp_state_t st;
	echo_dsp_state_defaults(&st);
	st.volume = 0.8f;
	st.ultrasound_hz = 32000;
	st.seq = 2;
	cannoli_dsp_apply_state(&da, &st, 0);
	cannoli_dsp_apply_state(&db, &st, 0);
	da.vol_gain = da.vol_target;
	db.vol_gain = db.vol_target;

	enum { TOTAL = 768 * 10 };
	static float in[TOTAL * 2];
	static float out_a[TOTAL];
	static float out_b[TOTAL];
	for (int i = 0; i < TOTAL; i++) {
		in[i * 2]     = 0.35f * sinf((float)(2.0 * M_PI * 115.0 * i / 96000.0));
		in[i * 2 + 1] = 0.25f * sinf((float)(2.0 * M_PI * 1450.0 * i / 96000.0));
	}

	for (int off = 0; off < TOTAL; off += 768)
		cannoli_dsp_process_f32(&da, in + off * 2, out_a + off, 768);

	static const int chunks[] = { 1536, 1000, 256, 17, 1, 768, 513, 999, 3 };
	int off = 0, ci = 0;
	while (off < TOTAL) {
		int n = chunks[ci++ % (int)(sizeof(chunks) / sizeof(chunks[0]))];
		if (off + n > TOTAL) n = TOTAL - off;
		cannoli_dsp_process_f32(&db, in + off * 2, out_b + off, (size_t)n);
		off += n;
	}

	double max_err = 0.0;
	for (int i = 0; i < TOTAL; i++) {
		double e = fabs((double)out_a[i] - (double)out_b[i]);
		if (e > max_err) max_err = e;
	}
	assert(max_err == 0.0);
	printf("[PASS] mixed_transfer_sizes (768 vs 1536/1000/256/17/1 max_err=%.2e)\n", max_err);
}

static void test_continuous_volume_sweep_clickfree(void)
{
	static cannoli_dsp_t d;
	cannoli_dsp_init(&d, 96000.0);

	echo_dsp_state_t st;
	echo_dsp_state_defaults(&st);
	float in[256 * 2];
	float out[256];

	size_t idx = 0;
	float prev = 0.0f;
	int warmed = 0;
	double max_diff = 0.0;

	/* Sweep continuously 0.05 -> 1.00 -> 0.05 in fine 1% steps on a 100 Hz sine. */
	for (int step = 5; step <= 195; step++) {
		int p = (step <= 100) ? step : (200 - step);
		st.volume = (float)p / 100.0f;
		st.seq += 2;
		cannoli_dsp_apply_state(&d, &st, 0);

		for (int rep = 0; rep < 6; rep++) {
			for (size_t i = 0; i < 256; i++) {
				float s = 0.25f * sinf((float)(2.0 * M_PI * 100.0 * (double)idx / 96000.0));
				in[i * 2]     = s;
				in[i * 2 + 1] = s;
				idx++;
			}
			cannoli_dsp_process_f32(&d, in, out, 256);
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
	assert(max_diff < 0.015);
	printf("[PASS] continuous_volume_sweep_clickfree (max_step=%.5f)\n", max_diff);
}

static double measure_steady_peak_db(cannoli_dsp_t *d, double hz, float amp, size_t total_frames)
{
	float in[768 * 2];
	float out[768];
	double peak = 0.0;
	for (size_t n = 0; n < total_frames; n += 768) {
		for (size_t i = 0; i < 768; i++) {
			float s = amp * sinf((float)(2.0 * M_PI * hz * (double)(n + i) / 96000.0));
			in[i * 2]     = s;
			in[i * 2 + 1] = s;
		}
		cannoli_dsp_process_f32(d, in, out, 768);
		if (n >= total_frames / 2) {
			for (size_t i = 0; i < 768; i++) {
				double a = fabs((double)out[i]);
				if (a > peak) peak = a;
			}
		}
	}
	return 20.0 * log10(peak);
}

static void test_limiters_thermal_uspd_and_bypass(void)
{
	static cannoli_dsp_t d;
	cannoli_dsp_init(&d, 96000.0);

	echo_dsp_state_t st;
	echo_dsp_state_defaults(&st);
	st.volume = 1.0f;
	st.seq = 2;

	/* 1. Verify exact MBL & FBL thermal absolute caps for tiers 0..3. */
	static const double want_b0[4]  = { -2.0, -2.0, -3.0, -5.0 };
	static const double want_b13[4] = { -1.0, -2.0, -3.0, -5.0 };
	static const double want_fbl[4] = { -0.1, -2.0, -3.0, -5.0 };
	for (int tier = 0; tier <= 3; tier++) {
		cannoli_dsp_apply_state(&d, &st, tier);
		assert(fabs(20.0 * log10(d.band_lim[0].ceiling) - want_b0[tier])  < 1e-6);
		assert(fabs(20.0 * log10(d.band_lim[1].ceiling) - want_b13[tier]) < 1e-6);
		assert(fabs(20.0 * log10(d.band_lim[2].ceiling) - want_b13[tier]) < 1e-6);
		assert(fabs(20.0 * log10(d.band_lim[3].ceiling) - want_b13[tier]) < 1e-6);
		assert(fabs(20.0 * log10(d.full_lim.ceiling)    - want_fbl[tier]) < 1e-6);
	}

	/* 2. Hot 50 Hz sub-bass sine (deep inside MBL band 0, -48 dB below 200 Hz HP4)
	 *    at each thermal tier: verifies MBL band 0 stays at -2 dB for tiers 0 & 1
	 *    and drops to -3/-5 dB for tiers 2 & 3. */
	double pk_t0 = 0.0, pk_t1 = 0.0, pk_t2 = 0.0, pk_t3 = 0.0;
	for (int tier = 0; tier <= 3; tier++) {
		cannoli_dsp_reset(&d);
		cannoli_dsp_apply_state(&d, &st, tier);
		d.vol_gain = d.vol_target;
		double pk = measure_steady_peak_db(&d, 50.0, 0.35f, 768 * 30);
		assert(pk <= want_b0[tier] + 0.15);
		assert(pk <= want_fbl[tier] + 1e-4); /* FBL strict zero overshoot */
		if (tier == 0) pk_t0 = pk;
		if (tier == 1) pk_t1 = pk;
		if (tier == 2) pk_t2 = pk;
		if (tier == 3) pk_t3 = pk;
	}
	assert(fabs(pk_t0 - pk_t1) < 0.15); /* tier 1 (-2 dB) does not lower band 0 (-2 dB) */
	assert(pk_t2 < pk_t1 - 0.8);
	assert(pk_t3 < pk_t2 - 1.8);

	/* 3. Hot 12 kHz sine (deep inside MBL band 3, >5000 Hz): cool (-1 dB) vs tier 1 (-2 dB) vs tier 3 (-5 dB). */
	cannoli_dsp_reset(&d);
	cannoli_dsp_apply_state(&d, &st, 0);
	cannoli_dsp_reset(&d); /* snap vol_gain and VolEQ smoother to steady state before parity check */
	double pk12k_t0 = measure_steady_peak_db(&d, 12000.0, 1.1f, 768 * 30);
	assert(pk12k_t0 <= -0.65); /* limited by band 3 (-1 dB) + small crossover skirt, well below FBL (-0.1 dB) */
	assert(d.band_lim[3].gain < 0.95);

	cannoli_dsp_reset(&d);
	cannoli_dsp_apply_state(&d, &st, 1);
	d.vol_gain = d.vol_target;
	double pk12k_t1 = measure_steady_peak_db(&d, 12000.0, 1.1f, 768 * 30);
	assert(pk12k_t1 <= -1.99);

	cannoli_dsp_reset(&d);
	cannoli_dsp_apply_state(&d, &st, 3);
	d.vol_gain = d.vol_target;
	double pk12k_t3 = measure_steady_peak_db(&d, 12000.0, 1.1f, 768 * 30);
	assert(pk12k_t3 <= -4.99);

	/* 3b. Hard-driven 120 Hz sine (+18 dB DriverEQ) exercises FBL directly: strict zero overshoot at every tier. */
	for (int tier = 0; tier <= 3; tier++) {
		cannoli_dsp_reset(&d);
		cannoli_dsp_apply_state(&d, &st, tier);
		d.vol_gain = d.vol_target;
		double pk_fbl = measure_steady_peak_db(&d, 120.0, 0.95f, 768 * 30);
		assert(pk_fbl <= want_fbl[tier] + 1e-4);
	}

	/* 4. USPDFBLThrottling across the 3 volume buckets (<=80%, 81-90%, 91-100%). */
	st.ultrasound_hz = 32000;
	st.volume = 15.0f / 30.0f; /* 73% -> idx 7 -> -2.23 dB */
	cannoli_dsp_apply_state(&d, &st, 0);
	assert(fabs(20.0 * log10(d.full_lim.ceiling) - (-2.23)) < 1e-6);

	st.volume = 20.0f / 30.0f; /* 90% -> idx 8 -> -1.5 dB */
	cannoli_dsp_apply_state(&d, &st, 0);
	assert(fabs(20.0 * log10(d.full_lim.ceiling) - (-1.5)) < 1e-6);

	st.volume = 1.0f; /* 100% -> idx 9 -> -1.0 dB */
	cannoli_dsp_apply_state(&d, &st, 0);
	assert(fabs(20.0 * log10(d.full_lim.ceiling) - (-1.0)) < 1e-6);

	/* 5. Bypass toggle fades out old path, resets filter/ultrasound state, and emits silence on silent input. */
	st.flags = ECHO_DSP_FLAG_BYPASS;
	st.seq += 2;
	cannoli_dsp_apply_state(&d, &st, 0);
	float in_b[768 * 2];
	float out_b[768];
	memset(in_b, 0, sizeof(in_b));
	/* Frame 0 drains prior FIFO, frame 1 fades out old path & resets, frames >= 2 emit exact 0.0 (ultrasound skipped). */
	for (int rep = 0; rep < 5; rep++) {
		cannoli_dsp_process_f32(&d, in_b, out_b, 768);
		if (rep >= 2) {
			for (int i = 0; i < 768; i++)
				assert(out_b[i] == 0.0f);
		}
	}
	assert(d.bypass_active == 1);
	assert(d.us_gain == 0.0);

	/* S16 -> S16 and S32 -> S16 produce identical L and R mono slots. */
	st.flags = 0;
	st.ultrasound_hz = 0;
	cannoli_dsp_apply_state(&d, &st, 0);
	int16_t s16_in[768 * 2], s16_out[768 * 2];
	int32_t s32_in[768 * 2];
	for (int i = 0; i < 768; i++) {
		s16_in[i * 2]     = 8000;
		s16_in[i * 2 + 1] = 4000;
		s32_in[i * 2]     = 8000 * 65536;
		s32_in[i * 2 + 1] = 4000 * 65536;
	}
	cannoli_dsp_process_s16_to_s16(&d, s16_in, s16_out, 768);
	for (int i = 0; i < 768; i++)
		assert(s16_out[i * 2] == s16_out[i * 2 + 1]);
	cannoli_dsp_process_s32_to_s16(&d, s32_in, s16_out, 768);
	for (int i = 0; i < 768; i++)
		assert(s16_out[i * 2] == s16_out[i * 2 + 1]);

	printf("[PASS] limiters_thermal_uspd_and_bypass (50Hz t0=%.2f t1=%.2f t2=%.2f t3=%.2f, 12kHz t0=%.2f t1=%.2f t3=%.2f dBFS)\n",
	       pk_t0, pk_t1, pk_t2, pk_t3, pk12k_t0, pk12k_t1, pk12k_t3);
}

static void test_ultrasound_presence_tone(void)
{
	static cannoli_dsp_t d;
	cannoli_dsp_init(&d, 96000.0);

	echo_dsp_state_t st;
	echo_dsp_state_defaults(&st);
	st.volume = 15.0f / 30.0f; /* 73% -> uspd -2.23 dB -> amp ~ 0.2150 */
	st.ultrasound_hz = 32000;
	st.seq = 2;
	cannoli_dsp_apply_state(&d, &st, 0);

	enum { BLOCKS = 40, N = 768 };
	static float silence[N * 2];
	static float out[N];
	memset(silence, 0, sizeof(silence));

	/* 1. Fade-in on silence: smooth envelope, clean 32 kHz tone after 200 ms. */
	double amp_32k = 0.0, amp_36k = 0.0, amp_1k = 0.0;
	for (int b = 0; b < BLOCKS; b++) {
		cannoli_dsp_process_f32(&d, silence, out, N);
		if (b == BLOCKS - 1) {
			amp_32k = dft_tone_amp(out, N, 32000.0, 96000.0);
			amp_36k = dft_tone_amp(out, N, 36000.0, 96000.0);
			amp_1k  = dft_tone_amp(out, N,  1000.0, 96000.0);
		}
	}
	double expect_amp = pow(10.0, -0.1 / 20.0) - pow(10.0, -2.23 / 20.0);
	assert(fabs(amp_32k - expect_amp) < 0.005);
	assert(amp_36k < 1e-4);
	assert(amp_1k  < 1e-4);

	/* 2. Frequency change 32000 -> 36000 Hz: old tone fades down cleanly before switching. */
	st.ultrasound_hz = 36000;
	st.seq += 2;
	cannoli_dsp_apply_state(&d, &st, 0);
	int saw_transition = 0;
	for (int b = 0; b < BLOCKS + 20; b++) {
		cannoli_dsp_process_f32(&d, silence, out, N);
		if (d.us_cur_hz == 32000 && d.us_gain < expect_amp * 0.5)
			saw_transition = 1;
	}
	assert(saw_transition);
	assert(d.us_cur_hz == 36000);
	double amp2_32k = dft_tone_amp(out, N, 32000.0, 96000.0);
	double amp2_36k = dft_tone_amp(out, N, 36000.0, 96000.0);
	assert(amp2_32k < 1e-4);
	assert(fabs(amp2_36k - expect_amp) < 0.005);

	/* 3. Sum with full-scale music at vol=1.0 never clips across volume buckets! */
	static const float test_vols[3] = { 15.0f / 30.0f, 20.0f / 30.0f, 1.0f };
	double worst_peak = 0.0;
	for (int vi = 0; vi < 3; vi++) {
		st.volume = test_vols[vi];
		st.ultrasound_hz = 32000;
		st.seq += 2;
		cannoli_dsp_apply_state(&d, &st, 0);
		d.vol_gain = d.vol_target;
		float music[N * 2];
		for (int b = 0; b < 30; b++) {
			for (int i = 0; i < N; i++) {
				float s = 0.99f * sinf((float)(2.0 * M_PI * 1000.0 * (b * N + i) / 96000.0))
				        + 0.50f * sinf((float)(2.0 * M_PI *  150.0 * (b * N + i) / 96000.0));
				if (s >  1.0f) s =  1.0f;
				if (s < -1.0f) s = -1.0f;
				music[i * 2] = s;
				music[i * 2 + 1] = s;
			}
			cannoli_dsp_process_f32(&d, music, out, N);
			for (int i = 0; i < N; i++) {
				double a = fabs((double)out[i]);
				if (a > worst_peak) worst_peak = a;
				assert(a <= 0.995); /* stays safely below digital clipping */
			}
		}
	}

	/* 4. Fade-out to 0: fades smoothly to exact zero AND releases USPD FBL throttle. */
	st.ultrasound_hz = 0;
	st.seq += 2;
	cannoli_dsp_apply_state(&d, &st, 0);
	assert(d.us_fbl_active == 1); /* still holding headroom while fading out */
	for (int b = 0; b < 50; b++)
		cannoli_dsp_process_f32(&d, silence, out, N);
	assert(d.us_cur_hz == 0);
	assert(d.us_gain == 0.0);
	assert(d.us_fbl_active == 0);
	assert(fabs(20.0 * log10(d.full_lim.ceiling) - (-0.1)) < 1e-6);
	for (int i = 0; i < N; i++)
		assert(fabsf(out[i]) < 1e-6f);

	/* 5. Out-of-range frequencies are safely rejected. */
	st.ultrasound_hz = 1000;
	cannoli_dsp_apply_state(&d, &st, 0);
	assert(d.us_want_hz == 0);
	st.ultrasound_hz = 48000;
	cannoli_dsp_apply_state(&d, &st, 0);
	assert(d.us_want_hz == 0);

	printf("[PASS] ultrasound_presence_tone (32k=%.4f -> 36k=%.4f, music+tone worst_peak=%.4f, clean fade-out)\n",
	       amp_32k, amp2_36k, worst_peak);
}

static void test_nan_inf_controls(void)
{
	static cannoli_dsp_t d;
	cannoli_dsp_init(&d, 96000.0);

	echo_dsp_state_t bad;
	echo_dsp_state_defaults(&bad);
	bad.volume    = NAN;
	bad.bass_db   = INFINITY;
	bad.mid_db    = -INFINITY;
	bad.treble_db = NAN;
	bad.seq       = 2;
	cannoli_dsp_apply_state(&d, &bad, 0);

	float in[768 * 2];
	float out[768];
	double energy = 0.0;
	for (int blk = 0; blk < 6; blk++) {
		for (int i = 0; i < 768; i++) {
			float s = 0.2f * sinf((float)(2.0 * M_PI * 200.0 * (blk * 768 + i) / 96000.0));
			in[i * 2] = s;
			in[i * 2 + 1] = s;
		}
		cannoli_dsp_process_f32(&d, in, out, 768);
		for (int i = 0; i < 768; i++) {
			assert(isfinite(out[i]));
			if (blk >= 2)
				energy += (double)out[i] * out[i];
		}
	}
	assert(energy > 0.1);
	printf("[PASS] nan_inf_controls (ignored non-finite controls, output healthy)\n");
}

static void biquad_eval_complex(const cannoli_biquad2_t *f, double w, double *hr, double *hi)
{
	double c1 = cos(w), s1 = -sin(w);
	double c2 = cos(2.0 * w), s2 = -sin(2.0 * w);
	double nr  = f->b0 + f->b1 * c1 + f->b2 * c2;
	double ni  = f->b1 * s1 + f->b2 * s2;
	double dr  = 1.0 + f->a1 * c1 + f->a2 * c2;
	double di  = f->a1 * s1 + f->a2 * s2;
	double den = dr * dr + di * di;
	*hr = (nr * dr + ni * di) / den;
	*hi = (ni * dr - nr * di) / den;
}

static void cmul(double ar, double ai, double br, double bi, double *rr, double *ri)
{
	*rr = ar * br - ai * bi;
	*ri = ar * bi + ai * br;
}

static void lr4_eval_complex(const cannoli_lr4_t *lr, double w, double *hr, double *hi)
{
	double ar, ai, br, bi;
	biquad_eval_complex(&lr->a, w, &ar, &ai);
	biquad_eval_complex(&lr->b, w, &br, &bi);
	cmul(ar, ai, br, bi, hr, hi);
}

static void test_lr4_crossover_unity_flatness(void)
{
	static cannoli_dsp_t d;
	cannoli_dsp_init(&d, 96000.0);

	double max_err_db = 0.0;
	static const double extra_hz[3] = { 200.0, 900.0, 5000.0 };
	for (int k = 0; k < 203; k++) {
		double hz = (k < 200)
			? (20.0 * pow(1000.0, (double)k / 199.0))
			: extra_hz[k - 200];
		double w = 2.0 * M_PI * hz / 96000.0;

		/* Compute exact complex transfer of each of the 4 phase-aligned bands. */
		double br[4], bi[4];
		double rr = 1.0, ri = 0.0;
		for (int i = 0; i < 3; i++) {
			double lr, li, hr, hi;
			lr4_eval_complex(&d.lim_xover.low[i],  w, &lr, &li);
			lr4_eval_complex(&d.lim_xover.high[i], w, &hr, &hi);
			cmul(rr, ri, lr, li, &br[i], &bi[i]);
			double nrr, nri;
			cmul(rr, ri, hr, hi, &nrr, &nri);
			rr = nrr; ri = nri;
		}
		br[3] = rr; bi[3] = ri;

		/* Allpass alignment: band 0 passes ap[1][0] & ap[2][0]; band 1 passes ap[2][1]. */
		for (int i = 1; i < 3; i++) {
			for (int b = 0; b < i; b++) {
				double ar, ai, nr, ni;
				biquad_eval_complex(&d.lim_xover.ap[i][b], w, &ar, &ai);
				cmul(br[b], bi[b], ar, ai, &nr, &ni);
				br[b] = nr; bi[b] = ni;
			}
		}

		double sum_r = br[0] + br[1] + br[2] + br[3];
		double sum_i = bi[0] + bi[1] + bi[2] + bi[3];
		double mag_db = fabs(20.0 * log10(hypot(sum_r, sum_i)));
		if (mag_db > max_err_db) max_err_db = mag_db;
		assert(mag_db <= 0.05);
	}
	printf("[PASS] lr4_crossover_unity_flatness (20 Hz-20 kHz max_err=%.2e dB)\n", max_err_db);
}

static void test_limiter_release_time_constants(void)
{
	static cannoli_dsp_t d;
	cannoli_dsp_init(&d, 96000.0);

	echo_dsp_state_t st;
	echo_dsp_state_defaults(&st);
	st.volume = 1.0f;
	cannoli_dsp_apply_state(&d, &st, 0);
	cannoli_dsp_reset(&d);

	enum { N = 768 };
	static float loud[N * 2];
	static float quiet[N * 2];
	static float out[N];
	memset(quiet, 0, sizeof(quiet));

	/* 1. Drive a 120 Hz burst to push both MBL band 0 and FBL well into gain reduction. */
	for (int blk = 0; blk < 10; blk++) {
		for (int i = 0; i < N; i++) {
			float s = 0.95f * sinf((float)(2.0 * M_PI * 120.0 * (blk * N + i) / 96000.0));
			loud[i * 2] = s; loud[i * 2 + 1] = s;
		}
		cannoli_dsp_process_f32(&d, loud, out, N);
	}
	double fbl_atk = d.full_lim.gain;
	double mbl_atk = d.band_lim[0].gain;
	assert(fbl_atk < 0.85);
	assert(mbl_atk < 0.30);

	/* 2. Feed quiet frames:
	 *    - FBL has H = 3 frames (24 ms) hold, then 8 ms release (~0.37 remaining gap per frame).
	 *    - MBL band 0 has H = 0 frames hold, 500 ms release (slow smooth recovery). */
	double fbl_hist[8], mbl_hist[12];
	for (int blk = 0; blk < 12; blk++) {
		cannoli_dsp_process_f32(&d, quiet, out, N);
		if (blk < 8) fbl_hist[blk] = d.full_lim.gain;
		mbl_hist[blk] = d.band_lim[0].gain;
	}

	/* Allow 1-2 frames for DriverEQ/xover impulse tail to settle below threshold, then verify:
	 * FBL recovers close to 1.0 within 8 frames (64 ms), while MBL band 0 (500 ms tau) is still
	 * recovering slowly and monotonically! */
	assert(fbl_hist[7] > 0.98);
	assert(mbl_hist[11] > mbl_atk + 0.04);
	assert(mbl_hist[11] < 0.55); /* 12 frames = 96 ms << 500 ms, must NOT snap to 1.0 */
	for (int k = 4; k < 11; k++)
		assert(mbl_hist[k + 1] >= mbl_hist[k] - 1e-9);

	printf("[PASS] limiter_release_time_constants (FBL %.3f->%.3f in 64ms, MBL0 %.3f->%.3f in 96ms)\n",
	       fbl_atk, fbl_hist[7], mbl_atk, mbl_hist[11]);
}

static void test_mute_vol0_thermal_and_stepdown_ultrasound(void)
{
	static cannoli_dsp_t d;
	cannoli_dsp_init(&d, 96000.0);

	enum { N = 768 };
	static float silence[N * 2];
	static float music[N * 2];
	static float out[N];
	memset(silence, 0, sizeof(silence));

	/* (c) volume == 0.0 WITHOUT FLAG_MUTE preserves ultrasound presence tone. */
	echo_dsp_state_t st;
	echo_dsp_state_defaults(&st);
	st.volume = 0.0f;
	st.flags = 0;
	st.ultrasound_hz = 32000;
	st.seq = 2;
	cannoli_dsp_apply_state(&d, &st, 0);
	for (int b = 0; b < 40; b++)
		cannoli_dsp_process_f32(&d, silence, out, N);
	double amp_vol0 = dft_tone_amp(out, N, 32000.0, 96000.0);
	double expect_amp = pow(10.0, -0.1 / 20.0) - pow(10.0, -2.23 / 20.0);
	assert(fabs(amp_vol0 - expect_amp) < 0.005);

	/* ECHO_DSP_FLAG_MUTE hard-mutes ultrasound tone smoothly to exact 0.0. */
	st.flags = ECHO_DSP_FLAG_MUTE;
	st.seq += 2;
	cannoli_dsp_apply_state(&d, &st, 0);
	for (int b = 0; b < 50; b++)
		cannoli_dsp_process_f32(&d, silence, out, N);
	assert(d.us_gain == 0.0);
	for (int i = 0; i < N; i++)
		assert(out[i] == 0.0f);

	/* Unmuting restores ultrasound cleanly even at volume == 0.0. */
	st.flags = 0;
	st.seq += 2;
	cannoli_dsp_apply_state(&d, &st, 0);
	for (int b = 0; b < 40; b++)
		cannoli_dsp_process_f32(&d, silence, out, N);
	double amp_unmute = dft_tone_amp(out, N, 32000.0, 96000.0);
	assert(fabs(amp_unmute - expect_amp) < 0.005);

	/* (d) Thermal tiers cap ultrasound cleanly with zero overshoot above thermal ceiling. */
	st.volume = 15.0f / 30.0f; /* 73% -> uspd -2.23 dB */
	st.ultrasound_hz = 32000;
	st.seq += 2;
	cannoli_dsp_apply_state(&d, &st, 1); /* tier 1: -2.0 dB */
	double expect_t1 = pow(10.0, -2.0 / 20.0) - pow(10.0, -2.23 / 20.0);
	assert(fabs(d.us_target_amp - expect_t1) < 1e-6);

	/* Drive hot music at tier 0, then abruptly enter tier 2 (-3 dB) and tier 3 (-5 dB). */
	cannoli_dsp_apply_state(&d, &st, 0);
	cannoli_dsp_reset(&d);
	for (int b = 0; b < 30; b++) {
		for (int i = 0; i < N; i++) {
			float s = 0.95f * sinf((float)(2.0 * M_PI * 1000.0 * (b * N + i) / 96000.0));
			music[i * 2] = s; music[i * 2 + 1] = s;
		}
		cannoli_dsp_process_f32(&d, music, out, N);
	}
	assert(d.us_gain > 0.19);

	/* Enter tier 2 (-3 dB): us_target_amp drops to 0.0, fades out, no overshoot above -3 dB. */
	st.seq += 2;
	cannoli_dsp_apply_state(&d, &st, 2);
	assert(d.us_target_amp == 0.0);
	double lim_t2 = pow(10.0, -3.0 / 20.0);
	for (int b = 0; b < 50; b++) {
		for (int i = 0; i < N; i++) {
			float s = 0.95f * sinf((float)(2.0 * M_PI * 1000.0 * ((b + 30) * N + i) / 96000.0));
			music[i * 2] = s; music[i * 2 + 1] = s;
		}
		cannoli_dsp_process_f32(&d, music, out, N);
		if (b >= 3) { /* after prior FIFO + 1 ms FBL lookahead settle */
			for (int i = 0; i < N; i++)
				assert(fabs((double)out[i]) <= lim_t2 + 0.002);
		}
	}
	assert(d.us_gain == 0.0);

	/* Enter tier 3 (-5 dB): zero overshoot above -5 dB and us_target_amp == 0.0. */
	st.seq += 2;
	cannoli_dsp_apply_state(&d, &st, 3);
	assert(d.us_target_amp == 0.0);
	double lim_t3 = pow(10.0, -5.0 / 20.0);
	for (int b = 0; b < 30; b++) {
		for (int i = 0; i < N; i++) {
			float s = 0.95f * sinf((float)(2.0 * M_PI * 1000.0 * ((b + 80) * N + i) / 96000.0));
			music[i * 2] = s; music[i * 2 + 1] = s;
		}
		cannoli_dsp_process_f32(&d, music, out, N);
		if (b >= 3) {
			for (int i = 0; i < N; i++)
				assert(fabs((double)out[i]) <= lim_t3 + 0.002);
		}
	}

	/* (e) Stepping volume DOWN (1.0 -> 20/30 -> 15/30) with ultrasound active: zero clipping! */
	cannoli_dsp_reset(&d);
	static const float down_vols[3] = { 1.0f, 20.0f / 30.0f, 15.0f / 30.0f };
	double worst_down = 0.0;
	for (int vi = 0; vi < 3; vi++) {
		st.volume = down_vols[vi];
		st.ultrasound_hz = 32000;
		st.seq += 2;
		cannoli_dsp_apply_state(&d, &st, 0);
		for (int b = 0; b < 30; b++) {
			for (int i = 0; i < N; i++) {
				float s = 0.99f * sinf((float)(2.0 * M_PI * 1000.0 * ((vi * 30 + b) * N + i) / 96000.0))
				        + 0.45f * sinf((float)(2.0 * M_PI *  150.0 * ((vi * 30 + b) * N + i) / 96000.0));
				if (s >  1.0f) s =  1.0f;
				if (s < -1.0f) s = -1.0f;
				music[i * 2] = s; music[i * 2 + 1] = s;
			}
			cannoli_dsp_process_f32(&d, music, out, N);
			for (int i = 0; i < N; i++) {
				double a = fabs((double)out[i]);
				if (a > worst_down) worst_down = a;
				assert(a <= 0.995);
			}
		}
	}

	printf("[PASS] mute_vol0_thermal_and_stepdown_ultrasound (vol0=%.4f, mute=0, t1_cap=%.4f, stepdown_peak=%.4f)\n",
	       amp_vol0, expect_t1, worst_down);
}

static void test_voleq_20ms_smoothing(void)
{
	static cannoli_dsp_t d;
	cannoli_dsp_init(&d, 96000.0);

	echo_dsp_state_t st;
	echo_dsp_state_defaults(&st);
	st.volume = 2.0f / 30.0f; /* L_eff = 10.0 */
	cannoli_dsp_apply_state(&d, &st, 0);
	cannoli_dsp_reset(&d);
	assert(fabs(d.voleq_L_cur - 10.0) < 1e-6);

	/* Jump to step 3 (L_eff = 20.0): must glide over multiple frames, not jump in 1 frame. */
	st.volume = 3.0f / 30.0f;
	st.seq += 2;
	cannoli_dsp_apply_state(&d, &st, 0);
	assert(fabs(d.voleq_L_cur - 10.0) < 1e-6);
	assert(fabs(d.voleq_L_target - 20.0) < 1e-6);

	float zero[768 * 2];
	float out[768];
	memset(zero, 0, sizeof(zero));

	/* Frame 1 (8 ms): ~10 + 10 * (1 - exp(-8/20)) = ~13.30. */
	cannoli_dsp_process_f32(&d, zero, out, 768);
	double l1 = d.voleq_L_cur;
	assert(l1 > 12.5 && l1 < 14.0);

	/* Frame 2 & 3: strictly advancing smoothly toward 20.0. */
	cannoli_dsp_process_f32(&d, zero, out, 768);
	double l2 = d.voleq_L_cur;
	cannoli_dsp_process_f32(&d, zero, out, 768);
	double l3 = d.voleq_L_cur;
	assert(l2 > l1 + 1.0 && l3 > l2 + 0.8 && l3 < 18.5);

	/* Settle within 30 frames (240 ms) to exact target 20.0. */
	for (int b = 0; b < 30; b++)
		cannoli_dsp_process_f32(&d, zero, out, 768);
	assert(d.voleq_L_cur == 20.0);

	printf("[PASS] voleq_20ms_smoothing (10.0 -> %.2f -> %.2f -> %.2f -> %.1f)\n",
	       l1, l2, l3, d.voleq_L_cur);
}

static void test_bypass_toggle_clickfree(void)
{
	static cannoli_dsp_t d;
	cannoli_dsp_init(&d, 96000.0);

	echo_dsp_state_t st;
	echo_dsp_state_defaults(&st);
	st.volume = 1.0f;
	st.seq = 2;
	cannoli_dsp_apply_state(&d, &st, 0);
	cannoli_dsp_reset(&d);

	enum { N = 768 };
	float in[N * 2];
	float out[N];
	size_t idx = 0;
	float prev = 0.0f;
	int warmed = 0;
	double max_step_on = 0.0, max_step_off = 0.0;

	/* Steady 200 Hz active sine for 12 frames. */
	for (int b = 0; b < 12; b++) {
		for (int i = 0; i < N; i++) {
			float s = 0.7f * sinf((float)(2.0 * M_PI * 200.0 * (double)idx / 96000.0));
			in[i * 2] = s; in[i * 2 + 1] = s;
			idx++;
		}
		cannoli_dsp_process_f32(&d, in, out, N);
		prev = out[N - 1];
		warmed = 1;
	}

	/* Toggle bypass ON mid-stream on full-scale active audio. */
	st.flags = ECHO_DSP_FLAG_BYPASS;
	st.seq += 2;
	cannoli_dsp_apply_state(&d, &st, 0);
	for (int b = 0; b < 10; b++) {
		for (int i = 0; i < N; i++) {
			float s = 0.7f * sinf((float)(2.0 * M_PI * 200.0 * (double)idx / 96000.0));
			in[i * 2] = s; in[i * 2 + 1] = s;
			idx++;
		}
		cannoli_dsp_process_f32(&d, in, out, N);
		for (int i = 0; i < N; i++) {
			if (warmed) {
				double step = fabs((double)out[i] - (double)prev);
				if (step > max_step_on) max_step_on = step;
			}
			prev = out[i];
		}
	}
	assert(d.bypass_active == 1);
	assert(max_step_on < 0.025);

	/* Toggle bypass OFF mid-stream on active audio. */
	st.flags = 0;
	st.seq += 2;
	cannoli_dsp_apply_state(&d, &st, 0);
	for (int b = 0; b < 10; b++) {
		for (int i = 0; i < N; i++) {
			float s = 0.7f * sinf((float)(2.0 * M_PI * 200.0 * (double)idx / 96000.0));
			in[i * 2] = s; in[i * 2 + 1] = s;
			idx++;
		}
		cannoli_dsp_process_f32(&d, in, out, N);
		for (int i = 0; i < N; i++) {
			double step = fabs((double)out[i] - (double)prev);
			if (step > max_step_off) max_step_off = step;
			prev = out[i];
		}
	}
	assert(d.bypass_active == 0);
	assert(max_step_off < 0.025);

	printf("[PASS] bypass_toggle_clickfree (on_max_step=%.5f, off_max_step=%.5f)\n",
	       max_step_on, max_step_off);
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
	test_limiter_release_time_constants();
	test_limiters_thermal_uspd_and_bypass();
	test_bypass_toggle_clickfree();
	test_ultrasound_presence_tone();
	test_mute_vol0_thermal_and_stepdown_ultrasound();
	test_nan_inf_controls();
	printf("ALL CANNOLI DSP TESTS PASSED\n");
	return 0;
}
