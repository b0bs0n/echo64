/*
 * crown_dsp.c — 48 kHz stereo playback DSP for Echo Show 8 1st Gen (crown).
 *
 * Clean-room board profile on top of edsp_core for dual 2" full-range stereo
 * drivers fed via MT8163 AFE -> RT5616 (S24_LE stereo). Chain:
 *   Volume (5 ms exponential ramp) -> UserEQ + SpeechCut
 *   -> VolEQ (loudness shelves + sliding HPF, 20 ms glide)
 *   -> 6-section DriverEQ (conservative initial baseline pending acoustic measurement)
 *   -> 4-band stereo-linked MBLimiter (80/220/4000 Hz)
 *   -> Stereo-linked Fullband Limiter DriverFBL_LR (-0.5 dBFS)
 *   -> Independent stereo L/R clamp.
 */
#include "crown_dsp.h"

#include <string.h>

#define N CROWN_DSP_FRAME

/* Limiter ceilings (dBFS) and absolute thermal caps (tiers 0..3). */
#define FBL_DEFAULT_DB (-0.5)
static const double band_lim_db[EDSP_BANDS] = { -6.0, -4.0, -1.5, -2.5 };
static const double thermal_cap_db[4]       = {  0.0, -2.0, -4.0, -8.0 };

/* VolEQ staircase breakpoints in 1/30 dial steps. */
static const double voleq_bp[EDSP_VOLEQ_STEPS] = { 2.0, 3.0, 4.0, 6.0, 8.0, 10.0, 13.0, 16.0, 20.0 };

/* ---------- Continuous perceptual volume curve ---------- */

static const double VOL_X1 = 1.0 / 30.0;

static double main_vol_db(double x)
{
	double u = 1.0 - x;
	return -12.0 * u - 32.0 * u * u;
}

double crown_volume_db(float xf)
{
	double x = (double)xf;
	if (!isfinite(x) || !(x > 0.0))
		return -INFINITY;
	if (x >= VOL_X1)
		return main_vol_db(x > 1.0 ? 1.0 : x);
	/* C1 power-law join below 1/30 reaching -inf smoothly at 0. */
	double d1    = main_vol_db(VOL_X1);
	double slope = 12.0 + 64.0 * (1.0 - VOL_X1);
	double n     = slope * VOL_X1 * M_LN10 / 20.0;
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

/* ---------- Stage parameterization ---------- */

static void design_voleq(crown_dsp_t *d, double L)
{
	double fs = d->sample_rate;
	double Lc = edsp_clamp(L, 10.0, 100.0);
	double u  = (Lc < 60.0) ? ((60.0 - Lc) / 50.0) : 0.0;

	/* Gentle equal-loudness bass/treble lift at quiet volumes; flat above L = 60. */
	double g_ls = 6.5 * u;
	double g_hs = 2.5 * u;

	/* Sliding 4th-order sub-sonic HPF: 20 Hz at low volume -> 65 Hz at max volume. */
	double fc_hp = 20.0 + 20.0 * edsp_smoothstep((Lc - 50.0) / 20.0)
	                    + 25.0 * edsp_smoothstep((Lc - 75.0) / 25.0);

	edsp_biquad_rbj(&d->voleq[0], EDSP_RBJ_LS, fs,   100.0, g_ls, 0.55);
	edsp_biquad_rbj(&d->voleq[1], EDSP_RBJ_HS, fs, 10000.0, g_hs, M_SQRT1_2);
	edsp_biquad_rbj(&d->voleq[2], EDSP_RBJ_HP, fs,   fc_hp,  0.0, M_SQRT1_2);
	edsp_biquad_rbj(&d->voleq[3], EDSP_RBJ_HP, fs,   fc_hp,  0.0, M_SQRT1_2);
}

static void init_driver_eq(crown_dsp_t *d)
{
	/*
	 * Conservative initial stereo 2" dual-driver baseline at 48 kHz, ready for
	 * refinement once on-unit acoustic sweeps are measured:
	 *   - 4th-order LR4 protective sub-sonic HPF @ 55 Hz (limits excursion below tuning)
	 *   - gentle enclosure warmth @ 95 Hz (+2.5 dB)
	 *   - lower-mid baffle-step compensation @ 320 Hz (-2.0 dB)
	 *   - upper-mid presence clarity @ 3.2 kHz (+1.5 dB)
	 *   - gentle top-end dispersion shelf @ 11 kHz (+2.0 dB)
	 */
	static const struct {
		int    type;
		double fc;
		double gain_db;
		double q;
	} secs[CROWN_DSP_DRIVER_SECS] = {
		{ EDSP_RBJ_HP,    55.0,  0.0, M_SQRT1_2 },
		{ EDSP_RBJ_HP,    55.0,  0.0, M_SQRT1_2 },
		{ EDSP_RBJ_PK,   320.0, -2.0, 1.10      },
		{ EDSP_RBJ_PK,    95.0, +2.5, 1.00      },
		{ EDSP_RBJ_PK,  3200.0, +1.5, 1.20      },
		{ EDSP_RBJ_HS, 11000.0, +2.0, M_SQRT1_2 },
	};
	for (size_t i = 0; i < CROWN_DSP_DRIVER_SECS; i++) {
		edsp_biquad_rbj(&d->driver[i], secs[i].type, d->sample_rate,
		                secs[i].fc, secs[i].gain_db, secs[i].q);
	}
}

static void reset_dsp_filters(crown_dsp_t *d)
{
	edsp_cascade_reset(d->usereq, EDSP_USEREQ_SECS);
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
	init_driver_eq(d);

	/* Holds 24/32/8/8 ms and 24 ms in 8 ms frames. */
	static const double lim_fc[3]   = { 80.0, 220.0, 4000.0 };
	static const int    lim_hold[4] = { 3, 4, 1, 1 };
	static const double lim_rel[4]  = { 8.0, 6.0, 2.0, 1.0 };

	edsp_xover4_init(&d->lim_xover, lim_fc, d->sample_rate);
	for (int b = 0; b < EDSP_BANDS; b++)
		edsp_limiter_init(&d->band_lim[b], EDSP_REL_APPROACH, band_lim_db[b],
		                  CROWN_DSP_LA, lim_hold[b], lim_rel[b], d->sample_rate);
	edsp_limiter_init(&d->full_lim, EDSP_REL_APPROACH, FBL_DEFAULT_DB,
	                  CROWN_DSP_LA, 3, 4.0, d->sample_rate);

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
		d->vol_target = (muted || d->ctl.vol <= 0.0f)
			? 0.0
			: edsp_gain_from_db(crown_volume_db(d->ctl.vol));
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
