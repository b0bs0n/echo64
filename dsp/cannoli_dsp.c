/*
 * cannoli_dsp.c — Self-contained, malloc-free 96 kHz playback DSP for Echo Dot 5th Gen (cannoli).
 *
 * Runs stereo-linked 768-sample (8.0 ms) frames in IEEE double precision
 * (ARMv8 NEON float64x2_t on aarch64, bit-identical FMA scalar fallback elsewhere) through:
 *   Volume (8 ms ramp) -> UserEQ + SpeechCut -> Continuous VolEQ (96 kHz fit)
 *   -> 10-section RBJ DriverEQ (96 kHz fit) -> 4-band MBLimiter (200/900/5000 Hz)
 *   -> Fullband Limiter (-0.1 dBFS, thermal + USPD headroom throttling)
 *   -> Mono downmix 0.5*(L+R) -> Optional post-FBL ultrasound presence tone.
 *
 * All filter coefficients are computed analytically from RBJ Audio EQ Cookbook
 * and Linkwitz-Riley formulas; no external files are read at runtime.
 */
#include "cannoli_dsp.h"

#include <math.h>
#include <string.h>

#if defined(__aarch64__) && !defined(CANNOLI_DSP_NO_NEON)
#include <arm_neon.h>
#define CANNOLI_USE_NEON 1
#else
#define CANNOLI_USE_NEON 0
#endif

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif
#ifndef M_SQRT1_2
#define M_SQRT1_2 0.70710678118654752440
#endif
#ifndef M_LN10
#define M_LN10 2.30258509299404568402
#endif

/* 1/e decay base (0.37) for per-sample limiter release. */
#define DECAY_BASE         0.37
/* Tiny target ceiling margin (1 - 2^-23) so rounding never exceeds limiter ceiling. */
#define LIM_TARGET_MARGIN  0.99999988

/* Default limiter ceilings (dBFS) and absolute thermal throttling caps (tiers 0..3). */
#define FBL_DEFAULT_DB     (-0.1)

enum {
	RBJ_HP = 0,
	RBJ_LP,
	RBJ_LS,
	RBJ_HS,
	RBJ_PK
};

static inline double clampd(double v, double lo, double hi)
{
	if (v < lo) return lo;
	if (v > hi) return hi;
	return v;
}

static inline double db_to_lin(double db)
{
	return pow(10.0, db / 20.0);
}

static inline double softplus(double z)
{
	return (z > 0.0) ? (z + log1p(exp(-z))) : log1p(exp(z));
}

static inline double smoothstep01(double t)
{
	if (t <= 0.0) return 0.0;
	if (t >= 1.0) return 1.0;
	return t * t * (3.0 - 2.0 * t);
}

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
	d[CANNOLI_VOL_STEPS] = clampd(e, 0.0, 3.0 * dl[CANNOLI_VOL_STEPS - 1]);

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
	return clampd(100.0 + 2.0 * db, 0.0, 100.0);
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

/* Smooth C1 staircase mapping normalized dial [0, 1] to VolEQ level [10, 100]. */
double cannoli_voleq_eff_level(float xf)
{
	static const double bp[9] = { 2.0, 4.0, 5.0, 7.0, 8.0, 11.0, 14.0, 16.0, 20.0 };
	double x = isfinite((double)xf) ? clampd((double)xf, 0.0, 1.0) : 0.0;
	double s = x * 30.0;
	double L = 10.0;
	for (size_t i = 0; i < 9; i++)
		L += 10.0 * smoothstep01(s - bp[i]);
	return L;
}

/* ---------- Stereo double-precision biquad & LR4 crossover (NEON / FMA scalar) ---------- */

static void biquad2_set_rbj(cannoli_biquad2_t *f, int type, double fs, double fc,
                            double gain_db, double q)
{
	double A  = pow(10.0, gain_db / 40.0);
	double w  = 2.0 * M_PI * fc / fs;
	double cw = cos(w);
	double sw = sin(w);
	double al = sw / (2.0 * q);
	double sA = 2.0 * sqrt(A) * al;
	double b0, b1, b2, a0, a1, a2;

	switch (type) {
	case RBJ_HP:
		b0 = (1.0 + cw) * 0.5;
		b1 = -(1.0 + cw);
		b2 = b0;
		a0 = 1.0 + al;
		a1 = -2.0 * cw;
		a2 = 1.0 - al;
		break;
	case RBJ_LP:
		b0 = (1.0 - cw) * 0.5;
		b1 = 1.0 - cw;
		b2 = b0;
		a0 = 1.0 + al;
		a1 = -2.0 * cw;
		a2 = 1.0 - al;
		break;
	case RBJ_LS:
		b0 = A * ((A + 1.0) - (A - 1.0) * cw + sA);
		b1 = 2.0 * A * ((A - 1.0) - (A + 1.0) * cw);
		b2 = A * ((A + 1.0) - (A - 1.0) * cw - sA);
		a0 = (A + 1.0) + (A - 1.0) * cw + sA;
		a1 = -2.0 * ((A - 1.0) + (A + 1.0) * cw);
		a2 = (A + 1.0) + (A - 1.0) * cw - sA;
		break;
	case RBJ_HS:
		b0 = A * ((A + 1.0) + (A - 1.0) * cw + sA);
		b1 = -2.0 * A * ((A - 1.0) + (A + 1.0) * cw);
		b2 = A * ((A + 1.0) + (A - 1.0) * cw - sA);
		a0 = (A + 1.0) - (A - 1.0) * cw + sA;
		a1 = 2.0 * ((A - 1.0) - (A + 1.0) * cw);
		a2 = (A + 1.0) - (A - 1.0) * cw - sA;
		break;
	default: /* RBJ_PK */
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

static void biquad2_set_allpass(cannoli_biquad2_t *f, double fs, double fc)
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

static inline void biquad2_reset(cannoli_biquad2_t *f)
{
	f->z1[0] = 0.0;
	f->z1[1] = 0.0;
	f->z2[0] = 0.0;
	f->z2[1] = 0.0;
}

/* Process one stereo TDF-II biquad section over a full 768-sample stereo frame. */
static void biquad2_process_frame(cannoli_biquad2_t *f,
                                  double buf[CANNOLI_DSP_FRAME][CANNOLI_DSP_CH])
{
#if CANNOLI_USE_NEON
	const float64x2_t b0  = vdupq_n_f64(f->b0);
	const float64x2_t b1  = vdupq_n_f64(f->b1);
	const float64x2_t b2  = vdupq_n_f64(f->b2);
	const float64x2_t na1 = vdupq_n_f64(-f->a1);
	const float64x2_t na2 = vdupq_n_f64(-f->a2);
	float64x2_t z1 = vld1q_f64(f->z1);
	float64x2_t z2 = vld1q_f64(f->z2);

	for (size_t i = 0; i < CANNOLI_DSP_FRAME; i++) {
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

	for (size_t i = 0; i < CANNOLI_DSP_FRAME; i++) {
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

static void cascade_process_frame(cannoli_biquad2_t *secs, size_t nsec,
                                  double buf[CANNOLI_DSP_FRAME][CANNOLI_DSP_CH])
{
	for (size_t s = 0; s < nsec; s++)
		biquad2_process_frame(&secs[s], buf);
}

static void xover4_init(cannoli_xover4_t *x, const double fc[CANNOLI_DSP_BANDS - 1], double fs)
{
	memset(x, 0, sizeof(*x));
	for (int i = 0; i < CANNOLI_DSP_BANDS - 1; i++) {
		biquad2_set_rbj(&x->low[i].a,  RBJ_LP, fs, fc[i], 0.0, M_SQRT1_2);
		biquad2_set_rbj(&x->low[i].b,  RBJ_LP, fs, fc[i], 0.0, M_SQRT1_2);
		biquad2_set_rbj(&x->high[i].a, RBJ_HP, fs, fc[i], 0.0, M_SQRT1_2);
		biquad2_set_rbj(&x->high[i].b, RBJ_HP, fs, fc[i], 0.0, M_SQRT1_2);
		for (int b = 0; b < i; b++)
			biquad2_set_allpass(&x->ap[i][b], fs, fc[i]);
	}
}

static void xover4_reset(cannoli_xover4_t *x)
{
	for (int i = 0; i < CANNOLI_DSP_BANDS - 1; i++) {
		biquad2_reset(&x->low[i].a);
		biquad2_reset(&x->low[i].b);
		biquad2_reset(&x->high[i].a);
		biquad2_reset(&x->high[i].b);
		for (int b = 0; b < i; b++)
			biquad2_reset(&x->ap[i][b]);
	}
}

static void xover4_process(cannoli_xover4_t *x,
                           const double in[CANNOLI_DSP_FRAME][CANNOLI_DSP_CH],
                           double bands[CANNOLI_DSP_BANDS][CANNOLI_DSP_FRAME][CANNOLI_DSP_CH])
{
	double (*rest)[CANNOLI_DSP_CH] = bands[CANNOLI_DSP_BANDS - 1];
	memcpy(rest, in, sizeof(double) * CANNOLI_DSP_FRAME * CANNOLI_DSP_CH);

	for (int i = 0; i < CANNOLI_DSP_BANDS - 1; i++) {
		double (*lo)[CANNOLI_DSP_CH] = bands[i];
		memcpy(lo, rest, sizeof(double) * CANNOLI_DSP_FRAME * CANNOLI_DSP_CH);
		biquad2_process_frame(&x->low[i].a, lo);
		biquad2_process_frame(&x->low[i].b, lo);
		biquad2_process_frame(&x->high[i].a, rest);
		biquad2_process_frame(&x->high[i].b, rest);
	}

	/* Allpass phase alignment: band 0 passes fc2 & fc3; band 1 passes fc3. */
	for (int i = 1; i < CANNOLI_DSP_BANDS - 1; i++) {
		for (int b = 0; b < i; b++)
			biquad2_process_frame(&x->ap[i][b], bands[b]);
	}
}

/* ---------- Frame-based look-ahead peak limiter (N = 768, stereo-linked) ---------- */

static void limiter_init(cannoli_limiter_t *l, double thresh_db, double la_ms,
                         double rel_ms, double hold_ms, double fs)
{
	memset(l, 0, sizeof(*l));
	l->ceiling  = db_to_lin(thresh_db);
	l->gain     = 1.0;
	l->m_target = 1.0;
	l->rel_r    = (rel_ms > 0.0) ? pow(DECAY_BASE, 1000.0 / (rel_ms * fs)) : 0.0;

	int la = (int)(la_ms * 0.001 * fs);
	if (la < 1) la = 1;
	if (la > CANNOLI_DSP_MAX_LA) la = CANNOLI_DSP_MAX_LA;
	l->la_samples = la;

	int h = (int)(hold_ms * fs / (1000.0 * (double)CANNOLI_DSP_FRAME) + 0.5);
	if (h < 0) h = 0;
	if (h > CANNOLI_DSP_MAX_HIST - 1) h = CANNOLI_DSP_MAX_HIST - 1;
	l->hold_frames = h;
	l->hold_cnt    = h; /* expired at startup */
	l->hist_len    = h + 1;
	l->hist_idx    = 0;
	for (int i = 0; i < l->hist_len; i++)
		l->hist[i] = 1.0;
}

static void limiter_reset(cannoli_limiter_t *l)
{
	l->gain     = 1.0;
	l->m_target = 1.0;
	l->hold_cnt = l->hold_frames;
	l->hist_idx = 0;
	for (int i = 0; i < l->hist_len; i++)
		l->hist[i] = 1.0;
	memset(l->delay, 0, sizeof(l->delay));
}

static inline void limiter_set_ceiling(cannoli_limiter_t *l, double db)
{
	l->ceiling = db_to_lin(db);
}

static void limiter_process_frame(cannoli_limiter_t *l,
                                  double buf[CANNOLI_DSP_FRAME][CANNOLI_DSP_CH],
                                  double delayed[CANNOLI_DSP_FRAME][CANNOLI_DSP_CH])
{
	const size_t L = (size_t)l->la_samples;

	/* 1. Stereo peak across the whole N-sample input frame. */
	double peak = 0.0;
	for (size_t i = 0; i < CANNOLI_DSP_FRAME; i++) {
		double al = fabs(buf[i][0]);
		double ar = fabs(buf[i][1]);
		if (al > peak) peak = al;
		if (ar > peak) peak = ar;
	}

	/* 2. Target gain for this frame with 1 - 2^-23 margin. */
	double g_t = (peak <= l->ceiling) ? 1.0 : ((l->ceiling * LIM_TARGET_MARGIN) / peak);

	/* 3. Record frame target gain in ring buffer of length H + 1. */
	l->hist[l->hist_idx] = g_t;
	l->hist_idx = (l->hist_idx + 1) % l->hist_len;

	/* 4. Assemble delayed frame: [old delay (L) | current input head (N - L)]. */
	memcpy(delayed, l->delay, L * sizeof(double[CANNOLI_DSP_CH]));
	memcpy(delayed + L, buf, (CANNOLI_DSP_FRAME - L) * sizeof(double[CANNOLI_DSP_CH]));
	memcpy(l->delay, buf + (CANNOLI_DSP_FRAME - L), L * sizeof(double[CANNOLI_DSP_CH]));

	double cur = l->gain;
	if (g_t == 1.0 && cur == 1.0) {
		memcpy(buf, delayed, CANNOLI_DSP_FRAME * sizeof(double[CANNOLI_DSP_CH]));
		l->m_target = 1.0;
		return;
	}

	if (g_t <= cur) {
		/* Attack: linear ramp across the L look-ahead samples landing on g_t, then flat g_t. */
		double step = (cur - g_t) / (double)L;
		for (size_t i = 0; i < L; i++) {
			double gi = (i + 1 == L) ? g_t : (cur - (double)(i + 1) * step);
			buf[i][0] = delayed[i][0] * gi;
			buf[i][1] = delayed[i][1] * gi;
		}
		for (size_t i = L; i < CANNOLI_DSP_FRAME; i++) {
			buf[i][0] = delayed[i][0] * g_t;
			buf[i][1] = delayed[i][1] * g_t;
		}
		l->gain     = g_t;
		l->m_target = g_t;
		l->hold_cnt = 0;
	} else if (l->hold_cnt < l->hold_frames) {
		/* Hold: whole frame at constant current gain. */
		for (size_t i = 0; i < CANNOLI_DSP_FRAME; i++) {
			buf[i][0] = delayed[i][0] * cur;
			buf[i][1] = delayed[i][1] * cur;
		}
		l->hold_cnt++;
	} else {
		/*
		 * Release: per-sample one-pole toward min(m, g_t) over the L delayed tail samples
		 * of the previous frame, then toward min(ring[0..H]) over the remaining N - L samples.
		 */
		const double c = l->rel_r;
		const double one_minus_c = 1.0 - c;
		double m = (l->m_target < g_t) ? l->m_target : g_t;
		for (size_t i = 0; i < L; i++) {
			cur = c * cur + one_minus_c * m;
			if (m == 1.0 && 1.0 - cur < 1e-7)
				cur = 1.0;
			buf[i][0] = delayed[i][0] * cur;
			buf[i][1] = delayed[i][1] * cur;
		}
		m = 1.0;
		for (int k = 0; k < l->hist_len; k++) {
			if (l->hist[k] < m)
				m = l->hist[k];
		}
		for (size_t i = L; i < CANNOLI_DSP_FRAME; i++) {
			cur = c * cur + one_minus_c * m;
			if (m == 1.0 && 1.0 - cur < 1e-7)
				cur = 1.0;
			buf[i][0] = delayed[i][0] * cur;
			buf[i][1] = delayed[i][1] * cur;
		}
		l->gain     = cur;
		l->m_target = m;
	}
}

/* ---------- Stage parameterization ---------- */

static void update_usereq(cannoli_dsp_t *d, float bass_db, float mid_db, float treble_db, int speech_cut)
{
	double fs = d->sample_rate;
	double b  = clampd((double)bass_db,   -6.0, 6.0);
	double m  = clampd((double)mid_db,    -6.0, 6.0);
	double t  = clampd((double)treble_db, -6.0, 6.0);
	double sc = speech_cut ? -9.0 : 0.0;

	/* Continuous RBJ cookbook poles kept at 0 dB when inactive to prevent switching clicks. */
	biquad2_set_rbj(&d->usereq[0], RBJ_LS, fs,  200.0,  b, M_SQRT1_2);
	biquad2_set_rbj(&d->usereq[1], RBJ_HS, fs,  200.0,  m, M_SQRT1_2);
	biquad2_set_rbj(&d->usereq[2], RBJ_HS, fs, 2000.0, -m, M_SQRT1_2);
	biquad2_set_rbj(&d->usereq[3], RBJ_HS, fs, 2000.0,  t, M_SQRT1_2);
	biquad2_set_rbj(&d->usereq[4], RBJ_LS, fs,  400.0, sc, M_SQRT1_2);
}

static void design_voleq_for_level(cannoli_dsp_t *d, double L)
{
	double fs = d->sample_rate;
	double Lc = clampd(L, 10.0, 100.0);
	double u  = (Lc < 60.0) ? (60.0 - Lc) : 0.0;

	double raw_ls = 0.2202807 * u + 6.266975e-6 * pow(u, 3.462377);
	double raw_hs = 0.3370916 * raw_ls - 0.0253678 * 0.3 * softplus((Lc - 58.74426) / 0.3);
	double g_ls   = raw_ls * 0.9895114591969686;
	double g_hs   = raw_hs * 1.0181882375299187;

	biquad2_set_rbj(&d->voleq[0], RBJ_LS, fs,  106.68141696691688, g_ls, 0.39857133556441493);
	biquad2_set_rbj(&d->voleq[1], RBJ_HS, fs, 9783.36888724556,    g_hs, 0.787563776888482);
}

static void init_driver_eq(cannoli_dsp_t *d)
{
	/*
	 * Clean-room 10-section RBJ parametric cascade fitted natively at 96 kHz
	 * (0.108 dB RMS, 0.351 dB max, 0.022 dB bass RMS, max pole radius 0.998554).
	 */
	static const double k_gain_db = 2.69205879151573;
	static const struct {
		int    type;
		double fc;
		double q;
		double gain_db;
	} secs[CANNOLI_DSP_DRIVER_SECS] = {
		{ RBJ_HP,    51.79678185094456,  0.8983814743902288,   0.0                 },
		{ RBJ_LS,   150.7115826463332,   1.5978142851519717, +10.592344712831421   },
		{ RBJ_HS,   757.655561707145,    1.1284290653306899,  -3.204948063769997   },
		{ RBJ_PK,  7679.828888738224,    0.8808722913098371, +13.188595279784424   },
		{ RBJ_PK,  8410.32725139269,     3.4441339874847343,  -9.587498086258561   },
		{ RBJ_PK,  3135.0282085673343,   1.6529492008415405,  -8.10029462263244    },
		{ RBJ_PK, 14762.223382153927,    1.885105289986949,   -3.7493535700193337  },
		{ RBJ_PK,   120.16017905927431,  2.2485241339978863,  +3.2899887147986075  },
		{ RBJ_PK,  2509.4012380012628,   3.56239289134884,    -2.317685817944936   },
		{ RBJ_PK,  1038.3682885178866,   1.0298656077159625,  +2.537527332958947   },
	};

	double k = db_to_lin(k_gain_db);
	for (size_t i = 0; i < CANNOLI_DSP_DRIVER_SECS; i++) {
		biquad2_set_rbj(&d->driver[i], secs[i].type, d->sample_rate,
		                secs[i].fc, secs[i].gain_db, secs[i].q);
	}
	d->driver[0].b0 *= k;
	d->driver[0].b1 *= k;
	d->driver[0].b2 *= k;
}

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

static double fbl_base_db_for_tier(int tier)
{
	static const double thermal_cap_db[4] = { 0.0, -2.0, -3.0, -5.0 };
	if (tier < 0) tier = 0;
	if (tier > 3) tier = 3;
	double full = FBL_DEFAULT_DB;
	if (tier > 0 && thermal_cap_db[tier] < full)
		full = thermal_cap_db[tier];
	return full;
}

static double compute_us_target_amp(const cannoli_dsp_t *d, int muted)
{
	if (d->us_want_hz == 0 || muted)
		return 0.0;
	double fbl_base_db = fbl_base_db_for_tier(d->last_thermal);
	double uspd_db     = uspd_fbl_db_for_vol(d, d->last_vol >= 0.0f ? d->last_vol : 0.67f);
	double uspd_eff_db = (uspd_db < fbl_base_db) ? uspd_db : fbl_base_db;
	double amp = db_to_lin(fbl_base_db) - db_to_lin(uspd_eff_db);
	return (amp > 0.0) ? amp : 0.0;
}

static void update_limiter_ceilings(cannoli_dsp_t *d)
{
	static const double base_band[CANNOLI_DSP_BANDS] = { -2.0, -1.0, -1.0, -1.0 };
	static const double thermal_cap_db[4]            = {  0.0, -2.0, -3.0, -5.0 };

	int tier = d->last_thermal;
	if (tier < 0) tier = 0;
	if (tier > 3) tier = 3;

	/* MBL thermal throttling: absolute dB caps, never raising a band above its default. */
	for (int b = 0; b < CANNOLI_DSP_BANDS; b++) {
		double lim = base_band[b];
		if (tier > 0 && thermal_cap_db[tier] < lim)
			lim = thermal_cap_db[tier];
		limiter_set_ceiling(&d->band_lim[b], lim);
	}

	/*
	 * FBL ceiling: min(-0.1, thermal_cap), minus headroom for any active or fading
	 * ultrasound tone so (music + tone) never exceeds the thermal-capped ceiling.
	 */
	double fbl_base_lin = db_to_lin(fbl_base_db_for_tier(tier));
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
	for (size_t i = 0; i < CANNOLI_DSP_USEREQ_SECS; i++)
		biquad2_reset(&d->usereq[i]);
	for (size_t i = 0; i < CANNOLI_DSP_VOLEQ_SECS; i++)
		biquad2_reset(&d->voleq[i]);
	for (size_t i = 0; i < CANNOLI_DSP_DRIVER_SECS; i++)
		biquad2_reset(&d->driver[i]);
	xover4_reset(&d->lim_xover);
	for (int b = 0; b < CANNOLI_DSP_BANDS; b++)
		limiter_reset(&d->band_lim[b]);
	limiter_reset(&d->full_lim);

	/* Clear ultrasound fade state so restart/bypass toggle fades cleanly from silence. */
	d->us_cur_hz    = 0;
	d->us_gain      = 0.0;
	d->us_phase     = 0.0;
	d->us_phase_inc = 0.0;
	if (d->us_fbl_active && d->us_target_amp == 0.0) {
		d->us_fbl_active = 0;
		update_limiter_ceilings(d);
	}
}

/* ---------- Public API ---------- */

void cannoli_dsp_init(cannoli_dsp_t *d, double sample_rate)
{
	memset(d, 0, sizeof(*d));
	d->sample_rate = (sample_rate > 0.0) ? sample_rate : (double)CANNOLI_DSP_RATE;
	vol_hermite_build(d->vol_y, d->vol_d, &d->vol_nexp);

	d->us_fade_alpha      = 1.0 - exp(-1.0 / (0.02 * d->sample_rate));
	d->voleq_smooth_alpha = 1.0 - exp(-((double)CANNOLI_DSP_FRAME * 1000.0 / d->sample_rate) / 20.0);

	d->last_seq       = UINT32_MAX;
	d->last_vol       = -1.0f;
	d->last_bass      = 99.0f;
	d->last_mid       = 99.0f;
	d->last_treble    = 99.0f;
	d->last_flags     = UINT32_MAX;
	d->last_thermal   = -1;
	d->voleq_L_cur    = -1.0;
	d->voleq_L_target = -1.0;

	init_driver_eq(d);

	static const double lim_fc[3]   = { 200.0, 900.0, 5000.0 };
	static const double lim_thr[4]  = {  -2.0,  -1.0,   -1.0,  -1.0 };
	static const double lim_rel[4]  = { 500.0, 300.0,  200.0, 200.0 };

	xover4_init(&d->lim_xover, lim_fc, d->sample_rate);
	for (int b = 0; b < CANNOLI_DSP_BANDS; b++)
		limiter_init(&d->band_lim[b], lim_thr[b], 2.0, lim_rel[b], 0.0, d->sample_rate);
	limiter_init(&d->full_lim, FBL_DEFAULT_DB, 1.0, 8.0, 24.0, d->sample_rate);

	echo_dsp_state_t def;
	echo_dsp_state_defaults(&def);
	cannoli_dsp_apply_state(d, &def, 0);
	d->vol_gain = d->vol_target;
}

void cannoli_dsp_reset(cannoli_dsp_t *d)
{
	reset_dsp_filters(d);
	d->vol_gain       = d->vol_target;
	d->bypass_active  = d->bypass_want;
	d->bypass_fade_in = 0;
	if (d->voleq_L_target >= 0.0 && d->voleq_L_cur != d->voleq_L_target) {
		d->voleq_L_cur = d->voleq_L_target;
		design_voleq_for_level(d, d->voleq_L_cur);
	}
	d->in_fill   = 0;
	d->out_read  = 0;
	d->out_avail = 0;
	memset(d->in_fifo, 0, sizeof(d->in_fifo));
	memset(d->out_fifo, 0, sizeof(d->out_fifo));
}

void cannoli_dsp_apply_state(cannoli_dsp_t *d, const echo_dsp_state_t *st, int thermal_tier)
{
	if (!st)
		return;
	if (st->thermal_mode >= 0 && st->thermal_mode <= 3)
		thermal_tier = st->thermal_mode;
	if (thermal_tier < 0) thermal_tier = 0;
	if (thermal_tier > 3) thermal_tier = 3;

	/* Reject non-finite control values so NaN/Inf can never poison filter state. */
	float vol    = isfinite(st->volume)    ? (float)clampd((double)st->volume, 0.0, 1.0)
	                                       : (d->last_vol >= 0.0f ? d->last_vol : 0.67f);
	float bass   = isfinite(st->bass_db)   ? (float)clampd((double)st->bass_db, -6.0, 6.0)
	                                       : (d->last_bass <= 6.0f ? d->last_bass : 0.0f);
	float mid    = isfinite(st->mid_db)    ? (float)clampd((double)st->mid_db, -6.0, 6.0)
	                                       : (d->last_mid <= 6.0f ? d->last_mid : 0.0f);
	float treble = isfinite(st->treble_db) ? (float)clampd((double)st->treble_db, -6.0, 6.0)
	                                       : (d->last_treble <= 6.0f ? d->last_treble : 0.0f);

	int muted  = (st->flags & ECHO_DSP_FLAG_MUTE) != 0;
	int speech = (st->flags & ECHO_DSP_FLAG_SPEECH_CUT) != 0;
	int bypass = (st->flags & ECHO_DSP_FLAG_BYPASS) != 0;

	/* Validate ultrasound frequency: 0 or [24000..44000] Hz strictly below Nyquist. */
	uint32_t us_hz = st->ultrasound_hz;
	if (us_hz != 0 &&
	    (us_hz < ECHO_DSP_US_MIN_HZ || us_hz > ECHO_DSP_US_MAX_HZ ||
	     2.0 * (double)us_hz >= d->sample_rate)) {
		us_hz = 0;
	}

	if (d->last_flags == UINT32_MAX) {
		d->bypass_active  = bypass;
		d->bypass_want    = bypass;
		d->bypass_fade_in = 0;
	} else {
		/* Defer filter reset to process_one_frame so the old path fades out cleanly first. */
		d->bypass_want = bypass;
	}

	int ceilings_dirty = 0;
	int mute_changed   = (d->last_flags == UINT32_MAX) ||
	                     ((st->flags & ECHO_DSP_FLAG_MUTE) != (d->last_flags & ECHO_DSP_FLAG_MUTE));

	if (vol != d->last_vol || mute_changed) {
		if (muted || vol <= 0.0f) {
			d->vol_target = 0.0;
		} else {
			double db = vol_eval_db(d->vol_y, d->vol_d, d->vol_nexp, (double)vol);
			d->vol_target = isfinite(db) ? db_to_lin(db) : 0.0;
		}
		if (vol != d->last_vol) {
			double target_L = cannoli_voleq_eff_level(vol);
			d->voleq_L_target = target_L;
			if (d->voleq_L_cur < 0.0) {
				d->voleq_L_cur = target_L;
				design_voleq_for_level(d, d->voleq_L_cur);
			}
			ceilings_dirty = 1;
		}
		if (mute_changed)
			ceilings_dirty = 1;
		d->last_vol = vol;
	}

	if (bass != d->last_bass || mid != d->last_mid || treble != d->last_treble ||
	    (st->flags & ECHO_DSP_FLAG_SPEECH_CUT) != (d->last_flags & ECHO_DSP_FLAG_SPEECH_CUT)) {
		update_usereq(d, bass, mid, treble, speech);
		d->last_bass   = bass;
		d->last_mid    = mid;
		d->last_treble = treble;
	}

	if (thermal_tier != d->last_thermal) {
		d->last_thermal = thermal_tier;
		ceilings_dirty = 1;
	}

	if (us_hz != d->us_want_hz || ceilings_dirty) {
		d->us_want_hz    = us_hz;
		d->us_target_amp = compute_us_target_amp(d, muted);
		if (d->us_target_amp > 0.0) {
			if (!d->us_fbl_active) {
				d->us_fbl_active = 1;
				ceilings_dirty = 1;
			}
		} else {
			/* Keep USPD FBL headroom active until any running tone finishes fading out. */
			if (d->us_fbl_active && d->us_gain == 0.0) {
				d->us_fbl_active = 0;
				ceilings_dirty = 1;
			}
		}
	}

	if (ceilings_dirty)
		update_limiter_ceilings(d);

	d->last_flags = st->flags;
	d->last_seq   = st->seq;
}

/* Process one complete 768-sample stereo frame in d->frame_lr -> mono output in out_mono. */
static void process_one_frame(cannoli_dsp_t *d, float out_mono[CANNOLI_DSP_FRAME])
{
	/* 1. Master Volume Gain (smooth 8 ms linear ramp across 768 samples). */
	const double g0 = d->vol_gain;
	const double g1 = d->vol_target;
	if (g0 == g1) {
		if (g1 != 1.0) {
			for (size_t i = 0; i < CANNOLI_DSP_FRAME; i++) {
				d->frame_lr[i][0] *= g1;
				d->frame_lr[i][1] *= g1;
			}
		}
	} else {
		const double dg = (g1 - g0) / (double)CANNOLI_DSP_FRAME;
		for (size_t i = 0; i < CANNOLI_DSP_FRAME; i++) {
			double g = (i + 1 == CANNOLI_DSP_FRAME) ? g1 : (g0 + dg * (double)(i + 1));
			d->frame_lr[i][0] *= g;
			d->frame_lr[i][1] *= g;
		}
		d->vol_gain = g1;
	}

	/*
	 * Click-free bypass fade-in: apply C1 raised-cosine 8 ms window at the INPUT
	 * of the newly activated path so IIR filters and limiters see a zero-slope
	 * ramp from 0.0 (eliminating any step-response transient after limiter delay).
	 */
	if (d->bypass_fade_in) {
		for (size_t i = 0; i < CANNOLI_DSP_FRAME; i++) {
			double w = 0.5 * (1.0 - cos(M_PI * (double)(i + 1) / (double)CANNOLI_DSP_FRAME));
			d->frame_lr[i][0] *= w;
			d->frame_lr[i][1] *= w;
		}
		d->bypass_fade_in = 0;
	}

	if (d->bypass_active) {
		for (size_t i = 0; i < CANNOLI_DSP_FRAME; i++) {
			double m = 0.5 * (d->frame_lr[i][0] + d->frame_lr[i][1]);
			out_mono[i] = (float)clampd(m, -1.0, 1.0);
		}
	} else {
		/* 2. UserEQ (4 shelves) + SpeechCut (1 low-shelf @ 400 Hz). */
		cascade_process_frame(d->usereq, CANNOLI_DSP_USEREQ_SECS, d->frame_lr);

		/* 3. Continuous Click-Free VolEQ (20 ms 1-pole dial smoothing, 96 kHz fit). */
		if (fabs(d->voleq_L_target - d->voleq_L_cur) > 1e-6) {
			d->voleq_L_cur += (d->voleq_L_target - d->voleq_L_cur) * d->voleq_smooth_alpha;
			if (fabs(d->voleq_L_target - d->voleq_L_cur) < 1e-3)
				d->voleq_L_cur = d->voleq_L_target;
			design_voleq_for_level(d, d->voleq_L_cur);
		}
		cascade_process_frame(d->voleq, CANNOLI_DSP_VOLEQ_SECS, d->frame_lr);

		/* 4. Clean-Room 10-Section RBJ DriverEQ (96 kHz native). */
		cascade_process_frame(d->driver, CANNOLI_DSP_DRIVER_SECS, d->frame_lr);

		/* 5. Stereo-Linked 4-Band Look-Ahead MBLimiter (200 / 900 / 5000 Hz, 2 ms LA). */
		xover4_process(&d->lim_xover, d->frame_lr, d->band_lr);
		for (int b = 0; b < CANNOLI_DSP_BANDS; b++)
			limiter_process_frame(&d->band_lim[b], d->band_lr[b], d->lim_delayed);
		for (size_t i = 0; i < CANNOLI_DSP_FRAME; i++) {
			d->frame_lr[i][0] = d->band_lr[0][i][0] + d->band_lr[1][i][0]
			                  + d->band_lr[2][i][0] + d->band_lr[3][i][0];
			d->frame_lr[i][1] = d->band_lr[0][i][1] + d->band_lr[1][i][1]
			                  + d->band_lr[2][i][1] + d->band_lr[3][i][1];
		}

		/* 6. Stereo-Linked Fullband Look-Ahead DriverFBL (-0.1 dBFS, 1 ms LA, 3-frame hold). */
		if (d->us_fbl_active)
			update_limiter_ceilings(d);
		limiter_process_frame(&d->full_lim, d->frame_lr, d->lim_delayed);

		/* 7. ChannelMapper Mono Downmix 0.5*(L+R) + 8. Optional Post-FBL Ultrasound Tone. */
		if (d->us_target_amp == 0.0 && d->us_gain == 0.0) {
			if (d->us_cur_hz != d->us_want_hz) {
				d->us_cur_hz    = d->us_want_hz;
				d->us_phase     = 0.0;
				d->us_phase_inc = (d->us_cur_hz > 0)
					? (2.0 * M_PI * (double)d->us_cur_hz / d->sample_rate)
					: 0.0;
			}
			for (size_t i = 0; i < CANNOLI_DSP_FRAME; i++) {
				double m = 0.5 * (d->frame_lr[i][0] + d->frame_lr[i][1]);
				out_mono[i] = (float)clampd(m, -1.0, 1.0);
			}
		} else {
			const double alpha  = d->us_fade_alpha;
			const double two_pi = 2.0 * M_PI;
			for (size_t i = 0; i < CANNOLI_DSP_FRAME; i++) {
				double m = 0.5 * (d->frame_lr[i][0] + d->frame_lr[i][1]);

				double want_amp = d->us_target_amp;
				if (d->us_want_hz != d->us_cur_hz) {
					want_amp = 0.0; /* fade old tone down to silence before switching frequency */
					if (d->us_gain < 1e-5) {
						d->us_cur_hz    = d->us_want_hz;
						d->us_gain      = 0.0;
						d->us_phase     = 0.0;
						d->us_phase_inc = (d->us_cur_hz > 0)
							? (two_pi * (double)d->us_cur_hz / d->sample_rate)
							: 0.0;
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

				out_mono[i] = (float)clampd(m, -1.0, 1.0);
			}

			/* Release USPD FBL headroom throttle once fade-out reaches silence. */
			if (d->us_target_amp == 0.0 && d->us_gain == 0.0 && d->us_fbl_active) {
				d->us_fbl_active = 0;
				update_limiter_ceilings(d);
			}
		}
	}

	/*
	 * Click-free bypass fade-out: when bypass_want != bypass_active, apply a C1
	 * raised-cosine 8 ms fade-out to the old path's output (landing on exact 0.0),
	 * then reset filters and flip bypass_active so the next frame fades in cleanly.
	 */
	if (d->bypass_want != d->bypass_active) {
		for (size_t i = 0; i < CANNOLI_DSP_FRAME; i++) {
			double w = 0.5 * (1.0 + cos(M_PI * (double)(i + 1) / (double)CANNOLI_DSP_FRAME));
			out_mono[i] = (float)((double)out_mono[i] * w);
		}
		reset_dsp_filters(d);
		d->bypass_active  = d->bypass_want;
		d->bypass_fade_in = 1;
	}
}

static inline int16_t float_to_s16(float v)
{
	if (!isfinite(v)) return 0;
	if (v >=  1.0f)   return INT16_MAX;
	if (v <= -1.0f)   return INT16_MIN;
	long s = lrint((double)v * 32767.0);
	if (s > INT16_MAX) return INT16_MAX;
	if (s < INT16_MIN) return INT16_MIN;
	return (int16_t)s;
}

/*
 * Always run through the fixed 768-sample framing FIFO so arbitrary or mixed
 * ALSA transfer sizes (1536, 1000, 256, 17, 1) have constant 767-sample framing
 * latency with 0.00e+00 mid-stream discrepancy.
 */
static inline float push_pull_sample(cannoli_dsp_t *d, float l, float r)
{
	d->in_fifo[d->in_fill][0] = l;
	d->in_fifo[d->in_fill][1] = r;
	d->in_fill++;
	if (d->in_fill == CANNOLI_DSP_FRAME) {
		for (size_t i = 0; i < CANNOLI_DSP_FRAME; i++) {
			d->frame_lr[i][0] = (double)d->in_fifo[i][0];
			d->frame_lr[i][1] = (double)d->in_fifo[i][1];
		}
		d->in_fill = 0;
		process_one_frame(d, d->out_fifo);
		d->out_read  = 0;
		d->out_avail = CANNOLI_DSP_FRAME;
	}
	if (d->out_avail > 0) {
		float y = d->out_fifo[d->out_read++];
		d->out_avail--;
		return y;
	}
	return 0.0f;
}

void cannoli_dsp_process_s16_to_s16(cannoli_dsp_t *d, const int16_t *in_lr, int16_t *out_lr, size_t frames)
{
	const float inv = 1.0f / 32768.0f;
	for (size_t off = 0; off < frames; off++) {
		size_t idx = off * 2;
		float y = push_pull_sample(d, (float)in_lr[idx] * inv, (float)in_lr[idx + 1] * inv);
		int16_t s = float_to_s16(y);
		out_lr[idx]     = s;
		out_lr[idx + 1] = s;
	}
}

void cannoli_dsp_process_s32_to_s16(cannoli_dsp_t *d, const int32_t *in_lr, int16_t *out_lr, size_t frames)
{
	const double inv = 1.0 / 2147483648.0;
	for (size_t off = 0; off < frames; off++) {
		size_t idx = off * 2;
		float y = push_pull_sample(d, (float)((double)in_lr[idx] * inv),
		                              (float)((double)in_lr[idx + 1] * inv));
		int16_t s = float_to_s16(y);
		out_lr[idx]     = s;
		out_lr[idx + 1] = s;
	}
}

void cannoli_dsp_process_f32(cannoli_dsp_t *d, const float *in_lr, float *out_mono, size_t frames)
{
	for (size_t off = 0; off < frames; off++) {
		size_t idx = off * 2;
		out_mono[off] = push_pull_sample(d, in_lr[idx], in_lr[idx + 1]);
	}
}
