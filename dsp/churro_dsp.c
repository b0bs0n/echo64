/*
 * churro_dsp.c — 48 kHz playback DSP for Echo Pop (churro).
 *
 * Board profile on top of edsp_core: volume curve, MBCompressor, sliding-HPF
 * VolEQ, DriverEQ, and limiter tuning. Chain:
 *   Volume (5 ms exponential ramp) -> UserEQ + SpeechCut
 *   -> 4-band MBCompressor (70/200/5000 Hz) -> VolEQ (incl. sliding HPF)
 *   -> 12-section DriverEQ -> 4-band MBLimiter (70/165/4000 Hz)
 *   -> Fullband Limiter (-1.0 dBFS) -> PBTL mono sum 0.5*(L+R).
 */
#include "churro_dsp.h"

#include <string.h>

#define N CHURRO_DSP_FRAME

/* 1/e time-constant decay base (0.37) for the per-frame MBC detector. */
#define DECAY_BASE 0.37

/* Limiter ceilings (dBFS) and absolute thermal caps (tiers 0..3). */
#define FBL_DEFAULT_DB (-1.0)
static const double band_lim_db[EDSP_BANDS] = { -10.0, -8.0, -3.0, -4.0 };
static const double thermal_cap_db[4]       = {   0.0, -3.0, -8.0, -15.0 };

/* VolEQ staircase breakpoints in 1/30 dial steps. */
static const double voleq_bp[EDSP_VOLEQ_STEPS] = { 2.0, 3.0, 4.0, 6.0, 8.0, 10.0, 13.0, 16.0, 20.0 };

/* ---------- Continuous fitted volume curve ---------- */

static const double VOL_DB_K[5]  = { 0.6215428, 0.003331333, 36.88675, 109.0357, 4.341506 };
static const double VOL_PCT_K[5] = { 0.6770799, 0.003917307, 38.67243, 129.0636, 2.499838 };
static const double VOL_X1       = 1.0 / 30.0;

static double knee_curve(double x, double base, double slope, const double k[5])
{
	double s = k[1] * edsp_softplus((k[0] - x) / k[1]);
	return base + slope * (x - 1.0) - (k[2] * s + k[3] * pow(s, k[4]));
}

double churro_volume_db(float xf)
{
	double x = (double)xf;
	if (!isfinite(x) || !(x > 0.0))
		return -INFINITY;
	if (x >= VOL_X1)
		return knee_curve(x > 1.0 ? 1.0 : x, 0.0, 15.0, VOL_DB_K);
	/* C1 power-law join below 1/30 reaching -inf smoothly at 0. */
	double d1 = knee_curve(VOL_X1, 0.0, 15.0, VOL_DB_K);
	const double h = 1e-6;
	double slope = (knee_curve(VOL_X1 + h, 0.0, 15.0, VOL_DB_K) -
	                knee_curve(VOL_X1 - h, 0.0, 15.0, VOL_DB_K)) / (2.0 * h);
	double n = slope * VOL_X1 * M_LN10 / 20.0;
	return d1 + 20.0 * n * log10(x / VOL_X1);
}

double churro_volume_pct(float xf)
{
	double x = (double)xf;
	if (!isfinite(x) || !(x > 0.0))
		return 0.0;
	if (x >= VOL_X1)
		return knee_curve(x > 1.0 ? 1.0 : x, 100.0, 30.0, VOL_PCT_K);
	return knee_curve(VOL_X1, 100.0, 30.0, VOL_PCT_K) * (x / VOL_X1);
}

double churro_voleq_eff_level(float x)
{
	return edsp_voleq_level(x, voleq_bp);
}

/* ---------- 4-band MBCompressor (70 / 200 / 5000 Hz, frame power detector) ---------- */

static void mbcomp_init(churro_mbcomp_t *m, double fs)
{
	static const double fc[3]  = { 70.0, 200.0, 5000.0 };
	static const double att[4] = { 80.0, 80.0, 200.0, 200.0 };
	static const double rel[4] = { 1000.0, 1000.0, 1000.0, 1000.0 };

	edsp_xover4_init(&m->xover, fc, fs);

	const double frame_ms = (double)N * 1000.0 / fs;
	for (int b = 0; b < EDSP_BANDS; b++) {
		m->band[b].thresh_db  = -5.0;
		m->band[b].thresh_pow = pow(10.0, -5.0 / 10.0);
		m->band[b].slope      = 0.05 * (1.0 - 1.0 / 2.0);
		m->band[b].att_co     = 1.0 - pow(DECAY_BASE, frame_ms / att[b]);
		m->band[b].rel_co     = 1.0 - pow(DECAY_BASE, frame_ms / rel[b]);
		m->band[b].power      = 0.0;
		m->band[b].prev_gain  = 1.0;
	}
}

static void mbcomp_reset(churro_mbcomp_t *m)
{
	edsp_xover4_reset(&m->xover);
	for (int b = 0; b < EDSP_BANDS; b++) {
		m->band[b].power     = 0.0;
		m->band[b].prev_gain = 1.0;
	}
}

static void mbcomp_run(churro_mbcomp_t *m, edsp_lr_t *frame, edsp_lr_t *bands)
{
	edsp_xover4_split(&m->xover, frame, bands, N);

	for (int b = 0; b < EDSP_BANDS; b++) {
		churro_comp_band_t *st = &m->band[b];
		edsp_lr_t *x = bands + (size_t)b * N;
		double acc = 0.0;
		for (size_t i = 0; i < N; i++)
			acc += x[i][0] * x[i][0] + x[i][1] * x[i][1];

		/* Stereo link: average of the L and R mean-square powers. */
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

static void design_voleq(churro_dsp_t *d, double L)
{
	double fs = d->sample_rate;
	double Lc = edsp_clamp(L, 10.0, 100.0);
	double u  = (Lc < 60.0) ? (60.0 - Lc) : 0.0;

	double g_ls  = 0.2202807 * u + 6.266975e-6 * pow(u, 3.462377);
	double g_hs  = 0.3370916 * g_ls - 0.0253678 * 0.3 * edsp_softplus((Lc - 58.74426) / 0.3);
	double fc_hp = 5.0 + 25.0 * edsp_smoothstep((Lc - 50.0) / 10.0)
	                   + 20.0 * edsp_smoothstep((Lc - 80.0) / 20.0);

	edsp_biquad_rbj(&d->voleq[0], EDSP_RBJ_LS, fs,  104.5716, g_ls, 0.3907284);
	edsp_biquad_rbj(&d->voleq[1], EDSP_RBJ_HS, fs, 9799.371,  g_hs, 0.7225642);
	edsp_biquad_rbj(&d->voleq[2], EDSP_RBJ_HP, fs, fc_hp,      0.0, M_SQRT1_2);
	edsp_biquad_rbj(&d->voleq[3], EDSP_RBJ_HP, fs, fc_hp,      0.0, M_SQRT1_2);
}

static void init_driver_eq(churro_dsp_t *d)
{
	/*
	 * 12-section RBJ parametric cascade at 48 kHz (max pole radius 0.998500).
	 * Cuts and high-passes are ordered ahead of bass/air boosts for headroom.
	 */
	static const struct {
		int    type;
		double fc;
		double gain_db;
		double q;
	} secs[CHURRO_DSP_DRIVER_SECS] = {
		{ EDSP_RBJ_HP,    19.282,   0.000, 0.84070 },
		{ EDSP_RBJ_HP,    46.816,   0.000, 1.07416 },
		{ EDSP_RBJ_PK,    65.567,  -3.036, 2.77432 },
		{ EDSP_RBJ_PK,   284.206,  -7.163, 1.34030 },
		{ EDSP_RBJ_PK,  2056.705,  -3.787, 0.60358 },
		{ EDSP_RBJ_PK,    35.021,  +3.067, 1.27978 },
		{ EDSP_RBJ_PK,    66.785, +13.905, 1.12970 },
		{ EDSP_RBJ_PK,    96.959,  +7.350, 1.07618 },
		{ EDSP_RBJ_PK,   142.427,  +3.175, 1.50127 },
		{ EDSP_RBJ_HS, 10487.306,  +0.539, 2.03537 },
		{ EDSP_RBJ_PK, 13282.040,  +7.535, 1.00550 },
		{ EDSP_RBJ_PK, 20102.267, +12.590, 1.31815 },
	};
	for (size_t i = 0; i < CHURRO_DSP_DRIVER_SECS; i++) {
		edsp_biquad_rbj(&d->driver[i], secs[i].type, d->sample_rate,
		                secs[i].fc, secs[i].gain_db, secs[i].q);
	}
}

static void reset_dsp_filters(churro_dsp_t *d)
{
	edsp_cascade_reset(d->usereq, EDSP_USEREQ_SECS);
	mbcomp_reset(&d->mbcomp);
	edsp_cascade_reset(d->voleq, CHURRO_DSP_VOLEQ_SECS);
	edsp_cascade_reset(d->driver, CHURRO_DSP_DRIVER_SECS);
	edsp_mbl_reset(&d->lim_xover, d->band_lim);
	edsp_limiter_reset(&d->full_lim);
}

/* ---------- Frame processing ---------- */

/* 5 ms per-sample exponential approach toward vol_target. */
static void volume_run(churro_dsp_t *d)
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

static void process_frame(void *ctx, const float (*in)[EDSP_CH], float *out)
{
	churro_dsp_t *d = ctx;
	for (size_t i = 0; i < N; i++) {
		d->frame_lr[i][0] = (double)in[i][0];
		d->frame_lr[i][1] = (double)in[i][1];
	}

	volume_run(d);
	edsp_bypass_fade_in(&d->ctl, d->frame_lr);

	if (d->ctl.bypass_active) {
		edsp_downmix(out, d->frame_lr, N);
	} else {
		edsp_cascade_run(d->usereq, EDSP_USEREQ_SECS, d->frame_lr, N);
		mbcomp_run(&d->mbcomp, d->frame_lr, d->band_lr);
		if (edsp_voleq_glide(&d->ctl))
			design_voleq(d, d->ctl.voleq_cur);
		edsp_cascade_run(d->voleq, CHURRO_DSP_VOLEQ_SECS, d->frame_lr, N);
		edsp_cascade_run(d->driver, CHURRO_DSP_DRIVER_SECS, d->frame_lr, N);
		edsp_mbl_run(&d->lim_xover, d->band_lim, d->frame_lr, d->band_lr, d->lim_scratch, N);
		edsp_limiter_run(&d->full_lim, d->frame_lr, d->lim_scratch, N);
		edsp_downmix(out, d->frame_lr, N);
	}

	if (edsp_bypass_fade_out(&d->ctl, out))
		reset_dsp_filters(d);
}

/* ---------- Public API ---------- */

void churro_dsp_init(churro_dsp_t *d, double sample_rate)
{
	memset(d, 0, sizeof(*d));
	d->sample_rate = (sample_rate > 0.0) ? sample_rate : (double)CHURRO_DSP_RATE;
	d->vol_ramp_co = 1.0 - exp(-1000.0 / (5.0 * d->sample_rate));
	edsp_ctl_init(&d->ctl, d->sample_rate, N, voleq_bp);
	edsp_io_init(&d->io, N);
	mbcomp_init(&d->mbcomp, d->sample_rate);
	init_driver_eq(d);

	/* Holds 24/64/8/8 ms and 24 ms in 8 ms frames. */
	static const double lim_fc[3]   = { 70.0, 165.0, 4000.0 };
	static const int    lim_hold[4] = { 3, 8, 1, 1 };
	static const double lim_rel[4]  = { 8.0, 6.0, 2.0, 1.0 };

	edsp_xover4_init(&d->lim_xover, lim_fc, d->sample_rate);
	for (int b = 0; b < EDSP_BANDS; b++)
		edsp_limiter_init(&d->band_lim[b], EDSP_REL_APPROACH, band_lim_db[b],
		                  CHURRO_DSP_LA, lim_hold[b], lim_rel[b], d->sample_rate);
	edsp_limiter_init(&d->full_lim, EDSP_REL_APPROACH, FBL_DEFAULT_DB,
	                  CHURRO_DSP_LA, 3, 4.0, d->sample_rate);

	echo_dsp_state_t def;
	echo_dsp_state_defaults(&def);
	churro_dsp_apply_state(d, &def, 0);
	d->vol_gain = d->vol_target;
}

void churro_dsp_reset(churro_dsp_t *d)
{
	reset_dsp_filters(d);
	d->vol_gain = d->vol_target;
	if (edsp_ctl_reset(&d->ctl))
		design_voleq(d, d->ctl.voleq_cur);
	edsp_io_reset(&d->io);
}

void churro_dsp_apply_state(churro_dsp_t *d, const echo_dsp_state_t *st, int thermal_tier)
{
	if (!st)
		return;
	/* st->ultrasound_hz is ignored: 48 kHz board, no presence tone. */
	unsigned chg = edsp_ctl_apply(&d->ctl, st, thermal_tier);

	if (chg & (EDSP_CHG_VOL | EDSP_CHG_MUTE)) {
		const bool muted = (d->ctl.flags & ECHO_DSP_FLAG_MUTE) != 0;
		d->vol_target = (muted || d->ctl.vol <= 0.0f)
			? 0.0
			: edsp_gain_from_db(churro_volume_db(d->ctl.vol));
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

void churro_dsp_process_s16_to_s32(churro_dsp_t *d, const int16_t *in_lr, int32_t *out_lr, size_t frames)
{
	edsp_io_run(&d->io, process_frame, d, in_lr, EDSP_S16, out_lr, EDSP_S32, frames);
}

void churro_dsp_process_s32_to_s32(churro_dsp_t *d, const int32_t *in_lr, int32_t *out_lr, size_t frames)
{
	edsp_io_run(&d->io, process_frame, d, in_lr, EDSP_S32, out_lr, EDSP_S32, frames);
}

void churro_dsp_process_f32(churro_dsp_t *d, const float *in_lr, float *out_mono, size_t frames)
{
	edsp_io_run(&d->io, process_frame, d, in_lr, EDSP_F32, out_mono, EDSP_F32, frames);
}
