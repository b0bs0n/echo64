/* Strictly Causal Online Multi-Channel RLS-WPE Dereverberation (Array-Agnostic, M >= 2).
 * Exact C11 translation of src/wpe.py (L=5, delay=3, lambda=0.992, eps_rel=1e-2). */
#ifndef ECHO_WPE_C
#define ECHO_WPE_C

#include "common.h"

#if (defined(__ARM_NEON) || defined(__ARM_NEON__)) && !defined(ECHO_USE_DOUBLE)
#include <arm_neon.h>
#define WPE_HAVE_NEON 1
#else
#define WPE_HAVE_NEON 0
#endif

/* Row stride for P[f] rounded up to multiple of 4 for clean 4-complex NEON loads/stores */
#define WPE_ROW_PAD(K) (((K) + 3) & ~3)

typedef struct {
    bool enabled;
    int taps;
    int delay;
    double forgetting;
    double eps_rel;
    double init_diag;
    double max_g_norm2;
} WPEConfig;

typedef struct {
    int F;
    int M;
    int K;          /* M * taps */
    int K_stride;   /* WPE_ROW_PAD(K) */
    int ring_len;   /* delay + taps + 2 */
    WPEConfig cfg;

    int ptr;
    int64_t count;  /* 64-bit: per-hop counter overflows int32 after ~397 days */
    c64 ring[MAX_WPE_HIST][STFT_F][MAX_MICS];
#if MAX_MICS <= 4
    c64 P_buf[STFT_F * MAX_WPE_DIM * ((MAX_WPE_DIM + 3) & ~3)];
#endif
    c64 *P;         /* [F * K * K_stride] contiguous rows for pure 4-wide NEON */
    c64 G[STFT_F][MAX_MICS][(MAX_WPE_DIM + 3) & ~3]; /* [f][m][k] contiguous in k for NEON dot */
    double pwr_ema[STFT_F];
} CausalMultiChannelWPE;

static WPEConfig wpe_default_config(void) {
    WPEConfig c;
    c.enabled = true;
    c.taps = MAX_WPE_TAPS < 5 ? MAX_WPE_TAPS : 5;
    c.delay = 3;
    c.forgetting = 0.992;
    c.eps_rel = 1e-2;
    c.init_diag = 0.5;
    c.max_g_norm2 = 2.0;
    return c;
}

static void wpe_reset(CausalMultiChannelWPE *w) {
    int K = w->K;
    int Ks = w->K_stride;
    memset(w->ring, 0, sizeof(w->ring));
    memset(w->G, 0, sizeof(w->G));
    if (w->P) memset(w->P, 0, (size_t)w->F * (size_t)K * (size_t)Ks * sizeof(c64));
    w->ptr = 0;
    w->count = 0;
    for (int f = 0; f < w->F; f++) {
        w->pwr_ema[f] = 1e-8;
        c64 *Pf = w->P + (size_t)f * (size_t)K * (size_t)Ks;
        for (int k = 0; k < K; k++) {
            Pf[k * Ks + k] = c64_make(w->cfg.init_diag, 0.0);
        }
    }
}

static void wpe_init(CausalMultiChannelWPE *w, int n_freqs, int n_mics, WPEConfig cfg) {
    memset(w, 0, sizeof(*w));
    w->F = n_freqs;
    w->M = n_mics;
    w->cfg = cfg;
    w->K = n_mics * cfg.taps;
    w->K_stride = WPE_ROW_PAD(w->K);
    w->ring_len = cfg.delay + cfg.taps + 2;
#if MAX_MICS <= 4
    w->P = w->P_buf;
#else
    w->P = (c64 *)calloc((size_t)n_freqs * (size_t)w->K * (size_t)w->K_stride, sizeof(c64));
#endif
    wpe_reset(w);
}

static void wpe_free(CausalMultiChannelWPE *w) {
#if MAX_MICS > 4
    if (w->P) free(w->P);
#endif
    w->P = NULL;
}

/* Process one STFT frame Y[F][MAX_MICS] -> Z[F][MAX_MICS]. */
static void wpe_process_frame(
    CausalMultiChannelWPE *w,
    const c64 Y[STFT_F][MAX_MICS],
    c64 Z[STFT_F][MAX_MICS],
    bool adapt
) {
    int F = w->F, M = w->M, K = w->K, Ks = w->K_stride, L = w->cfg.taps, D = w->cfg.delay;
    int cur = w->ptr;
    for (int f = 0; f < F; f++) {
        for (int m = 0; m < M; m++) {
            w->ring[cur][f][m] = Y[f][m];
        }
    }
    w->ptr = (cur + 1) % w->ring_len;
    w->count++;

    if (!w->cfg.enabled || w->count <= D + L) {
        for (int f = 0; f < F; f++) {
            for (int m = 0; m < M; m++) Z[f][m] = Y[f][m];
        }
        return;
    }

    int tap_idx[MAX_WPE_TAPS];
    for (int t = 0; t < L; t++) {
        int idx = (cur - D - t) % w->ring_len;
        if (idx < 0) idx += w->ring_len;
        tap_idx[t] = idx;
    }

    double alpha = w->cfg.forgetting;
    real_t r_inv_a_eff = (real_t)(1.0 / alpha);
    bool do_sym = (w->count % 32 == 0);
    size_t f_p_stride = (size_t)K * (size_t)Ks;

    for (int f = 0; f < F; f++) {
        c64 y_tilde[(MAX_WPE_DIM + 3) & ~3];
        for (int t = 0; t < L; t++) {
            const c64 *yt = w->ring[tap_idx[t]][f];
            for (int m = 0; m < M; m++) {
                y_tilde[t * M + m] = yt[m];
            }
        }
        for (int k = K; k < Ks; k++) { y_tilde[k].r = 0; y_tilde[k].i = 0; }

        /* Causal prediction using G(t-1): pred[m] = sum_k conj(G[f][m][k]) * y_tilde[k] */
        real_t inst_p_f = (real_t)0.0;
#if WPE_HAVE_NEON
        float32x4x2_t yt0, yt1, yt2, yt3;
        if (Ks == 16) {
            const float *yt = &y_tilde[0].r;
            yt0 = vld2q_f32(yt);
            yt1 = vld2q_f32(yt + 8);
            yt2 = vld2q_f32(yt + 16);
            yt3 = vld2q_f32(yt + 24);
            for (int m = 0; m < M; m++) {
                const float *gm = &w->G[f][m][0].r;
                float32x4x2_t g0 = vld2q_f32(gm);
                float32x4x2_t g1 = vld2q_f32(gm + 8);
                float32x4x2_t g2 = vld2q_f32(gm + 16);
                float32x4x2_t g3 = vld2q_f32(gm + 24);
                float32x4_t ar = vmlaq_f32(vmulq_f32(g0.val[0], yt0.val[0]), g0.val[1], yt0.val[1]);
                float32x4_t ai = vmlsq_f32(vmulq_f32(g0.val[0], yt0.val[1]), g0.val[1], yt0.val[0]);
                ar = vmlaq_f32(ar, g1.val[0], yt1.val[0]); ar = vmlaq_f32(ar, g1.val[1], yt1.val[1]);
                ai = vmlaq_f32(ai, g1.val[0], yt1.val[1]); ai = vmlsq_f32(ai, g1.val[1], yt1.val[0]);
                ar = vmlaq_f32(ar, g2.val[0], yt2.val[0]); ar = vmlaq_f32(ar, g2.val[1], yt2.val[1]);
                ai = vmlaq_f32(ai, g2.val[0], yt2.val[1]); ai = vmlsq_f32(ai, g2.val[1], yt2.val[0]);
                ar = vmlaq_f32(ar, g3.val[0], yt3.val[0]); ar = vmlaq_f32(ar, g3.val[1], yt3.val[1]);
                ai = vmlaq_f32(ai, g3.val[0], yt3.val[1]); ai = vmlsq_f32(ai, g3.val[1], yt3.val[0]);
                float32x2_t pr2 = vadd_f32(vget_low_f32(ar), vget_high_f32(ar));
                float32x2_t pi2 = vadd_f32(vget_low_f32(ai), vget_high_f32(ai));
                c64 zfm = { Y[f][m].r - (vget_lane_f32(pr2, 0) + vget_lane_f32(pr2, 1)),
                            Y[f][m].i - (vget_lane_f32(pi2, 0) + vget_lane_f32(pi2, 1)) };
                Z[f][m] = zfm;
                inst_p_f += zfm.r * zfm.r + zfm.i * zfm.i;
            }
        } else {
            for (int m = 0; m < M; m++) {
                const float *gm = &w->G[f][m][0].r;
                const float *yt = &y_tilde[0].r;
                float32x4_t acc_r = vdupq_n_f32(0.0f);
                float32x4_t acc_i = vdupq_n_f32(0.0f);
                for (int k = 0; k < Ks; k += 4) {
                    float32x4x2_t g = vld2q_f32(gm + 2 * k);
                    float32x4x2_t y = vld2q_f32(yt + 2 * k);
                    acc_r = vmlaq_f32(acc_r, g.val[0], y.val[0]);
                    acc_r = vmlaq_f32(acc_r, g.val[1], y.val[1]);
                    acc_i = vmlaq_f32(acc_i, g.val[0], y.val[1]);
                    acc_i = vmlsq_f32(acc_i, g.val[1], y.val[0]);
                }
                float32x2_t pr2 = vadd_f32(vget_low_f32(acc_r), vget_high_f32(acc_r));
                float32x2_t pi2 = vadd_f32(vget_low_f32(acc_i), vget_high_f32(acc_i));
                c64 zfm = { Y[f][m].r - (vget_lane_f32(pr2, 0) + vget_lane_f32(pr2, 1)),
                            Y[f][m].i - (vget_lane_f32(pi2, 0) + vget_lane_f32(pi2, 1)) };
                Z[f][m] = zfm;
                inst_p_f += zfm.r * zfm.r + zfm.i * zfm.i;
            }
        }
#else
        for (int m = 0; m < M; m++) {
            c64 pred = c64_make(0.0, 0.0);
            for (int k = 0; k < K; k++) {
                pred = c64_add(pred, c64_mul_conj_a(w->G[f][m][k], y_tilde[k]));
            }
            c64 zfm = c64_sub(Y[f][m], pred);
            Z[f][m] = zfm;
            inst_p_f += c64_abs2(zfm);
        }
#endif
        double inst_p = (double)inst_p_f / (double)M;

        if (!adapt) continue;

        w->pwr_ema[f] = 0.95 * w->pwr_ema[f] + 0.05 * inst_p;
        if (inst_p <= 1e-11) continue;

        double lam_floor = w->cfg.eps_rel * w->pwr_ema[f] + 1e-11;
        double lam = inst_p > lam_floor ? inst_p : lam_floor;

        /* Py = P[f] * y_tilde (y_tilde pinned in NEON registers across all K rows!) */
        c64 *Pf = w->P + (size_t)f * f_p_stride;
#if defined(__GNUC__) || defined(__clang__)
        if (f + 1 < F) __builtin_prefetch(w->P + (size_t)(f + 1) * f_p_stride, 0, 0);
#endif
        c64 Py[(MAX_WPE_DIM + 3) & ~3];
        real_t yPy = (real_t)0.0;
#if WPE_HAVE_NEON
        if (Ks == 16) {
            for (int k = 0; k < K; k++) {
                const float *pk = &(Pf + k * 16)[0].r;
                float32x4x2_t p0 = vld2q_f32(pk);
                float32x4x2_t p1 = vld2q_f32(pk + 8);
                float32x4x2_t p2 = vld2q_f32(pk + 16);
                float32x4x2_t p3 = vld2q_f32(pk + 24);
                float32x4_t ar = vmlsq_f32(vmulq_f32(p0.val[0], yt0.val[0]), p0.val[1], yt0.val[1]);
                float32x4_t ai = vmlaq_f32(vmulq_f32(p0.val[0], yt0.val[1]), p0.val[1], yt0.val[0]);
                ar = vmlaq_f32(ar, p1.val[0], yt1.val[0]); ar = vmlsq_f32(ar, p1.val[1], yt1.val[1]);
                ai = vmlaq_f32(ai, p1.val[0], yt1.val[1]); ai = vmlaq_f32(ai, p1.val[1], yt1.val[0]);
                ar = vmlaq_f32(ar, p2.val[0], yt2.val[0]); ar = vmlsq_f32(ar, p2.val[1], yt2.val[1]);
                ai = vmlaq_f32(ai, p2.val[0], yt2.val[1]); ai = vmlaq_f32(ai, p2.val[1], yt2.val[0]);
                ar = vmlaq_f32(ar, p3.val[0], yt3.val[0]); ar = vmlsq_f32(ar, p3.val[1], yt3.val[1]);
                ai = vmlaq_f32(ai, p3.val[0], yt3.val[1]); ai = vmlaq_f32(ai, p3.val[1], yt3.val[0]);
                float32x2_t sr2 = vadd_f32(vget_low_f32(ar), vget_high_f32(ar));
                float32x2_t si2 = vadd_f32(vget_low_f32(ai), vget_high_f32(ai));
                float sr = vget_lane_f32(sr2, 0) + vget_lane_f32(sr2, 1);
                float si = vget_lane_f32(si2, 0) + vget_lane_f32(si2, 1);
                Py[k].r = sr;
                Py[k].i = si;
                yPy += y_tilde[k].r * sr + y_tilde[k].i * si;
            }
        } else {
            const float *yt = &y_tilde[0].r;
            for (int k = 0; k < K; k++) {
                const float *pk = &(Pf + k * Ks)[0].r;
                float32x4_t acc_r = vdupq_n_f32(0.0f);
                float32x4_t acc_i = vdupq_n_f32(0.0f);
                for (int l = 0; l < Ks; l += 4) {
                    float32x4x2_t p = vld2q_f32(pk + 2 * l);
                    float32x4x2_t y = vld2q_f32(yt + 2 * l);
                    acc_r = vmlaq_f32(acc_r, p.val[0], y.val[0]);
                    acc_r = vmlsq_f32(acc_r, p.val[1], y.val[1]);
                    acc_i = vmlaq_f32(acc_i, p.val[0], y.val[1]);
                    acc_i = vmlaq_f32(acc_i, p.val[1], y.val[0]);
                }
                float32x2_t sr2 = vadd_f32(vget_low_f32(acc_r), vget_high_f32(acc_r));
                float32x2_t si2 = vadd_f32(vget_low_f32(acc_i), vget_high_f32(acc_i));
                float sr = vget_lane_f32(sr2, 0) + vget_lane_f32(sr2, 1);
                float si = vget_lane_f32(si2, 0) + vget_lane_f32(si2, 1);
                Py[k].r = sr;
                Py[k].i = si;
                yPy += y_tilde[k].r * sr + y_tilde[k].i * si;
            }
        }
#else
        for (int k = 0; k < K; k++) {
            real_t sr = (real_t)0.0, si = (real_t)0.0;
            const c64 *Pk = Pf + k * Ks;
            for (int l = 0; l < K; l++) {
                sr += Pk[l].r * y_tilde[l].r - Pk[l].i * y_tilde[l].i;
                si += Pk[l].r * y_tilde[l].i + Pk[l].i * y_tilde[l].r;
            }
            Py[k].r = sr;
            Py[k].i = si;
            yPy += y_tilde[k].r * sr + y_tilde[k].i * si;
        }
#endif
        for (int k = K; k < Ks; k++) { Py[k].r = 0; Py[k].i = 0; }

        real_t denom = (real_t)(alpha * lam) + yPy + (real_t)1e-15;
        real_t inv_denom = (real_t)1.0 / denom;

        c64 kg[(MAX_WPE_DIM + 3) & ~3];
        for (int k = 0; k < K; k++) {
            kg[k].r = Py[k].r * inv_denom;
            kg[k].i = Py[k].i * inv_denom;
        }
        for (int k = K; k < Ks; k++) { kg[k].r = 0; kg[k].i = 0; }

        /* G[f][m][k] += kg[k] * conj(Z[f][m]) */
#if WPE_HAVE_NEON
        if (Ks == 16) {
            const float *kgp = &kg[0].r;
            float32x4x2_t kv0 = vld2q_f32(kgp);
            float32x4x2_t kv1 = vld2q_f32(kgp + 8);
            float32x4x2_t kv2 = vld2q_f32(kgp + 16);
            float32x4x2_t kv3 = vld2q_f32(kgp + 24);
            for (int m = 0; m < M; m++) {
                float32x4_t vzr = vdupq_n_f32(Z[f][m].r);
                float32x4_t vzi = vdupq_n_f32(Z[f][m].i);
                float *gm = &w->G[f][m][0].r;
                float32x4x2_t g0 = vld2q_f32(gm),      g1 = vld2q_f32(gm + 8);
                float32x4x2_t g2 = vld2q_f32(gm + 16), g3 = vld2q_f32(gm + 24);
                g0.val[0] = vmlaq_f32(vmlaq_f32(g0.val[0], kv0.val[0], vzr), kv0.val[1], vzi);
                g0.val[1] = vmlsq_f32(vmlaq_f32(g0.val[1], kv0.val[1], vzr), kv0.val[0], vzi);
                g1.val[0] = vmlaq_f32(vmlaq_f32(g1.val[0], kv1.val[0], vzr), kv1.val[1], vzi);
                g1.val[1] = vmlsq_f32(vmlaq_f32(g1.val[1], kv1.val[1], vzr), kv1.val[0], vzi);
                g2.val[0] = vmlaq_f32(vmlaq_f32(g2.val[0], kv2.val[0], vzr), kv2.val[1], vzi);
                g2.val[1] = vmlsq_f32(vmlaq_f32(g2.val[1], kv2.val[1], vzr), kv2.val[0], vzi);
                g3.val[0] = vmlaq_f32(vmlaq_f32(g3.val[0], kv3.val[0], vzr), kv3.val[1], vzi);
                g3.val[1] = vmlsq_f32(vmlaq_f32(g3.val[1], kv3.val[1], vzr), kv3.val[0], vzi);
                vst2q_f32(gm, g0); vst2q_f32(gm + 8, g1);
                vst2q_f32(gm + 16, g2); vst2q_f32(gm + 24, g3);
            }
        } else {
            for (int m = 0; m < M; m++) {
                float32x4_t vzr = vdupq_n_f32(Z[f][m].r);
                float32x4_t vzi = vdupq_n_f32(Z[f][m].i);
                float *gm = &w->G[f][m][0].r;
                const float *kgp = &kg[0].r;
                for (int k = 0; k < Ks; k += 4) {
                    float32x4x2_t g = vld2q_f32(gm + 2 * k);
                    float32x4x2_t kv = vld2q_f32(kgp + 2 * k);
                    g.val[0] = vmlaq_f32(g.val[0], kv.val[0], vzr);
                    g.val[0] = vmlaq_f32(g.val[0], kv.val[1], vzi);
                    g.val[1] = vmlaq_f32(g.val[1], kv.val[1], vzr);
                    g.val[1] = vmlsq_f32(g.val[1], kv.val[0], vzi);
                    vst2q_f32(gm + 2 * k, g);
                }
            }
        }
#else
        for (int m = 0; m < M; m++) {
            real_t zr = Z[f][m].r, zi = Z[f][m].i;
            for (int k = 0; k < K; k++) {
                w->G[f][m][k].r += kg[k].r * zr + kg[k].i * zi;
                w->G[f][m][k].i += kg[k].i * zr - kg[k].r * zi;
            }
        }
#endif

        /* P[f] = (P[f] - kg * Py^H) / alpha (Py pinned in NEON registers across all K rows!) */
#if WPE_HAVE_NEON
        float32x4_t via = vdupq_n_f32(r_inv_a_eff);
        const float *pyp = &Py[0].r;
        if (Ks == 16) {
            float32x4x2_t py0 = vld2q_f32(pyp);
            float32x4x2_t py1 = vld2q_f32(pyp + 8);
            float32x4x2_t py2 = vld2q_f32(pyp + 16);
            float32x4x2_t py3 = vld2q_f32(pyp + 24);
            for (int k = 0; k < K; k++) {
                float32x4_t vkr = vdupq_n_f32(kg[k].r);
                float32x4_t vki = vdupq_n_f32(kg[k].i);
                float *pkf = &(Pf + k * 16)[0].r;
                {
                    float32x4x2_t p = vld2q_f32(pkf);
                    float32x4_t pr = vmlaq_f32(vmulq_f32(vkr, py0.val[0]), vki, py0.val[1]);
                    float32x4_t pi = vmlsq_f32(vmulq_f32(vki, py0.val[0]), vkr, py0.val[1]);
                    p.val[0] = vmulq_f32(vsubq_f32(p.val[0], pr), via);
                    p.val[1] = vmulq_f32(vsubq_f32(p.val[1], pi), via);
                    vst2q_f32(pkf, p);
                }
                {
                    float32x4x2_t p = vld2q_f32(pkf + 8);
                    float32x4_t pr = vmlaq_f32(vmulq_f32(vkr, py1.val[0]), vki, py1.val[1]);
                    float32x4_t pi = vmlsq_f32(vmulq_f32(vki, py1.val[0]), vkr, py1.val[1]);
                    p.val[0] = vmulq_f32(vsubq_f32(p.val[0], pr), via);
                    p.val[1] = vmulq_f32(vsubq_f32(p.val[1], pi), via);
                    vst2q_f32(pkf + 8, p);
                }
                {
                    float32x4x2_t p = vld2q_f32(pkf + 16);
                    float32x4_t pr = vmlaq_f32(vmulq_f32(vkr, py2.val[0]), vki, py2.val[1]);
                    float32x4_t pi = vmlsq_f32(vmulq_f32(vki, py2.val[0]), vkr, py2.val[1]);
                    p.val[0] = vmulq_f32(vsubq_f32(p.val[0], pr), via);
                    p.val[1] = vmulq_f32(vsubq_f32(p.val[1], pi), via);
                    vst2q_f32(pkf + 16, p);
                }
                {
                    float32x4x2_t p = vld2q_f32(pkf + 24);
                    float32x4_t pr = vmlaq_f32(vmulq_f32(vkr, py3.val[0]), vki, py3.val[1]);
                    float32x4_t pi = vmlsq_f32(vmulq_f32(vki, py3.val[0]), vkr, py3.val[1]);
                    p.val[0] = vmulq_f32(vsubq_f32(p.val[0], pr), via);
                    p.val[1] = vmulq_f32(vsubq_f32(p.val[1], pi), via);
                    vst2q_f32(pkf + 24, p);
                }
            }
        } else {
            for (int k = 0; k < K; k++) {
                float32x4_t vkr = vdupq_n_f32(kg[k].r);
                float32x4_t vki = vdupq_n_f32(kg[k].i);
                float *pkf = &(Pf + k * Ks)[0].r;
                for (int l = 0; l < Ks; l += 4) {
                    float32x4x2_t p = vld2q_f32(pkf + 2 * l);
                    float32x4x2_t py = vld2q_f32(pyp + 2 * l);
                    float32x4_t pr = vmlaq_f32(vmulq_f32(vkr, py.val[0]), vki, py.val[1]);
                    float32x4_t pi = vmlsq_f32(vmulq_f32(vki, py.val[0]), vkr, py.val[1]);
                    p.val[0] = vmulq_f32(vsubq_f32(p.val[0], pr), via);
                    p.val[1] = vmulq_f32(vsubq_f32(p.val[1], pi), via);
                    vst2q_f32(pkf + 2 * l, p);
                }
            }
        }
#else
        for (int k = 0; k < K; k++) {
            real_t kr = kg[k].r, ki = kg[k].i;
            c64 *Pk = Pf + k * Ks;
            for (int l = 0; l < K; l++) {
                real_t pr = kr * Py[l].r + ki * Py[l].i;
                real_t pi = ki * Py[l].r - kr * Py[l].i;
                Pk[l].r = (Pk[l].r - pr) * r_inv_a_eff;
                Pk[l].i = (Pk[l].i - pi) * r_inv_a_eff;
            }
        }
#endif

        if (do_sym) {
            for (int k = 0; k < K; k++) {
                Pf[k * Ks + k].i = (real_t)0.0;
                for (int l = k + 1; l < K; l++) {
                    c64 avg = c64_scale(c64_add(Pf[k * Ks + l], c64_conj(Pf[l * Ks + k])), 0.5);
                    Pf[k * Ks + l] = avg;
                    Pf[l * Ks + k] = c64_conj(avg);
                }
            }
            for (int m = 0; m < M; m++) {
                double n2 = 0.0;
                for (int k = 0; k < K; k++) n2 += c64_abs2(w->G[f][m][k]);
                if (n2 > w->cfg.max_g_norm2) {
                    double sc = sqrt(w->cfg.max_g_norm2 / (n2 + 1e-12));
                    for (int k = 0; k < K; k++) w->G[f][m][k] = c64_scale(w->G[f][m][k], sc);
                }
            }
        }
    }
}

#endif /* ECHO_WPE_C */
