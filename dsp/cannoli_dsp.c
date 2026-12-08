/*
 * cannoli_dsp.c — 96 kHz playback DSP for Echo Dot 5th Gen (cannoli).
 *
 * Board profile on top of edsp_core: volume curve, VolEQ fit, DriverEQ, limiter
 * tuning, USPD headroom, and the post-FBL ultrasound presence tone. Chain:
 *   Volume (8 ms ramp) -> UserEQ + SpeechCut -> VolEQ -> 10-section DriverEQ
 *   -> 4-band MBLimiter (200/900/5000 Hz) -> Fullband Limiter (-0.1 dBFS)
 *   -> Mono downmix 0.5*(L+R) -> Optional ultrasound tone.
 */
#include "cannoli_dsp.h"

#include <string.h>

#define N CANNOLI_DSP_FRAME

/* Limiter ceilings (dBFS) and absolute thermal caps (tiers 0..3). */
#define FBL_DEFAULT_DB (-0.1)
static const double band_lim_db[EDSP_BANDS] = { -2.0, -1.0, -1.0, -1.0 };
static const double thermal_cap_db[4]       = {  0.0, -2.0, -3.0, -5.0 };

/* VolEQ staircase breakpoints in 1/30 dial steps. */
static const double voleq_bp[EDSP_VOLEQ_STEPS] = { 2.0, 4.0, 5.0, 7.0, 8.0, 11.0, 14.0, 16.0, 20.0 };

/* ---------- Continuous C1 Fritsch-Butland volume curve ---------- */

static const double k_music_pct[CANNOLI_VOL_STEPS + 1] = {
	 0.0,  5.0,  8.0, 15.0, 20.0, 26.0, 32.0, 40.0, 45.0, 51.0, 56.0,
	60.0, 65.0, 68.0, 70.0, 73.0, 78.0, 82.0, 87.0, 89.0, 90.0,
	91.0, 92.0, 93.0, 94.0, 95.0, 96.0, 97.0, 98.0, 99.0, 100.0
};

static void vol_hermite_build(double y[CANNOLI_VOL_STEPS + 1],
                              double d[CANNOLI_VOL_STEPS + 1],
                              double *nexp_out)
{
	double dl[CANNOLI_VOL_STEPS + 1];
	memset(dl, 0, sizeof(dl));
	y[0] = 0.0;
	d[0] = 0.0;

	for (int k = 1; k <= CANNOLI_VOL_STEPS; k++)
		y[k] = (k_music_pct[k] - 100.0) * 0.5; /* exact 0.5 dB per percent */
	for (int k = 1; k < CANNOLI_VOL_STEPS; k++)
		dl[k] = y[k + 1] - y[k];

	/* Fritsch-Butland harmonic mean slopes: provably monotone on every interval. */
	for (int k = 2; k < CANNOLI_VOL_STEPS; k++) {
		d[k] = (dl[k - 1] * dl[k] <= 0.0)
			? 0.0
			: (2.0 / (1.0 / dl[k - 1] + 1.0 / dl[k]));
	}

	/* Right endpoint: clamped three-point slope. */
	double e = 0.5 * (3.0 * dl[CANNOLI_VOL_STEPS - 1] - dl[CANNOLI_VOL_STEPS - 2]);
	d[CANNOLI_VOL_STEPS] = edsp_clamp(e, 0.0, 3.0 * dl[CANNOLI_VOL_STEPS - 1]);

	/* Left endpoint (step 1): steepest slope keeping alpha^2 + beta^2 <= 9. */
	double beta = (dl[1] > 0.0) ? (d[2] / dl[1]) : 0.0;
	double rem  = 9.0 - beta * beta;
	d[1] = dl[1] * sqrt(rem > 0.0 ? rem : 0.0);

	*nexp_out = d[1] * (M_LN10 / 20.0);
}

static double vol_eval_db(const double y[CANNOLI_VOL_STEPS + 1],
                          const double d[CANNOLI_VOL_STEPS + 1],
                          double nexp, double x)
{
	if (!isfinite(x) || !(x > 0.0))
		return -INFINITY;
	if (x >= 1.0)
		return 0.0;

	const double x1 = 1.0 / (double)CANNOLI_VOL_STEPS;
	if (x < x1)
		return y[1] + 20.0 * nexp * log10(x / x1); /* C1 power-law fade to -inf */

	double s = x * (double)CANNOLI_VOL_STEPS;
	int k = (int)s;
	if (k < 1) k = 1;
	if (k > CANNOLI_VOL_STEPS - 1) k = CANNOLI_VOL_STEPS - 1;

	double t  = s - (double)k;
	double t2 = t * t;
	double t3 = t2 * t;
	return (2.0 * t3 - 3.0 * t2 + 1.0) * y[k]
	     + (t3 - 2.0 * t2 + t) * d[k]
	     + (-2.0 * t3 + 3.0 * t2) * y[k + 1]
	     + (t3 - t2) * d[k + 1];
}

static double vol_eval_pct(const double y[CANNOLI_VOL_STEPS + 1],
                           const double d[CANNOLI_VOL_STEPS + 1],
                           double nexp, double x)
{
	if (!isfinite(x) || !(x > 0.0))
		return 0.0;
	if (x >= 1.0)
		return 100.0;

	const double x1 = 1.0 / (double)CANNOLI_VOL_STEPS;
	if (x < x1)
		return k_music_pct[1] * (x / x1);

	double db = vol_eval_db(y, d, nexp, x);
	return edsp_clamp(100.0 + 2.0 * db, 0.0, 100.0);
}

double cannoli_volume_db(float x)
{
	double y[CANNOLI_VOL_STEPS + 1];
	double d[CANNOLI_VOL_STEPS + 1];
	double nexp = 0.0;
	vol_hermite_build(y, d, &nexp);
	return vol_eval_db(y, d, nexp, (double)x);
}

double cannoli_volume_pct(float x)
{
	double y[CANNOLI_VOL_STEPS + 1];
	double d[CANNOLI_VOL_STEPS + 1];
	double nexp = 0.0;
	vol_hermite_build(y, d, &nexp);
	return vol_eval_pct(y, d, nexp, (double)x);
}

double cannoli_voleq_eff_level(float x)
{
	return edsp_voleq_level(x, voleq_bp);
}

/* ---------- Stage parameterization ---------- */

static void design_voleq(cannoli_dsp_t *d, double L)
{
	double fs = d->sample_rate;
	double Lc = edsp_clamp(L, 10.0, 100.0);
	double u  = (Lc < 60.0) ? (60.0 - Lc) : 0.0;

	double raw_ls = 0.2202807 * u + 6.266975e-6 * pow(u, 3.462377);
	double raw_hs = 0.3370916 * raw_ls - 0.0253678 * 0.3 * edsp_softplus((Lc - 58.74426) / 0.3);
	double g_ls   = raw_ls * 0.9895114591969686;
	double g_hs   = raw_hs * 1.0181882375299187;

	edsp_biquad_rbj(&d->voleq[0], EDSP_RBJ_LS, fs,  106.68141696691688, g_ls, 0.39857133556441493);
	edsp_biquad_rbj(&d->voleq[1], EDSP_RBJ_HS, fs, 9783.36888724556,    g_hs, 0.787563776888482);
}

static void init_driver_eq(cannoli_dsp_t *d)
{
	/*
	 * 10-section RBJ parametric cascade fitted natively at 96 kHz
	 * (0.108 dB RMS, 0.351 dB max, 0.022 dB bass RMS, max pole radius 0.998554).
	 */
	static const double k_gain_db = 2.69205879151573;
	static const struct {
		int    type;
		double fc;
		double q;
		double gain_db;
	} secs[CANNOLI_DSP_DRIVER_SECS] = {
		{ EDSP_RBJ_HP,    51.79678185094456,  0.8983814743902288,   0.0                 },
		{ EDSP_RBJ_LS,   150.7115826463332,   1.5978142851519717, +10.592344712831421   },
		{ EDSP_RBJ_HS,   757.655561707145,    1.1284290653306899,  -3.204948063769997   },
		{ EDSP_RBJ_PK,  7679.828888738224,    0.8808722913098371, +13.188595279784424   },
		{ EDSP_RBJ_PK,  8410.32725139269,     3.4441339874847343,  -9.587498086258561   },
		{ EDSP_RBJ_PK,  3135.0282085673343,   1.6529492008415405,  -8.10029462263244    },
		{ EDSP_RBJ_PK, 14762.223382153927,    1.885105289986949,   -3.7493535700193337  },
		{ EDSP_RBJ_PK,   120.16017905927431,  2.2485241339978863,  +3.2899887147986075  },
		{ EDSP_RBJ_PK,  2509.4012380012628,   3.56239289134884,    -2.317685817944936   },
		{ EDSP_RBJ_PK,  1038.3682885178866,   1.0298656077159625,  +2.537527332958947   },
	};

	double k = edsp_db_to_lin(k_gain_db);
	for (size_t i = 0; i < CANNOLI_DSP_DRIVER_SECS; i++) {
		edsp_biquad_rbj(&d->driver[i], secs[i].type, d->sample_rate,
		                secs[i].fc, secs[i].gain_db, secs[i].q);
	}
	d->driver[0].b0 *= k;
	d->driver[0].b1 *= k;
	d->driver[0].b2 *= k;
}

/* USPD FBL ceiling by volume bucket: <= 80 %, 81-90 %, 91-100 %. */
static double uspd_fbl_db_for_vol(const cannoli_dsp_t *d, float vol)
{
	double pct = vol_eval_pct(d->vol_y, d->vol_d, d->vol_nexp, (double)vol);
	int p = (int)lrint(pct);
	if (p < 1) p = 1;
	if (p > 100) p = 100;
	int idx = (p - 1) / 10;
	if (idx <= 7) return -2.23;
	if (idx == 8) return -1.5;
	return -1.0;
}

static double compute_us_target_amp(const cannoli_dsp_t *d, bool muted)
{
	if (d->us_want_hz == 0 || muted)
		return 0.0;
	double fbl_base_db = edsp_thermal_db(FBL_DEFAULT_DB, thermal_cap_db, d->ctl.thermal);
	double uspd_db     = uspd_fbl_db_for_vol(d, d->ctl.vol);
	double uspd_eff_db = (uspd_db < fbl_base_db) ? uspd_db : fbl_base_db;
	double amp = edsp_db_to_lin(fbl_base_db) - edsp_db_to_lin(uspd_eff_db);
	return (amp > 0.0) ? amp : 0.0;
}

static void update_limiter_ceilings(cannoli_dsp_t *d)
{
	edsp_mbl_set_ceilings(d->band_lim, band_lim_db, thermal_cap_db, d->ctl.thermal);

	/*
	 * FBL ceiling: min(-0.1, thermal cap), minus headroom for any active or fading
	 * ultrasound tone so (music + tone) never exceeds the thermal-capped ceiling.
	 */
	double fbl_base_lin = edsp_db_to_lin(edsp_thermal_db(FBL_DEFAULT_DB, thermal_cap_db, d->ctl.thermal));
	double full_lin     = fbl_base_lin;
	if (d->us_fbl_active) {
		double max_us  = (d->us_gain > d->us_target_amp) ? d->us_gain : d->us_target_amp;
		double us_ceil = fbl_base_lin - max_us;
		if (us_ceil < 0.031628) /* -30 dB safety floor */
			us_ceil = 0.031628;
		if (us_ceil < full_lin)
			full_lin = us_ceil;
	}
	d->full_lim.ceiling = full_lin;
}

static void reset_dsp_filters(cannoli_dsp_t *d)
{
	edsp_cascade_reset(d->usereq, EDSP_USEREQ_SECS);
	edsp_cascade_reset(d->voleq, CANNOLI_DSP_VOLEQ_SECS);
	edsp_cascade_reset(d->driver, CANNOLI_DSP_DRIVER_SECS);
	edsp_mbl_reset(&d->lim_xover, d->band_lim);
	edsp_limiter_reset(&d->full_lim);

	/* Restart and bypass toggles fade the ultrasound tone in from silence. */
	d->us_cur_hz    = 0;
	d->us_gain      = 0.0;
	d->us_phase     = 0.0;
	d->us_phase_inc = 0.0;
	if (d->us_fbl_active && d->us_target_amp == 0.0) {
		d->us_fbl_active = false;
		update_limiter_ceilings(d);
	}
}

/* ---------- Frame processing ---------- */

static void set_us_freq(cannoli_dsp_t *d, uint32_t hz)
{
	d->us_cur_hz    = hz;
	d->us_phase     = 0.0;
	d->us_phase_inc = (hz > 0) ? (2.0 * M_PI * (double)hz / d->sample_rate) : 0.0;
}

/* Mono downmix plus the post-FBL presence tone (fades down before any frequency switch). */
static void downmix_ultrasound(cannoli_dsp_t *d, float *out)
{
	if (d->us_target_amp == 0.0 && d->us_gain == 0.0) {
		if (d->us_cur_hz != d->us_want_hz)
			set_us_freq(d, d->us_want_hz);
		edsp_downmix(out, d->frame_lr, N);
		return;
	}

	const double alpha  = d->us_fade_alpha;
	const double two_pi = 2.0 * M_PI;
	for (size_t i = 0; i < N; i++) {
		double m = 0.5 * (d->frame_lr[i][0] + d->frame_lr[i][1]);

		double want_amp = d->us_target_amp;
		if (d->us_want_hz != d->us_cur_hz) {
			want_amp = 0.0;
			if (d->us_gain < 1e-5) {
				d->us_gain = 0.0;
				set_us_freq(d, d->us_want_hz);
				if (d->us_cur_hz != 0)
					want_amp = d->us_target_amp;
			}
		}

		if (d->us_cur_hz != 0) {
			if (want_amp == 0.0 && d->us_gain < 1e-5) {
				d->us_gain = 0.0;
			} else {
				d->us_gain += (want_amp - d->us_gain) * alpha;
				m += d->us_gain * cos(d->us_phase);
				d->us_phase += d->us_phase_inc;
				if (d->us_phase >= two_pi)
					d->us_phase -= two_pi;
			}
		}

		out[i] = (float)edsp_clamp(m, -1.0, 1.0);
	}

	/* Release the USPD FBL headroom once the fade-out reaches silence. */
	if (d->us_target_amp == 0.0 && d->us_gain == 0.0 && d->us_fbl_active) {
		d->us_fbl_active = false;
		update_limiter_ceilings(d);
	}
}

static void process_frame(void *ctx, const float (*in)[EDSP_CH], float *out)
{
	cannoli_dsp_t *d = ctx;
	for (size_t i = 0; i < N; i++) {
		d->frame_lr[i][0] = (double)in[i][0];
		d->frame_lr[i][1] = (double)in[i][1];
	}

	/* 1. Master volume: 8 ms linear ramp across the frame. */
	edsp_gain_ramp(d->frame_lr, d->frame_lr, N, N, d->vol_gain, d->vol_target);
	d->vol_gain = d->vol_target;
	edsp_bypass_fade_in(&d->ctl, d->frame_lr);

	if (d->ctl.bypass_active) {
		edsp_downmix(out, d->frame_lr, N);
	} else {
		/* 2-4. UserEQ + SpeechCut, gliding VolEQ, DriverEQ. */
		edsp_cascade_run(d->usereq, EDSP_USEREQ_SECS, d->frame_lr, N);
		if (edsp_voleq_glide(&d->ctl))
			design_voleq(d, d->ctl.voleq_cur);
		edsp_cascade_run(d->voleq, CANNOLI_DSP_VOLEQ_SECS, d->frame_lr, N);
		edsp_cascade_run(d->driver, CANNOLI_DSP_DRIVER_SECS, d->frame_lr, N);

		/* 5-6. Stereo-linked MBLimiter, then FBL (tracking any fading tone headroom). */
		edsp_mbl_run(&d->lim_xover, d->band_lim, d->frame_lr, d->band_lr, d->lim_scratch, N);
		if (d->us_fbl_active)
			update_limiter_ceilings(d);
		edsp_limiter_run(&d->full_lim, d->frame_lr, d->lim_scratch, N);

		/* 7-8. Mono downmix + ultrasound presence tone. */
		downmix_ultrasound(d, out);
	}

	if (edsp_bypass_fade_out(&d->ctl, out))
		reset_dsp_filters(d);
}

/* ---------- Public API ---------- */

void cannoli_dsp_init(cannoli_dsp_t *d, double sample_rate)
{
	memset(d, 0, sizeof(*d));
	d->sample_rate   = (sample_rate > 0.0) ? sample_rate : (double)CANNOLI_DSP_RATE;
	d->us_fade_alpha = 1.0 - exp(-1.0 / (0.02 * d->sample_rate));
	vol_hermite_build(d->vol_y, d->vol_d, &d->vol_nexp);
	edsp_ctl_init(&d->ctl, d->sample_rate, N, voleq_bp);
	edsp_io_init(&d->io, N);
	init_driver_eq(d);

	static const double lim_fc[3]  = { 200.0, 900.0, 5000.0 };
	static const double lim_rel[4] = { 500.0, 300.0,  200.0, 200.0 };

	edsp_xover4_init(&d->lim_xover, lim_fc, d->sample_rate);
	for (int b = 0; b < EDSP_BANDS; b++)
		edsp_limiter_init(&d->band_lim[b], EDSP_REL_ONE_POLE, band_lim_db[b],
		                  CANNOLI_DSP_MBL_LA, 0, lim_rel[b], d->sample_rate);
	edsp_limiter_init(&d->full_lim, EDSP_REL_ONE_POLE, FBL_DEFAULT_DB,
	                  CANNOLI_DSP_FBL_LA, 3 /* 24 ms */, 8.0, d->sample_rate);

	echo_dsp_state_t def;
	echo_dsp_state_defaults(&def);
	cannoli_dsp_apply_state(d, &def, 0);
	d->vol_gain = d->vol_target;
}

void cannoli_dsp_reset(cannoli_dsp_t *d)
{
	reset_dsp_filters(d);
	d->vol_gain = d->vol_target;
	if (edsp_ctl_reset(&d->ctl))
		design_voleq(d, d->ctl.voleq_cur);
	edsp_io_reset(&d->io);
}

void cannoli_dsp_apply_state(cannoli_dsp_t *d, const echo_dsp_state_t *st, int thermal_tier)
{
	if (!st)
		return;
	unsigned chg = edsp_ctl_apply(&d->ctl, st, thermal_tier);
	const bool muted = (d->ctl.flags & ECHO_DSP_FLAG_MUTE) != 0;

	if (chg & (EDSP_CHG_VOL | EDSP_CHG_MUTE)) {
		d->vol_target = (muted || d->ctl.vol <= 0.0f)
			? 0.0
			: edsp_gain_from_db(vol_eval_db(d->vol_y, d->vol_d, d->vol_nexp, (double)d->ctl.vol));
	}
	if (chg & EDSP_CHG_VOLEQ)
		design_voleq(d, d->ctl.voleq_cur);
	if (chg & EDSP_CHG_TONE)
		edsp_usereq_design(d->usereq, d->sample_rate, d->ctl.bass, d->ctl.mid, d->ctl.treble,
		                   (d->ctl.flags & ECHO_DSP_FLAG_SPEECH_CUT) != 0);

	/* Ultrasound: 0 or [24000..44000] Hz strictly below Nyquist. */
	uint32_t us_hz = st->ultrasound_hz;
	if (us_hz != 0 &&
	    (us_hz < ECHO_DSP_US_MIN_HZ || us_hz > ECHO_DSP_US_MAX_HZ ||
	     2.0 * (double)us_hz >= d->sample_rate)) {
		us_hz = 0;
	}

	bool ceilings_dirty = (chg & (EDSP_CHG_VOL | EDSP_CHG_MUTE | EDSP_CHG_THERMAL)) != 0;
	if (us_hz != d->us_want_hz || ceilings_dirty) {
		d->us_want_hz    = us_hz;
		d->us_target_amp = compute_us_target_amp(d, muted);
		if (d->us_target_amp > 0.0) {
			if (!d->us_fbl_active) {
				d->us_fbl_active = true;
				ceilings_dirty = true;
			}
		} else if (d->us_fbl_active && d->us_gain == 0.0) {
			/* Otherwise keep the headroom until the running tone has faded out. */
			d->us_fbl_active = false;
			ceilings_dirty = true;
		}
	}

	if (ceilings_dirty)
		update_limiter_ceilings(d);
}

void cannoli_dsp_process_s16_to_s16(cannoli_dsp_t *d, const int16_t *in_lr, int16_t *out_lr, size_t frames)
{
	edsp_io_run(&d->io, process_frame, d, in_lr, EDSP_S16, out_lr, EDSP_S16, frames);
}

void cannoli_dsp_process_s32_to_s16(cannoli_dsp_t *d, const int32_t *in_lr, int16_t *out_lr, size_t frames)
{
	edsp_io_run(&d->io, process_frame, d, in_lr, EDSP_S32, out_lr, EDSP_S16, frames);
}

void cannoli_dsp_process_f32(cannoli_dsp_t *d, const float *in_lr, float *out_mono, size_t frames)
{
	edsp_io_run(&d->io, process_frame, d, in_lr, EDSP_F32, out_mono, EDSP_F32, frames);
}
