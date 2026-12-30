/*
 * crown_dsp.c — 48 kHz stereo playback DSP for Echo Show 8 1st Gen (crown).
 *
 * Clean-room board profile on top of edsp_core for dual 2" full-range stereo
 * drivers fed via MT8163 AFE -> RT5616 (S24_LE stereo). Chain:
 *   Volume (5 ms exponential ramp; separate speaker & headphone curves)
 *   -> UserEQ + SpeechCut
 *   -> 4-band stereo-linked MBCompressor (80/220/4000 Hz)
 *   -> VolEQ (loudness shelves + single sliding LR4 HPF 35..60 Hz, 20 ms glide)
 *   -> 4-section DriverEQ (baffle-step, warmth, presence, air shelf)
 *   -> 4-band stereo-linked MBLimiter (80/220/4000 Hz, 160/140/60/30 ms release)
 *   -> Stereo-linked Fullband Limiter DriverFBL_LR (-1.0 dBFS, 40 ms release)
 *   -> Independent stereo L/R clamp.
 */
#include "crown_dsp.h"

#include <string.h>

#define N CROWN_DSP_FRAME

/* 1/e time-constant decay base (0.37) for the per-frame MBC detector. */
#define DECAY_BASE 0.37

/* Limiter ceilings (dBFS) and absolute thermal caps (tiers 0..3). */
#define FBL_DEFAULT_DB (-1.0)
static const double band_lim_db[EDSP_BANDS] = { -8.0, -6.0, -2.0, -3.0 };
static const double thermal_cap_db[4]       = {  0.0, -3.0, -6.0, -12.0 };

/* VolEQ staircase breakpoints in 1/30 dial steps. */
static const double voleq_bp[EDSP_VOLEQ_STEPS] = { 2.0, 3.0, 4.0, 6.0, 8.0, 10.0, 13.0, 16.0, 20.0 };

/* ---------- Continuous perceptual volume curves ---------- */

static const double VOL_X1 = 1.0 / 30.0;

/* Calibrated speaker curve (~-32.5 dB @ 1/30, -14.7 dB @ 10/30, -8.3 dB @ 15/30, 0 dB @ 30/30). */
static double spk_vol_db(double x)
{
	double u = 1.0 - x;
	return -4.0 * u - 19.0 * u * u - 12.0 * u * u * u;
}

static double spk_vol_slope(double x)
{
	double u = 1.0 - x;
	return 4.0 + 38.0 * u + 36.0 * u * u;
}

/* Linear-in-dB headphone curve (~-39.1 dB @ 1/30, -19.6 dB @ 15/30, 0 dB @ 30/30). */
static double hp_vol_db(double x)
{
	double u = 1.0 - x;
	return -38.0 * u - 2.5 * u * u;
}

static double hp_vol_slope(double x)
{
	double u = 1.0 - x;
	return 38.0 + 5.0 * u;
}

double crown_volume_db(float xf)
{
	double x = (double)xf;
	if (!isfinite(x) || !(x > 0.0))
		return -INFINITY;
	if (x >= VOL_X1)
		return spk_vol_db(x > 1.0 ? 1.0 : x);
	/* C1 power-law join below 1/30 reaching -inf smoothly at 0. */
	double d1 = spk_vol_db(VOL_X1);
	double n  = spk_vol_slope(VOL_X1) * VOL_X1 * M_LN10 / 20.0;
	return d1 + 20.0 * n * log10(x / VOL_X1);
}

double crown_headphone_volume_db(float xf)
{
	double x = (double)xf;
	if (!isfinite(x) || !(x > 0.0))
		return -INFINITY;
	if (x >= VOL_X1)
		return hp_vol_db(x > 1.0 ? 1.0 : x);
	double d1 = hp_vol_db(VOL_X1);
	double n  = hp_vol_slope(VOL_X1) * VOL_X1 * M_LN10 / 20.0;
	return d1 + 20.0 * n * log10(x / VOL_X1);
}

double crown_volume_pct(float xf)
{
	double x = (double)xf;
	if (!isfinite(x) || !(x > 0.0))
		return 0.0;
	if (x >= 1.0)
		return 100.0;
	return 100.0 * x;
}

double crown_voleq_eff_level(float x)
{
	return edsp_voleq_level(x, voleq_bp);
}

/* ---------- 4-band stereo-linked MBCompressor (80 / 220 / 4000 Hz) ---------- */

static void mbcomp_init(crown_mbcomp_t *m, double fs)
{
	static const double fc[3]  = { 80.0, 220.0, 4000.0 };
	static const double att[4] = { 80.0, 80.0, 200.0, 200.0 };
	static const double rel[4] = { 600.0, 600.0, 800.0, 800.0 };

	edsp_xover4_init(&m->xover, fc, fs);

	const double frame_ms = (double)N * 1000.0 / fs;
	for (int b = 0; b < EDSP_BANDS; b++) {
		m->band[b].thresh_db  = -6.0;
		m->band[b].thresh_pow = pow(10.0, -6.0 / 10.0);
		m->band[b].slope      = 0.05 * (1.0 - 1.0 / 2.0); /* 2:1 RMS ratio */
		m->band[b].att_co     = 1.0 - pow(DECAY_BASE, frame_ms / att[b]);
		m->band[b].rel_co     = 1.0 - pow(DECAY_BASE, frame_ms / rel[b]);
		m->band[b].power      = 0.0;
		m->band[b].prev_gain  = 1.0;
	}
}

static void mbcomp_reset(crown_mbcomp_t *m)
{
	edsp_xover4_reset(&m->xover);
	for (int b = 0; b < EDSP_BANDS; b++) {
		m->band[b].power     = 0.0;
		m->band[b].prev_gain = 1.0;
	}
}

static void mbcomp_run(crown_mbcomp_t *m, edsp_lr_t *frame, edsp_lr_t *bands)
{
	edsp_xover4_split(&m->xover, frame, bands, N);

	for (int b = 0; b < EDSP_BANDS; b++) {
		crown_comp_band_t *st = &m->band[b];
		edsp_lr_t *x = bands + (size_t)b * N;
		double acc = 0.0;
		for (size_t i = 0; i < N; i++)
			acc += x[i][0] * x[i][0] + x[i][1] * x[i][1];

		/* Stereo link: average of the L and R mean-square powers preserves L/R balance. */
		double p_inst = acc / (double)(N * EDSP_CH);
		double co = (p_inst > st->power) ? st->att_co : st->rel_co;
		st->power += (p_inst - st->power) * co;
		if (st->power < 1e-18)
			st->power = 0.0;

		double gain = 1.0;
		if (st->power > st->thresh_pow) {
			double lvl_db = 10.0 * log10(st->power);
			gain = pow(10.0, st->slope * (st->thresh_db - lvl_db));
		}

		/* Linear ramp from the previous frame's gain over the first N/2 samples, then flat. */
		edsp_gain_ramp(x, x, N, N / 2, st->prev_gain, gain);
		st->prev_gain = gain;
	}

	edsp_bands_sum(frame, bands, N);
}

/* ---------- Stage parameterization ---------- */

static void design_voleq(crown_dsp_t *d, double L)
{
	double fs = d->sample_rate;
	double Lc = edsp_clamp(L, 10.0, 100.0);
	double u  = (Lc < 60.0) ? ((60.0 - Lc) / 50.0) : 0.0;

	/* Gentle equal-loudness bass/treble lift at quiet volumes; flat above L = 60. */
	double g_ls = 6.0 * u;
	double g_hs = 2.0 * u;

	/* Single 4th-order LR4 protective sub-sonic HPF: 35 Hz at low volume -> 60 Hz at max volume. */
	double fc_hp = 35.0 + 10.0 * edsp_smoothstep((Lc - 50.0) / 20.0)
	                    + 15.0 * edsp_smoothstep((Lc - 75.0) / 25.0);

	edsp_biquad_rbj(&d->voleq[0], EDSP_RBJ_LS, fs,   100.0, g_ls, 0.55);
	edsp_biquad_rbj(&d->voleq[1], EDSP_RBJ_HS, fs, 10000.0, g_hs, M_SQRT1_2);
	edsp_biquad_rbj(&d->voleq[2], EDSP_RBJ_HP, fs,   fc_hp,  0.0, M_SQRT1_2);
	edsp_biquad_rbj(&d->voleq[3], EDSP_RBJ_HP, fs,   fc_hp,  0.0, M_SQRT1_2);
}

static void init_driver_eq(crown_dsp_t *d)
{
	/*
	 * 4-section parametric enclosure EQ for dual 2" stereo drivers + passive
	 * radiator at 48 kHz (VolEQ owns the single protective LR4 HPF so there is
	 * no stacked 48 dB/oct rolloff):
	 *   - lower-mid baffle-step compensation @ 320 Hz (-2.0 dB)
	 *   - gentle enclosure warmth @ 95 Hz (+2.0 dB)
	 *   - upper-mid presence clarity @ 3.2 kHz (+1.5 dB)
	 *   - gentle top-end dispersion shelf @ 11 kHz (+1.5 dB)
	 */
	static const struct {
		int    type;
		double fc;
		double gain_db;
		double q;
	} secs[CROWN_DSP_DRIVER_SECS] = {
		{ EDSP_RBJ_PK,   320.0, -2.0, 1.10      },
		{ EDSP_RBJ_PK,    95.0, +2.0, 1.00      },
		{ EDSP_RBJ_PK,  3200.0, +1.5, 1.20      },
		{ EDSP_RBJ_HS, 11000.0, +1.5, M_SQRT1_2 },
	};
	for (size_t i = 0; i < CROWN_DSP_DRIVER_SECS; i++) {
		edsp_biquad_rbj(&d->driver[i], secs[i].type, d->sample_rate,
		                secs[i].fc, secs[i].gain_db, secs[i].q);
	}
}

static void reset_dsp_filters(crown_dsp_t *d)
{
	edsp_cascade_reset(d->usereq, EDSP_USEREQ_SECS);
	mbcomp_reset(&d->mbcomp);
	edsp_cascade_reset(d->voleq, CROWN_DSP_VOLEQ_SECS);
	edsp_cascade_reset(d->driver, CROWN_DSP_DRIVER_SECS);
	edsp_mbl_reset(&d->lim_xover, d->band_lim);
	edsp_limiter_reset(&d->full_lim);
}

/* ---------- Frame processing ---------- */

/* 5 ms per-sample exponential approach toward vol_target. */
static void volume_run(crown_dsp_t *d)
{
	const double target = d->vol_target;
	const double ramp   = d->vol_ramp_co;
	double g = d->vol_gain;

	if (g == target) {
		edsp_gain_apply(d->frame_lr, d->frame_lr, N, target);
		return;
	}
	for (size_t i = 0; i < N; i++) {
		g += (target - g) * ramp;
		if (target == 0.0 && g < 1e-9)
			g = 0.0;
		d->frame_lr[i][0] *= g;
		d->frame_lr[i][1] *= g;
	}
	if (fabs(target - g) < 1e-12)
		g = target;
	d->vol_gain = g;
}

static void process_frame(void *ctx, const float (*in)[EDSP_CH], float (*out)[EDSP_CH])
{
	crown_dsp_t *d = ctx;
	for (size_t i = 0; i < N; i++) {
		d->frame_lr[i][0] = (double)in[i][0];
		d->frame_lr[i][1] = (double)in[i][1];
	}

	volume_run(d);
	edsp_bypass_fade_in(&d->ctl, d->frame_lr);

	if (d->ctl.bypass_active) {
		edsp_clamp_lr(out, d->frame_lr, N);
	} else {
		edsp_cascade_run(d->usereq, EDSP_USEREQ_SECS, d->frame_lr, N);
		mbcomp_run(&d->mbcomp, d->frame_lr, d->band_lr);
		if (edsp_voleq_glide(&d->ctl))
			design_voleq(d, d->ctl.voleq_cur);
		edsp_cascade_run(d->voleq, CROWN_DSP_VOLEQ_SECS, d->frame_lr, N);
		edsp_cascade_run(d->driver, CROWN_DSP_DRIVER_SECS, d->frame_lr, N);
		edsp_mbl_run(&d->lim_xover, d->band_lim, d->frame_lr, d->band_lr, d->lim_scratch, N);
		edsp_limiter_run(&d->full_lim, d->frame_lr, d->lim_scratch, N);
		edsp_clamp_lr(out, d->frame_lr, N);
	}

	if (edsp_bypass_fade_out_lr(&d->ctl, out))
		reset_dsp_filters(d);
}

/* ---------- Public API ---------- */

void crown_dsp_init(crown_dsp_t *d, double sample_rate)
{
	memset(d, 0, sizeof(*d));
	d->sample_rate = (sample_rate > 0.0) ? sample_rate : (double)CROWN_DSP_RATE;
	d->vol_ramp_co = 1.0 - exp(-1000.0 / (5.0 * d->sample_rate));
	edsp_ctl_init(&d->ctl, d->sample_rate, N, voleq_bp);
	edsp_io_lr_init(&d->io, N);
	mbcomp_init(&d->mbcomp, d->sample_rate);
	init_driver_eq(d);

	/* Holds 24/32/8/8 ms in 8 ms frames; slow releases prevent bass pumping. */
	static const double lim_fc[3]   = { 80.0, 220.0, 4000.0 };
	static const int    lim_hold[4] = { 3, 4, 1, 1 };
	static const double lim_rel[4]  = { 160.0, 140.0, 60.0, 30.0 };

	edsp_xover4_init(&d->lim_xover, lim_fc, d->sample_rate);
	for (int b = 0; b < EDSP_BANDS; b++)
		edsp_limiter_init(&d->band_lim[b], EDSP_REL_APPROACH, band_lim_db[b],
		                  CROWN_DSP_LA, lim_hold[b], lim_rel[b], d->sample_rate);
	edsp_limiter_init(&d->full_lim, EDSP_REL_APPROACH, FBL_DEFAULT_DB,
	                  CROWN_DSP_LA, 3, 40.0, d->sample_rate);

	echo_dsp_state_t def;
	echo_dsp_state_defaults(&def);
	crown_dsp_apply_state(d, &def, 0);
	d->vol_gain = d->vol_target;
}

void crown_dsp_reset(crown_dsp_t *d)
{
	reset_dsp_filters(d);
	d->vol_gain = d->vol_target;
	if (edsp_ctl_reset(&d->ctl))
		design_voleq(d, d->ctl.voleq_cur);
	edsp_io_lr_reset(&d->io);
}

void crown_dsp_apply_state(crown_dsp_t *d, const echo_dsp_state_t *st, int thermal_tier)
{
	if (!st)
		return;
	/* st->ultrasound_hz is ignored: 48 kHz board, no presence tone. */
	unsigned chg = edsp_ctl_apply(&d->ctl, st, thermal_tier);

	if (chg & (EDSP_CHG_VOL | EDSP_CHG_MUTE)) {
		const bool muted = (d->ctl.flags & ECHO_DSP_FLAG_MUTE) != 0;
		const bool hp    = (d->ctl.flags & ECHO_DSP_FLAG_HEADPHONE) != 0;
		double db = hp ? crown_headphone_volume_db(d->ctl.vol)
		               : crown_volume_db(d->ctl.vol);
		d->vol_target = (muted || d->ctl.vol <= 0.0f) ? 0.0 : edsp_gain_from_db(db);
	}
	if (chg & EDSP_CHG_VOLEQ)
		design_voleq(d, d->ctl.voleq_cur);
	if (chg & EDSP_CHG_TONE)
		edsp_usereq_design(d->usereq, d->sample_rate, d->ctl.bass, d->ctl.mid, d->ctl.treble,
		                   (d->ctl.flags & ECHO_DSP_FLAG_SPEECH_CUT) != 0);
	if (chg & EDSP_CHG_THERMAL) {
		edsp_mbl_set_ceilings(d->band_lim, band_lim_db, thermal_cap_db, d->ctl.thermal);
		d->full_lim.ceiling = edsp_db_to_lin(edsp_thermal_db(FBL_DEFAULT_DB, thermal_cap_db,
		                                                     d->ctl.thermal));
	}
}

void crown_dsp_process_s16_to_s24(crown_dsp_t *d, const int16_t *in_lr, int32_t *out_lr, size_t frames)
{
	edsp_io_lr_run(&d->io, process_frame, d, in_lr, EDSP_S16, out_lr, EDSP_S24, frames);
}

void crown_dsp_process_s32_to_s24(crown_dsp_t *d, const int32_t *in_lr, int32_t *out_lr, size_t frames)
{
	edsp_io_lr_run(&d->io, process_frame, d, in_lr, EDSP_S32, out_lr, EDSP_S24, frames);
}

void crown_dsp_process_f32(crown_dsp_t *d, const float *in_lr, float *out_lr, size_t frames)
{
	edsp_io_lr_run(&d->io, process_frame, d, in_lr, EDSP_F32, out_lr, EDSP_F32, frames);
}
