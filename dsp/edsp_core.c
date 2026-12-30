/*
 * edsp_core.c — Shared malloc-free playback DSP stages (see edsp_core.h).
 *
 * Coefficients come analytically from the RBJ Audio EQ Cookbook and
 * Linkwitz-Riley formulas. Operation order is fixed so NEON and scalar
 * builds (and every board) produce bit-identical results.
 */
#include "edsp_core.h"

#include <string.h>

#if defined(__aarch64__) && !defined(EDSP_NO_NEON)
#include <arm_neon.h>
#define EDSP_USE_NEON 1
#else
#define EDSP_USE_NEON 0
#endif

/* 1/e decay base (0.37) for per-sample limiter release. */
#define DECAY_BASE        0.37
/* Target ceiling margin (1 - 2^-23) so rounding never exceeds the limiter ceiling. */
#define LIM_TARGET_MARGIN 0.99999988

/* ---------- Biquads ---------- */

void edsp_biquad_rbj(edsp_biquad2_t *f, int type, double fs, double fc, double gain_db, double q)
{
	double A  = pow(10.0, gain_db / 40.0);
	double w  = 2.0 * M_PI * fc / fs;
	double cw = cos(w);
	double sw = sin(w);
	double al = sw / (2.0 * q);
	double sA = 2.0 * sqrt(A) * al;
	double b0, b1, b2, a0, a1, a2;

	switch (type) {
	case EDSP_RBJ_HP:
		b0 = (1.0 + cw) * 0.5;
		b1 = -(1.0 + cw);
		b2 = b0;
		a0 = 1.0 + al;
		a1 = -2.0 * cw;
		a2 = 1.0 - al;
		break;
	case EDSP_RBJ_LP:
		b0 = (1.0 - cw) * 0.5;
		b1 = 1.0 - cw;
		b2 = b0;
		a0 = 1.0 + al;
		a1 = -2.0 * cw;
		a2 = 1.0 - al;
		break;
	case EDSP_RBJ_LS:
		b0 = A * ((A + 1.0) - (A - 1.0) * cw + sA);
		b1 = 2.0 * A * ((A - 1.0) - (A + 1.0) * cw);
		b2 = A * ((A + 1.0) - (A - 1.0) * cw - sA);
		a0 = (A + 1.0) + (A - 1.0) * cw + sA;
		a1 = -2.0 * ((A - 1.0) + (A + 1.0) * cw);
		a2 = (A + 1.0) + (A - 1.0) * cw - sA;
		break;
	case EDSP_RBJ_HS:
		b0 = A * ((A + 1.0) + (A - 1.0) * cw + sA);
		b1 = -2.0 * A * ((A - 1.0) + (A + 1.0) * cw);
		b2 = A * ((A + 1.0) + (A - 1.0) * cw - sA);
		a0 = (A + 1.0) - (A - 1.0) * cw + sA;
		a1 = 2.0 * ((A - 1.0) - (A + 1.0) * cw);
		a2 = (A + 1.0) - (A - 1.0) * cw - sA;
		break;
	default: /* EDSP_RBJ_PK */
		b0 = 1.0 + al * A;
		b1 = -2.0 * cw;
		b2 = 1.0 - al * A;
		a0 = 1.0 + al / A;
		a1 = -2.0 * cw;
		a2 = 1.0 - al / A;
		break;
	}

	f->b0 = b0 / a0;
	f->b1 = b1 / a0;
	f->b2 = b2 / a0;
	f->a1 = a1 / a0;
	f->a2 = a2 / a0;
}

void edsp_biquad_allpass(edsp_biquad2_t *f, double fs, double fc)
{
	double w  = 2.0 * M_PI * fc / fs;
	double cw = cos(w);
	double sw = sin(w);
	double al = sw / (2.0 * M_SQRT1_2);
	double a0 = 1.0 + al;
	f->b0 = (1.0 - al) / a0;
	f->b1 = -2.0 * cw / a0;
	f->b2 = 1.0;
	f->a1 = -2.0 * cw / a0;
	f->a2 = (1.0 - al) / a0;
}

void edsp_biquad_reset(edsp_biquad2_t *f)
{
	f->z1[0] = 0.0;
	f->z1[1] = 0.0;
	f->z2[0] = 0.0;
	f->z2[1] = 0.0;
}

void edsp_biquad_run(edsp_biquad2_t *f, edsp_lr_t *buf, size_t n)
{
#if EDSP_USE_NEON
	const float64x2_t b0  = vdupq_n_f64(f->b0);
	const float64x2_t b1  = vdupq_n_f64(f->b1);
	const float64x2_t b2  = vdupq_n_f64(f->b2);
	const float64x2_t na1 = vdupq_n_f64(-f->a1);
	const float64x2_t na2 = vdupq_n_f64(-f->a2);
	float64x2_t z1 = vld1q_f64(f->z1);
	float64x2_t z2 = vld1q_f64(f->z2);

	for (size_t i = 0; i < n; i++) {
		float64x2_t x = vld1q_f64(buf[i]);
		float64x2_t y = vfmaq_f64(z1, b0, x);
		z1 = vfmaq_f64(vfmaq_f64(z2, b1, x), na1, y);
		z2 = vfmaq_f64(vmulq_f64(b2, x), na2, y);
		vst1q_f64(buf[i], y);
	}
	vst1q_f64(f->z1, z1);
	vst1q_f64(f->z2, z2);
#else
	const double b0  = f->b0;
	const double b1  = f->b1;
	const double b2  = f->b2;
	const double na1 = -f->a1;
	const double na2 = -f->a2;
	double z1l = f->z1[0], z1r = f->z1[1];
	double z2l = f->z2[0], z2r = f->z2[1];

	for (size_t i = 0; i < n; i++) {
		double xl = buf[i][0];
		double xr = buf[i][1];
		double yl = fma(b0, xl, z1l);
		double yr = fma(b0, xr, z1r);
		z1l = fma(na1, yl, fma(b1, xl, z2l));
		z1r = fma(na1, yr, fma(b1, xr, z2r));
		z2l = fma(na2, yl, b2 * xl);
		z2r = fma(na2, yr, b2 * xr);
		buf[i][0] = yl;
		buf[i][1] = yr;
	}
	f->z1[0] = z1l; f->z1[1] = z1r;
	f->z2[0] = z2l; f->z2[1] = z2r;
#endif
}

void edsp_cascade_reset(edsp_biquad2_t *secs, size_t nsec)
{
	for (size_t s = 0; s < nsec; s++)
		edsp_biquad_reset(&secs[s]);
}

void edsp_cascade_run(edsp_biquad2_t *secs, size_t nsec, edsp_lr_t *buf, size_t n)
{
	for (size_t s = 0; s < nsec; s++)
		edsp_biquad_run(&secs[s], buf, n);
}

/* ---------- LR4 crossover ---------- */

void edsp_xover4_init(edsp_xover4_t *x, const double fc[EDSP_BANDS - 1], double fs)
{
	memset(x, 0, sizeof(*x));
	for (int i = 0; i < EDSP_BANDS - 1; i++) {
		edsp_biquad_rbj(&x->low[i].a,  EDSP_RBJ_LP, fs, fc[i], 0.0, M_SQRT1_2);
		edsp_biquad_rbj(&x->low[i].b,  EDSP_RBJ_LP, fs, fc[i], 0.0, M_SQRT1_2);
		edsp_biquad_rbj(&x->high[i].a, EDSP_RBJ_HP, fs, fc[i], 0.0, M_SQRT1_2);
		edsp_biquad_rbj(&x->high[i].b, EDSP_RBJ_HP, fs, fc[i], 0.0, M_SQRT1_2);
		for (int b = 0; b < i; b++)
			edsp_biquad_allpass(&x->ap[i][b], fs, fc[i]);
	}
}

void edsp_xover4_reset(edsp_xover4_t *x)
{
	for (int i = 0; i < EDSP_BANDS - 1; i++) {
		edsp_biquad_reset(&x->low[i].a);
		edsp_biquad_reset(&x->low[i].b);
		edsp_biquad_reset(&x->high[i].a);
		edsp_biquad_reset(&x->high[i].b);
		for (int b = 0; b < i; b++)
			edsp_biquad_reset(&x->ap[i][b]);
	}
}

void edsp_xover4_split(edsp_xover4_t *x, const edsp_lr_t *in, edsp_lr_t *bands, size_t n)
{
	edsp_lr_t *rest = bands + (EDSP_BANDS - 1) * n;
	memcpy(rest, in, n * sizeof(edsp_lr_t));

	for (int i = 0; i < EDSP_BANDS - 1; i++) {
		edsp_lr_t *lo = bands + (size_t)i * n;
		memcpy(lo, rest, n * sizeof(edsp_lr_t));
		edsp_biquad_run(&x->low[i].a, lo, n);
		edsp_biquad_run(&x->low[i].b, lo, n);
		edsp_biquad_run(&x->high[i].a, rest, n);
		edsp_biquad_run(&x->high[i].b, rest, n);
	}

	/* Allpass phase alignment: band 0 passes fc2 & fc3; band 1 passes fc3. */
	for (int i = 1; i < EDSP_BANDS - 1; i++) {
		for (int b = 0; b < i; b++)
			edsp_biquad_run(&x->ap[i][b], bands + (size_t)b * n, n);
	}
}

void edsp_bands_sum(edsp_lr_t *out, const edsp_lr_t *bands, size_t n)
{
	const edsp_lr_t *b0 = bands, *b1 = bands + n, *b2 = bands + 2 * n, *b3 = bands + 3 * n;
	for (size_t i = 0; i < n; i++) {
		out[i][0] = b0[i][0] + b1[i][0] + b2[i][0] + b3[i][0];
		out[i][1] = b0[i][1] + b1[i][1] + b2[i][1] + b3[i][1];
	}
}

void edsp_usereq_design(edsp_biquad2_t secs[EDSP_USEREQ_SECS], double fs,
                        float bass_db, float mid_db, float treble_db, bool speech_cut)
{
	double b  = edsp_clamp((double)bass_db,   -6.0, 6.0);
	double m  = edsp_clamp((double)mid_db,    -6.0, 6.0);
	double t  = edsp_clamp((double)treble_db, -6.0, 6.0);
	double sc = speech_cut ? -9.0 : 0.0;

	/* Sections stay in the chain at 0 dB when inactive so toggling never clicks. */
	edsp_biquad_rbj(&secs[0], EDSP_RBJ_LS, fs,  200.0,  b, M_SQRT1_2);
	edsp_biquad_rbj(&secs[1], EDSP_RBJ_HS, fs,  200.0,  m, M_SQRT1_2);
	edsp_biquad_rbj(&secs[2], EDSP_RBJ_HS, fs, 2000.0, -m, M_SQRT1_2);
	edsp_biquad_rbj(&secs[3], EDSP_RBJ_HS, fs, 2000.0,  t, M_SQRT1_2);
	edsp_biquad_rbj(&secs[4], EDSP_RBJ_LS, fs,  400.0, sc, M_SQRT1_2);
}

/* ---------- Gains ---------- */

void edsp_gain_apply(edsp_lr_t *dst, const edsp_lr_t *src, size_t n, double g)
{
	if (g == 1.0) {
		if (dst != src)
			memcpy(dst, src, n * sizeof(edsp_lr_t));
		return;
	}
	for (size_t i = 0; i < n; i++) {
		dst[i][0] = src[i][0] * g;
		dst[i][1] = src[i][1] * g;
	}
}

void edsp_gain_ramp(edsp_lr_t *dst, const edsp_lr_t *src, size_t n, size_t ramp,
                    double g0, double g1)
{
	if (ramp > n)
		ramp = n;
	size_t i = 0;
	if (g0 != g1 && ramp > 0) {
		const double dg = (g1 - g0) / (double)ramp;
		for (; i < ramp; i++) {
			double g = (i + 1 == ramp) ? g1 : (g0 + dg * (double)(i + 1));
			dst[i][0] = src[i][0] * g;
			dst[i][1] = src[i][1] * g;
		}
	}
	edsp_gain_apply(dst + i, src + i, n - i, g1);
}

void edsp_downmix(float *out, const edsp_lr_t *lr, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		double m = 0.5 * (lr[i][0] + lr[i][1]);
		out[i] = (float)edsp_clamp(m, -1.0, 1.0);
	}
}

void edsp_clamp_lr(float (*out)[EDSP_CH], const edsp_lr_t *lr, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		out[i][0] = (float)edsp_clamp(lr[i][0], -1.0, 1.0);
		out[i][1] = (float)edsp_clamp(lr[i][1], -1.0, 1.0);
	}
}

/* ---------- Limiter ---------- */

void edsp_limiter_init(edsp_limiter_t *l, edsp_release_t release, double thresh_db,
                       int la_samples, int hold_frames, double rel_ms, double fs)
{
	memset(l, 0, sizeof(*l));
	l->ceiling = edsp_db_to_lin(thresh_db);
	l->gain    = 1.0;
	l->target  = 1.0;
	l->rel_r   = (rel_ms > 0.0) ? pow(DECAY_BASE, 1000.0 / (rel_ms * fs)) : 0.0;
	l->release = release;

	if (la_samples < 1) la_samples = 1;
	if (la_samples > EDSP_MAX_LA) la_samples = EDSP_MAX_LA;
	l->la_samples = la_samples;

	if (hold_frames < 0) hold_frames = 0;
	if (hold_frames > EDSP_MAX_HIST - 1) hold_frames = EDSP_MAX_HIST - 1;
	l->hold_frames = hold_frames;
	edsp_limiter_reset(l);
}

void edsp_limiter_reset(edsp_limiter_t *l)
{
	l->gain     = 1.0;
	l->target   = 1.0;
	l->hold_cnt = l->hold_frames; /* hold expired */
	l->hist_len = l->hold_frames + 1;
	l->hist_idx = 0;
	for (int i = 0; i < l->hist_len; i++)
		l->hist[i] = 1.0;
	memset(l->delay, 0, sizeof(l->delay));
}

static double release_one_pole(edsp_lr_t *dst, const edsp_lr_t *src, size_t from, size_t to,
                               double cur, double m, double c)
{
	const double one_minus_c = 1.0 - c;
	for (size_t i = from; i < to; i++) {
		cur = c * cur + one_minus_c * m;
		if (m == 1.0 && 1.0 - cur < 1e-7)
			cur = 1.0;
		dst[i][0] = src[i][0] * cur;
		dst[i][1] = src[i][1] * cur;
	}
	return cur;
}

static double release_approach(edsp_lr_t *dst, const edsp_lr_t *src, size_t from, size_t to,
                               double cur, double t, double r)
{
	for (size_t i = from; i < to; i++) {
		if (cur < t) {
			cur = t + r * (cur - t);
			if (t - cur < 1e-7)
				cur = t;
		}
		dst[i][0] = src[i][0] * cur;
		dst[i][1] = src[i][1] * cur;
	}
	return cur;
}

void edsp_limiter_run(edsp_limiter_t *l, edsp_lr_t *buf, edsp_lr_t *scratch, size_t n)
{
	const size_t L = (size_t)l->la_samples;

	/* 1. Stereo peak across the whole input frame -> target gain with margin. */
	double peak = 0.0;
	for (size_t i = 0; i < n; i++) {
		double al = fabs(buf[i][0]);
		double ar = fabs(buf[i][1]);
		if (al > peak) peak = al;
		if (ar > peak) peak = ar;
	}
	double g = (peak <= l->ceiling) ? 1.0 : ((l->ceiling * LIM_TARGET_MARGIN) / peak);

	/* 2. Ring of the last H + 1 frame targets. */
	l->hist[l->hist_idx] = g;
	l->hist_idx = (l->hist_idx + 1) % l->hist_len;

	/* 3. Delayed frame: [old delay (L) | current input head (n - L)]. */
	edsp_lr_t *delayed = scratch;
	memcpy(delayed, l->delay, L * sizeof(edsp_lr_t));
	memcpy(delayed + L, buf, (n - L) * sizeof(edsp_lr_t));
	memcpy(l->delay, buf + (n - L), L * sizeof(edsp_lr_t));

	double cur = l->gain;
	if (g == 1.0 && cur == 1.0) {
		memcpy(buf, delayed, n * sizeof(edsp_lr_t));
		l->target = 1.0;
		return;
	}

	if (g <= cur) {
		/* Attack: linear ramp over the L look-ahead samples landing on g, then flat g. */
		edsp_gain_ramp(buf, delayed, n, L, cur, g);
		l->gain     = g;
		l->target   = g;
		l->hold_cnt = 0;
		return;
	}

	if (l->hold_cnt < l->hold_frames) {
		edsp_gain_apply(buf, delayed, n, cur);
		l->hold_cnt++;
		if (l->release == EDSP_REL_APPROACH)
			l->target = g;
		return;
	}

	/*
	 * Release: the L delayed tail samples of the previous frame head toward
	 * min(target, g), the remaining n - L toward the hold-window minimum.
	 */
	double hist_min = 1.0;
	for (int k = 0; k < l->hist_len; k++) {
		if (l->hist[k] < hist_min)
			hist_min = l->hist[k];
	}
	double t1 = (l->target < g) ? l->target : g;
	if (l->release == EDSP_REL_ONE_POLE) {
		cur = release_one_pole(buf, delayed, 0, L, cur, t1, l->rel_r);
		cur = release_one_pole(buf, delayed, L, n, cur, hist_min, l->rel_r);
		l->target = hist_min;
	} else {
		cur = release_approach(buf, delayed, 0, L, cur, t1, l->rel_r);
		cur = release_approach(buf, delayed, L, n, cur, hist_min, l->rel_r);
		l->target = g;
	}
	l->gain = cur;
}

void edsp_mbl_run(edsp_xover4_t *x, edsp_limiter_t lim[EDSP_BANDS], edsp_lr_t *frame,
                  edsp_lr_t *bands, edsp_lr_t *scratch, size_t n)
{
	edsp_xover4_split(x, frame, bands, n);
	for (int b = 0; b < EDSP_BANDS; b++)
		edsp_limiter_run(&lim[b], bands + (size_t)b * n, scratch, n);
	edsp_bands_sum(frame, bands, n);
}

void edsp_mbl_reset(edsp_xover4_t *x, edsp_limiter_t lim[EDSP_BANDS])
{
	edsp_xover4_reset(x);
	for (int b = 0; b < EDSP_BANDS; b++)
		edsp_limiter_reset(&lim[b]);
}

double edsp_thermal_db(double base_db, const double caps[4], int tier)
{
	if (tier < 0) tier = 0;
	if (tier > 3) tier = 3;
	return (tier > 0 && caps[tier] < base_db) ? caps[tier] : base_db;
}

void edsp_mbl_set_ceilings(edsp_limiter_t lim[EDSP_BANDS], const double base_db[EDSP_BANDS],
                           const double caps[4], int tier)
{
	for (int b = 0; b < EDSP_BANDS; b++)
		lim[b].ceiling = edsp_db_to_lin(edsp_thermal_db(base_db[b], caps, tier));
}

/* ---------- Controls ---------- */

double edsp_voleq_level(float xf, const double bp[EDSP_VOLEQ_STEPS])
{
	double x = isfinite((double)xf) ? edsp_clamp((double)xf, 0.0, 1.0) : 0.0;
	double s = x * 30.0;
	double L = 10.0;
	for (size_t i = 0; i < EDSP_VOLEQ_STEPS; i++)
		L += 10.0 * edsp_smoothstep(s - bp[i]);
	return L;
}

void edsp_ctl_init(edsp_ctl_t *c, double fs, size_t n, const double voleq_bp[EDSP_VOLEQ_STEPS])
{
	memset(c, 0, sizeof(*c));
	c->voleq_bp    = voleq_bp;
	c->voleq_alpha = 1.0 - exp(-((double)n * 1000.0 / fs) / 20.0);
	c->n           = n;
	for (size_t i = 0; i < n; i++)
		c->fade_cos[i] = cos(M_PI * (double)(i + 1) / (double)n);
}

unsigned edsp_ctl_apply(edsp_ctl_t *c, const echo_dsp_state_t *st, int thermal_tier)
{
	if (st->thermal_mode >= 0 && st->thermal_mode <= 3)
		thermal_tier = st->thermal_mode;
	if (thermal_tier < 0) thermal_tier = 0;
	if (thermal_tier > 3) thermal_tier = 3;

	/* Reject non-finite controls so NaN/Inf can never poison filter state. */
	const bool p = c->primed;
	float vol    = isfinite(st->volume)    ? (float)edsp_clamp((double)st->volume, 0.0, 1.0)
	                                       : (p ? c->vol : 0.67f);
	float bass   = isfinite(st->bass_db)   ? (float)edsp_clamp((double)st->bass_db, -6.0, 6.0)
	                                       : (p ? c->bass : 0.0f);
	float mid    = isfinite(st->mid_db)    ? (float)edsp_clamp((double)st->mid_db, -6.0, 6.0)
	                                       : (p ? c->mid : 0.0f);
	float treble = isfinite(st->treble_db) ? (float)edsp_clamp((double)st->treble_db, -6.0, 6.0)
	                                       : (p ? c->treble : 0.0f);
	const uint32_t toggled = p ? (st->flags ^ c->flags) : UINT32_MAX;
	unsigned chg = 0;

	/* A toggle is deferred to the frame loop so the old path can fade out first. */
	c->bypass_want = (st->flags & (ECHO_DSP_FLAG_BYPASS | ECHO_DSP_FLAG_HEADPHONE)) != 0;
	if (!p) {
		c->bypass_active  = c->bypass_want;
		c->bypass_fade_in = false;
	}

	if (toggled & (ECHO_DSP_FLAG_MUTE | ECHO_DSP_FLAG_HEADPHONE))
		chg |= EDSP_CHG_MUTE;
	if (!p || vol != c->vol) {
		chg |= EDSP_CHG_VOL;
		c->voleq_target = edsp_voleq_level(vol, c->voleq_bp);
		if (!p) {
			c->voleq_cur = c->voleq_target;
			chg |= EDSP_CHG_VOLEQ;
		}
		c->vol = vol;
	}
	if (!p || bass != c->bass || mid != c->mid || treble != c->treble ||
	    (toggled & ECHO_DSP_FLAG_SPEECH_CUT)) {
		chg |= EDSP_CHG_TONE;
		c->bass   = bass;
		c->mid    = mid;
		c->treble = treble;
	}
	if (!p || thermal_tier != c->thermal) {
		chg |= EDSP_CHG_THERMAL;
		c->thermal = thermal_tier;
	}

	c->flags  = st->flags;
	c->primed = true;
	return chg;
}

bool edsp_ctl_reset(edsp_ctl_t *c)
{
	c->bypass_active  = c->bypass_want;
	c->bypass_fade_in = false;
	if (c->primed && c->voleq_cur != c->voleq_target) {
		c->voleq_cur = c->voleq_target;
		return true;
	}
	return false;
}

bool edsp_voleq_glide(edsp_ctl_t *c)
{
	if (!(fabs(c->voleq_target - c->voleq_cur) > 1e-6))
		return false;
	c->voleq_cur += (c->voleq_target - c->voleq_cur) * c->voleq_alpha;
	if (fabs(c->voleq_target - c->voleq_cur) < 1e-3)
		c->voleq_cur = c->voleq_target;
	return true;
}

void edsp_bypass_fade_in(edsp_ctl_t *c, edsp_lr_t *lr)
{
	if (!c->bypass_fade_in)
		return;
	/* Zero-slope ramp from 0 so filters and limiters see no step after the switch. */
	for (size_t i = 0; i < c->n; i++) {
		double w = 0.5 * (1.0 - c->fade_cos[i]);
		lr[i][0] *= w;
		lr[i][1] *= w;
	}
	c->bypass_fade_in = false;
}

bool edsp_bypass_fade_out(edsp_ctl_t *c, float *out)
{
	if (c->bypass_want == c->bypass_active)
		return false;
	/* Old path output lands on exactly 0.0; the next frame fades the new path in. */
	for (size_t i = 0; i < c->n; i++) {
		double w = 0.5 * (1.0 + c->fade_cos[i]);
		out[i] = (float)((double)out[i] * w);
	}
	c->bypass_active  = c->bypass_want;
	c->bypass_fade_in = true;
	return true;
}

bool edsp_bypass_fade_out_lr(edsp_ctl_t *c, float (*out)[EDSP_CH])
{
	if (c->bypass_want == c->bypass_active)
		return false;
	for (size_t i = 0; i < c->n; i++) {
		double w = 0.5 * (1.0 + c->fade_cos[i]);
		out[i][0] = (float)((double)out[i][0] * w);
		out[i][1] = (float)((double)out[i][1] * w);
	}
	c->bypass_active  = c->bypass_want;
	c->bypass_fade_in = true;
	return true;
}

/* ---------- Framing FIFO ---------- */

void edsp_io_init(edsp_io_t *io, size_t n)
{
	io->n = n;
	edsp_io_reset(io);
}

void edsp_io_reset(edsp_io_t *io)
{
	io->fill  = 0;
	io->read  = 0;
	io->avail = 0;
	memset(io->in, 0, sizeof(io->in));
	memset(io->out, 0, sizeof(io->out));
}

static inline int16_t f32_to_s16(float v)
{
	if (!isfinite(v)) return 0;
	if (v >=  1.0f)   return INT16_MAX;
	if (v <= -1.0f)   return INT16_MIN;
	long s = lrint((double)v * 32767.0);
	if (s > INT16_MAX) return INT16_MAX;
	if (s < INT16_MIN) return INT16_MIN;
	return (int16_t)s;
}

#define EDSP_S24_MAX ( 8388607)
#define EDSP_S24_MIN (-8388608)

static inline int32_t f32_to_s24(float v)
{
	if (!isfinite(v)) return 0;
	double c = edsp_clamp((double)v, -1.0, 1.0);
	long s = lrint(c * 8388607.0);
	if (s > EDSP_S24_MAX) return EDSP_S24_MAX;
	if (s < EDSP_S24_MIN) return EDSP_S24_MIN;
	return (int32_t)s;
}

static inline int32_t f32_to_s32(float v)
{
	if (!isfinite(v))     return 0;
	if (v >= 0.9999995f)  return INT32_MAX;
	if (v <= -0.9999995f) return -INT32_MAX;
	return (int32_t)lrint((double)v * 2147483647.0);
}

static inline float push_pull(edsp_io_t *io, edsp_frame_fn fn, void *ctx, float l, float r)
{
	io->in[io->fill][0] = l;
	io->in[io->fill][1] = r;
	if (++io->fill == io->n) {
		io->fill = 0;
		fn(ctx, (const float (*)[EDSP_CH])io->in, io->out);
		io->read  = 0;
		io->avail = io->n;
	}
	if (io->avail == 0)
		return 0.0f;
	io->avail--;
	return io->out[io->read++];
}

void edsp_io_run(edsp_io_t *io, edsp_frame_fn fn, void *ctx,
                 const void *in, edsp_fmt_t in_fmt, void *out, edsp_fmt_t out_fmt, size_t frames)
{
	for (size_t i = 0; i < frames; i++) {
		float l, r;
		if (in_fmt == EDSP_S16) {
			const int16_t *s = (const int16_t *)in + 2 * i;
			l = (float)s[0] * (1.0f / 32768.0f);
			r = (float)s[1] * (1.0f / 32768.0f);
		} else if (in_fmt == EDSP_S24) {
			const int32_t *s = (const int32_t *)in + 2 * i;
			l = (float)((double)s[0] * (1.0 / 8388608.0));
			r = (float)((double)s[1] * (1.0 / 8388608.0));
		} else if (in_fmt == EDSP_S32) {
			const int32_t *s = (const int32_t *)in + 2 * i;
			l = (float)((double)s[0] * (1.0 / 2147483648.0));
			r = (float)((double)s[1] * (1.0 / 2147483648.0));
		} else {
			const float *s = (const float *)in + 2 * i;
			l = s[0];
			r = s[1];
		}

		float y = push_pull(io, fn, ctx, l, r);

		if (out_fmt == EDSP_S16) {
			int16_t *d = (int16_t *)out + 2 * i;
			d[0] = d[1] = f32_to_s16(y);
		} else if (out_fmt == EDSP_S24) {
			int32_t *d = (int32_t *)out + 2 * i;
			d[0] = d[1] = f32_to_s24(y);
		} else if (out_fmt == EDSP_S32) {
			int32_t *d = (int32_t *)out + 2 * i;
			d[0] = d[1] = f32_to_s32(y);
		} else {
			((float *)out)[i] = y;
		}
	}
}

void edsp_io_lr_init(edsp_io_lr_t *io, size_t n)
{
	io->n = n;
	edsp_io_lr_reset(io);
}

void edsp_io_lr_reset(edsp_io_lr_t *io)
{
	io->fill  = 0;
	io->read  = 0;
	io->avail = 0;
	memset(io->in, 0, sizeof(io->in));
	memset(io->out, 0, sizeof(io->out));
}

static inline void push_pull_lr(edsp_io_lr_t *io, edsp_frame_lr_fn fn, void *ctx,
                                float l, float r, float *yl, float *yr)
{
	io->in[io->fill][0] = l;
	io->in[io->fill][1] = r;
	if (++io->fill == io->n) {
		io->fill = 0;
		fn(ctx, (const float (*)[EDSP_CH])io->in, io->out);
		io->read  = 0;
		io->avail = io->n;
	}
	if (io->avail == 0) {
		*yl = 0.0f;
		*yr = 0.0f;
		return;
	}
	io->avail--;
	*yl = io->out[io->read][0];
	*yr = io->out[io->read][1];
	io->read++;
}

void edsp_io_lr_run(edsp_io_lr_t *io, edsp_frame_lr_fn fn, void *ctx,
                    const void *in, edsp_fmt_t in_fmt, void *out, edsp_fmt_t out_fmt, size_t frames)
{
	for (size_t i = 0; i < frames; i++) {
		float l, r;
		if (in_fmt == EDSP_S16) {
			const int16_t *s = (const int16_t *)in + 2 * i;
			l = (float)s[0] * (1.0f / 32768.0f);
			r = (float)s[1] * (1.0f / 32768.0f);
		} else if (in_fmt == EDSP_S24) {
			const int32_t *s = (const int32_t *)in + 2 * i;
			l = (float)((double)s[0] * (1.0 / 8388608.0));
			r = (float)((double)s[1] * (1.0 / 8388608.0));
		} else if (in_fmt == EDSP_S32) {
			const int32_t *s = (const int32_t *)in + 2 * i;
			l = (float)((double)s[0] * (1.0 / 2147483648.0));
			r = (float)((double)s[1] * (1.0 / 2147483648.0));
		} else {
			const float *s = (const float *)in + 2 * i;
			l = s[0];
			r = s[1];
		}

		float yl, yr;
		push_pull_lr(io, fn, ctx, l, r, &yl, &yr);

		if (out_fmt == EDSP_S16) {
			int16_t *d = (int16_t *)out + 2 * i;
			d[0] = f32_to_s16(yl);
			d[1] = f32_to_s16(yr);
		} else if (out_fmt == EDSP_S24) {
			int32_t *d = (int32_t *)out + 2 * i;
			d[0] = f32_to_s24(yl);
			d[1] = f32_to_s24(yr);
		} else if (out_fmt == EDSP_S32) {
			int32_t *d = (int32_t *)out + 2 * i;
			d[0] = f32_to_s32(yl);
			d[1] = f32_to_s32(yr);
		} else {
			float *d = (float *)out + 2 * i;
			d[0] = yl;
			d[1] = yr;
		}
	}
}
