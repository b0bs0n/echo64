/*
 * test_dsp_common.h — Helpers shared by the per-board DSP unit tests.
 */
#ifndef TEST_DSP_COMMON_H
#define TEST_DSP_COMMON_H

#include "edsp_core.h"

#undef NDEBUG
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#if defined(__aarch64__) && !defined(EDSP_NO_NEON)
#define TEST_SIMD_MODE "NEON float64x2_t"
#else
#define TEST_SIMD_MODE "scalar FMA"
#endif

/* ---------- Frequency response ---------- */

static inline void cmul(double ar, double ai, double br, double bi, double *rr, double *ri)
{
	*rr = ar * br - ai * bi;
	*ri = ar * bi + ai * br;
}

static inline void biquad_eval_complex(const edsp_biquad2_t *f, double w, double *hr, double *hi)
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

static inline double cascade_mag_db(const edsp_biquad2_t *secs, size_t n, double hz, double fs)
{
	double w  = 2.0 * M_PI * hz / fs;
	double hr = 1.0, hi = 0.0;
	for (size_t i = 0; i < n; i++) {
		double qr, qi, nhr, nhi;
		biquad_eval_complex(&secs[i], w, &qr, &qi);
		cmul(hr, hi, qr, qi, &nhr, &nhi);
		hr = nhr;
		hi = nhi;
	}
	return 20.0 * log10(hypot(hr, hi));
}

static inline double max_pole_radius(const edsp_biquad2_t *secs, size_t n)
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

static inline void lr4_eval_complex(const edsp_lr4_t *lr, double w, double *hr, double *hi)
{
	double ar, ai, br, bi;
	biquad_eval_complex(&lr->a, w, &ar, &ai);
	biquad_eval_complex(&lr->b, w, &br, &bi);
	cmul(ar, ai, br, bi, hr, hi);
}

/* Max |sum of 4 phase-aligned bands| error in dB over 20 Hz..20 kHz plus extra_hz; asserts <= tol_db. */
static inline double xover_unity_err_db(const edsp_xover4_t *x, const double extra_hz[3],
                                        double fs, double tol_db)
{
	double max_err_db = 0.0;
	for (int k = 0; k < 203; k++) {
		double hz = (k < 200)
			? (20.0 * pow(1000.0, (double)k / 199.0))
			: extra_hz[k - 200];
		double w = 2.0 * M_PI * hz / fs;

		double br[4], bi[4];
		double rr = 1.0, ri = 0.0;
		for (int i = 0; i < 3; i++) {
			double lr, li, hr, hi;
			lr4_eval_complex(&x->low[i],  w, &lr, &li);
			lr4_eval_complex(&x->high[i], w, &hr, &hi);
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
				biquad_eval_complex(&x->ap[i][b], w, &ar, &ai);
				cmul(br[b], bi[b], ar, ai, &nr, &ni);
				br[b] = nr; bi[b] = ni;
			}
		}

		double sum_r  = br[0] + br[1] + br[2] + br[3];
		double sum_i  = bi[0] + bi[1] + bi[2] + bi[3];
		double mag_db = fabs(20.0 * log10(hypot(sum_r, sum_i)));
		if (mag_db > max_err_db) max_err_db = mag_db;
		assert(mag_db <= tol_db);
	}
	return max_err_db;
}

/* Single-frequency tone amplitude (peak of cosine/sine component) via DFT. */
static inline double dft_tone_amp(const float *x, size_t n, double hz, double fs)
{
	double re = 0.0, im = 0.0;
	for (size_t i = 0; i < n; i++) {
		double ph = 2.0 * M_PI * hz * (double)i / fs;
		re += (double)x[i] * cos(ph);
		im += (double)x[i] * sin(ph);
	}
	return 2.0 * hypot(re, im) / (double)n;
}

/* ---------- Pure scalar FMA reference (TDF-II) ---------- */

static inline void ref_biquad_run(edsp_biquad2_t *f, edsp_lr_t *buf, size_t n)
{
	double b0 = f->b0, b1 = f->b1, b2 = f->b2;
	double na1 = -f->a1, na2 = -f->a2;
	double z1l = f->z1[0], z1r = f->z1[1];
	double z2l = f->z2[0], z2r = f->z2[1];
	for (size_t i = 0; i < n; i++) {
		double xl = buf[i][0], xr = buf[i][1];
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
}

static inline void ref_xover_sum(edsp_xover4_t *x, edsp_lr_t *buf, size_t n)
{
	static edsp_lr_t bands[EDSP_BANDS][EDSP_MAX_FRAME];
	edsp_lr_t *rest = bands[EDSP_BANDS - 1];
	memcpy(rest, buf, n * sizeof(edsp_lr_t));

	for (int i = 0; i < EDSP_BANDS - 1; i++) {
		edsp_lr_t *lo = bands[i];
		memcpy(lo, rest, n * sizeof(edsp_lr_t));
		ref_biquad_run(&x->low[i].a, lo, n);
		ref_biquad_run(&x->low[i].b, lo, n);
		ref_biquad_run(&x->high[i].a, rest, n);
		ref_biquad_run(&x->high[i].b, rest, n);
	}
	for (int i = 1; i < EDSP_BANDS - 1; i++) {
		for (int b = 0; b < i; b++)
			ref_biquad_run(&x->ap[i][b], bands[b], n);
	}
	for (size_t i = 0; i < n; i++) {
		buf[i][0] = bands[0][i][0] + bands[1][i][0] + bands[2][i][0] + bands[3][i][0];
		buf[i][1] = bands[0][i][1] + bands[1][i][1] + bands[2][i][1] + bands[3][i][1];
	}
}

static inline double max_biquad_state_diff(const edsp_biquad2_t *a, const edsp_biquad2_t *b)
{
	double m = 0.0;
	for (int ch = 0; ch < 2; ch++) {
		double e1 = fabs(a->z1[ch] - b->z1[ch]);
		double e2 = fabs(a->z2[ch] - b->z2[ch]);
		if (e1 > m) m = e1;
		if (e2 > m) m = e2;
	}
	return m;
}

static inline double max_xover_state_diff(const edsp_xover4_t *a, const edsp_xover4_t *b)
{
	double m = 0.0;
	for (int i = 0; i < EDSP_BANDS - 1; i++) {
		double e;
		e = max_biquad_state_diff(&a->low[i].a,  &b->low[i].a);  if (e > m) m = e;
		e = max_biquad_state_diff(&a->low[i].b,  &b->low[i].b);  if (e > m) m = e;
		e = max_biquad_state_diff(&a->high[i].a, &b->high[i].a); if (e > m) m = e;
		e = max_biquad_state_diff(&a->high[i].b, &b->high[i].b); if (e > m) m = e;
		for (int j = 0; j < i; j++) {
			e = max_biquad_state_diff(&a->ap[i][j], &b->ap[i][j]);
			if (e > m) m = e;
		}
	}
	return m;
}

#endif /* TEST_DSP_COMMON_H */
