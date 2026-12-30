/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * echo_mic_flushlock.c — Synchronous FlushLock engine (single-threaded by default).
 *
 * Replaces the multi-threaded async pipeline and 15+ discrete lock/reboot/idle state machines
 * with a deterministic 10 ms (160-sample) synchronous loop:
 *   1. Exact 160-sample (10 ms) hop (2 steps per 20 ms daemon block):
 *      - Default build has no DSP workers, mutexes or condition variables.
 *      - Zero 320<->256 FIFO queues and zero PCM remainder buffers.
 *   2. 4x COLA zero-padded STFT (W=640, N=1024, H=160): 30 ms algorithmic latency,
 *      15.625 Hz bin spacing, and 24 ms linear-convolution guard band.
 *   3. Hammerstein + Kalman PBFDAF NL-AEC (N=512, B=160, 250 ms linear + 10 ms NL tail):
 *      - Centered quadratic (r^2) and board-tuned odd nonlinear basis (tanh(2*r) on churro,
 *        projected 2*r^3 on cannoli) using the unfiltered reference.
 *      - Scale-invariant covariance floors with 5-block loud-echo acoustic-coupling prior seeding.
 *   4. Shared WNG-bounded WPD MVDR scan/target beamformers (3-tap [0,2,4] on churro,
 *      2-tap [0,4] on cannoli) with noise-quotient residual echo estimation.
 *   5. 4-beam cardinal (0, 2, 4, 6) LiveKit v2 Conformer wake detection with 75/25 top-2 logit
 *      fusion, quiet-idle 1-Conformer fast path, and decoupled 0.65 s causal ref veto.
 *   6. Closed-form 3x3 Cholesky Whitened Capon DOA + continuous exponential directional focus.
 */
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#elif defined(__linux__)
#define _GNU_SOURCE
#endif
#define _POSIX_C_SOURCE 200809L

#include "echo_mic_flushlock.h"
#include "flushlock/common.h"
#include "flushlock/fft.c"
#include "flushlock/lk_conformer.c"

#if FL_NEON_F32
#include <arm_neon.h>
#endif

/* ---- Unified 10 ms (160-sample) geometry constants ---- */
#define FL_SR         16000
#define FL_HOP        160              /* 10 ms step & exact half of 320-sample block */
#define FL_WIN        640              /* 40 ms 4-overlap COLA sqrt-Hann window */
#define FL_FFT        1024             /* 64 ms FFT (384-sample zero-pad guard) */
#define FL_BINS       (FL_FFT / 2 + 1) /* 513 */
#define FL_RING       96               /* 0.96 s STFT ring (covers 0.80 s delay + lags) */

#define FL_DOA_LO     19  /* 296.875 Hz (covers speech band >= 300 Hz) */
#define FL_DOA_HI     288 /* 4500.0 Hz */
#define FL_DOA_BINS   (FL_DOA_HI - FL_DOA_LO + 1)
#define FL_DOA_GRID   72 /* 5 deg grid */

#define FL_BEAMS        8                            /* 8 fixed scan azimuths (45 deg spacing) */
#define FL_WAKE_BEAMS   4                            /* 4 cardinal wake beams (0, 2, 4, 6) */
#define FL_WPD_MAX_TAPS 3                            /* churro: 3 taps [0,2,4]; cannoli: 2 [0,4] */
#define FL_WPD_LAG      4                            /* 40 ms max lag (= FL_WIN, past direct path) */
#define FL_WPD_MAX_DIM  (MAX_MICS * FL_WPD_MAX_TAPS) /* 9 max (6 on cannoli, 9 on churro) */

static const int k_fl_wake_beams[FL_WAKE_BEAMS] = {0, 2, 4, 6};

#define FL_AEC_N      512
#define FL_AEC_K      (FL_AEC_N / 2 + 1) /* 257 */
#define FL_AEC_PLIN   25                 /* 25 * 10 ms = 250 ms linear room echo tail */
#define FL_AEC_PNL    1                  /* 10 ms nonlinear direct speaker path */
#define FL_AEC_PTOT   (FL_AEC_PLIN + 2 * FL_AEC_PNL)

#define FL_DIAG_REG   0.003

static inline int fl_ring_idx(int pos) {
    int r = pos % FL_RING;
    return r < 0 ? (r + FL_RING) : r;
}

/* ---- Array geometry (cannoli 3-mic L, churro 3-mic triangle, crown 4-mic linear) ---- */
typedef struct {
    int n_mics;
    double pos[MAX_MICS][2];
    double pos_z[MAX_MICS];
    double c_sound;
    double diffraction_scale;
    bool is_linear;
} FLGeometry;

static void fl_geom_init(FLGeometry *g, int n_mics, const double (*xy)[2], double z1,
                         double diff_scale) {
    memset(g, 0, sizeof(*g));
    g->n_mics = n_mics;
    g->c_sound = 343.0;
    g->diffraction_scale = diff_scale;
    double mx = 0.0, my = 0.0;
    for (int m = 0; m < n_mics; m++) {
        mx += xy[m][0];
        my += xy[m][1];
    }
    mx /= (double)n_mics;
    my /= (double)n_mics;
    double max_abs_x = 0.0, max_abs_y = 0.0;
    for (int m = 0; m < n_mics; m++) {
        g->pos[m][0] = xy[m][0] - mx;
        g->pos[m][1] = xy[m][1] - my;
        double ax = fabs(g->pos[m][0]);
        double ay = fabs(g->pos[m][1]);
        if (ax > max_abs_x)
            max_abs_x = ax;
        if (ay > max_abs_y)
            max_abs_y = ay;
    }
    g->pos_z[1] = z1;
    g->is_linear = (max_abs_x > 1e-6 && max_abs_y < 1e-6);
}

static double fl_geom_max_spacing(const FLGeometry *g) {
    const int M = g->n_mics;
    double d_max = 0.0;
    if (g->is_linear) {
        /* 1D linear array: spatial aliasing is governed by inter-element spacing. */
        for (int i = 0; i < M; i++) {
            double d_nn = 1e30;
            for (int j = 0; j < M; j++) {
                if (i == j)
                    continue;
                double d = hypot(g->pos[i][0] - g->pos[j][0], g->pos[i][1] - g->pos[j][1]);
                if (d < d_nn)
                    d_nn = d;
            }
            if (d_nn < 1e29 && d_nn > d_max)
                d_max = d_nn;
        }
        return d_max;
    }
    for (int i = 0; i < M; i++) {
        for (int j = i + 1; j < M; j++) {
            double d = hypot(g->pos[i][0] - g->pos[j][0], g->pos[i][1] - g->pos[j][1]);
            if (d > d_max)
                d_max = d;
        }
    }
    return d_max;
}

static void fl_steering_vec(const FLGeometry *g, const double *freqs, int n_freqs, double az_deg,
                            c64 *out) {
    const int M = g->n_mics;
    double rad = az_deg * (M_PI / 180.0);
    double ux = cos(rad), uy = sin(rad);
    double taus[MAX_MICS];
    for (int m = 0; m < M; m++)
        taus[m] = g->diffraction_scale * (ux * g->pos[m][0] + uy * g->pos[m][1]) / g->c_sound;
    for (int f = 0; f < n_freqs; f++) {
        double w = 2.0 * M_PI * freqs[f];
        for (int m = 0; m < M; m++) {
            double ph = w * taus[m];
            out[f * M + m] = c64_make(cos(ph), sin(ph));
        }
    }
}

static void fl_diffuse_coherence(const FLGeometry *g, const double *freqs, int n_freqs,
                                 double diag_reg, c64 (*out)[MAX_MICS * MAX_MICS]) {
    const int M = g->n_mics;
    double dist[MAX_MICS][MAX_MICS];
    for (int i = 0; i < M; i++) {
        for (int j = 0; j < M; j++) {
            double dx = g->pos[i][0] - g->pos[j][0];
            double dy = g->pos[i][1] - g->pos[j][1];
            double dz = g->pos_z[i] - g->pos_z[j];
            dist[i][j] = sqrt(dx * dx + dy * dy + dz * dz);
        }
    }
    for (int f = 0; f < n_freqs; f++) {
        c64 *gf = out[f];
        for (int i = 0; i < M; i++) {
            for (int j = 0; j < M; j++) {
                double x = 2.0 * M_PI * freqs[f] * dist[i][j] / g->c_sound;
                double s = (x < 1e-8) ? 1.0 : (sin(x) / x);
                if (i == j)
                    s += diag_reg;
                gf[i * M + j] = c64_make(s, 0.0);
            }
        }
    }
}

/* ---- Compact NEON Hermitian Cholesky & WPD SIMD kernels (zero Jacobi eigh) ---- */
static int fl_cholesky_invd(int n, const c64 *A, c64 *L, real_t *inv_diag) {
    real_t id_local[FL_WPD_MAX_DIM];
    real_t *id = inv_diag ? inv_diag : id_local;
    for (int i = 0; i < n; i++) {
        c64 *Li = L + i * n;
        const c64 *Ai = A + i * n;
        for (int j = 0; j <= i; j++) {
            const c64 *Lj = L + j * n;
            real_t sr = Ai[j].r, si = Ai[j].i;
            int k = 0;
#if FL_NEON_F32
            if (j >= 4) {
                float32x4_t vsr = vdupq_n_f32(0.0f), vsi = vdupq_n_f32(0.0f);
                const float *lif = &Li[0].r, *ljf = &Lj[0].r;
                for (; k + 4 <= j; k += 4) {
                    float32x4x2_t vi = vld2q_f32(lif + 2 * k);
                    float32x4x2_t vj = vld2q_f32(ljf + 2 * k);
                    vsr = vmlaq_f32(vmlaq_f32(vsr, vi.val[0], vj.val[0]), vi.val[1], vj.val[1]);
                    vsi = vmlsq_f32(vmlaq_f32(vsi, vi.val[1], vj.val[0]), vi.val[0], vj.val[1]);
                }
                float32x2_t r2 = vadd_f32(vget_low_f32(vsr), vget_high_f32(vsr));
                float32x2_t i2 = vadd_f32(vget_low_f32(vsi), vget_high_f32(vsi));
                sr -= vget_lane_f32(r2, 0) + vget_lane_f32(r2, 1);
                si -= vget_lane_f32(i2, 0) + vget_lane_f32(i2, 1);
            }
#endif
            for (; k < j; k++) {
                sr -= Li[k].r * Lj[k].r + Li[k].i * Lj[k].i;
                si -= Li[k].i * Lj[k].r - Li[k].r * Lj[k].i;
            }
            if (i == j) {
                if (!(sr > (real_t)1e-30))
                    return -1;
                real_t d = REAL_SQRT(sr);
                Li[i].r = d;
                Li[i].i = (real_t)0.0;
                id[i] = (real_t)1.0 / d;
            } else {
                real_t invd = id[j];
                Li[j].r = sr * invd;
                Li[j].i = si * invd;
            }
        }
    }
    return 0;
}

static void fl_solve_basis_cols(int K, int M, const c64 *L, const real_t *inv_diag, c64 *U_cols) {
    c64 y[FL_WPD_MAX_DIM];
    for (int m = 0; m < M; m++) {
        for (int k = 0; k < m; k++) {
            y[k].r = 0.0f;
            y[k].i = 0.0f;
        }
        y[m].r = inv_diag[m];
        y[m].i = 0.0f;
        for (int i = m + 1; i < K; i++) {
            const c64 *Li = L + i * K;
            real_t sr = 0.0f, si = 0.0f;
            for (int k = m; k < i; k++) {
                sr -= Li[k].r * y[k].r - Li[k].i * y[k].i;
                si -= Li[k].r * y[k].i + Li[k].i * y[k].r;
            }
            y[i].r = sr * inv_diag[i];
            y[i].i = si * inv_diag[i];
        }
        c64 *u = U_cols + m * K;
        memcpy(u, y, (size_t)K * sizeof(c64));
        for (int i = K - 1; i >= 0; i--) {
            real_t invd = inv_diag[i];
            real_t ur = u[i].r * invd, ui = u[i].i * invd;
            u[i].r = ur;
            u[i].i = ui;
            const c64 *Li = L + i * K;
            for (int j = 0; j < i; j++) {
                u[j].r -= Li[j].r * ur + Li[j].i * ui;
                u[j].i -= Li[j].r * ui - Li[j].i * ur;
            }
        }
    }
}

static inline double fl_quad_herm_lower(int K, const c64 *R, const c64 *w) {
    real_t acc = 0.0f;
    for (int i = 0; i < K; i++) {
        const c64 *Ri = R + i * K;
        c64 wi = w[i];
        acc += Ri[i].r * (wi.r * wi.r + wi.i * wi.i);
        real_t off = 0.0f;
        for (int j = 0; j < i; j++) {
            real_t rwr = Ri[j].r * w[j].r - Ri[j].i * w[j].i;
            real_t rwi = Ri[j].r * w[j].i + Ri[j].i * w[j].r;
            off += wi.r * rwr + wi.i * rwi;
        }
        acc += 2.0f * off;
    }
    return (double)acc;
}

static inline c64 fl_dot_wpd_conj_a(int K, const c64 *w, const c64 *x) {
#if FL_NEON_F32
    if (K == 6) {
        const float *wf = &w[0].r, *xf = &x[0].r;
        float32x4x2_t w0 = vld2q_f32(wf), x0 = vld2q_f32(xf);
        float32x2x2_t w1 = vld2_f32(wf + 8), x1 = vld2_f32(xf + 8);
        float32x4_t ar = vmlaq_f32(vmulq_f32(w0.val[0], x0.val[0]), w0.val[1], x0.val[1]);
        float32x4_t ai = vmlsq_f32(vmulq_f32(w0.val[0], x0.val[1]), w0.val[1], x0.val[0]);
        float32x2_t r2 = vadd_f32(vget_low_f32(ar), vget_high_f32(ar));
        float32x2_t i2 = vadd_f32(vget_low_f32(ai), vget_high_f32(ai));
        r2 = vmla_f32(vmla_f32(r2, w1.val[0], x1.val[0]), w1.val[1], x1.val[1]);
        i2 = vmls_f32(vmla_f32(i2, w1.val[0], x1.val[1]), w1.val[1], x1.val[0]);
        c64 z = {vget_lane_f32(r2, 0) + vget_lane_f32(r2, 1),
                 vget_lane_f32(i2, 0) + vget_lane_f32(i2, 1)};
        return z;
    }
    if (K == 9) {
        const float *wf = &w[0].r, *xf = &x[0].r;
        float32x4x2_t w0 = vld2q_f32(wf), x0 = vld2q_f32(xf);
        float32x4x2_t w1 = vld2q_f32(wf + 8), x1 = vld2q_f32(xf + 8);
        float32x4_t ar = vmlaq_f32(vmulq_f32(w0.val[0], x0.val[0]), w0.val[1], x0.val[1]);
        float32x4_t ai = vmlsq_f32(vmulq_f32(w0.val[0], x0.val[1]), w0.val[1], x0.val[0]);
        ar = vmlaq_f32(vmlaq_f32(ar, w1.val[0], x1.val[0]), w1.val[1], x1.val[1]);
        ai = vmlsq_f32(vmlaq_f32(ai, w1.val[0], x1.val[1]), w1.val[1], x1.val[0]);
        float32x2_t r2 = vadd_f32(vget_low_f32(ar), vget_high_f32(ar));
        float32x2_t i2 = vadd_f32(vget_low_f32(ai), vget_high_f32(ai));
        c64 z = {vget_lane_f32(r2, 0) + vget_lane_f32(r2, 1) + w[8].r * x[8].r + w[8].i * x[8].i,
                 vget_lane_f32(i2, 0) + vget_lane_f32(i2, 1) + w[8].r * x[8].i - w[8].i * x[8].r};
        return z;
    }
    if (K == 8) {
        const float *wf = &w[0].r, *xf = &x[0].r;
        float32x4x2_t w0 = vld2q_f32(wf), x0 = vld2q_f32(xf);
        float32x4x2_t w1 = vld2q_f32(wf + 8), x1 = vld2q_f32(xf + 8);
        float32x4_t ar = vmlaq_f32(vmulq_f32(w0.val[0], x0.val[0]), w0.val[1], x0.val[1]);
        float32x4_t ai = vmlsq_f32(vmulq_f32(w0.val[0], x0.val[1]), w0.val[1], x0.val[0]);
        ar = vmlaq_f32(vmlaq_f32(ar, w1.val[0], x1.val[0]), w1.val[1], x1.val[1]);
        ai = vmlsq_f32(vmlaq_f32(ai, w1.val[0], x1.val[1]), w1.val[1], x1.val[0]);
        float32x2_t r2 = vadd_f32(vget_low_f32(ar), vget_high_f32(ar));
        float32x2_t i2 = vadd_f32(vget_low_f32(ai), vget_high_f32(ai));
        c64 z = {vget_lane_f32(r2, 0) + vget_lane_f32(r2, 1),
                 vget_lane_f32(i2, 0) + vget_lane_f32(i2, 1)};
        return z;
    }
    if (K == 12) {
        const float *wf = &w[0].r, *xf = &x[0].r;
        float32x4x2_t w0 = vld2q_f32(wf), x0 = vld2q_f32(xf);
        float32x4x2_t w1 = vld2q_f32(wf + 8), x1 = vld2q_f32(xf + 8);
        float32x4x2_t w2 = vld2q_f32(wf + 16), x2 = vld2q_f32(xf + 16);
        float32x4_t ar = vmlaq_f32(vmulq_f32(w0.val[0], x0.val[0]), w0.val[1], x0.val[1]);
        float32x4_t ai = vmlsq_f32(vmulq_f32(w0.val[0], x0.val[1]), w0.val[1], x0.val[0]);
        ar = vmlaq_f32(vmlaq_f32(ar, w1.val[0], x1.val[0]), w1.val[1], x1.val[1]);
        ai = vmlsq_f32(vmlaq_f32(ai, w1.val[0], x1.val[1]), w1.val[1], x1.val[0]);
        ar = vmlaq_f32(vmlaq_f32(ar, w2.val[0], x2.val[0]), w2.val[1], x2.val[1]);
        ai = vmlsq_f32(vmlaq_f32(ai, w2.val[0], x2.val[1]), w2.val[1], x2.val[0]);
        float32x2_t r2 = vadd_f32(vget_low_f32(ar), vget_high_f32(ar));
        float32x2_t i2 = vadd_f32(vget_low_f32(ai), vget_high_f32(ai));
        c64 z = {vget_lane_f32(r2, 0) + vget_lane_f32(r2, 1),
                 vget_lane_f32(i2, 0) + vget_lane_f32(i2, 1)};
        return z;
    }
#endif
    c64 z = c64_make(0.0, 0.0);
    for (int k = 0; k < K; k++)
        z = c64_add(z, c64_mul_conj_a(w[k], x[k]));
    return z;
}

static inline void fl_rank1_lower(int K, c64 *R, const c64 *y, real_t aw, real_t step) {
    for (int i = 0; i < K; i++) {
        c64 *row = R + i * K;
        real_t yir = y[i].r * step, yii = y[i].i * step;
        for (int j = 0; j <= i; j++) {
            row[j].r = row[j].r * aw + (yir * y[j].r + yii * y[j].i);
            row[j].i = row[j].i * aw + (yii * y[j].r - yir * y[j].i);
        }
    }
}

/* ---- 2nd-order Butterworth HPF & Smooth Speech Leveler ---- */
typedef struct {
    double b0, b1, b2, a1, a2;
    double z1[MAX_MICS], z2[MAX_MICS];
    int ch;
} FLHPF2;

static void fl_hpf_init(FLHPF2 *h, double fc_hz, int ch) {
    memset(h, 0, sizeof(*h));
    h->ch = ch;
    double K = tan(M_PI * fc_hz / (double)FL_SR);
    double K2 = K * K, s2 = sqrt(2.0);
    double norm = 1.0 / (1.0 + s2 * K + K2);
    h->b0 = norm;
    h->b1 = -2.0 * norm;
    h->b2 = norm;
    h->a1 = 2.0 * (K2 - 1.0) * norm;
    h->a2 = (1.0 - s2 * K + K2) * norm;
}

static void fl_hpf_reset(FLHPF2 *h) {
    memset(h->z1, 0, sizeof(h->z1));
    memset(h->z2, 0, sizeof(h->z2));
}

static void fl_hpf_step(FLHPF2 *h, const double *in, double *out, int n) {
    for (int c = 0; c < h->ch; c++) {
        double z1 = h->z1[c], z2 = h->z2[c];
        for (int i = 0; i < n; i++) {
            double x = in[i * h->ch + c];
            double y = h->b0 * x + z1;
            z1 = h->b1 * x - h->a1 * y + z2;
            z2 = h->b2 * x - h->a2 * y;
            out[i * h->ch + c] = y;
        }
        h->z1[c] = z1;
        h->z2[c] = z2;
    }
}

typedef struct {
    double target_rms;
    double max_gain;
    double min_gain;
    double floor_rms;
    double attack_s;
    double release_s;
    double env_rms;
    double nf_rms;
    double gain;
    bool nf_init;
} FLAGC;

static void fl_leveler_agc_init(FLAGC *a) {
    memset(a, 0, sizeof(*a));
    a->target_rms = 0.11;
    a->max_gain = pow(10.0, 56.0 / 20.0);
    a->min_gain = pow(10.0, -12.0 / 20.0);
    a->floor_rms = 8.0e-5;
    a->attack_s = 0.06;
    a->release_s = 2.0;
    a->env_rms = a->floor_rms;
    a->nf_rms = a->floor_rms;
    a->gain = 1.0;
}

static void fl_agc_step(FLAGC *a, const double *x, float *out, int n, double ref_n,
                        double floor_hr_ovr, double max_gain_cap) {
    double sum2 = 0.0;
    for (int i = 0; i < n; i++)
        sum2 += x[i] * x[i];
    double rms = sqrt(sum2 / (double)n + 1e-18);
    double dt = (double)n / (double)FL_SR;

    double hr = floor_hr_ovr > 0.0 ? floor_hr_ovr : 1.90;
    if (!a->nf_init && rms > 1e-7) {
        a->nf_rms = rms;
        a->nf_init = true;
    } else if (rms < a->nf_rms) {
        double an = exp(-dt / 0.35);
        a->nf_rms = an * a->nf_rms + (1.0 - an) * rms;
    } else {
        double up = a->nf_rms * exp(dt / 15.0);
        a->nf_rms = rms < up ? rms : up;
    }
    if (a->nf_rms < a->floor_rms)
        a->nf_rms = a->floor_rms;

    if (rms > a->env_rms) {
        double att = (rms > 2.5 * a->env_rms) ? 0.05 : a->attack_s;
        double aa = exp(-dt / att);
        a->env_rms = aa * a->env_rms + (1.0 - aa) * rms;
    } else if (rms > 1.75 * a->nf_rms) {
        double ar = exp(-dt / a->release_s);
        a->env_rms = ar * a->env_rms + (1.0 - ar) * rms;
    } else {
        double tau = (a->env_rms > 8.0 * a->nf_rms) ? 2.0 : 18.0;
        double ab = exp(-dt / tau);
        a->env_rms = ab * a->env_rms + (1.0 - ab) * (hr * a->nf_rms);
    }
    double denom = a->env_rms;
    if (hr * a->nf_rms > denom)
        denom = hr * a->nf_rms;
    if (a->floor_rms > denom)
        denom = a->floor_rms;
    double gs = (ref_n > 0.0 && ref_n != (double)n) ? pow(0.85, (double)n / ref_n) : 0.85;

    double eff_max =
        (max_gain_cap > 0.0 && max_gain_cap < a->max_gain) ? max_gain_cap : a->max_gain;
    double des = clamp_d(a->target_rms / denom, a->min_gain, eff_max);
    double g0 = a->gain;
    double g1 = gs * g0 + (1.0 - gs) * des;
    a->gain = g1;

    double step = (n > 1) ? ((g1 - g0) / (double)(n - 1)) : 0.0;
    for (int i = 0; i < n; i++) {
        double y = x[i] * (g0 + step * (double)i);
        double ay = fabs(y);
        if (ay > 0.92) {
            double sgn = (y >= 0.0) ? 1.0 : -1.0;
            y = sgn * (0.92 + 0.08 * tanh((ay - 0.92) / 0.08));
        }
        out[i] = (float)y;
    }
}

static void fl_ola_hop(real_t ola[FL_WIN], const real_t td[FL_FFT], const real_t win_f[FL_WIN],
                       double out[FL_HOP], bool sanitize) {
    const int keep = FL_WIN - FL_HOP;
    if (sanitize) {
        for (int n = 0; n < FL_WIN; n++) {
            real_t s = td[n] * win_f[n];
            ola[n] += isfinite((double)s) ? s : (real_t)0.0;
        }
        for (int n = 0; n < FL_HOP; n++) {
            double v = (double)ola[n];
            out[n] = isfinite(v) ? v : 0.0;
        }
    } else {
        for (int n = 0; n < FL_WIN; n++)
            ola[n] += td[n] * win_f[n];
        for (int n = 0; n < FL_HOP; n++)
            out[n] = (double)ola[n];
    }
    memmove(ola, ola + FL_HOP, (size_t)keep * sizeof(real_t));
    memset(ola + keep, 0, FL_HOP * sizeof(real_t));
}

/* ---- Stage 1: Kalman PBFDAF + Volume-Invariant Physical Hammerstein NL-AEC ---- */
typedef struct {
    int n_mics;
    RealFFTPlan fft;
    real_t ref_win[FL_AEC_N];
    real_t even_win[FL_AEC_N];
    real_t odd_win[FL_AEC_N];
    double even_mean_ema;
    double odd_proj_num;
    double odd_proj_den;

    /* Ring-indexed reference spectra + cached power (avoids 57 KB/hop shift & 32 KB stack). */
    c64 X_lin[FL_AEC_PLIN][FL_AEC_K];
    c64 X_ev[FL_AEC_PNL][FL_AEC_K];
    c64 X_od[FL_AEC_PNL][FL_AEC_K];
    real_t X_lin_abs2[FL_AEC_PLIN][FL_AEC_K];
    real_t X_ev_abs2[FL_AEC_PNL][FL_AEC_K];
    real_t X_od_abs2[FL_AEC_PNL][FL_AEC_K];
    int lin_head;
    int nl_head;

    c64 H_shad[MAX_MICS][FL_AEC_PTOT][FL_AEC_K];
    c64 H_main[MAX_MICS][FL_AEC_PTOT][FL_AEC_K];
    real_t P_cov[MAX_MICS][FL_AEC_PTOT][FL_AEC_K];
    real_t psi_s[MAX_MICS][FL_AEC_K];

    double e_main_pwr[MAX_MICS];
    double e_shad_pwr[MAX_MICS];
    double y_pwr[MAX_MICS];
    bool use_shad;
    bool p_seeded;
    bool nl_tanh; /* true on churro (soft-clipping tanh(2r)), false on cannoli (2r^3) */
    int seed_cnt;
    double seed_y;
    double seed_x;
    real_t p_max;
    real_t p_rollback;
    int diverge_cnt;
    int64_t blk_cnt;
    int silent_blks;
} FLAEC;

static void fl_aec_clear_ref(FLAEC *a) {
    memset(a->ref_win, 0, sizeof(a->ref_win));
    memset(a->even_win, 0, sizeof(a->even_win));
    memset(a->odd_win, 0, sizeof(a->odd_win));
    memset(a->X_lin, 0, sizeof(a->X_lin));
    memset(a->X_ev, 0, sizeof(a->X_ev));
    memset(a->X_od, 0, sizeof(a->X_od));
    memset(a->X_lin_abs2, 0, sizeof(a->X_lin_abs2));
    memset(a->X_ev_abs2, 0, sizeof(a->X_ev_abs2));
    memset(a->X_od_abs2, 0, sizeof(a->X_od_abs2));
    a->lin_head = 0;
    a->nl_head = 0;
}

static void fl_aec_reset(FLAEC *a) {
    fl_aec_clear_ref(a);
    a->even_mean_ema = 0.0;
    a->odd_proj_num = 0.0;
    a->odd_proj_den = 1e-6;
    memset(a->H_shad, 0, sizeof(a->H_shad));
    memset(a->H_main, 0, sizeof(a->H_main));

    for (int m = 0; m < a->n_mics; m++) {
        for (int p = 0; p < FL_AEC_PLIN; p++) {
            /* A ~390 ms RT60 prior favors the direct path during startup;
             * auto-seeded from measured acoustic coupling on first loud echo. */
            real_t v = (real_t)(0.05 * pow(0.70, (double)p));
            for (int k = 0; k < FL_AEC_K; k++)
                a->P_cov[m][p][k] = v;
        }
        for (int p = 0; p < FL_AEC_PNL; p++) {
            real_t v = (real_t)(0.008 * pow(0.60, (double)p));
            for (int k = 0; k < FL_AEC_K; k++) {
                a->P_cov[m][FL_AEC_PLIN + p][k] = v;
                a->P_cov[m][FL_AEC_PLIN + FL_AEC_PNL + p][k] = v;
            }
        }
        for (int k = 0; k < FL_AEC_K; k++)
            a->psi_s[m][k] = 1e-10f;
        a->e_main_pwr[m] = 1e-10;
        a->e_shad_pwr[m] = 1e-10;
        a->y_pwr[m] = 1e-10;
    }
    a->use_shad = false;
    a->p_seeded = false;
    a->seed_cnt = 0;
    a->seed_y = 0.0;
    a->seed_x = 0.0;
    a->p_max = 1.0f;
    a->p_rollback = 1e-3f;
    a->diverge_cnt = 0;
    a->blk_cnt = 0;
    a->silent_blks = FL_AEC_PLIN + 4;
}

static void fl_aec_init(FLAEC *a, int n_mics, bool nl_tanh) {
    memset(a, 0, sizeof(*a));
    a->n_mics = n_mics;
    a->nl_tanh = nl_tanh;
    rfft_init(&a->fft, FL_AEC_N);
    fl_aec_reset(a);
}

static void fl_aec_step(FLAEC *a, const double *mics, const double *ref, bool freeze_adapt,
                        double *err_out, double *echo_out) {
    const int M = a->n_mics;
    double ref_s2 = 0.0;
    for (int i = 0; i < FL_HOP; i++)
        ref_s2 += ref[i] * ref[i];
    double ref_rms = sqrt(ref_s2 / (double)FL_HOP);

    if (ref_rms < 1e-6) {
        if (a->silent_blks <= FL_AEC_PLIN + 4)
            a->silent_blks++;
        if (a->silent_blks > FL_AEC_PLIN + 3) {
            memcpy(err_out, mics, (size_t)(FL_HOP * M) * sizeof(double));
            memset(echo_out, 0, (size_t)(FL_HOP * M) * sizeof(double));
            return;
        }
    } else {
        if (a->silent_blks > FL_AEC_PLIN + 3)
            fl_aec_clear_ref(a);
        a->silent_blks = 0;
    }

    double even_blk[FL_HOP], odd_blk[FL_HOP];
    double m_ev = 0.0, m_or = 0.0, m_r2 = 0.0;
    for (int i = 0; i < FL_HOP; i++) {
        double r = clamp_d(ref[i], -1.0, 1.0);
        double re = r * r;
        double ro = a->nl_tanh ? tanh(2.0 * r) : (2.0 * r * re);
        m_ev += re;
        m_or += ro * r;
        m_r2 += re;
        even_blk[i] = re;
        odd_blk[i] = ro;
    }
    m_ev /= (double)FL_HOP;
    m_or /= (double)FL_HOP;
    m_r2 /= (double)FL_HOP;
    if (m_r2 > 1e-9) {
        a->even_mean_ema = 0.96 * a->even_mean_ema + 0.04 * m_ev;
        a->odd_proj_num = 0.98 * a->odd_proj_num + 0.02 * m_or;
        a->odd_proj_den = 0.98 * a->odd_proj_den + 0.02 * m_r2;
    }
    double beta = a->odd_proj_num / (a->odd_proj_den + 1e-7);

    const int keep = FL_AEC_N - FL_HOP;
    memmove(a->ref_win, a->ref_win + FL_HOP, (size_t)keep * sizeof(real_t));
    memmove(a->even_win, a->even_win + FL_HOP, (size_t)keep * sizeof(real_t));
    memmove(a->odd_win, a->odd_win + FL_HOP, (size_t)keep * sizeof(real_t));
    for (int i = 0; i < FL_HOP; i++) {
        a->ref_win[keep + i] = (real_t)ref[i];
        a->even_win[keep + i] = (real_t)(3.0 * (even_blk[i] - a->even_mean_ema));
        a->odd_win[keep + i] = (real_t)(3.0 * (odd_blk[i] - beta * ref[i]));
    }

    a->lin_head = (a->lin_head == 0) ? (FL_AEC_PLIN - 1) : (a->lin_head - 1);
    a->nl_head = (a->nl_head == 0) ? (FL_AEC_PNL - 1) : (a->nl_head - 1);
    rfft_forward(&a->fft, a->ref_win, a->X_lin[a->lin_head]);
    rfft_forward(&a->fft, a->even_win, a->X_ev[a->nl_head]);
    rfft_forward(&a->fft, a->odd_win, a->X_od[a->nl_head]);
    for (int k = 0; k < FL_AEC_K; k++) {
        a->X_lin_abs2[a->lin_head][k] = c64_abs2(a->X_lin[a->lin_head][k]);
        a->X_ev_abs2[a->nl_head][k] = c64_abs2(a->X_ev[a->nl_head][k]);
        a->X_od_abs2[a->nl_head][k] = c64_abs2(a->X_od[a->nl_head][k]);
    }

    const c64 *Xp_tbl[FL_AEC_PTOT];
    const real_t *Xa_tbl[FL_AEC_PTOT];
    for (int p = 0; p < FL_AEC_PLIN; p++) {
        int idx = a->lin_head + p;
        if (idx >= FL_AEC_PLIN)
            idx -= FL_AEC_PLIN;
        Xp_tbl[p] = a->X_lin[idx];
        Xa_tbl[p] = a->X_lin_abs2[idx];
    }
    for (int p = 0; p < FL_AEC_PNL; p++) {
        int idx = a->nl_head + p;
        if (idx >= FL_AEC_PNL)
            idx -= FL_AEC_PNL;
        Xp_tbl[FL_AEC_PLIN + p] = a->X_ev[idx];
        Xa_tbl[FL_AEC_PLIN + p] = a->X_ev_abs2[idx];
        Xp_tbl[FL_AEC_PLIN + FL_AEC_PNL + p] = a->X_od[idx];
        Xa_tbl[FL_AEC_PLIN + FL_AEC_PNL + p] = a->X_od_abs2[idx];
    }

    if (!freeze_adapt) {
        a->blk_cnt++;
        /* Seed P_cov from the measured mic-to-ref acoustic coupling over the first 50 ms of
         * loud playback (>= -30 dBFS) so convergence matches both 0 dB and +20 dB mic scales. */
        if (!a->p_seeded && m_r2 > 1e-3) {
            double y_tot = 0.0;
            for (int i = 0; i < FL_HOP * M; i++)
                y_tot += mics[i] * mics[i];
            a->seed_y += y_tot / (double)(FL_HOP * M);
            a->seed_x += m_r2;
            a->seed_cnt++;
            if (a->seed_cnt >= 5) {
                double raw_g2 = a->seed_y / (a->seed_x + 1e-12);
                /* Allow scale-invariant headroom when speaker-to-mic coupling exceeds -8 dB
                 * (e.g. Show 8 with hot MICPGA relative to render tap) while preserving
                 * identical normal-coupling bounds for Dot 5 and Pop. */
                bool high_cpl = (raw_g2 > 0.15);
                double g2 = clamp_d(raw_g2, 5e-4, high_cpl ? 16.0 : 0.15);
                double p0_lin =
                    high_cpl ? clamp_d(8.0 * g2, 0.50, 64.0) : clamp_d(8.0 * g2, 0.006, 0.50);
                double p0_nl = p0_lin * 0.16;
                a->p_max = high_cpl ? (real_t)clamp_d(4.0 * p0_lin, 1.0, 256.0) : 1.0f;
                a->p_rollback = high_cpl ? (real_t)clamp_d(0.02 * g2, 1e-3, 0.32) : 1e-3f;
                for (int m = 0; m < M; m++) {
                    for (int p = 0; p < FL_AEC_PLIN; p++) {
                        real_t v = (real_t)(p0_lin * pow(0.70, (double)p));
                        for (int k = 0; k < FL_AEC_K; k++)
                            a->P_cov[m][p][k] = v;
                    }
                    for (int p = 0; p < FL_AEC_PNL; p++) {
                        real_t v = (real_t)(p0_nl * pow(0.60, (double)p));
                        for (int k = 0; k < FL_AEC_K; k++) {
                            a->P_cov[m][FL_AEC_PLIN + p][k] = v;
                            a->P_cov[m][FL_AEC_PLIN + FL_AEC_PNL + p][k] = v;
                        }
                    }
                }
                a->p_seeded = true;
            }
        }
    }
    const real_t A = 0.99998f, A2 = A * A, omA2 = 1.0f - A2, q_min = 1e-11f;
    const real_t alpha_s = 0.72f, omas = 1.0f - alpha_s;

    double e_sh[MAX_MICS][FL_HOP], e_mn[MAX_MICS][FL_HOP];
    double d_sh[MAX_MICS][FL_HOP], d_mn[MAX_MICS][FL_HOP];
    double tot_em = 0.0, tot_es = 0.0, tot_y = 0.0;

    for (int m = 0; m < M; m++) {
        c64 D_s[FL_AEC_K], D_m[FL_AEC_K];
        memset(D_s, 0, sizeof(D_s));
        memset(D_m, 0, sizeof(D_m));
        for (int p = 0; p < FL_AEC_PTOT; p++) {
            const c64 *Hs = a->H_shad[m][p], *Hm = a->H_main[m][p], *Xp = Xp_tbl[p];
            int k = 0;
#if FL_NEON_F32
            for (; k + 4 <= FL_AEC_K; k += 4) {
                float32x4x2_t x = vld2q_f32(&Xp[k].r);
                float32x4x2_t hs = vld2q_f32(&Hs[k].r), hm = vld2q_f32(&Hm[k].r);
                float32x4x2_t ds = vld2q_f32(&D_s[k].r), dm = vld2q_f32(&D_m[k].r);
                ds.val[0] =
                    vmlsq_f32(vmlaq_f32(ds.val[0], hs.val[0], x.val[0]), hs.val[1], x.val[1]);
                ds.val[1] =
                    vmlaq_f32(vmlaq_f32(ds.val[1], hs.val[0], x.val[1]), hs.val[1], x.val[0]);
                dm.val[0] =
                    vmlsq_f32(vmlaq_f32(dm.val[0], hm.val[0], x.val[0]), hm.val[1], x.val[1]);
                dm.val[1] =
                    vmlaq_f32(vmlaq_f32(dm.val[1], hm.val[0], x.val[1]), hm.val[1], x.val[0]);
                vst2q_f32(&D_s[k].r, ds);
                vst2q_f32(&D_m[k].r, dm);
            }
#endif
            for (; k < FL_AEC_K; k++) {
                real_t xr = Xp[k].r, xi = Xp[k].i;
                D_s[k].r += Hs[k].r * xr - Hs[k].i * xi;
                D_s[k].i += Hs[k].r * xi + Hs[k].i * xr;
                D_m[k].r += Hm[k].r * xr - Hm[k].i * xi;
                D_m[k].i += Hm[k].r * xi + Hm[k].i * xr;
            }
        }
        real_t ds_td[FL_AEC_N], dm_td[FL_AEC_N];
        rfft_inverse(&a->fft, D_s, ds_td);
        rfft_inverse(&a->fft, D_m, dm_td);

        real_t e_pad[FL_AEC_N];
        memset(e_pad, 0, (size_t)keep * sizeof(real_t));
        double es_b = 0.0, em_b = 0.0, y_b = 0.0;
        for (int i = 0; i < FL_HOP; i++) {
            double ym = mics[i * M + m];
            d_sh[m][i] = (double)ds_td[keep + i];
            d_mn[m][i] = (double)dm_td[keep + i];
            e_sh[m][i] = ym - d_sh[m][i];
            e_mn[m][i] = ym - d_mn[m][i];
            e_pad[keep + i] = (real_t)e_sh[m][i];
            es_b += e_sh[m][i] * e_sh[m][i];
            em_b += e_mn[m][i] * e_mn[m][i];
            y_b += ym * ym;
        }
        es_b /= (double)FL_HOP;
        em_b /= (double)FL_HOP;
        y_b /= (double)FL_HOP;
        tot_es += es_b;
        tot_em += em_b;
        tot_y += y_b;

        if (freeze_adapt)
            continue;

        c64 E_s[FL_AEC_K];
        rfft_forward(&a->fft, e_pad, E_s);

        real_t P_pred[FL_AEC_PTOT][FL_AEC_K];
        real_t uncert[FL_AEC_K];
        memset(uncert, 0, sizeof(uncert));
        for (int p = 0; p < FL_AEC_PTOT; p++) {
            const c64 *Hp = a->H_shad[m][p];
            const real_t *Pc = a->P_cov[m][p], *Xa = Xa_tbl[p];
            for (int k = 0; k < FL_AEC_K; k++) {
                real_t pp = A2 * Pc[k] + omA2 * c64_abs2(Hp[k]) + q_min;
                P_pred[p][k] = pp;
                uncert[k] += pp * Xa[k];
            }
        }
        real_t inv_S[FL_AEC_K];
        for (int k = 0; k < FL_AEC_K; k++) {
            real_t e2 = c64_abs2(E_s[k]);
            a->psi_s[m][k] =
                (a->blk_cnt == 1) ? (0.5f * e2 + 1e-12f) : (alpha_s * a->psi_s[m][k] + omas * e2);
            real_t pe = a->psi_s[m][k] > 1e-14f ? a->psi_s[m][k] : 1e-14f;
            inv_S[k] = 1.0f / (uncert[k] + 2.0f * pe + 1e-14f);
        }

        for (int p = 0; p < FL_AEC_PTOT; p++) {
            c64 *Hp = a->H_shad[m][p];
            real_t *Pc = a->P_cov[m][p];
            const c64 *Xp = Xp_tbl[p];
            const real_t *Pp = P_pred[p], *Xa = Xa_tbl[p];
            bool do_con = (p < 3) || (((a->blk_cnt + p) & 3) == 0);
            c64 H_new[FL_AEC_K];
            c64 *Hd = do_con ? H_new : Hp;
            for (int k = 0; k < FL_AEC_K; k++) {
                real_t mu = Pp[k] * inv_S[k];
                Hd[k].r = Hp[k].r * A + (Xp[k].r * E_s[k].r + Xp[k].i * E_s[k].i) * mu;
                Hd[k].i = Hp[k].i * A + (Xp[k].r * E_s[k].i - Xp[k].i * E_s[k].r) * mu;
                real_t sh = 1.0f - 0.20f * mu * Xa[k];
                if (sh < 0.1f)
                    sh = 0.1f;
                if (sh > 1.0f)
                    sh = 1.0f;
                real_t pn = sh * Pp[k];
                Pc[k] = pn < 1e-9f ? 1e-9f : (pn > a->p_max ? a->p_max : pn);
            }
            if (do_con) {
                real_t h_td[FL_AEC_N];
                rfft_inverse(&a->fft, H_new, h_td);
                memset(h_td + FL_HOP, 0, (size_t)keep * sizeof(real_t));
                rfft_forward(&a->fft, h_td, Hp);
            }
        }
        a->e_main_pwr[m] = 0.90 * a->e_main_pwr[m] + 0.10 * em_b;
        a->e_shad_pwr[m] = 0.90 * a->e_shad_pwr[m] + 0.10 * es_b;
        a->y_pwr[m] = 0.90 * a->y_pwr[m] + 0.10 * y_b;
    }

    if (!freeze_adapt) {
        double sm_em = 0.0, sm_es = 0.0, sm_y = 0.0;
        for (int m = 0; m < M; m++) {
            sm_em += a->e_main_pwr[m];
            sm_es += a->e_shad_pwr[m];
            sm_y += a->y_pwr[m];
        }
        if (sm_es < 0.98 * sm_em && sm_es < 0.85 * sm_y) {
            for (int m = 0; m < M; m++) {
                memcpy(a->H_main[m], a->H_shad[m], sizeof(a->H_main[m]));
                a->e_main_pwr[m] = a->e_shad_pwr[m];
            }
        } else if (sm_es > 2.5 * sm_em && sm_em < 0.5 * sm_y) {
            for (int m = 0; m < M; m++) {
                memcpy(a->H_shad[m], a->H_main[m], sizeof(a->H_shad[m]));
                a->e_shad_pwr[m] = a->e_main_pwr[m];
                for (int p = 0; p < FL_AEC_PTOT; p++)
                    for (int k = 0; k < FL_AEC_K; k++)
                        if (a->P_cov[m][p][k] > a->p_rollback)
                            a->P_cov[m][p][k] = a->p_rollback;
            }
        }
    }
    if (tot_es < 0.90 * tot_em)
        a->use_shad = true;
    else if (tot_em <= 0.98 * tot_es)
        a->use_shad = false;

    /* Guard against echo-path or timing jumps where a stale filter adds energy.
     * Pass through raw mics on excess power; reset after 6 consecutive nontrivial
     * adapting hops (60 ms) while never resetting on frozen double-talk or quiet pauses. */
    double tot_out = a->use_shad ? tot_es : tot_em;
    if (tot_out > 1.25 * tot_y + 1e-8) {
        memcpy(err_out, mics, (size_t)(FL_HOP * M) * sizeof(double));
        memset(echo_out, 0, (size_t)(FL_HOP * M) * sizeof(double));
        if (!freeze_adapt && ref_rms >= 1e-4 && tot_out > (double)M * 2.5e-7) {
            if (++a->diverge_cnt >= 6)
                fl_aec_reset(a);
        } else {
            a->diverge_cnt = 0;
        }
        return;
    }
    a->diverge_cnt = 0;

    for (int i = 0; i < FL_HOP; i++) {
        for (int m = 0; m < M; m++) {
            err_out[i * M + m] = a->use_shad ? e_sh[m][i] : e_mn[m][i];
            echo_out[i * M + m] = a->use_shad ? d_sh[m][i] : d_mn[m][i];
        }
    }
}

/* ---- Per-slot LiveKit v2 Conformer wake state (4 cardinal beams + playback ref) ---- */
typedef struct {
    LKModel *model;
    LKCoreState *states[FL_WAKE_BEAMS];
    LKCoreState *ref_state;
    uint32_t loaded_gen;
    uint32_t err_gen;
    bool model_err;
    bool was_active;
    bool states_synced; /* true when states[0..3] are identical (steady quiet idle) */
    float last_score;
    bool rearmed;
    int64_t last_trig_sample;
    int64_t last_ref_wake_sample;
} FLWakeSlot;

/* ---- Unified Single-Struct Synchronous Engine State ---- */
typedef struct {
    uint32_t board_id;
    int n_mics;
    FLGeometry geom;
    RealFFTPlan fft1024;
    double freqs[FL_BINS];
    double win[FL_WIN];
    real_t win_f[FL_WIN];
    double doa_grid_deg[FL_DOA_GRID];
    c64 D_scan[FL_BINS][FL_BEAMS][MAX_MICS];
    c64 D_grid[FL_DOA_BINS][FL_DOA_GRID][MAX_MICS];
    c64 gamma_diff[FL_BINS][MAX_MICS * MAX_MICS];
    double max_norm2[FL_BINS];
    double max_norm2_scan[FL_BINS];
    int sb_f0, sb_f1;
    int doa_f0, doa_f1;
    int omni_ref_mic;
    int wake_beams[FL_WAKE_BEAMS];
    int wpd_taps;
    int wpd_dim;
    int wpd_lags[FL_WPD_MAX_TAPS];

    FLHPF2 hp_mics;
    FLHPF2 hp_ref;
    FLHPF2 hp_out;
    FLAEC aec;
    FLAGC out_agc;

    double in_buf[FL_WIN][MAX_MICS];
    double echo_buf[FL_WIN][MAX_MICS];
    int echo_active_hops;
    int ec_old_tail_hops;
    real_t out_ola[FL_WIN];

    c64 Y_ring[FL_RING][FL_BINS][MAX_MICS];
    float echo_pwr_ring[FL_RING][FL_BINS];
    int ring_ptr;
    int64_t hop_count;

    c64 R_cov[FL_BINS][FL_WPD_MAX_DIM * FL_WPD_MAX_DIM];
    c64 W_tar[FL_BINS][FL_WPD_MAX_DIM];
    c64 W_scan[FL_BINS][FL_BEAMS][FL_WPD_MAX_DIM];
    int64_t bg_updates;
    int64_t bg_elev_hops;

    c64 R_sp1[FL_DOA_BINS][MAX_MICS * MAX_MICS];
    c64 R_bg1[FL_DOA_BINS][MAX_MICS * MAX_MICS];
    c64 R_ec1[FL_DOA_BINS][MAX_MICS * MAX_MICS];

    double echo_ema[FL_BINS];
    double scan_res[FL_BINS][FL_BEAMS];
    double scan_res_num[FL_BINS][FL_BEAMS];
    double scan_res_den[FL_BINS];
    double tar_res[FL_BINS];
    double tar_gain_sm[FL_BINS];
    int64_t echo_updates;

    /* Continuous State-Free Directional Focus (fx, fy) */
    double focus_x, focus_y;
    c64 d_focus[FL_BINS][MAX_MICS];
    double wake_hold;
    int freeze_hops;
    double live_doa_deg;
    bool has_doa;

    double ref_rms_ema;
    int ref_hold_samples;

    /* Shared 4-beam wake frontend + multi-slot LiveKit v2 Conformer bank */
    LKScratch lk_scratch;
    FLWakeSlot slots[ECHO_MIC_WAKE_SLOTS];
    FLAGC lk_agc4[FL_WAKE_BEAMS];
#define FL_SEL_FLOOR_LEN 150 /* 1.5 s sliding minimum noise-floor window at 10 ms hops */
    struct {
        double p_fast[FL_BEAMS];
        double p_slow[FL_BEAMS];
        double floor_ring[FL_BEAMS][FL_SEL_FLOOR_LEN];
        double snr_sm[FL_BEAMS];
        real_t wake_ola[FL_WAKE_BEAMS][FL_WIN];
        FLHPF2 hp_wake[FL_WAKE_BEAMS];
        int ring_pos;
        int ring_filled;
        int cur_beam;
        int hold_hops;
        double rho_sm;
    } lk_sel;
    float lk_pcm4[FL_WAKE_BEAMS][LK_CHUNK];
    int lk_pcm_fill;
    bool lk_chunk_quiet;
    int lk_quiet_chunks;
    float lk_ref_pcm[LK_CHUNK];
    int lk_ref_tail_hops;

    bool was_muted;
    bool was_listening;
    bool initialized;
} FLEngine;

static FLEngine g_fl;

#include "flushlock/wake_batch.c"

static inline void fl_inv_lower3(const c64 L[9], c64 Li[9]) {
    real_t d0 = 1.0f / L[0].r, d1 = 1.0f / L[4].r, d2 = 1.0f / L[8].r;
    memset(Li, 0, sizeof(c64) * 9);
    Li[0].r = d0;
    Li[4].r = d1;
    Li[8].r = d2;
    Li[3].r = -L[3].r * d0 * d1;
    Li[3].i = -L[3].i * d0 * d1;
    Li[7].r = -L[7].r * d1 * d2;
    Li[7].i = -L[7].i * d1 * d2;
    c64 t = c64_mul(L[7], Li[3]);
    Li[6].r = (-L[6].r * d0 - t.r) * d2;
    Li[6].i = (-L[6].i * d0 - t.i) * d2;
}

static inline void fl_inv_lower(int M, const c64 *L, c64 *Li) {
    if (M == 3) {
        fl_inv_lower3(L, Li);
        return;
    }
    memset(Li, 0, sizeof(c64) * (size_t)(M * M));
    real_t inv_d[MAX_MICS];
    for (int i = 0; i < M; i++) {
        inv_d[i] = 1.0f / L[i * M + i].r;
        Li[i * M + i].r = inv_d[i];
    }
    for (int i = 1; i < M; i++) {
        for (int j = 0; j < i; j++) {
            c64 sum = c64_make(0.0, 0.0);
            for (int k = j; k < i; k++)
                sum = c64_add(sum, c64_mul(L[i * M + k], Li[k * M + j]));
            Li[i * M + j].r = -sum.r * inv_d[i];
            Li[i * M + j].i = -sum.i * inv_d[i];
        }
    }
}

static void fl_set_geom_focus(FLEngine *e, double az_deg) {
    const int M = e->n_mics;
    c64 tmp_sv[FL_BINS * MAX_MICS];
    fl_steering_vec(&e->geom, e->freqs, FL_BINS, az_deg, tmp_sv);
    for (int f = 0; f < FL_BINS; f++)
        for (int m = 0; m < M; m++)
            e->d_focus[f][m] = tmp_sv[f * M + m];
}

static void fl_apply_doa(FLEngine *e, double az_deg) {
    e->focus_x = cos(az_deg * M_PI / 180.0);
    e->focus_y = sin(az_deg * M_PI / 180.0);
    fl_set_geom_focus(e, az_deg);
    e->live_doa_deg = az_deg;
    e->has_doa = true;
}

/* Lower-triangular Cholesky Whitened Capon DOA (zero Jacobi eigh, zero invert_hpd). */
static double fl_whitened_capon_doa(const FLEngine *e, bool use_ring_win, int win_beam,
                                    int end_margin_hops, double *conf_out) {
    const int M = e->n_mics;
    const int M2 = M * M;
    double spec[FL_DOA_GRID];
    memset(spec, 0, sizeof(spec));
    double tot_w = 0.0;
    bool ec_whiten = (e->echo_updates > 8);
    double max_ec = 0.0;
    for (int f = e->sb_f0; f < e->sb_f1; f++)
        if (e->echo_ema[f] > max_ec)
            max_ec = e->echo_ema[f];
    ec_whiten = ec_whiten && (max_ec > 1e-8);

    int n_use = 0;
    int idxs[72];
    double frame_w[72];
    if (use_ring_win) {
        int avail = e->hop_count < (FL_RING - 12) ? (int)e->hop_count : (FL_RING - 12);
        int max_eo = avail - 8;
        if (max_eo < 0)
            max_eo = 0;
        int margin = end_margin_hops < max_eo ? end_margin_hops : max_eo;
        n_use = avail - margin;
        if (n_use > 68)
            n_use = 68;
        for (int k = 0; k < n_use; k++)
            idxs[k] = fl_ring_idx(e->ring_ptr - 1 - margin - k);

        if (n_use >= 6 && win_beam >= 0 && win_beam < FL_BEAMS) {
            const int K = e->wpd_dim;
            double bg_bp[FL_BINS];
            for (int f = e->sb_f0; f < e->sb_f1; f++)
                bg_bp[f] =
                    fmax(fl_quad_herm_lower(K, e->R_cov[f], e->W_scan[f][win_beam]), 0.0) +
                    1e-15;
            int pos_cnt = 0;
            double w_sum = 0.0;
            int n_sb = e->sb_f1 - e->sb_f0;
            for (int ti = 0; ti < n_use; ti++) {
                double snr_s = 0.0;
                for (int f = e->sb_f0; f < e->sb_f1; f++) {
                    c64 st[FL_WPD_MAX_DIM];
                    for (int t = 0; t < e->wpd_taps; t++) {
                        const c64 *src = e->Y_ring[fl_ring_idx(idxs[ti] - e->wpd_lags[t])][f];
                        for (int m = 0; m < M; m++)
                            st[t * M + m] = src[m];
                    }
                    c64 zb = fl_dot_wpd_conj_a(K, e->W_scan[f][win_beam], st);
                    snr_s += (double)c64_abs2(zb) / bg_bp[f];
                }
                double fsnr = snr_s / (double)n_sb;
                double wv = fsnr > 0.8 ? (fsnr - 0.8) : 0.0;
                frame_w[ti] = wv;
                if (wv > 0.0)
                    pos_cnt++;
                w_sum += wv;
            }
            if (pos_cnt < 6) {
                w_sum = (double)n_use;
                for (int ti = 0; ti < n_use; ti++)
                    frame_w[ti] = 1.0;
            }
            for (int ti = 0; ti < n_use; ti++)
                frame_w[ti] /= (w_sum + 1e-12);
        } else {
            for (int ti = 0; ti < n_use; ti++)
                frame_w[ti] = 1.0 / (double)(n_use > 0 ? n_use : 1);
        }
    }

    int f_step = use_ring_win ? 1 : 2;
    for (int f = e->doa_f0; f < e->doa_f1; f += f_step) {
        int df = f - FL_DOA_LO;
        c64 R_sp[MAX_MICS * MAX_MICS];
        double p_sp = 0.0;
        if (use_ring_win && n_use >= 6) {
            memset(R_sp, 0, sizeof(c64) * (size_t)M2);
            for (int ti = 0; ti < n_use; ti++) {
                const c64 *y = e->Y_ring[idxs[ti]][f];
                double wt = frame_w[ti];
                for (int i = 0; i < M; i++) {
                    p_sp += c64_abs2(y[i]);
                    for (int j = 0; j <= i; j++)
                        R_sp[i * M + j] =
                            c64_add(R_sp[i * M + j], c64_scale(c64_mul_conj_b(y[i], y[j]), wt));
                }
            }
            p_sp /= (double)(n_use * M);
        } else {
            memcpy(R_sp, e->R_sp1[df], sizeof(c64) * (size_t)M2);
            real_t p_sp_f = 0.0f;
            for (int i = 0; i < M; i++)
                p_sp_f += R_sp[i * M + i].r;
            p_sp = (double)p_sp_f / (double)M;
        }
        if (p_sp < 1e-12)
            p_sp = 1e-12;

        c64 R_n[MAX_MICS * MAX_MICS];
        if (e->bg_updates < 8) {
            for (int i = 0; i < M2; i++)
                R_n[i] = c64_scale(e->gamma_diff[f][i], 0.10 * p_sp);
        } else {
            memcpy(R_n, e->R_bg1[df], sizeof(c64) * (size_t)M2);
        }
        if (ec_whiten) {
            for (int i = 0; i < M2; i++)
                R_n[i] = c64_add(R_n[i], c64_scale(e->R_ec1[df][i], 0.5));
        }
        real_t tr_f = 0.0f;
        for (int i = 0; i < M; i++)
            tr_f += R_n[i * M + i].r;
        double tr = (double)tr_f / (double)M;
        if (tr < 1e-12)
            tr = 1e-12;
        for (int i = 0; i < M; i++) {
            for (int j = 0; j <= i; j++) {
                R_n[i * M + j] = c64_add(c64_scale(R_n[i * M + j], 0.998),
                                         c64_scale(e->gamma_diff[f][i * M + j], 0.002 * tr));
            }
            R_n[i * M + i].r += (real_t)(0.01 * tr);
        }

        c64 Ln[MAX_MICS * MAX_MICS], Lni[MAX_MICS * MAX_MICS];
        if (fl_cholesky_invd(M, R_n, Ln, NULL) != 0)
            continue;
        fl_inv_lower(M, Ln, Lni);

        for (int i = 0; i < M; i++) {
            for (int j = 0; j < i; j++)
                R_sp[j * M + i] = c64_conj(R_sp[i * M + j]);
        }
        c64 tmp[MAX_MICS * MAX_MICS], Phi[MAX_MICS * MAX_MICS];
        for (int i = 0; i < M; i++) {
            for (int j = 0; j < M; j++) {
                c64 a = c64_make(0.0, 0.0);
                for (int k = 0; k <= i; k++)
                    a = c64_add(a, c64_mul(Lni[i * M + k], R_sp[k * M + j]));
                tmp[i * M + j] = a;
            }
        }
        for (int i = 0; i < M; i++) {
            for (int j = 0; j <= i; j++) {
                c64 a = c64_make(0.0, 0.0);
                for (int k = 0; k <= j; k++)
                    a = c64_add(a, c64_mul_conj_b(tmp[i * M + k], Lni[j * M + k]));
                Phi[i * M + j] = a;
            }
            Phi[i * M + i].i = 0.0f;
        }
        double xi;
        if (M == 3) {
            real_t tr_phi_f = 0.0f;
            for (int i = 0; i < M; i++)
                tr_phi_f += Phi[i * M + i].r;
            double tr_phi = (double)tr_phi_f;
            xi = tr_phi > (double)M ? (tr_phi - (double)M) : 0.0;
        } else {
            /* Frobenius excess over isotropic sqrt(M) avoids penalizing rank-1 speech by extra
             * empty noise dimensions when R_n is still elevated right after playback stops. */
            double frob2 = 0.0;
            for (int i = 0; i < M; i++) {
                double d = (double)Phi[i * M + i].r;
                frob2 += d * d;
                for (int j = 0; j < i; j++)
                    frob2 += 2.0 * (double)c64_abs2(Phi[i * M + j]);
            }
            double fn = sqrt(frob2);
            double iso = sqrt((double)M);
            xi = fn > iso ? (fn - iso) : 0.0;
        }
        if (xi <= 0.25)
            continue;

        for (int i = 0; i < M; i++)
            Phi[i * M + i].r += 0.05f;
        c64 Lp[MAX_MICS * MAX_MICS], Lpi[MAX_MICS * MAX_MICS];
        if (fl_cholesky_invd(M, Phi, Lp, NULL) != 0)
            continue;
        fl_inv_lower(M, Lp, Lpi);

        double wf = log1p(xi);
        const int n_grid = e->geom.is_linear ? (FL_DOA_GRID / 2 + 1) : FL_DOA_GRID;
        for (int g = 0; g < n_grid; g++) {
            const c64 *dg = e->D_grid[df][g];
            if (M == 3) {
                c64 u0 = c64_mul(Lni[0], dg[0]);
                c64 u1 = c64_add(c64_mul(Lni[3], dg[0]), c64_mul(Lni[4], dg[1]));
                c64 u2 = c64_add(c64_add(c64_mul(Lni[6], dg[0]), c64_mul(Lni[7], dg[1])),
                                 c64_mul(Lni[8], dg[2]));
                real_t un2 = c64_abs2(u0) + c64_abs2(u1) + c64_abs2(u2) + 1e-12f;
                c64 v0 = c64_mul(Lpi[0], u0);
                c64 v1 = c64_add(c64_mul(Lpi[3], u0), c64_mul(Lpi[4], u1));
                c64 v2 =
                    c64_add(c64_add(c64_mul(Lpi[6], u0), c64_mul(Lpi[7], u1)), c64_mul(Lpi[8], u2));
                double quad = (double)(c64_abs2(v0) + c64_abs2(v1) + c64_abs2(v2)) / (double)un2;
                spec[g] -= wf * log(quad + 1e-12);
            } else {
                c64 u[MAX_MICS];
                real_t un2 = 1e-12f;
                for (int i = 0; i < M; i++) {
                    c64 s = c64_make(0.0, 0.0);
                    for (int j = 0; j <= i; j++)
                        s = c64_add(s, c64_mul(Lni[i * M + j], dg[j]));
                    u[i] = s;
                    un2 += c64_abs2(s);
                }
                real_t vn2 = 0.0f;
                for (int i = 0; i < M; i++) {
                    c64 s = c64_make(0.0, 0.0);
                    for (int j = 0; j <= i; j++)
                        s = c64_add(s, c64_mul(Lpi[i * M + j], u[j]));
                    vn2 += c64_abs2(s);
                }
                double quad = (double)vn2 / (double)un2;
                spec[g] -= wf * log(quad + 1e-12);
            }
        }
        tot_w += wf;
    }

    if (tot_w <= 0.0) {
        if (conf_out)
            *conf_out = 0.0;
        return 0.0;
    }
    const int n_grid = e->geom.is_linear ? (FL_DOA_GRID / 2 + 1) : FL_DOA_GRID;
    int best_g = 0;
    double best_v = -1e30, sum_v = 0.0;
    for (int g = 0; g < n_grid; g++) {
        spec[g] /= tot_w;
        sum_v += spec[g];
        if (spec[g] > best_v) {
            best_v = spec[g];
            best_g = g;
        }
    }
    double mean_v = sum_v / (double)n_grid;
    if (conf_out)
        *conf_out = best_v - mean_v;

    if (e->geom.is_linear) {
        double delta = 0.0;
        if (best_g > 0 && best_g < n_grid - 1) {
            double ym = spec[best_g - 1];
            double y0 = spec[best_g];
            double yp = spec[best_g + 1];
            double den = ym - 2.0 * y0 + yp;
            if (fabs(den) > 1e-12)
                delta = clamp_d(0.5 * (ym - yp) / den, -0.5, 0.5);
        }
        return clamp_d(e->doa_grid_deg[best_g] + delta * 5.0, 0.0, 180.0);
    }

    double ym = spec[(best_g - 1 + FL_DOA_GRID) % FL_DOA_GRID];
    double y0 = spec[best_g];
    double yp = spec[(best_g + 1) % FL_DOA_GRID];
    double den = ym - 2.0 * y0 + yp;
    double delta = fabs(den) > 1e-12 ? clamp_d(0.5 * (ym - yp) / den, -0.5, 0.5) : 0.0;
    return fmod(e->doa_grid_deg[best_g] + delta * 5.0 + 360.0, 360.0);
}

/* Prepare regularized lower-triangular covariance R_base and initial diagonal loading for bin f. */
static void fl_cov_prep_bin(int K, int M, const c64 *R_in, const c64 *gamma_diff, double diag_reg,
                            c64 R_base[FL_WPD_MAX_DIM * FL_WPD_MAX_DIM],
                            real_t bdiag[FL_WPD_MAX_DIM], double *tr_out, double *extra_out) {
    double tr = 0.0;
    for (int i = 0; i < K; i++) {
        for (int j = 0; j <= i; j++)
            R_base[i * K + j] = R_in[i * K + j];
        tr += R_in[i * K + i].r;
    }
    tr /= (double)K;
    if (tr < 1e-12)
        tr = 1e-12;

    double tr_m = 0.0, frob0 = 0.0;
    for (int i = 0; i < M; i++) {
        double di = R_in[i * K + i].r;
        tr_m += di;
        frob0 += di * di;
        for (int j = 0; j < i; j++)
            frob0 += 2.0 * c64_abs2(R_in[i * K + j]);
    }
    double tr0 = tr_m > 1e-18 ? tr_m : 1e-18;
    tr_m /= (double)M;
    if (tr_m < 1e-12)
        tr_m = 1e-12;

    const double diff_reg = 0.002;
    for (int i = 0; i < M; i++) {
        for (int j = 0; j <= i; j++) {
            c64 g = c64_scale(gamma_diff[i * M + j], diff_reg * tr_m);
            R_base[i * K + j] = c64_add(c64_scale(R_base[i * K + j], 1.0 - diff_reg), g);
        }
    }

    double eta =
        clamp_d(((double)M * frob0 / (tr0 * tr0 + 1e-36) - 1.0) / (double)(M - 1), 0.0, 1.0);
    double u_iso = clamp_d(1.0 - eta / 0.32, 0.0, 1.0);
    for (int i = 0; i < K; i++)
        bdiag[i] = R_base[i * K + i].r;
    *tr_out = tr;
    *extra_out = diag_reg + 0.50 * u_iso * u_iso;
}

static bool fl_apply_basis_beams(int K, int M, const c64 U_cols[MAX_MICS * FL_WPD_MAX_DIM],
                                 int n_beams, const c64 (*D_in)[MAX_MICS], double max_norm2_lim,
                                 c64 (*W_out)[FL_WPD_MAX_DIM]) {
    for (int b = 0; b < n_beams; b++) {
        const c64 *db = D_in[b];
        c64 v[FL_WPD_MAX_DIM];
        for (int k = 0; k < K; k++) {
            real_t vr = 0.0f, vi = 0.0f;
            for (int m = 0; m < M; m++) {
                c64 u = U_cols[m * K + k], d = db[m];
                vr += u.r * d.r - u.i * d.i;
                vi += u.r * d.i + u.i * d.r;
            }
            v[k].r = vr;
            v[k].i = vi;
        }
        real_t den = 1e-12f;
        for (int m = 0; m < M; m++)
            den += db[m].r * v[m].r + db[m].i * v[m].i;
        real_t iden = 1.0f / den, n2 = 0.0f;
        for (int k = 0; k < K; k++) {
            real_t wr = v[k].r * iden, wi = v[k].i * iden;
            W_out[b][k].r = wr;
            W_out[b][k].i = wi;
            n2 += wr * wr + wi * wi;
        }
        if (!(n2 <= (real_t)max_norm2_lim))
            return false;
    }
    return true;
}

static void fl_das_fallback(int K, int M, int n_beams, const c64 (*D_in)[MAX_MICS],
                            c64 (*W_out)[FL_WPD_MAX_DIM]) {
    for (int b = 0; b < n_beams; b++) {
        for (int m = 0; m < M; m++)
            W_out[b][m] = c64_scale(D_in[b][m], 1.0 / (double)M);
        for (int k = M; k < K; k++)
            W_out[b][k] = c64_make(0.0, 0.0);
    }
}

/* An unfocused target on compact/linear arrays (Dot 5 and Show 8) should preserve
 * in-phase speech shared across all capsules rather than letting a one-hot vector
 * cancel it against the other mics. Keep the single-mic target during playback
 * and its acoustic tail for echo rejection. */
static bool fl_common_target(const FLEngine *e) {
    return (e->board_id == ECHO_MIC_BOARD_CANNOLI || e->board_id == ECHO_MIC_BOARD_CROWN) &&
           e->aec.silent_blks > FL_AEC_PLIN + 3;
}

static void fl_build_tar_sv(const FLEngine *e, double rho, int f, c64 d_eff[MAX_MICS]) {
    const int M = e->n_mics;
    bool common = fl_common_target(e);
    for (int m = 0; m < M; m++) {
        c64 do_ = (common || m == e->omni_ref_mic) ? c64_make(1.0, 0.0) : c64_make(0.0, 0.0);
        d_eff[m] = c64_add(c64_scale(e->d_focus[f][m], rho), c64_scale(do_, 1.0 - rho));
    }
}

/* Factor R_cov[f] once per bin and solve requested beam sets (scan and/or target) from it. */
static void fl_update_weights(FLEngine *e, bool do_scan) {
    const int K = e->wpd_dim, M = e->n_mics;
    double f_mag = hypot(e->focus_x, e->focus_y);
    double rho = clamp_d(e->wake_hold > f_mag ? e->wake_hold : f_mag, 0.0, 1.0);
    if ((e->board_id == ECHO_MIC_BOARD_CANNOLI || e->board_id == ECHO_MIC_BOARD_CROWN) &&
        !e->has_doa)
        rho = 0.0;
    for (int f = 0; f < FL_BINS; f++) {
        c64 d_eff[MAX_MICS];
        fl_build_tar_sv(e, rho, f, d_eff);

        c64 R_base[FL_WPD_MAX_DIM * FL_WPD_MAX_DIM];
        real_t bdiag[FL_WPD_MAX_DIM];
        double tr = 0.0, extra = 0.0;
        fl_cov_prep_bin(K, M, e->R_cov[f], e->gamma_diff[f], FL_DIAG_REG, R_base, bdiag, &tr,
                        &extra);

        c64 L[FL_WPD_MAX_DIM * FL_WPD_MAX_DIM];
        c64 U_cols[MAX_MICS * FL_WPD_MAX_DIM];
        real_t inv_d[FL_WPD_MAX_DIM];
        bool done_scan = !do_scan, done_tar = false;
        for (int att = 0; att <= 5; att++) {
            for (int i = 0; i < K; i++) {
                double sc = (att == 0 && K > M && i >= M) ? 2.0 : 1.0;
                R_base[i * K + i].r = bdiag[i] + (real_t)(extra * tr * sc);
            }
            if (fl_cholesky_invd(K, R_base, L, inv_d) == 0) {
                fl_solve_basis_cols(K, M, L, inv_d, U_cols);
                if (!done_scan)
                    done_scan = fl_apply_basis_beams(K, M, U_cols, FL_BEAMS, e->D_scan[f],
                                                     e->max_norm2_scan[f], e->W_scan[f]);
                if (!done_tar)
                    done_tar = fl_apply_basis_beams(K, M, U_cols, 1, (const c64(*)[MAX_MICS]) & d_eff,
                                                    e->max_norm2[f],
                                                    (c64(*)[FL_WPD_MAX_DIM]) & e->W_tar[f]);
                if (done_scan && done_tar)
                    break;
            }
            extra *= 3.5;
        }
        if (!done_scan)
            fl_das_fallback(K, M, FL_BEAMS, e->D_scan[f], e->W_scan[f]);
        if (!done_tar)
            fl_das_fallback(K, M, 1, (const c64(*)[MAX_MICS]) & d_eff,
                            (c64(*)[FL_WPD_MAX_DIM]) & e->W_tar[f]);
    }
}

static void fl_update_tar_weights(FLEngine *e) { fl_update_weights(e, false); }
static void fl_update_all_weights(FLEngine *e) { fl_update_weights(e, true); }

static void fl_lk_sel_reset(FLEngine *e) {
    memset(&e->lk_sel, 0, sizeof(e->lk_sel));
    for (int b = 0; b < FL_BEAMS; b++) {
        e->lk_sel.p_fast[b] = 1e-10;
        e->lk_sel.p_slow[b] = 1e-10;
        e->lk_sel.snr_sm[b] = 1.0;
        for (int k = 0; k < FL_SEL_FLOOR_LEN; k++)
            e->lk_sel.floor_ring[b][k] = 1e-10;
    }
    for (int k = 0; k < FL_WAKE_BEAMS; k++)
        fl_hpf_init(&e->lk_sel.hp_wake[k], 115.0, 1);
}

static inline double fl_scan_res_raw(const FLEngine *e, int f, int b, c64 z) {
    double phi_r = 1.25 * e->scan_res[f][b] * e->echo_ema[f];
    double zp = (double)c64_abs2(z) + 1e-15;
    double fl = e->freqs[f] < 250.0 ? 0.04 : 0.16;
    /* Preserve weak speech when the residual estimate approaches beam power. */
    return fl + (1.0 - fl) * zp / (zp + phi_r);
}

static inline c64 fl_eval_scan_beam_bin(const FLEngine *e, const int tap_idx[FL_WPD_MAX_TAPS],
                                        int b, int f) {
    const int M = e->n_mics;
    c64 yc[FL_WPD_MAX_DIM];
    for (int t = 0; t < e->wpd_taps; t++) {
        const c64 *ys = e->Y_ring[tap_idx[t]][f];
        for (int m = 0; m < M; m++)
            yc[t * M + m] = ys[m];
    }
    return fl_dot_wpd_conj_a(e->wpd_dim, e->W_scan[f][b], yc);
}

/* Fill out-of-band bins [0, sb_f0) and [sb_f1, FL_BINS) for one active scan beam lazily (bit-exact). */
static void fl_lk_fill_beam_oob(const FLEngine *e, c64 z_beam[FL_BINS],
                                const int tap_idx[FL_WPD_MAX_TAPS], int b, bool echo_res_on,
                                const double gr_lo[2], const double gr_hi[2]) {
    const int f0 = e->sb_f0;
    const int f1 = e->sb_f1;
    const int sb_lo = (f0 > 0) ? (f0 - 1) : 0;
    const int sb_hi = (f1 < FL_BINS) ? (f1 + 1) : FL_BINS;
    const int z_f0 = echo_res_on ? sb_lo : f0;
    const int z_f1 = echo_res_on ? sb_hi : f1;

    for (int f = 0; f < z_f0; f++)
        z_beam[f] = fl_eval_scan_beam_bin(e, tap_idx, b, f);
    for (int f = z_f1; f < FL_BINS; f++)
        z_beam[f] = fl_eval_scan_beam_bin(e, tap_idx, b, f);

    if (echo_res_on) {
        double gr[FL_BINS];
        if (f0 > 0) {
            for (int f = 0; f < sb_lo; f++)
                gr[f] = fl_scan_res_raw(e, f, b, z_beam[f]);
            gr[sb_lo] = gr_lo[0];
            gr[f0] = gr_lo[1];
            for (int f = 0; f < f0; f++) {
                double gs = (f > 0 && f < FL_BINS - 1)
                                ? (0.2 * gr[f - 1] + 0.6 * gr[f] + 0.2 * gr[f + 1])
                                : gr[f];
                z_beam[f] = c64_scale(z_beam[f], gs);
            }
        }
        if (f1 < FL_BINS) {
            gr[f1 - 1] = gr_hi[0];
            gr[sb_hi - 1] = gr_hi[1];
            for (int f = sb_hi; f < FL_BINS; f++)
                gr[f] = fl_scan_res_raw(e, f, b, z_beam[f]);
            for (int f = f1; f < FL_BINS; f++) {
                double gs = (f > 0 && f < FL_BINS - 1)
                                ? (0.2 * gr[f - 1] + 0.6 * gr[f] + 0.2 * gr[f + 1])
                                : gr[f];
                z_beam[f] = c64_scale(z_beam[f], gs);
            }
        }
    }
}

/*
 * 4-beam cardinal wake frontend: tracks speech/playback activity to blend smoothly with the
 * omni mic in quiet idle rooms (returning true when rho == 0 so all 4 beams carry identical
 * omni audio and steady quiet runs only 1 Conformer), and synthesizes the 4 cardinal WPD MVDR
 * post-RES beams (0, 2, 4, 6) with dedicated detector AGCs during playback or directional speech.
 */
static bool fl_lk_wake_beams_hop(FLEngine *e, c64 Z_scan[FL_BEAMS][FL_BINS], int cur,
                                 const int tap_idx[FL_WPD_MAX_TAPS], bool echo_res_on,
                                 const double gr_lo[FL_BEAMS][2], const double gr_hi[FL_BEAMS][2],
                                 bool ref_active, float lk_hops[FL_WAKE_BEAMS][FL_HOP]) {
    const int f0 = e->sb_f0;
    const int f1 = e->sb_f1;
    const double inv_nb = (f1 > f0) ? (1.0 / (double)(f1 - f0)) : 1.0;
    const int rlen = e->lk_sel.ring_filled < FL_SEL_FLOOR_LEN ? (e->lk_sel.ring_filled + 1)
                                                              : FL_SEL_FLOOR_LEN;

    for (int b = 0; b < FL_BEAMS; b++) {
        double sum = 0.0;
        /* Normalize by instantaneous echo residual and bound any single bin's vote. */
        for (int f = f0; f < f1; f++) {
            double p = (double)c64_abs2(Z_scan[b][f]);
            double bg = e->scan_res[f][b] * e->echo_ema[f];
            sum += echo_res_on ? p / (bg + 1e-9 + 0.005 * p) : p;
        }
        double eb = (isfinite(sum) && sum >= 0.0) ? (sum * inv_nb) : 1e-12;
        if (eb < 1e-12)
            eb = 1e-12;
        if (e->lk_sel.ring_filled == 0) {
            e->lk_sel.p_fast[b] = eb;
            e->lk_sel.p_slow[b] = eb;
        } else {
            double af = (eb > 1.2 * e->lk_sel.p_fast[b]) ? 0.30 : 0.90;
            e->lk_sel.p_fast[b] = af * e->lk_sel.p_fast[b] + (1.0 - af) * eb;
            double as = (eb > e->lk_sel.p_slow[b]) ? 0.992 : 0.95;
            e->lk_sel.p_slow[b] = as * e->lk_sel.p_slow[b] + (1.0 - as) * eb;
        }
        e->lk_sel.floor_ring[b][e->lk_sel.ring_pos] = e->lk_sel.p_slow[b];

        double mn = e->lk_sel.floor_ring[b][0];
        for (int k = 1; k < rlen; k++) {
            if (e->lk_sel.floor_ring[b][k] < mn)
                mn = e->lk_sel.floor_ring[b][k];
        }
        if (mn < e->lk_sel.p_slow[b] * 0.01)
            mn = e->lk_sel.p_slow[b] * 0.01;
        if (mn < 1e-12)
            mn = 1e-12;

        double snr = e->lk_sel.p_fast[b] / (mn + 1e-12);
        if (!isfinite(snr))
            snr = 1.0;
        e->lk_sel.snr_sm[b] = 0.65 * e->lk_sel.snr_sm[b] + 0.35 * snr;
    }
    e->lk_sel.ring_pos = (e->lk_sel.ring_pos + 1) % FL_SEL_FLOOR_LEN;
    if (e->lk_sel.ring_filled < FL_SEL_FLOOR_LEN)
        e->lk_sel.ring_filled++;

    int best_b = 0;
    double best_snr = e->lk_sel.snr_sm[0];
    for (int b = 1; b < FL_BEAMS; b++) {
        if (e->lk_sel.snr_sm[b] > best_snr) {
            best_snr = e->lk_sel.snr_sm[b];
            best_b = b;
        }
    }

    if (best_snr > 1.8) {
        if (best_b == e->lk_sel.cur_beam) {
            e->lk_sel.hold_hops = 15;
        } else if (e->lk_sel.hold_hops <= 1 ||
                   best_snr > e->lk_sel.snr_sm[e->lk_sel.cur_beam] * 1.30) {
            e->lk_sel.cur_beam = best_b;
            e->lk_sel.hold_hops = 15;
        } else {
            e->lk_sel.hold_hops--;
        }
    } else if (e->lk_sel.hold_hops > 0) {
        e->lk_sel.hold_hops--;
    }

    if (echo_res_on || ref_active) {
        e->lk_sel.rho_sm = 1.0;
    } else {
        double target_rho = (e->lk_sel.hold_hops > 0) ? 1.0 : 0.0;
        e->lk_sel.rho_sm = 0.70 * e->lk_sel.rho_sm + 0.30 * target_rho;
        if (e->lk_sel.rho_sm < 1e-9)
            e->lk_sel.rho_sm = 0.0;
    }

    const real_t rho_f = (real_t)e->lk_sel.rho_sm;
    const real_t om_f = (real_t)1.0 - rho_f;
    const int om_m = e->omni_ref_mic;

    if (rho_f == (real_t)0.0) {
        /* Quiet idle: synthesize clean omni once and mirror into beams 1..3 for seamless wake-up. */
        c64 S_omni[FL_BINS];
        for (int f = 0; f < FL_BINS; f++) {
            c64 yo = e->Y_ring[cur][f][om_m];
            if (!isfinite((double)yo.r) || !isfinite((double)yo.i)) {
                S_omni[f].r = (real_t)0.0;
                S_omni[f].i = (real_t)0.0;
            } else {
                S_omni[f] = yo;
            }
        }
        real_t td_wake[FL_FFT];
        double raw_omni[FL_HOP];
        rfft_inverse(&e->fft1024, S_omni, td_wake);
        fl_ola_hop(e->lk_sel.wake_ola[0], td_wake, e->win_f, raw_omni, true);
        fl_hpf_step(&e->lk_sel.hp_wake[0], raw_omni, raw_omni, FL_HOP);
        fl_agc_step(&e->lk_agc4[0], raw_omni, lk_hops[0], FL_HOP, 256.0, 0.0, 0.0);
        for (int k = 1; k < FL_WAKE_BEAMS; k++) {
            memcpy(e->lk_sel.wake_ola[k], e->lk_sel.wake_ola[0], sizeof(e->lk_sel.wake_ola[0]));
            e->lk_sel.hp_wake[k] = e->lk_sel.hp_wake[0];
            e->lk_agc4[k] = e->lk_agc4[0];
            memcpy(lk_hops[k], lk_hops[0], sizeof(lk_hops[0]));
        }
        return true;
    }

    for (int k = 0; k < FL_WAKE_BEAMS; k++) {
        int b = e->wake_beams[k];
        if (tap_idx) {
            fl_lk_fill_beam_oob(e, Z_scan[b], tap_idx, b, echo_res_on,
                                gr_lo ? gr_lo[b] : NULL, gr_hi ? gr_hi[b] : NULL);
        }
        c64 Sb[FL_BINS];
        for (int f = 0; f < FL_BINS; f++) {
            real_t sr = Z_scan[b][f].r, si = Z_scan[b][f].i;
            if (om_f > (real_t)1e-4) {
                c64 yo = e->Y_ring[cur][f][om_m];
                sr = rho_f * sr + om_f * yo.r;
                si = rho_f * si + om_f * yo.i;
            }
            Sb[f].r = isfinite((double)sr) ? sr : (real_t)0.0;
            Sb[f].i = isfinite((double)si) ? si : (real_t)0.0;
        }
        real_t tdb[FL_FFT];
        double rawb[FL_HOP];
        rfft_inverse(&e->fft1024, Sb, tdb);
        fl_ola_hop(e->lk_sel.wake_ola[k], tdb, e->win_f, rawb, true);
        fl_hpf_step(&e->lk_sel.hp_wake[k], rawb, rawb, FL_HOP);
        fl_agc_step(&e->lk_agc4[k], rawb, lk_hops[k], FL_HOP, 256.0, 0.0, 0.0);
    }
    return false;
}

static inline bool fl_slot_has_model(const FLWakeSlot *sl) {
    return sl->model && sl->model->valid && !sl->model_err;
}

static bool fl_any_loaded(const FLEngine *e) {
    for (uint32_t s = 0; s < ECHO_MIC_WAKE_SLOTS; s++) {
        if (fl_slot_has_model(&e->slots[s]))
            return true;
    }
    return false;
}

static void fl_lk_reset_frontend(FLEngine *e) {
    fl_lk_sel_reset(e);
    for (int k = 0; k < FL_WAKE_BEAMS; k++)
        fl_leveler_agc_init(&e->lk_agc4[k]);
    e->lk_pcm_fill = 0;
    e->lk_chunk_quiet = true;
    e->lk_quiet_chunks = 0;
    e->lk_ref_tail_hops = 0;
}

static void fl_slot_reset_stream(FLWakeSlot *sl) {
    if (sl->model && sl->model->valid) {
        for (int k = 0; k < FL_WAKE_BEAMS; k++) {
            if (sl->states[k])
                lk_state_reset_warm(sl->model, sl->states[k]);
        }
        if (sl->ref_state)
            lk_state_reset_warm(sl->model, sl->ref_state);
    }
    sl->states_synced = true;
    sl->last_score = 0.0f;
    sl->rearmed = true;
}

static void fl_slot_free(FLWakeSlot *sl) {
    if (sl->model) {
        lk_model_free(sl->model);
        free(sl->model);
        sl->model = NULL;
    }
    for (int k = 0; k < FL_WAKE_BEAMS; k++) {
        free(sl->states[k]);
        sl->states[k] = NULL;
    }
    free(sl->ref_state);
    sl->ref_state = NULL;
    sl->was_active = false;
    sl->states_synced = true;
    sl->last_score = 0.0f;
    sl->rearmed = true;
    sl->last_trig_sample = -(int64_t)10 * FL_SR;
    sl->last_ref_wake_sample = -(int64_t)10 * FL_SR;
}

static void fl_lk_reset_all_streams(FLEngine *e) {
    for (uint32_t s = 0; s < ECHO_MIC_WAKE_SLOTS; s++)
        fl_slot_reset_stream(&e->slots[s]);
    fl_lk_reset_frontend(e);
}

static void fl_free_all_models(FLEngine *e) {
    for (uint32_t s = 0; s < ECHO_MIC_WAKE_SLOTS; s++) {
        fl_slot_free(&e->slots[s]);
        e->slots[s].loaded_gen = 0;
        e->slots[s].err_gen = 0;
        e->slots[s].model_err = false;
    }
    fl_lk_reset_frontend(e);
}

/* Take ownership of buf, parse an LKWW model, and allocate/warm its 4 beam + ref states. */
static int fl_init_lk_from_owned(uint8_t *buf, size_t len, LKModel **out_m,
                                 LKCoreState *out_st[FL_WAKE_BEAMS], LKCoreState **out_ref) {
    LKModel *nm = (LKModel *)calloc(1, sizeof(LKModel));
    if (!nm || lk_model_load_owned_buffer(nm, buf, len) != 0) {
        if (!nm)
            free(buf);
        else
            free(nm);
        return -1;
    }
    LKCoreState *sts[FL_WAKE_BEAMS] = {NULL};
    bool ok = true;
    for (int k = 0; k < FL_WAKE_BEAMS; k++) {
        sts[k] = (LKCoreState *)calloc(1, sizeof(LKCoreState));
        if (!sts[k])
            ok = false;
    }
    LKCoreState *sref = (LKCoreState *)calloc(1, sizeof(LKCoreState));
    if (!ok || !sref) {
        for (int k = 0; k < FL_WAKE_BEAMS; k++)
            free(sts[k]);
        free(sref);
        lk_model_free(nm);
        free(nm);
        return -1;
    }
    for (int k = 0; k < FL_WAKE_BEAMS; k++) {
        lk_state_reset_warm(nm, sts[k]);
        out_st[k] = sts[k];
    }
    lk_state_reset_warm(nm, sref);
    *out_m = nm;
    *out_ref = sref;
    return 0;
}

static void fl_reset_transient(FLEngine *e) {
    fl_lk_reset_all_streams(e);
    fl_hpf_reset(&e->hp_mics);
    fl_hpf_reset(&e->hp_ref);
    fl_hpf_reset(&e->hp_out);
    memset(e->in_buf, 0, sizeof(e->in_buf));
    memset(e->echo_buf, 0, sizeof(e->echo_buf));
    memset(e->out_ola, 0, sizeof(e->out_ola));
}

int echo_mic_fl_init(uint32_t board_id) {
    if (g_fl.initialized)
        echo_mic_fl_deinit();
    memset(&g_fl, 0, sizeof(g_fl));

    static const double dot5_xy[3][2] = {
        {0.00172, 0.01668},
        {-0.01035, -0.00230},
        {0.00863, -0.01438},
    };
    static const double churro_xy[3][2] = {
        {-0.00456, -0.02607},
        {0.00912, 0.00000},
        {-0.00456, 0.02607},
    };
    /* Provisional 4-mic linear top-edge array (~35 mm pitch centered at x=0);
     * verify capsule spacing and channel order on hardware. */
    static const double crown_xy[4][2] = {
        {-0.0525, 0.0},
        {-0.0175, 0.0},
        {0.0175, 0.0},
        {0.0525, 0.0},
    };
    const int M = (int)echo_mic_board_mics(board_id);
    if (M > MAX_MICS)
        return -1;
    g_fl.board_id = board_id;
    g_fl.n_mics = M;
    bool is_churro = (board_id == ECHO_MIC_BOARD_CHURRO);
    bool is_crown = (board_id == ECHO_MIC_BOARD_CROWN);
    if (is_crown)
        fl_geom_init(&g_fl.geom, 4, crown_xy, 0.0, 1.04);
    else if (is_churro)
        fl_geom_init(&g_fl.geom, 3, churro_xy, 0.0188, 1.04);
    else
        fl_geom_init(&g_fl.geom, 3, dot5_xy, 0.0, 1.08);

    rfft_init(&g_fl.fft1024, FL_FFT);
    for (int n = 0; n < FL_WIN; n++) {
        double h = 0.5 - 0.5 * cos(2.0 * M_PI * (double)n / (double)FL_WIN);
        g_fl.win[n] = sqrt(0.5 * h);
        g_fl.win_f[n] = (real_t)g_fl.win[n];
    }

    if (is_churro) {
        g_fl.wpd_taps = 3;
        g_fl.wpd_lags[0] = 0;
        g_fl.wpd_lags[1] = 2;
        g_fl.wpd_lags[2] = 4;
    } else {
        /* 2-tap [0,4] WPD: 6-dim on cannoli, 8-dim on 4-mic crown (fits Cortex-A53 budget). */
        g_fl.wpd_taps = 2;
        g_fl.wpd_lags[0] = 0;
        g_fl.wpd_lags[1] = FL_WPD_LAG;
    }
    g_fl.wpd_dim = M * g_fl.wpd_taps;

    double best_r2 = 1e30;
    for (int m = 0; m < M; m++) {
        double r2 =
            g_fl.geom.pos[m][0] * g_fl.geom.pos[m][0] + g_fl.geom.pos[m][1] * g_fl.geom.pos[m][1];
        if (r2 < best_r2) {
            best_r2 = r2;
            g_fl.omni_ref_mic = m;
        }
    }

    double d_max = fl_geom_max_spacing(&g_fl.geom);
    double alias_hz = d_max > 1e-6 ? (0.95 * g_fl.geom.c_sound / (2.0 * d_max)) : 4500.0;
    double doa_fmax = alias_hz < 4500.0 ? alias_hz : 4500.0;

    g_fl.sb_f0 = g_fl.doa_f0 = FL_BINS;
    g_fl.sb_f1 = g_fl.doa_f1 = 0;
    for (int f = 0; f < FL_BINS; f++) {
        double hz = (double)f * (double)FL_SR / (double)FL_FFT;
        g_fl.freqs[f] = hz;
        if (hz >= 300.0 && hz <= 3500.0) {
            if (f < g_fl.sb_f0)
                g_fl.sb_f0 = f;
            g_fl.sb_f1 = f + 1;
        }
        if (f >= FL_DOA_LO && f <= FL_DOA_HI && hz >= 400.0 && hz <= doa_fmax) {
            if (f < g_fl.doa_f0)
                g_fl.doa_f0 = f;
            g_fl.doa_f1 = f + 1;
        }
        double rw = clamp_d((hz - 300.0) / 1100.0, 0.0, 1.0);
        double wng_l = (1.0 - rw) * (-8.0) + rw * (-13.0);
        double rs = clamp_d((hz - 200.0) / 300.0, 0.0, 1.0);
        double wng_s = (1.0 - rs) * (-10.0) + rs * (-12.0);
        g_fl.max_norm2[f] = pow(10.0, -wng_l / 10.0);
        g_fl.max_norm2_scan[f] = pow(10.0, -wng_s / 10.0);
    }

    static const double k_linear_scan_deg[FL_BEAMS] = {
        0.0, 30.0, 60.0, 80.0, 100.0, 120.0, 150.0, 180.0
    };
    static const int k_linear_wake_beams[FL_WAKE_BEAMS] = {0, 2, 5, 7}; /* 0, 60, 120, 180 deg */
    for (int k = 0; k < FL_WAKE_BEAMS; k++)
        g_fl.wake_beams[k] = g_fl.geom.is_linear ? k_linear_wake_beams[k] : k_fl_wake_beams[k];

    c64 tmp_sv[FL_BINS * MAX_MICS];
    for (int b = 0; b < FL_BEAMS; b++) {
        double az = g_fl.geom.is_linear ? k_linear_scan_deg[b]
                                        : (360.0 * (double)b / (double)FL_BEAMS);
        fl_steering_vec(&g_fl.geom, g_fl.freqs, FL_BINS, az, tmp_sv);
        for (int f = 0; f < FL_BINS; f++)
            for (int m = 0; m < M; m++)
                g_fl.D_scan[f][b][m] = tmp_sv[f * M + m];
    }
    for (int g = 0; g < FL_DOA_GRID; g++) {
        g_fl.doa_grid_deg[g] = 5.0 * (double)g;
        fl_steering_vec(&g_fl.geom, g_fl.freqs, FL_BINS, g_fl.doa_grid_deg[g], tmp_sv);
        for (int f = FL_DOA_LO; f <= FL_DOA_HI; f++)
            for (int m = 0; m < M; m++)
                g_fl.D_grid[f - FL_DOA_LO][g][m] = tmp_sv[f * M + m];
    }

    const int M2 = M * M;
    fl_diffuse_coherence(&g_fl.geom, g_fl.freqs, FL_BINS, 1e-2, g_fl.gamma_diff);
    for (int f = 0; f < FL_BINS; f++) {
        for (int k = 0; k < g_fl.wpd_dim; k++)
            g_fl.R_cov[f][k * g_fl.wpd_dim + k] = c64_make(1e-8, 0.0);
        if (f >= FL_DOA_LO && f <= FL_DOA_HI) {
            for (int i = 0; i < M2; i++) {
                g_fl.R_bg1[f - FL_DOA_LO][i] = c64_scale(g_fl.gamma_diff[f][i], 1e-8);
                g_fl.R_sp1[f - FL_DOA_LO][i] = g_fl.R_bg1[f - FL_DOA_LO][i];
            }
        }
        g_fl.echo_ema[f] = 1e-12;
        g_fl.tar_gain_sm[f] = 1.0;
    }
    fl_aec_init(&g_fl.aec, M, is_churro);
    fl_set_geom_focus(&g_fl, is_crown ? 90.0 : 0.0);
    fl_update_all_weights(&g_fl);

    fl_hpf_init(&g_fl.hp_mics, 80.0, M);
    fl_hpf_init(&g_fl.hp_ref, 80.0, 1);
    fl_hpf_init(&g_fl.hp_out, 115.0, 1);
    fl_leveler_agc_init(&g_fl.out_agc);
    fl_lk_reset_frontend(&g_fl);
    for (uint32_t s = 0; s < ECHO_MIC_WAKE_SLOTS; s++) {
        g_fl.slots[s].states_synced = true;
        g_fl.slots[s].rearmed = true;
        g_fl.slots[s].last_trig_sample = -(int64_t)10 * FL_SR;
        g_fl.slots[s].last_ref_wake_sample = -(int64_t)10 * FL_SR;
    }
#if FL_WAKE_HELPERS
    fl_pool_start();
#endif
    g_fl.initialized = true;
    return 0;
}

void echo_mic_fl_deinit(void) {
    if (!g_fl.initialized)
        return;
#if FL_WAKE_HELPERS
    fl_pool_stop();
#endif
    fl_free_all_models(&g_fl);
    g_fl.initialized = false;
}

void echo_mic_fl_reset_queues(void) {
    if (!g_fl.initialized)
        return;
    fl_reset_transient(&g_fl);
}

void echo_mic_fl_unload_model(uint32_t slot) {
    if (!g_fl.initialized)
        return;
    if (slot == ECHO_MIC_SLOT_ALL) {
        fl_free_all_models(&g_fl);
        return;
    }
    if (slot >= ECHO_MIC_WAKE_SLOTS)
        return;
    FLWakeSlot *sl = &g_fl.slots[slot];
    fl_slot_free(sl);
    sl->loaded_gen = 0;
    sl->err_gen = 0;
    sl->model_err = false;
    if (!fl_any_loaded(&g_fl))
        fl_lk_reset_frontend(&g_fl);
}

struct echo_mic_fl_prepared {
    LKModel *lk_model;
    LKCoreState *lk_states[FL_WAKE_BEAMS];
    LKCoreState *lk_ref_state;
};

void echo_mic_fl_free_prepared(echo_mic_fl_prepared_t *prep) {
    if (!prep)
        return;
    if (prep->lk_model) {
        lk_model_free(prep->lk_model);
        free(prep->lk_model);
    }
    for (int k = 0; k < FL_WAKE_BEAMS; k++)
        free(prep->lk_states[k]);
    free(prep->lk_ref_state);
    free(prep);
}

echo_mic_fl_prepared_t *echo_mic_fl_prepare_model(uint8_t *owned_buf, uint32_t len) {
    if (!owned_buf || len == 0 || !lk_buffer_is_lkww(owned_buf, len)) {
        free(owned_buf);
        return NULL;
    }

    echo_mic_fl_prepared_t *prep = (echo_mic_fl_prepared_t *)calloc(1, sizeof(*prep));
    if (!prep) {
        free(owned_buf);
        return NULL;
    }
    if (fl_init_lk_from_owned(owned_buf, len, &prep->lk_model, prep->lk_states,
                              &prep->lk_ref_state) != 0) {
        free(prep);
        return NULL;
    }
    fprintf(stderr, "echo-micd: prepared LKWW conformer model (%u bytes, dtype=%s, th=%.2f)\n",
            len, lk_dtype_name(prep->lk_model->dtype), (double)prep->lk_model->default_threshold);
    return prep;
}

void echo_mic_fl_install_prepared(uint32_t slot, uint32_t model_gen, echo_mic_fl_prepared_t *prep) {
    if (!g_fl.initialized || slot >= ECHO_MIC_WAKE_SLOTS) {
        echo_mic_fl_free_prepared(prep);
        return;
    }
    if (model_gen == 0) {
        echo_mic_fl_free_prepared(prep);
        echo_mic_fl_unload_model(slot);
        return;
    }
    FLWakeSlot *sl = &g_fl.slots[slot];
    fl_slot_free(sl);
    bool other_loaded = fl_any_loaded(&g_fl);
    sl->loaded_gen = model_gen;
    if (!prep) {
        sl->model_err = true;
        sl->err_gen = model_gen;
        if (!other_loaded)
            fl_lk_reset_frontend(&g_fl);
        return;
    }
    sl->model = prep->lk_model;
    for (int k = 0; k < FL_WAKE_BEAMS; k++)
        sl->states[k] = prep->lk_states[k];
    sl->ref_state = prep->lk_ref_state;
    sl->states_synced = true;
    sl->model_err = false;
    sl->err_gen = 0;
    free(prep);
    if (!other_loaded)
        fl_lk_reset_frontend(&g_fl);
}

void echo_mic_fl_load_model(uint32_t slot, uint32_t model_gen, uint8_t *owned_buf, uint32_t len) {
    if (!g_fl.initialized || slot >= ECHO_MIC_WAKE_SLOTS) {
        free(owned_buf);
        return;
    }
    if (model_gen == 0 || !owned_buf || len == 0) {
        free(owned_buf);
        echo_mic_fl_unload_model(slot);
        return;
    }
    echo_mic_fl_prepared_t *prep = echo_mic_fl_prepare_model(owned_buf, len);
    echo_mic_fl_install_prepared(slot, model_gen, prep);
}

/* Process one synchronous 160-sample (10 ms) step. */
static bool fl_step_160(FLEngine *e, const double *mics_in,
                        const double ref_in[FL_HOP], bool aec_adapt, bool force_lock, bool leveling,
                        uint32_t slot_active_mask, const double slot_th[ECHO_MIC_WAKE_SLOTS],
                        float out_f32[FL_HOP], bool *locked_beam_out, uint32_t *trig_slot_out,
                        float *trig_score_out, float *live_score_out) {
    const int M = e->n_mics;

    /* 1. 80 Hz input HPF + playback reference envelope */
    double mics_hp[FL_HOP * MAX_MICS], ref_hp[FL_HOP];
    fl_hpf_step(&e->hp_mics, mics_in, mics_hp, FL_HOP);
    fl_hpf_step(&e->hp_ref, ref_in, ref_hp, FL_HOP);

    double r2 = 0.0;
    for (int i = 0; i < FL_HOP; i++)
        r2 += ref_hp[i] * ref_hp[i];
    double ref_rms = sqrt(r2 / (double)FL_HOP + 1e-18);
    if (ref_rms > e->ref_rms_ema)
        e->ref_rms_ema = 0.50 * e->ref_rms_ema + 0.50 * ref_rms;
    else
        e->ref_rms_ema = 0.975 * e->ref_rms_ema + 0.025 * ref_rms;

    /* 2. Multi-channel Kalman + Hammerstein NL-AEC (unfiltered ref avoids HPF bass phase shift) */
    double mics_aec[FL_HOP * MAX_MICS], echo_hat[FL_HOP * MAX_MICS];
    bool was_common = fl_common_target(e);
    fl_aec_step(&e->aec, mics_hp, ref_in, !aec_adapt, mics_aec, echo_hat);
    /* Do not wait for a background update. Those can be frozen during speech. */
    if (was_common != fl_common_target(e))
        fl_update_tar_weights(e);

    /* 3. 4x COLA zero-padded STFT (W=640 in N=1024, H=160) straight into the ring */
    const int keep = FL_WIN - FL_HOP;
    const int cur = e->ring_ptr;
    memmove(&e->in_buf[0][0], &e->in_buf[FL_HOP][0], (size_t)(keep * MAX_MICS) * sizeof(double));
    for (int n = 0; n < FL_HOP; n++)
        for (int m = 0; m < M; m++)
            e->in_buf[keep + n][m] = mics_aec[n * M + m];

    real_t fft_in[FL_FFT];
    memset(fft_in + FL_WIN, 0, (FL_FFT - FL_WIN) * sizeof(real_t));
    for (int m = 0; m < M; m++) {
        c64 tmp[FL_BINS];
        for (int n = 0; n < FL_WIN; n++)
            fft_in[n] = (real_t)(e->in_buf[n][m] * e->win[n]);
        rfft_forward(&e->fft1024, fft_in, tmp);
        for (int f = 0; f < FL_BINS; f++)
            e->Y_ring[cur][f][m] = tmp[f];
    }

    float *echo_pwr = e->echo_pwr_ring[cur];
    memset(echo_pwr, 0, FL_BINS * sizeof(float));
    double e_pk = 0.0;
    for (int i = 0; i < FL_HOP * M; i++) {
        double a = fabs(echo_hat[i]);
        if (a > e_pk)
            e_pk = a;
    }
    if (e_pk > 0.0)
        e->echo_active_hops = 4;
    if (e->echo_active_hops > 0) {
        memmove(&e->echo_buf[0][0], &e->echo_buf[FL_HOP][0],
                (size_t)(keep * MAX_MICS) * sizeof(double));
        for (int n = 0; n < FL_HOP; n++)
            for (int m = 0; m < M; m++)
                e->echo_buf[keep + n][m] = echo_hat[n * M + m];
        for (int m = 0; m < M; m++) {
            c64 tmp[FL_BINS];
            for (int n = 0; n < FL_WIN; n++)
                fft_in[n] = (real_t)(e->echo_buf[n][m] * e->win[n]);
            rfft_forward(&e->fft1024, fft_in, tmp);
            for (int f = 0; f < FL_BINS; f++)
                echo_pwr[f] += c64_abs2(tmp[f]) * (1.0f / (float)M);
        }
        if (e_pk == 0.0)
            e->echo_active_hops--;
    }

    /* Update fast M x M raw-mic speech cross-spectrum R_sp1 (~180 ms EMA) */
    double sp_tr = 0.0, bg_tr = 0.0;
    for (int f = e->doa_f0; f < e->doa_f1; f++) {
        int df = f - FL_DOA_LO;
        const c64 *y = e->Y_ring[cur][f];
        for (int i = 0; i < M; i++) {
            for (int j = 0; j <= i; j++) {
                c64 o = c64_mul_conj_b(y[i], y[j]);
                e->R_sp1[df][i * M + j] =
                    c64_add(c64_scale(e->R_sp1[df][i * M + j], 0.945), c64_scale(o, 0.055));
            }
            sp_tr += e->R_sp1[df][i * M + i].r;
            bg_tr += e->R_bg1[df][i * M + i].r;
        }
    }

    /* 4. Advance STFT ring pointer */
    bool speech_active = (sp_tr > 1.75 * (bg_tr + 1e-12) && sp_tr > 1e-8);
    e->ring_ptr = (cur + 1) % FL_RING;
    e->hop_count++;
    int64_t sample_cursor = e->hop_count * FL_HOP;

    /* 5. Delayed Huber-clamped background covariance update (0.80 s = 80 hops) */
    if (e->freeze_hops > 0)
        e->freeze_hops--;
    const int delay_hops = 80;
    const int max_lag = FL_WPD_LAG;
    if (e->hop_count > delay_hops + max_lag) {
        int old = fl_ring_idx(cur - delay_hops);
        double p_cur = 0.0, p_bg = 0.0, ec_old = 0.0;
        int n_sb = e->sb_f1 - e->sb_f0;
        for (int f = e->sb_f0; f < e->sb_f1; f++) {
            double pc = 0.0, pb = 0.0;
            int df = f - FL_DOA_LO;
            for (int m = 0; m < M; m++) {
                pc += c64_abs2(e->Y_ring[old][f][m]);
                pb += e->R_bg1[df][m * M + m].r;
            }
            p_cur += pc / (double)M + 1e-18;
            pb /= (double)M;
            p_bg += pb > 1e-15 ? pb : 1e-15;
            ec_old += e->echo_pwr_ring[old][f];
        }
        p_cur /= (double)n_sb;
        p_bg /= (double)n_sb;
        ec_old /= (double)n_sb;
        bool ec_active = ec_old > 1e-7;
        if (ec_active)
            e->ec_old_tail_hops = 300;
        else if (e->ec_old_tail_hops > 0)
            e->ec_old_tail_hops--;
        bool post_ec = !ec_active && (e->ec_old_tail_hops > 0);
        double ratio = p_cur / (p_bg + 1e-15);

        bool skip_bg = (e->bg_updates > 30) && !ec_active &&
                       ((e->freeze_hops > 360 && !(post_ec && ratio < 0.25)) ||
                        (e->freeze_hops > 0 && ratio > 1.25));

        if (!skip_bg) {
            e->bg_updates++;
            double amp = 1.0, alpha;
            if (e->bg_updates > 30) {
                if (e->wake_hold > 0.45 && e->freeze_hops > 0 && !ec_active && ratio > 1.35) {
                    amp = sqrt(1.35 / ratio);
                    alpha = 0.997;
                } else if (ec_active) {
                    /* Keep Huber clamping active during echo so intermittent loud chimes cannot
                     * trip bg_elev_hops and inflate R_bg1/R_cov above subsequent quiet speech. */
                    amp = ratio > 2.2 ? sqrt(2.2 / ratio) : 1.0;
                    alpha = 0.993;
                } else if (ratio > 2.2) {
                    e->bg_elev_hops++;
                    if (e->bg_elev_hops >= 75) {
                        alpha = 0.948;
                    } else {
                        amp = sqrt(2.2 / ratio);
                        alpha = 0.993;
                    }
                } else {
                    if (post_ec && ratio < 0.25)
                        e->bg_elev_hops = 0;
                    else
                        e->bg_elev_hops = e->bg_elev_hops > 1 ? (e->bg_elev_hops - 1) : 0;
                    alpha = (ratio < 0.25) ? 0.96 : 0.991;
                }
            } else {
                alpha = 1.0 - 1.0 / (double)(e->bg_updates + 1);
            }

            if (ec_active)
                e->echo_updates++;
            double sc2 = amp * amp;
            double oma = (1.0 - alpha) * sc2;
            double a_ec = 1.0 - (1.0 / (double)(e->echo_updates + 2) > 0.006
                                     ? 1.0 / (double)(e->echo_updates + 2)
                                     : 0.006);
            for (int f = FL_DOA_LO; f <= FL_DOA_HI; f++) {
                int df = f - FL_DOA_LO;
                const c64 *yo = e->Y_ring[old][f];
                for (int i = 0; i < M; i++) {
                    for (int j = 0; j <= i; j++) {
                        c64 o = c64_mul_conj_b(yo[i], yo[j]);
                        e->R_bg1[df][i * M + j] =
                            c64_add(c64_scale(e->R_bg1[df][i * M + j], alpha), c64_scale(o, oma));
                        if (ec_active) {
                            e->R_ec1[df][i * M + j] =
                                c64_add(c64_scale(e->R_ec1[df][i * M + j], a_ec),
                                        c64_scale(o, (1.0 - a_ec) * sc2));
                        }
                    }
                }
            }

            bool do_cov = (e->bg_updates <= 30) || ((e->bg_updates & 1) == 0);
            bool do_scan_res = ec_active;
            if (do_cov || do_scan_res) {
                const int K = e->wpd_dim;
                double aw = (e->bg_updates <= 30) ? alpha : (alpha * alpha);
                real_t r_aw = (real_t)aw;
                real_t r_step = (real_t)((1.0 - aw) * sc2);
                for (int f = 0; f < FL_BINS; f++) {
                    c64 y_st[FL_WPD_MAX_DIM];
                    for (int t = 0; t < e->wpd_taps; t++) {
                        const c64 *ys = e->Y_ring[fl_ring_idx(old - e->wpd_lags[t])][f];
                        for (int m = 0; m < M; m++)
                            y_st[t * M + m] = ys[m];
                    }
                    if (do_cov)
                        fl_rank1_lower(K, e->R_cov[f], y_st, r_aw, r_step);
                    if (do_scan_res) {
                        double ef = (double)e->echo_pwr_ring[old][f];
                        e->scan_res_den[f] = 0.98 * e->scan_res_den[f] + 0.02 * ef;
                        double q = e->scan_res_den[f] + 1e-12;
                        for (int b = 0; b < FL_BEAMS; b++) {
                            c64 zb = fl_dot_wpd_conj_a(K, e->W_scan[f][b], y_st);
                            double num = (double)c64_abs2(zb) * sc2;
                            e->scan_res_num[f][b] = 0.98 * e->scan_res_num[f][b] + 0.02 * num;
                            e->scan_res[f][b] = clamp_d(e->scan_res_num[f][b] / q, 0.0, 0.5);
                        }
                    }
                }
            }
            if ((e->bg_updates <= 30 && (e->bg_updates & 1) == 0) || (e->bg_updates % 12 == 0))
                fl_update_all_weights(e);
        }
    }

    /* 6. Post-wake smooth DOA tracking & force-lock */
    double max_ec = 0.0;
    for (int f = 0; f < FL_BINS; f++) {
        e->echo_ema[f] = 0.78 * e->echo_ema[f] + 0.22 * (double)echo_pwr[f];
        if (e->echo_ema[f] > max_ec)
            max_ec = e->echo_ema[f];
    }

    e->wake_hold *= 0.9997; /* smooth ~33 s exponential decay (~46 s natural unlock horizon) */
    if (e->wake_hold < 0.25 && hypot(e->focus_x, e->focus_y) > 0.0) {
        e->focus_x *= 0.996;
        e->focus_y *= 0.996;
    }

    if (force_lock) {
        double conf = 0.0;
        double az = fl_whitened_capon_doa(e, true, -1, 4, &conf);
        if (conf >= 0.14) {
            fl_apply_doa(e, az);
            e->wake_hold = 1.0;
            e->freeze_hops = 520;
            fl_update_tar_weights(e);
        }
    } else if (speech_active && e->freeze_hops > 0 && e->wake_hold > 0.45 && max_ec <= 1e-8 &&
               ((e->hop_count & 7) == 0)) {
        double conf = 0.0;
        double az = fl_whitened_capon_doa(e, false, -1, 0, &conf);
        if (conf >= 0.24) {
            double ux = cos(az * M_PI / 180.0), uy = sin(az * M_PI / 180.0);
            if (ux * e->focus_x + uy * e->focus_y > 0.88) {
                double nx = 0.90 * e->focus_x + 0.10 * ux;
                double ny = 0.90 * e->focus_y + 0.10 * uy;
                double nm = hypot(nx, ny);
                if (nm > 1e-6) {
                    e->focus_x = nx / nm;
                    e->focus_y = ny / nm;
                }
                e->live_doa_deg = fmod(atan2(e->focus_y, e->focus_x) * 180.0 / M_PI + 360.0, 360.0);
                fl_set_geom_focus(e, e->live_doa_deg);
                fl_update_tar_weights(e);
            }
        }
    }

    /* 7. Evaluate in-band scan beams (lazy out-of-band in 4-beam wake synth) + target ASR stream */
    c64 Z_scan[FL_BEAMS][FL_BINS];
    c64 S_hat[FL_BINS];
    int tap_idx[FL_WPD_MAX_TAPS];
    for (int t = 0; t < e->wpd_taps; t++)
        tap_idx[t] = fl_ring_idx(cur - e->wpd_lags[t]);

    /* Keep the delayed noise estimates warm even when only clean PCM is requested. */
    bool run_wake = (slot_active_mask != 0u);
    int scan_count = run_wake ? FL_BEAMS : 0;
    bool echo_res_on = (e->echo_updates > 5 && max_ec > 1e-8);
    const int sb_lo = (e->sb_f0 > 0) ? (e->sb_f0 - 1) : 0;
    const int sb_hi = (e->sb_f1 < FL_BINS) ? (e->sb_f1 + 1) : FL_BINS;
    const int z_f0 = echo_res_on ? sb_lo : e->sb_f0;
    const int z_f1 = echo_res_on ? sb_hi : e->sb_f1;
    double G_res_raw[FL_BINS];
    double lk_gr_lo[FL_BEAMS][2];
    double lk_gr_hi[FL_BEAMS][2];
    const int K_wpd = e->wpd_dim;

    for (int f = 0; f < FL_BINS; f++) {
        c64 yc[FL_WPD_MAX_DIM];
        for (int t = 0; t < e->wpd_taps; t++) {
            const c64 *ys = e->Y_ring[tap_idx[t]][f];
            for (int m = 0; m < M; m++)
                yc[t * M + m] = ys[m];
        }
        if (scan_count > 0 && f >= z_f0 && f < z_f1) {
            for (int b = 0; b < scan_count; b++)
                Z_scan[b][f] = fl_dot_wpd_conj_a(K_wpd, e->W_scan[f][b], yc);
        }

        c64 z_bf = fl_dot_wpd_conj_a(K_wpd, e->W_tar[f], yc);
        S_hat[f] = z_bf;

        if (echo_res_on) {
            double zp = (double)c64_abs2(z_bf) + 1e-15;
            if (!speech_active && e->echo_ema[f] > 1e-9) {
                double ic = clamp_d(zp / (e->echo_ema[f] + 1e-12), 0.0, 0.5);
                e->tar_res[f] = 0.95 * e->tar_res[f] + 0.05 * ic;
            }
            double phi = 0.60 * e->tar_res[f] * e->echo_ema[f] * (speech_active ? 0.55 : 1.0);
            double fl = speech_active ? 0.45 : (e->freqs[f] < 250.0 ? 0.10 : 0.22);
            G_res_raw[f] = zp > phi ? clamp_d(sqrt((zp - phi) / zp), fl, 1.0) : fl;
        } else {
            G_res_raw[f] = 1.0;
        }
    }

    if (echo_res_on) {
        for (int b = 0; b < scan_count; b++) {
            double gr[FL_BINS];
            for (int f = sb_lo; f < sb_hi; f++)
                gr[f] = fl_scan_res_raw(e, f, b, Z_scan[b][f]);
            lk_gr_lo[b][0] = gr[sb_lo];
            lk_gr_lo[b][1] = gr[e->sb_f0];
            lk_gr_hi[b][0] = gr[e->sb_f1 - 1];
            lk_gr_hi[b][1] = gr[sb_hi - 1];
            for (int f = e->sb_f0; f < e->sb_f1; f++) {
                double gs = (f > 0 && f < FL_BINS - 1)
                                ? (0.2 * gr[f - 1] + 0.6 * gr[f] + 0.2 * gr[f + 1])
                                : gr[f];
                Z_scan[b][f] = c64_scale(Z_scan[b][f], gs);
            }
        }
        for (int f = 0; f < FL_BINS; f++) {
            double gs = (f > 0 && f < FL_BINS - 1)
                            ? (0.2 * G_res_raw[f - 1] + 0.6 * G_res_raw[f] + 0.2 * G_res_raw[f + 1])
                            : G_res_raw[f];
            double at = gs > e->tar_gain_sm[f] ? 0.25 : 0.72;
            e->tar_gain_sm[f] = at * e->tar_gain_sm[f] + (1.0 - at) * gs;
            S_hat[f] = c64_scale(S_hat[f], e->tar_gain_sm[f]);
        }
    } else {
        for (int f = 0; f < FL_BINS; f++)
            e->tar_gain_sm[f] = 0.5 * e->tar_gain_sm[f] + 0.5;
    }

    real_t td_out[FL_FFT];
    rfft_inverse(&e->fft1024, S_hat, td_out);
    double target_raw[FL_HOP];
    fl_ola_hop(e->out_ola, td_out, e->win_f, target_raw, false);
    fl_hpf_step(&e->hp_out, target_raw, target_raw, FL_HOP);

    /* 8. Multi-slot 4-beam cardinal LiveKit v2 Conformer wake detection (75/25 top-2 logit fusion) */
    bool fired = false;
    *locked_beam_out = false;
    *trig_slot_out = 0u;
    *trig_score_out = 0.0f;
    *live_score_out = 0.0f;

    if (run_wake) {
        /* Synthesize the 4 cardinal wake streams (or 1 omni mirrored in quiet idle). */
        float lk_hops[FL_WAKE_BEAMS][FL_HOP];
        bool hop_quiet = fl_lk_wake_beams_hop(
            e, Z_scan, cur, tap_idx, echo_res_on, echo_res_on ? lk_gr_lo : NULL,
            echo_res_on ? lk_gr_hi : NULL, e->ref_rms_ema > 0.0015, lk_hops);
        if (e->lk_pcm_fill == 0)
            e->lk_chunk_quiet = hop_quiet;
        else
            e->lk_chunk_quiet = e->lk_chunk_quiet && hop_quiet;

        /*
         * Phase-locked playback reference veto: runs on the exact same 80 ms chunk boundary
         * as the mic detector (scored first to eliminate any inter-chunk race) and keeps
         * draining zeros for 1.6 s (> 1.28 s head window) after playback stops.
         */
        bool ref_loud = (e->ref_rms_ema > 0.0015);
        if (ref_loud) {
            if (e->lk_ref_tail_hops == 0) {
                for (uint32_t s = 0; s < ECHO_MIC_WAKE_SLOTS; s++) {
                    FLWakeSlot *sl = &e->slots[s];
                    if (fl_slot_has_model(sl) && sl->ref_state)
                        lk_state_reset_warm(sl->model, sl->ref_state);
                }
                if (e->lk_pcm_fill > 0)
                    memset(e->lk_ref_pcm, 0, (size_t)e->lk_pcm_fill * sizeof(float));
            }
            e->lk_ref_tail_hops = 160; /* 1.6 s tail */
        } else if (e->lk_ref_tail_hops > 0) {
            e->lk_ref_tail_hops--;
        }

        if (e->lk_ref_tail_hops > 0) {
            if (ref_loud) {
                double ref_gain = clamp_d(0.10 / fmax(e->ref_rms_ema, 0.0015), 1.0, 40.0);
                for (int i = 0; i < FL_HOP; i++) {
                    double v = clamp_d(ref_hp[i] * ref_gain, -1.0, 1.0);
                    e->lk_ref_pcm[e->lk_pcm_fill + i] = isfinite(v) ? (float)v : 0.0f;
                }
            } else {
                memset(e->lk_ref_pcm + e->lk_pcm_fill, 0, FL_HOP * sizeof(float));
            }
        }

        for (int k = 0; k < FL_WAKE_BEAMS; k++) {
            for (int i = 0; i < FL_HOP; i++) {
                float v = lk_hops[k][i];
                e->lk_pcm4[k][e->lk_pcm_fill + i] =
                    isfinite(v) ? (float)clamp_d((double)v, -1.0, 1.0) : 0.0f;
            }
        }
        e->lk_pcm_fill += FL_HOP;

        if (e->lk_pcm_fill >= LK_CHUNK) {
            e->lk_pcm_fill = 0;
            bool chunk_quiet = e->lk_chunk_quiet;
            if (chunk_quiet) {
                if (e->lk_quiet_chunks < 1000)
                    e->lk_quiet_chunks++;
            } else {
                e->lk_quiet_chunks = 0;
            }

            uint32_t win_slot = 0u;
            float win_score = -1.0f;

            /* Run all streams of this chunk first, then decide in slot order as before. */
            float ref_score[ECHO_MIC_WAKE_SLOTS] = {0.0f};
            float beam_score[ECHO_MIC_WAKE_SLOTS][FL_WAKE_BEAMS] = {{0.0f}};
            FLWakeJob jobs[ECHO_MIC_WAKE_SLOTS * (FL_WAKE_BEAMS + 1)];
            int n_jobs = 0;
            for (uint32_t s = 0; s < ECHO_MIC_WAKE_SLOTS; s++) {
                if ((slot_active_mask & (1u << s)) == 0u)
                    continue;
                FLWakeSlot *sl = &e->slots[s];
                if (e->lk_ref_tail_hops > 0)
                    jobs[n_jobs++] =
                        (FLWakeJob){sl->model, sl->ref_state, e->lk_ref_pcm, &ref_score[s]};
                int streams = (chunk_quiet && sl->states_synced) ? 1 : FL_WAKE_BEAMS;
                for (int k = 0; k < streams; k++)
                    jobs[n_jobs++] =
                        (FLWakeJob){sl->model, sl->states[k], e->lk_pcm4[k], &beam_score[s][k]};
            }
            fl_wake_run(jobs, n_jobs, &e->lk_scratch);

            for (uint32_t s = 0; s < ECHO_MIC_WAKE_SLOTS; s++) {
                if ((slot_active_mask & (1u << s)) == 0u)
                    continue;
                FLWakeSlot *sl = &e->slots[s];
                double eff_th = (slot_th[s] > 0.0 && slot_th[s] <= 1.0)
                                    ? slot_th[s]
                                    : (double)sl->model->default_threshold;

                if (e->lk_ref_tail_hops > 0) {
                    float rsc = ref_score[s];
                    /* Decoupled causal ref veto (~raw z >= 3.8 on T=2.0 calibrated models). */
                    if ((double)rsc >= fmin(eff_th, 0.29))
                        sl->last_ref_wake_sample = sample_cursor;
                }

                float score;
                if (chunk_quiet && sl->states_synced) {
                    score = beam_score[s][0];
                    for (int k = 1; k < FL_WAKE_BEAMS; k++)
                        memcpy(sl->states[k], sl->states[0], sizeof(LKCoreState));
                } else {
                    float u1 = -1e9f, u2 = -1e9f;
                    for (int k = 0; k < FL_WAKE_BEAMS; k++) {
                        float pk = beam_score[s][k];
                        float pc = pk < 1e-6f ? 1e-6f : (pk > 1.0f - 1e-6f ? (1.0f - 1e-6f) : pk);
                        float uk = logf(pc / (1.0f - pc));
                        if (uk > u1) {
                            u2 = u1;
                            u1 = uk;
                        } else if (uk > u2) {
                            u2 = uk;
                        }
                    }
                    /* Affine logit fusion: sigmoid(0.75*u1 + 0.25*u2) = sigmoid((0.75*z1+0.25*z2 - b)/T). */
                    float u_top2 = 0.75f * u1 + 0.25f * u2;
                    score = 1.0f / (1.0f + expf(-u_top2));
                    if (chunk_quiet && e->lk_quiet_chunks >= 48) {
                        for (int k = 1; k < FL_WAKE_BEAMS; k++)
                            memcpy(sl->states[k], sl->states[0], sizeof(LKCoreState));
                        sl->states_synced = true;
                    } else if (!chunk_quiet) {
                        sl->states_synced = false;
                    }
                }
                bool veto = sample_cursor - sl->last_ref_wake_sample <= (int64_t)(0.65 * FL_SR);

                sl->last_score = veto ? 0.0f : score;
                if ((double)score < 0.5 * eff_th)
                    sl->rearmed = true;

                if (!veto && sl->rearmed && (double)score >= eff_th &&
                    sample_cursor - sl->last_trig_sample >= (int64_t)(1.5 * FL_SR)) {
                    if (!fired || score > win_score) {
                        fired = true;
                        win_slot = s;
                        win_score = score;
                    }
                }
            }

            if (fired) {
                e->slots[win_slot].rearmed = false;
                e->slots[win_slot].last_trig_sample = sample_cursor;
                *locked_beam_out = (e->wake_hold >= 0.35);
                *trig_slot_out = win_slot;
                *trig_score_out = win_score;

                double conf = 0.0;
                double az = fl_whitened_capon_doa(e, true, -1, 10, &conf);
                if (conf < 0.14) {
                    double conf0 = 0.0;
                    double az0 = fl_whitened_capon_doa(e, true, -1, 0, &conf0);
                    if (conf0 >= 0.18 && conf0 > conf) {
                        az = az0;
                        conf = conf0;
                    }
                }
                if (conf >= 0.14) {
                    fl_apply_doa(e, az);
                } else if (e->board_id == ECHO_MIC_BOARD_CANNOLI ||
                           e->board_id == ECHO_MIC_BOARD_CROWN) {
                    /* A fresh wake with no bearing must not inherit the previous talker. */
                    e->focus_x = e->focus_y = 0.0;
                    e->has_doa = false;
                }
                e->wake_hold = 1.0;
                e->freeze_hops = 520;
                fl_update_tar_weights(e);
            }
        }

        float peak_live = 0.0f;
        for (uint32_t s = 0; s < ECHO_MIC_WAKE_SLOTS; s++) {
            if ((slot_active_mask & (1u << s)) != 0u && e->slots[s].last_score > peak_live)
                peak_live = e->slots[s].last_score;
        }
        *live_score_out = peak_live;
    }

    /* 9. Smooth speech-gated output leveler */
    if (leveling) {
        bool idle_echo = (e->ref_rms_ema > 0.0015 && e->freeze_hops == 0 &&
                          !(e->wake_hold >= 0.25 && speech_active));
        fl_agc_step(&e->out_agc, target_raw, out_f32, FL_HOP, 256.0, idle_echo ? 10.0 : 0.0,
                    idle_echo ? 63.1 : 0.0);
    } else {
        for (int i = 0; i < FL_HOP; i++)
            out_f32[i] = (float)target_raw[i];
    }
    return fired;
}

void echo_mic_fl_process(const double *mics_320,
                         const double ref_320[ECHO_MIC_CLEAN_BLOCK], int ref_valid,
                         const echo_mic_fl_ctrl_t *ctrl, int16_t out_s16[ECHO_MIC_CLEAN_BLOCK],
                         echo_mic_fl_out_t *out_meta) {
    memset(out_meta, 0, sizeof(*out_meta));
    if (!g_fl.initialized) {
        memset(out_s16, 0, ECHO_MIC_CLEAN_BLOCK * sizeof(int16_t));
        return;
    }

    bool want_muted = ctrl->muted != 0;
    if (g_fl.was_muted && !want_muted)
        fl_reset_transient(&g_fl);
    g_fl.was_muted = want_muted;

    int eff_db = echo_mic_clamp_gain_db(ctrl->mic_gain_db);
    double mic_norm = pow(10.0, -(double)eff_db / 20.0);
    double inv_mic_norm = 1.0 / mic_norm;

    uint32_t slot_active_mask = 0u;
    double slot_th[ECHO_MIC_WAKE_SLOTS];
    uint32_t slot_mask = 0u;
    for (uint32_t s = 0; s < ECHO_MIC_WAKE_SLOTS; s++) {
        FLWakeSlot *sl = &g_fl.slots[s];
        bool slot_en = (ctrl->slot_disable_mask & (1u << s)) == 0u;
        bool has_m = fl_slot_has_model(sl);
        if (has_m)
            slot_mask |= ECHO_MIC_SLOT_LOADED_BIT(s);
        if (slot_en)
            slot_mask |= ECHO_MIC_SLOT_ENABLED_BIT(s);
        if (sl->model_err) {
            slot_mask |= ECHO_MIC_SLOT_ERR_BIT(s);
            out_meta->slot_err_gen[s] = sl->err_gen;
        }

        bool active = (ctrl->enable_wake != 0) && !want_muted && slot_en && has_m;
        if (!active && sl->was_active)
            fl_slot_reset_stream(sl);
        sl->was_active = active;
        if (active)
            slot_active_mask |= (1u << s);

        slot_th[s] = (double)echo_mic_clamp_threshold(ctrl->slot_threshold[s]);
    }

    if (slot_active_mask == 0u && g_fl.was_listening)
        fl_lk_reset_frontend(&g_fl);
    g_fl.was_listening = (slot_active_mask != 0u);

    bool any_wake = false, any_lbeam = false;
    uint32_t trig_slot = 0u;
    float trig_score = 0.0f, live_score = 0.0f;

    if (want_muted) {
        memset(out_s16, 0, ECHO_MIC_CLEAN_BLOCK * sizeof(int16_t));
    } else {
        double zero_ref[FL_HOP];
        memset(zero_ref, 0, sizeof(zero_ref));
        bool fl_pulse = (ctrl->force_lock != 0);

        const int M = g_fl.n_mics;
        for (int s = 0; s < 2; s++) {
            int off = s * FL_HOP;
            double m_hop[FL_HOP * MAX_MICS];
            for (int i = 0; i < FL_HOP * M; i++)
                m_hop[i] = mics_320[off * M + i] * mic_norm;
            const double *r_hop = ref_valid ? (ref_320 + off) : zero_ref;

            float f_hop[FL_HOP];
            bool lb = false;
            uint32_t wslot = 0u;
            float ts = 0.0f, ls = 0.0f;
            if (fl_step_160(&g_fl, m_hop, r_hop, ctrl->aec_adapt != 0, fl_pulse,
                            ctrl->leveling != 0, slot_active_mask, slot_th, f_hop, &lb, &wslot,
                            &ts, &ls)) {
                if (!any_wake || ts > trig_score) {
                    any_wake = true;
                    any_lbeam = lb;
                    trig_slot = wslot;
                    trig_score = ts;
                }
            }
            if (ls > live_score)
                live_score = ls;
            fl_pulse = false;

            for (int i = 0; i < FL_HOP; i++) {
                double v = (double)f_hop[i];
                if (ctrl->leveling == 0)
                    v *= inv_mic_norm;
                v = clamp_d(v * 32767.0, -32768.0, 32767.0);
                out_s16[off + i] = (int16_t)lrint(v);
            }
        }
    }

    if (!want_muted && ref_valid && g_fl.ref_rms_ema > 0.01) {
        g_fl.ref_hold_samples = FL_SR;
    } else if (g_fl.ref_hold_samples > 0) {
        g_fl.ref_hold_samples -= (int)ECHO_MIC_CLEAN_BLOCK;
        if (g_fl.ref_hold_samples < 0)
            g_fl.ref_hold_samples = 0;
    }

    uint32_t cf = 0;
    if (any_wake) {
        cf |= ECHO_MIC_CLN_FIRED;
        if (any_lbeam)
            cf |= ECHO_MIC_CLN_LOCKED_BEAM;
    }
    if (g_fl.wake_hold >= 0.25 || hypot(g_fl.focus_x, g_fl.focus_y) >= 0.55)
        cf |= ECHO_MIC_CLN_LOCKED;
    if (g_fl.ref_hold_samples > 0)
        cf |= ECHO_MIC_CLN_CANCELING;
    if (want_muted)
        cf |= ECHO_MIC_CLN_CUT;
    if (!want_muted && g_fl.has_doa && isfinite(g_fl.live_doa_deg))
        cf |= ECHO_MIC_CLN_HAS_DOA;

    float gain_db = 0.0f;
    if (!want_muted && ctrl->leveling != 0) {
        double ng = g_fl.out_agc.gain * mic_norm;
        gain_db = (float)(20.0 * log10(ng > 1e-6 ? ng : 1e-6));
    }

    out_meta->clean_flags = cf;
    out_meta->score = !want_muted ? (any_wake ? trig_score : live_score) : 0.0f;
    out_meta->doa_deg = (cf & ECHO_MIC_CLN_HAS_DOA) ? (float)g_fl.live_doa_deg : 0.0f;
    out_meta->gain_db = isfinite(gain_db) ? gain_db : 0.0f;
    out_meta->wake_slot = any_wake ? trig_slot : 0u;
    out_meta->slot_mask = slot_mask;
}
