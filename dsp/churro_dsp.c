/*
 * churro_dsp.c — Self-contained, malloc-free 48 kHz playback DSP for Echo Pop (churro).
 *
 * Runs stereo-linked 384-sample (8.0 ms) frames in IEEE double precision
 * (ARMv8 NEON float64x2_t on aarch64, bit-identical FMA scalar fallback elsewhere) through:
 *   Volume (5 ms exponential ramp) -> UserEQ + SpeechCut
 *   -> 4-band MBCompressor (70/200/5000 Hz) -> Continuous VolEQ (20 ms smoothing + sliding HPF)
 *   -> 12-section RBJ DriverEQ -> 4-band MBLimiter (70/165/4000 Hz)
 *   -> Fullband Limiter (-1.0 dBFS, thermal caps 0/-3/-8/-15 dB) -> PBTL mono sum 0.5*(L+R).
 *
 * All filter coefficients are computed analytically from RBJ Audio EQ Cookbook
 * and Linkwitz-Riley formulas; no external files are read at runtime.
 */
#include "churro_dsp.h"

#include <math.h>
#include <string.h>

#if defined(__aarch64__) && !defined(CHURRO_DSP_NO_NEON)
#include <arm_neon.h>
#define CHURRO_USE_NEON 1
#else
#define CHURRO_USE_NEON 0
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

/* 1/e time-constant decay base (0.37) for per-frame MBC and per-sample limiter release. */
#define DECAY_BASE         0.37
/* Tiny target ceiling margin (1 - 2^-23) so rounding never exceeds the limiter ceiling. */
#define LIM_TARGET_MARGIN  0.99999988

/* Default limiter ceilings (dBFS) and absolute thermal throttling caps (tiers 0..3). */
#define FBL_DEFAULT_DB     (-1.0)
static const double band_lim_db[CHURRO_DSP_BANDS] = { -10.0, -8.0, -3.0, -4.0 };
static const double thermal_cap_db[4]             = {   0.0, -3.0, -8.0, -15.0 };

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

/* ---------- Continuous fitted volume curve ---------- */

static const double VOL_DB_K[5]  = { 0.6215428, 0.003331333, 36.88675, 109.0357, 4.341506 };
static const double VOL_PCT_K[5] = { 0.6770799, 0.003917307, 38.67243, 129.0636, 2.499838 };
static const double VOL_X1       = 1.0 / 30.0;

static double knee_curve(double x, double base, double slope, const double k[5])
{
	double s = k[1] * softplus((k[0] - x) / k[1]);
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

/* Smooth C1 staircase mapping normalized dial [0, 1] to VolEQ level [10, 100]. */
double churro_voleq_eff_level(float xf)
{
	static const double bp[9] = { 2.0, 3.0, 4.0, 6.0, 8.0, 10.0, 13.0, 16.0, 20.0 };
	double x = isfinite((double)xf) ? clampd((double)xf, 0.0, 1.0) : 0.0;
	double s = x * 30.0;
	double L = 10.0;
	for (size_t i = 0; i < 9; i++)
		L += 10.0 * smoothstep01(s - bp[i]);
	return L;
}

/* ---------- Stereo double-precision biquad & LR4 crossover (NEON / FMA scalar) ---------- */

static void biquad2_set_rbj(churro_biquad2_t *f, int type, double fs, double fc,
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

static void biquad2_set_allpass(churro_biquad2_t *f, double fs, double fc)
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

static inline void biquad2_reset(churro_biquad2_t *f)
{
	f->z1[0] = 0.0;
	f->z1[1] = 0.0;
	f->z2[0] = 0.0;
	f->z2[1] = 0.0;
}

/* Process one stereo TDF-II biquad section over a full 384-sample stereo frame. */
static void biquad2_process_frame(churro_biquad2_t *f,
                                  double buf[CHURRO_DSP_FRAME][CHURRO_DSP_CH])
{
#if CHURRO_USE_NEON
	const float64x2_t b0  = vdupq_n_f64(f->b0);
	const float64x2_t b1  = vdupq_n_f64(f->b1);
	const float64x2_t b2  = vdupq_n_f64(f->b2);
	const float64x2_t na1 = vdupq_n_f64(-f->a1);
	const float64x2_t na2 = vdupq_n_f64(-f->a2);
	float64x2_t z1 = vld1q_f64(f->z1);
	float64x2_t z2 = vld1q_f64(f->z2);

	for (size_t i = 0; i < CHURRO_DSP_FRAME; i++) {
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

	for (size_t i = 0; i < CHURRO_DSP_FRAME; i++) {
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

static void cascade_process_frame(churro_biquad2_t *secs, size_t nsec,
                                  double buf[CHURRO_DSP_FRAME][CHURRO_DSP_CH])
{
	for (size_t s = 0; s < nsec; s++)
		biquad2_process_frame(&secs[s], buf);
}

static void xover4_init(churro_xover4_t *x, const double fc[CHURRO_DSP_BANDS - 1], double fs)
{
	memset(x, 0, sizeof(*x));
	for (int i = 0; i < CHURRO_DSP_BANDS - 1; i++) {
		biquad2_set_rbj(&x->low[i].a,  RBJ_LP, fs, fc[i], 0.0, M_SQRT1_2);
		biquad2_set_rbj(&x->low[i].b,  RBJ_LP, fs, fc[i], 0.0, M_SQRT1_2);
		biquad2_set_rbj(&x->high[i].a, RBJ_HP, fs, fc[i], 0.0, M_SQRT1_2);
		biquad2_set_rbj(&x->high[i].b, RBJ_HP, fs, fc[i], 0.0, M_SQRT1_2);
		for (int b = 0; b < i; b++)
			biquad2_set_allpass(&x->ap[i][b], fs, fc[i]);
	}
}

static void xover4_reset(churro_xover4_t *x)
{
	for (int i = 0; i < CHURRO_DSP_BANDS - 1; i++) {
		biquad2_reset(&x->low[i].a);
		biquad2_reset(&x->low[i].b);
		biquad2_reset(&x->high[i].a);
		biquad2_reset(&x->high[i].b);
		for (int b = 0; b < i; b++)
			biquad2_reset(&x->ap[i][b]);
	}
}

static void xover4_process(churro_xover4_t *x,
                           const double in[CHURRO_DSP_FRAME][CHURRO_DSP_CH],
                           double bands[CHURRO_DSP_BANDS][CHURRO_DSP_FRAME][CHURRO_DSP_CH])
{
	double (*rest)[CHURRO_DSP_CH] = bands[CHURRO_DSP_BANDS - 1];
	memcpy(rest, in, sizeof(double) * CHURRO_DSP_FRAME * CHURRO_DSP_CH);

	for (int i = 0; i < CHURRO_DSP_BANDS - 1; i++) {
		double (*lo)[CHURRO_DSP_CH] = bands[i];
		memcpy(lo, rest, sizeof(double) * CHURRO_DSP_FRAME * CHURRO_DSP_CH);
		biquad2_process_frame(&x->low[i].a, lo);
		biquad2_process_frame(&x->low[i].b, lo);
		biquad2_process_frame(&x->high[i].a, rest);
		biquad2_process_frame(&x->high[i].b, rest);
	}

	/* Allpass phase alignment: band 0 passes fc2 & fc3; band 1 passes fc3. */
	for (int i = 1; i < CHURRO_DSP_BANDS - 1; i++) {
		for (int b = 0; b < i; b++)
			biquad2_process_frame(&x->ap[i][b], bands[b]);
	}
}

/* ---------- 4-band MBCompressor (70 / 200 / 5000 Hz, N = 384 power detector) ---------- */

static void mbcomp_init(churro_mbcomp_t *m, double fs)
{
	static const double fc[3]  = { 70.0, 200.0, 5000.0 };
	static const double att[4] = { 80.0, 80.0, 200.0, 200.0 };
	static const double rel[4] = { 1000.0, 1000.0, 1000.0, 1000.0 };

	xover4_init(&m->xover, fc, fs);

	const double frame_ms = (double)CHURRO_DSP_FRAME * 1000.0 / fs;
	for (int b = 0; b < CHURRO_DSP_BANDS; b++) {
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
	xover4_reset(&m->xover);
	for (int b = 0; b < CHURRO_DSP_BANDS; b++) {
		m->band[b].power     = 0.0;
		m->band[b].prev_gain = 1.0;
	}
}

static void mbcomp_process_frame(churro_mbcomp_t *m,
                                 double frame_lr[CHURRO_DSP_FRAME][CHURRO_DSP_CH],
                                 double bands[CHURRO_DSP_BANDS][CHURRO_DSP_FRAME][CHURRO_DSP_CH])
{
	xover4_process(&m->xover, frame_lr, bands);

	for (int b = 0; b < CHURRO_DSP_BANDS; b++) {
		churro_comp_band_t *st = &m->band[b];
		double acc = 0.0;
		for (size_t i = 0; i < CHURRO_DSP_FRAME; i++) {
			double l = bands[b][i][0];
			double r = bands[b][i][1];
			acc += l * l + r * r;
		}
		/* Stereo link for 2 channels: average of L and R mean-square powers. */
		double p_inst = acc / (double)(CHURRO_DSP_FRAME * CHURRO_DSP_CH);
		double co = (p_inst > st->power) ? st->att_co : st->rel_co;
		st->power += (p_inst - st->power) * co;
		if (st->power < 1e-18)
			st->power = 0.0;

		double gain = 1.0;
		if (st->power > st->thresh_pow) {
			double lvl_db = 10.0 * log10(st->power);
			gain = pow(10.0, st->slope * (st->thresh_db - lvl_db));
		}

		/* Linear ramp from previous frame gain over first N/2 = 192 samples, then flat. */
		double g0 = st->prev_gain;
		if (g0 == gain) {
			if (gain != 1.0) {
				for (size_t i = 0; i < CHURRO_DSP_FRAME; i++) {
					bands[b][i][0] *= gain;
					bands[b][i][1] *= gain;
				}
			}
		} else {
			double dg = (gain - g0) / (double)(CHURRO_DSP_FRAME / 2);
			for (size_t i = 0; i < CHURRO_DSP_FRAME / 2; i++) {
				double gi = (i + 1 == CHURRO_DSP_FRAME / 2)
					? gain
					: (g0 + dg * (double)(i + 1));
				bands[b][i][0] *= gi;
				bands[b][i][1] *= gi;
			}
			for (size_t i = CHURRO_DSP_FRAME / 2; i < CHURRO_DSP_FRAME; i++) {
				bands[b][i][0] *= gain;
				bands[b][i][1] *= gain;
			}
		}
		st->prev_gain = gain;
	}

	for (size_t i = 0; i < CHURRO_DSP_FRAME; i++) {
		frame_lr[i][0] = bands[0][i][0] + bands[1][i][0]
		               + bands[2][i][0] + bands[3][i][0];
		frame_lr[i][1] = bands[0][i][1] + bands[1][i][1]
		               + bands[2][i][1] + bands[3][i][1];
	}
}

/* ---------- Frame-based look-ahead limiter (N = 384, L = 96, frame hold) ---------- */

static void limiter_init(churro_limiter_t *l, double thresh_db, double rel_ms,
                         double hold_ms, double fs)
{
	memset(l, 0, sizeof(*l));
	l->ceiling     = db_to_lin(thresh_db);
	l->gain        = 1.0;
	l->prev_target = 1.0;
	l->rel_r       = (rel_ms > 0.0) ? pow(DECAY_BASE, 1000.0 / (rel_ms * fs)) : 0.0;

	int h = (int)(hold_ms * fs / (1000.0 * (double)CHURRO_DSP_FRAME) + 0.5);
	if (h < 0) h = 0;
	if (h > CHURRO_DSP_MAX_HIST - 1) h = CHURRO_DSP_MAX_HIST - 1;
	l->hold_frames = h;
	l->hold_cnt    = h; /* expired at startup */
	l->hist_len    = h + 1;
	l->hist_idx    = 0;
	for (int i = 0; i < l->hist_len; i++)
		l->hist[i] = 1.0;
}

static void limiter_reset(churro_limiter_t *l)
{
	l->gain        = 1.0;
	l->prev_target = 1.0;
	l->hold_cnt    = l->hold_frames;
	l->hist_idx    = 0;
	for (int i = 0; i < l->hist_len; i++)
		l->hist[i] = 1.0;
	memset(l->delay, 0, sizeof(l->delay));
}

static inline void limiter_set_ceiling(churro_limiter_t *l, double db)
{
	l->ceiling = db_to_lin(db);
}

static void limiter_process_frame(churro_limiter_t *l,
                                  double buf[CHURRO_DSP_FRAME][CHURRO_DSP_CH],
                                  double delayed[CHURRO_DSP_FRAME][CHURRO_DSP_CH])
{
	/* 1. Stereo peak across the whole 384-sample frame. */
	double peak = 0.0;
	for (size_t i = 0; i < CHURRO_DSP_FRAME; i++) {
		double al = fabs(buf[i][0]);
		double ar = fabs(buf[i][1]);
		if (al > peak) peak = al;
		if (ar > peak) peak = ar;
	}

	/* 2. Target gain for this frame with 1 - 2^-23 margin. */
	double g = (peak <= l->ceiling) ? 1.0 : ((l->ceiling * LIM_TARGET_MARGIN) / peak);

	/* 3. Update history ring of last H+1 frame target gains. */
	l->hist[l->hist_idx] = g;
	l->hist_idx = (l->hist_idx + 1) % l->hist_len;
	double hist_min = 1.0;
	for (int i = 0; i < l->hist_len; i++) {
		if (l->hist[i] < hist_min)
			hist_min = l->hist[i];
	}

	/* 4. Assemble delayed frame: [old delay (96) | current input head (288)]. */
	memcpy(delayed, l->delay, CHURRO_DSP_LA * sizeof(double[CHURRO_DSP_CH]));
	memcpy(delayed + CHURRO_DSP_LA, buf,
	       (CHURRO_DSP_FRAME - CHURRO_DSP_LA) * sizeof(double[CHURRO_DSP_CH]));
	memcpy(l->delay, buf + (CHURRO_DSP_FRAME - CHURRO_DSP_LA),
	       CHURRO_DSP_LA * sizeof(double[CHURRO_DSP_CH]));

	double cur = l->gain;
	if (g == 1.0 && cur == 1.0) {
		memcpy(buf, delayed, CHURRO_DSP_FRAME * sizeof(double[CHURRO_DSP_CH]));
		l->prev_target = 1.0;
		return;
	}

	if (g <= cur) {
		/* Attack: linear ramp over 96 delayed samples landing cleanly on g, then flat g. */
		double step = (g - cur) / (double)CHURRO_DSP_LA;
		for (size_t i = 0; i < CHURRO_DSP_LA; i++) {
			double gi = (i + 1 == CHURRO_DSP_LA) ? g : (cur + step * (double)(i + 1));
			buf[i][0] = delayed[i][0] * gi;
			buf[i][1] = delayed[i][1] * gi;
		}
		for (size_t i = CHURRO_DSP_LA; i < CHURRO_DSP_FRAME; i++) {
			buf[i][0] = delayed[i][0] * g;
			buf[i][1] = delayed[i][1] * g;
		}
		l->gain     = g;
		l->hold_cnt = 0;
	} else if (l->hold_cnt < l->hold_frames) {
		/* Hold: keep current gain for the whole frame. */
		for (size_t i = 0; i < CHURRO_DSP_FRAME; i++) {
			buf[i][0] = delayed[i][0] * cur;
			buf[i][1] = delayed[i][1] * cur;
		}
		l->hold_cnt++;
	} else {
		/*
		 * Release: 96 delayed samples release exponentially toward min(g, prev_target);
		 * remaining 288 samples release toward hist_min (peak-hold over H+1 frames).
		 */
		double r = l->rel_r;
		double t1 = (g < l->prev_target) ? g : l->prev_target;
		double t2 = hist_min;
		for (size_t i = 0; i < CHURRO_DSP_LA; i++) {
			if (cur < t1) {
				cur = t1 + r * (cur - t1);
				if (t1 - cur < 1e-7)
					cur = t1;
			}
			buf[i][0] = delayed[i][0] * cur;
			buf[i][1] = delayed[i][1] * cur;
		}
		for (size_t i = CHURRO_DSP_LA; i < CHURRO_DSP_FRAME; i++) {
			if (cur < t2) {
				cur = t2 + r * (cur - t2);
				if (t2 - cur < 1e-7)
					cur = t2;
			}
			buf[i][0] = delayed[i][0] * cur;
			buf[i][1] = delayed[i][1] * cur;
		}
		l->gain = cur;
	}
	l->prev_target = g;
}

/* ---------- Stage parameterization ---------- */

static void update_usereq(churro_dsp_t *d, float bass_db, float mid_db, float treble_db, int speech_cut)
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

static void design_voleq_for_level(churro_dsp_t *d, double L)
{
	double fs = d->sample_rate;
	double Lc = clampd(L, 10.0, 100.0);
	double u  = (Lc < 60.0) ? (60.0 - Lc) : 0.0;

	double g_ls  = 0.2202807 * u + 6.266975e-6 * pow(u, 3.462377);
	double g_hs  = 0.3370916 * g_ls - 0.0253678 * 0.3 * softplus((Lc - 58.74426) / 0.3);
	double fc_hp = 5.0 + 25.0 * smoothstep01((Lc - 50.0) / 10.0)
	                   + 20.0 * smoothstep01((Lc - 80.0) / 20.0);

	biquad2_set_rbj(&d->voleq[0], RBJ_LS, fs,  104.5716, g_ls, 0.3907284);
	biquad2_set_rbj(&d->voleq[1], RBJ_HS, fs, 9799.371,  g_hs, 0.7225642);
	biquad2_set_rbj(&d->voleq[2], RBJ_HP, fs, fc_hp,      0.0, M_SQRT1_2);
	biquad2_set_rbj(&d->voleq[3], RBJ_HP, fs, fc_hp,      0.0, M_SQRT1_2);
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
		{ RBJ_HP,    19.282,   0.000, 0.84070 },
		{ RBJ_HP,    46.816,   0.000, 1.07416 },
		{ RBJ_PK,    65.567,  -3.036, 2.77432 },
		{ RBJ_PK,   284.206,  -7.163, 1.34030 },
		{ RBJ_PK,  2056.705,  -3.787, 0.60358 },
		{ RBJ_PK,    35.021,  +3.067, 1.27978 },
		{ RBJ_PK,    66.785, +13.905, 1.12970 },
		{ RBJ_PK,    96.959,  +7.350, 1.07618 },
		{ RBJ_PK,   142.427,  +3.175, 1.50127 },
		{ RBJ_HS, 10487.306,  +0.539, 2.03537 },
		{ RBJ_PK, 13282.040,  +7.535, 1.00550 },
		{ RBJ_PK, 20102.267, +12.590, 1.31815 },
	};
	for (size_t i = 0; i < CHURRO_DSP_DRIVER_SECS; i++) {
		biquad2_set_rbj(&d->driver[i], secs[i].type, d->sample_rate,
		                secs[i].fc, secs[i].gain_db, secs[i].q);
	}
}

static void update_thermal_ceilings(churro_dsp_t *d, int tier)
{
	if (tier < 0) tier = 0;
	if (tier > 3) tier = 3;

	double full = FBL_DEFAULT_DB;
	if (tier > 0 && thermal_cap_db[tier] < full)
		full = thermal_cap_db[tier];
	limiter_set_ceiling(&d->full_lim, full);

	for (int b = 0; b < CHURRO_DSP_BANDS; b++) {
		double lim = band_lim_db[b];
		if (tier > 0 && thermal_cap_db[tier] < lim)
			lim = thermal_cap_db[tier];
		limiter_set_ceiling(&d->band_lim[b], lim);
	}
}

static void reset_dsp_filters(churro_dsp_t *d)
{
	for (size_t i = 0; i < CHURRO_DSP_USEREQ_SECS; i++)
		biquad2_reset(&d->usereq[i]);
	mbcomp_reset(&d->mbcomp);
	for (size_t i = 0; i < CHURRO_DSP_VOLEQ_SECS; i++)
		biquad2_reset(&d->voleq[i]);
	for (size_t i = 0; i < CHURRO_DSP_DRIVER_SECS; i++)
		biquad2_reset(&d->driver[i]);
	xover4_reset(&d->lim_xover);
	for (int b = 0; b < CHURRO_DSP_BANDS; b++)
		limiter_reset(&d->band_lim[b]);
	limiter_reset(&d->full_lim);
}

/* ---------- Public API ---------- */

void churro_dsp_init(churro_dsp_t *d, double sample_rate)
{
	memset(d, 0, sizeof(*d));
	d->sample_rate        = (sample_rate > 0.0) ? sample_rate : (double)CHURRO_DSP_RATE;
	d->vol_ramp_co        = 1.0 - exp(-1000.0 / (5.0 * d->sample_rate));
	d->voleq_smooth_alpha = 1.0 - exp(-((double)CHURRO_DSP_FRAME * 1000.0 / d->sample_rate) / 20.0);

	d->last_vol       = -1.0f;
	d->last_bass      = 99.0f;
	d->last_mid       = 99.0f;
	d->last_treble    = 99.0f;
	d->last_flags     = UINT32_MAX;
	d->last_thermal   = -1;
	d->voleq_L_cur    = -1.0;
	d->voleq_L_target = -1.0;

	mbcomp_init(&d->mbcomp, d->sample_rate);
	init_driver_eq(d);

	static const double lim_fc[3]   = { 70.0, 165.0, 4000.0 };
	static const double lim_hold[4] = { 24.0, 64.0, 8.0, 8.0 };
	static const double lim_rel[4]  = { 8.0, 6.0, 2.0, 1.0 };

	xover4_init(&d->lim_xover, lim_fc, d->sample_rate);
	for (int b = 0; b < CHURRO_DSP_BANDS; b++)
		limiter_init(&d->band_lim[b], band_lim_db[b], lim_rel[b], lim_hold[b], d->sample_rate);
	limiter_init(&d->full_lim, FBL_DEFAULT_DB, 4.0, 24.0, d->sample_rate);

	echo_dsp_state_t def;
	echo_dsp_state_defaults(&def);
	churro_dsp_apply_state(d, &def, 0);
	d->vol_gain = d->vol_target;
}

void churro_dsp_reset(churro_dsp_t *d)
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

void churro_dsp_apply_state(churro_dsp_t *d, const echo_dsp_state_t *st, int thermal_tier)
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

	/* st->ultrasound_hz is intentionally ignored (48 kHz board, no ultrasound tone). */

	if (d->last_flags == UINT32_MAX) {
		d->bypass_active  = bypass;
		d->bypass_want    = bypass;
		d->bypass_fade_in = 0;
	} else {
		/* Defer filter reset to process_one_frame so the old path fades out cleanly first. */
		d->bypass_want = bypass;
	}

	int mute_changed = (d->last_flags == UINT32_MAX) ||
	                   ((st->flags & ECHO_DSP_FLAG_MUTE) != (d->last_flags & ECHO_DSP_FLAG_MUTE));

	if (vol != d->last_vol || mute_changed) {
		if (muted || vol <= 0.0f) {
			d->vol_target = 0.0;
		} else {
			double db = churro_volume_db(vol);
			d->vol_target = isfinite(db) ? db_to_lin(db) : 0.0;
		}
		if (vol != d->last_vol) {
			double target_L = churro_voleq_eff_level(vol);
			d->voleq_L_target = target_L;
			if (d->voleq_L_cur < 0.0) {
				d->voleq_L_cur = target_L;
				design_voleq_for_level(d, d->voleq_L_cur);
			}
		}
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
		update_thermal_ceilings(d, thermal_tier);
		d->last_thermal = thermal_tier;
	}

	d->last_flags = st->flags;
}

/* Process one complete 384-sample stereo frame in d->frame_lr -> mono PBTL in out_mono. */
static void process_one_frame(churro_dsp_t *d, float out_mono[CHURRO_DSP_FRAME])
{
	/* 1. Master Volume Gain (5 ms exponential smoothing). */
	const double target = d->vol_target;
	const double ramp   = d->vol_ramp_co;
	double g = d->vol_gain;

	if (g == target) {
		if (target != 1.0) {
			for (size_t i = 0; i < CHURRO_DSP_FRAME; i++) {
				d->frame_lr[i][0] *= target;
				d->frame_lr[i][1] *= target;
			}
		}
	} else {
		for (size_t i = 0; i < CHURRO_DSP_FRAME; i++) {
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

	/*
	 * Click-free bypass fade-in: apply C1 raised-cosine 8 ms window at the INPUT
	 * of the newly activated path so IIR filters and limiters see a zero-slope
	 * ramp from 0.0 (eliminating any step-response transient after limiter delay).
	 */
	if (d->bypass_fade_in) {
		for (size_t i = 0; i < CHURRO_DSP_FRAME; i++) {
			double w = 0.5 * (1.0 - cos(M_PI * (double)(i + 1) / (double)CHURRO_DSP_FRAME));
			d->frame_lr[i][0] *= w;
			d->frame_lr[i][1] *= w;
		}
		d->bypass_fade_in = 0;
	}

	if (d->bypass_active) {
		for (size_t i = 0; i < CHURRO_DSP_FRAME; i++) {
			double m = 0.5 * (d->frame_lr[i][0] + d->frame_lr[i][1]);
			out_mono[i] = (float)clampd(m, -1.0, 1.0);
		}
	} else {
		/* 2. UserEQ (4 shelves) + SpeechCut (1 low-shelf @ 400 Hz). */
		cascade_process_frame(d->usereq, CHURRO_DSP_USEREQ_SECS, d->frame_lr);

		/* 3. Stereo-linked 4-band MBCompressor (70 / 200 / 5000 Hz, N = 384 power). */
		mbcomp_process_frame(&d->mbcomp, d->frame_lr, d->band_lr);

		/* 4. Continuous Click-Free VolEQ (20 ms 1-pole dial smoothing, 4 sections incl. HPF). */
		if (fabs(d->voleq_L_target - d->voleq_L_cur) > 1e-6) {
			d->voleq_L_cur += (d->voleq_L_target - d->voleq_L_cur) * d->voleq_smooth_alpha;
			if (fabs(d->voleq_L_target - d->voleq_L_cur) < 1e-3)
				d->voleq_L_cur = d->voleq_L_target;
			design_voleq_for_level(d, d->voleq_L_cur);
		}
		cascade_process_frame(d->voleq, CHURRO_DSP_VOLEQ_SECS, d->frame_lr);

		/* 5. 12-Section Parametric DriverEQ (48 kHz). */
		cascade_process_frame(d->driver, CHURRO_DSP_DRIVER_SECS, d->frame_lr);

		/* 6. Stereo-Linked 4-Band Look-Ahead MBLimiter (70 / 165 / 4000 Hz, 2 ms LA). */
		xover4_process(&d->lim_xover, d->frame_lr, d->band_lr);
		for (int b = 0; b < CHURRO_DSP_BANDS; b++)
			limiter_process_frame(&d->band_lim[b], d->band_lr[b], d->lim_delayed);
		for (size_t i = 0; i < CHURRO_DSP_FRAME; i++) {
			d->frame_lr[i][0] = d->band_lr[0][i][0] + d->band_lr[1][i][0]
			                  + d->band_lr[2][i][0] + d->band_lr[3][i][0];
			d->frame_lr[i][1] = d->band_lr[0][i][1] + d->band_lr[1][i][1]
			                  + d->band_lr[2][i][1] + d->band_lr[3][i][1];
		}

		/* 7. Stereo-Linked Fullband Look-Ahead DriverFBL (-1.0 dBFS, 2 ms LA, 3-frame hold). */
		limiter_process_frame(&d->full_lim, d->frame_lr, d->lim_delayed);

		/* 8. PBTL mono sum 0.5*(L+R). */
		for (size_t i = 0; i < CHURRO_DSP_FRAME; i++) {
			double m = 0.5 * (d->frame_lr[i][0] + d->frame_lr[i][1]);
			out_mono[i] = (float)clampd(m, -1.0, 1.0);
		}
	}

	/*
	 * Click-free bypass fade-out: when bypass_want != bypass_active, apply a C1
	 * raised-cosine 8 ms fade-out to the old path's output (landing on exact 0.0),
	 * then reset filters and flip bypass_active so the next frame fades in cleanly.
	 */
	if (d->bypass_want != d->bypass_active) {
		for (size_t i = 0; i < CHURRO_DSP_FRAME; i++) {
			double w = 0.5 * (1.0 + cos(M_PI * (double)(i + 1) / (double)CHURRO_DSP_FRAME));
			out_mono[i] = (float)((double)out_mono[i] * w);
		}
		reset_dsp_filters(d);
		d->bypass_active  = d->bypass_want;
		d->bypass_fade_in = 1;
	}
}

static inline int32_t float_to_s32(float v)
{
	if (!isfinite(v))     return 0;
	if (v >= 0.9999995f)  return INT32_MAX;
	if (v <= -0.9999995f) return -INT32_MAX;
	return (int32_t)lrint((double)v * 2147483647.0);
}

/*
 * Always run through the fixed 384-sample framing FIFO so arbitrary or mixed
 * ALSA transfer sizes (768, 1000, 256, 17, 1) have constant 383-sample framing
 * latency with 0.00e+00 mid-stream discrepancy.
 */
static inline float push_pull_sample(churro_dsp_t *d, float l, float r)
{
	d->in_fifo[d->in_fill][0] = l;
	d->in_fifo[d->in_fill][1] = r;
	d->in_fill++;
	if (d->in_fill == CHURRO_DSP_FRAME) {
		for (size_t i = 0; i < CHURRO_DSP_FRAME; i++) {
			d->frame_lr[i][0] = (double)d->in_fifo[i][0];
			d->frame_lr[i][1] = (double)d->in_fifo[i][1];
		}
		d->in_fill = 0;
		process_one_frame(d, d->out_fifo);
		d->out_read  = 0;
		d->out_avail = CHURRO_DSP_FRAME;
	}
	if (d->out_avail > 0) {
		float y = d->out_fifo[d->out_read++];
		d->out_avail--;
		return y;
	}
	return 0.0f;
}

void churro_dsp_process_s16_to_s32(churro_dsp_t *d, const int16_t *in_lr, int32_t *out_lr, size_t frames)
{
	const float inv = 1.0f / 32768.0f;
	for (size_t off = 0; off < frames; off++) {
		size_t idx = off * 2;
		float y = push_pull_sample(d, (float)in_lr[idx] * inv, (float)in_lr[idx + 1] * inv);
		int32_t s = float_to_s32(y);
		out_lr[idx]     = s;
		out_lr[idx + 1] = s;
	}
}

void churro_dsp_process_s32_to_s32(churro_dsp_t *d, const int32_t *in_lr, int32_t *out_lr, size_t frames)
{
	const double inv = 1.0 / 2147483648.0;
	for (size_t off = 0; off < frames; off++) {
		size_t idx = off * 2;
		float y = push_pull_sample(d, (float)((double)in_lr[idx] * inv),
		                              (float)((double)in_lr[idx + 1] * inv));
		int32_t s = float_to_s32(y);
		out_lr[idx]     = s;
		out_lr[idx + 1] = s;
	}
}

void churro_dsp_process_f32(churro_dsp_t *d, const float *in_lr, float *out_mono, size_t frames)
{
	for (size_t off = 0; off < frames; off++) {
		size_t idx = off * 2;
		out_mono[off] = push_pull_sample(d, in_lr[idx], in_lr[idx + 1]);
	}
}
