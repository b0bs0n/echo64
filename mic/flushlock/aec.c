/* Multi-channel State-Space Kalman PBFDAF + Orthogonalized Hammerstein NL-AEC + Two-Path Shadow/Main.
 * Exact C11 translation of src/aec.py (B=128, P=32, P_nl=4, nl_ref_thresh_db=-55.0). */
#ifndef ECHO_AEC_C
#define ECHO_AEC_C

#include "common.h"
#include "fft.c"

#if (defined(__ARM_NEON) || defined(__ARM_NEON__)) && !defined(ECHO_USE_DOUBLE) && !defined(AEC_FORCE_SCALAR)
#include <arm_neon.h>
#define AEC_HAVE_NEON 1
#else
#define AEC_HAVE_NEON 0
#endif

typedef struct {
    bool use_nonlinear;
    double nl_ref_thresh_db;
    double state_transition;
    double process_noise_min;
    double near_end_smooth;
    bool use_shadow_filter;
    double ref_active_thresh;
} AECConfig;

typedef struct {
    int num_mics;
    int P_nl;
    int P_tot;
    AECConfig cfg;
    RealFFTPlan fft;

    double ref_prev[AEC_B];
    double even_prev[AEC_B];
    double odd_prev[AEC_B];
    double ref_pwr_ema;
    double even_mean_ema;
    double odd_proj_num;
    double odd_proj_den;

    /* Input partition buffers: X_all[P_tot][AEC_K] laid out as lin[0..31], even[32..35], odd[36..39] */
    c64 X_all[AEC_P_TOT][AEC_K];

    /* Weights & Kalman covariances: [MAX_MICS][AEC_P_TOT][AEC_K] */
    c64 H_shadow[MAX_MICS][AEC_P_TOT][AEC_K];
    c64 H_main[MAX_MICS][AEC_P_TOT][AEC_K];
    real_t P_cov[MAX_MICS][AEC_P_TOT][AEC_K];

    real_t psi_s[MAX_MICS][AEC_K];
    double e_main_pwr[MAX_MICS];
    double e_shad_pwr[MAX_MICS];
    double y_pwr[MAX_MICS];
    bool use_shad_state;
    int64_t block_count;
    int silent_blocks;
    bool freeze_adapt;
} MultiChannelKalmanAEC;

static AECConfig aec_default_config(void) {
    AECConfig c;
    c.use_nonlinear = true;
    c.nl_ref_thresh_db = -55.0;
    c.state_transition = 0.9998;
    c.process_noise_min = 1e-9;
    c.near_end_smooth = 0.70;
    c.use_shadow_filter = true;
    c.ref_active_thresh = 1e-6;
    return c;
}

static void aec_reset(MultiChannelKalmanAEC *a) {
    memset(a->ref_prev, 0, sizeof(a->ref_prev));
    memset(a->even_prev, 0, sizeof(a->even_prev));
    memset(a->odd_prev, 0, sizeof(a->odd_prev));
    a->ref_pwr_ema = 1e-6;
    a->even_mean_ema = 0.0;
    a->odd_proj_num = 1e-6;
    a->odd_proj_den = 1e-6;

    memset(a->X_all, 0, sizeof(a->X_all));
    memset(a->H_shadow, 0, sizeof(a->H_shadow));
    memset(a->H_main, 0, sizeof(a->H_main));

    double p_init[AEC_P_TOT];
    for (int p = 0; p < AEC_P_LIN; p++) {
        p_init[p] = 0.5 * pow(0.85, (double)p);
    }
    for (int p = 0; p < a->P_nl; p++) {
        double v = 0.05 * pow(0.6, (double)p);
        p_init[AEC_P_LIN + p] = v;
        p_init[AEC_P_LIN + a->P_nl + p] = v;
    }
    for (int m = 0; m < a->num_mics; m++) {
        for (int p = 0; p < a->P_tot; p++) {
            for (int k = 0; k < AEC_K; k++) {
                a->P_cov[m][p][k] = p_init[p];
            }
        }
        for (int k = 0; k < AEC_K; k++) a->psi_s[m][k] = 1e-8;
        a->e_main_pwr[m] = 1e-10;
        a->e_shad_pwr[m] = 1e-10;
        a->y_pwr[m] = 1e-10;
    }
    a->use_shad_state = false;
    a->block_count = 0;
    a->silent_blocks = AEC_P_LIN + 3;
    a->freeze_adapt = false;
}

static void aec_init(MultiChannelKalmanAEC *a, int num_mics, AECConfig cfg) {
    memset(a, 0, sizeof(*a));
    a->num_mics = num_mics;
    a->cfg = cfg;
    a->P_nl = cfg.use_nonlinear ? AEC_P_NL : 0;
    a->P_tot = AEC_P_LIN + 2 * a->P_nl;
    rfft_init(&a->fft, AEC_N);
    aec_reset(a);
}

static void aec_make_nl_signals(MultiChannelKalmanAEC *a, const double *r, double *even_sig, double *odd_sig) {
    double blk_pwr = 0.0;
    for (int i = 0; i < AEC_B; i++) blk_pwr += r[i] * r[i];
    blk_pwr /= (double)AEC_B;
    a->ref_pwr_ema = 0.95 * a->ref_pwr_ema + 0.05 * blk_pwr;
    double scale = sqrt(a->ref_pwr_ema + 1e-12);

    double rn[AEC_B], raw_even[AEC_B], raw_odd[AEC_B];
    double mean_even = 0.0, mean_odd_rn = 0.0, mean_rn2 = 0.0;
    for (int i = 0; i < AEC_B; i++) {
        rn[i] = clamp_d(r[i] / scale, -5.0, 5.0);
        raw_even[i] = rn[i] * rn[i];
        raw_odd[i] = fabs(rn[i]) * rn[i];
        mean_even += raw_even[i];
        mean_odd_rn += raw_odd[i] * rn[i];
        mean_rn2 += rn[i] * rn[i];
    }
    mean_even /= (double)AEC_B;
    mean_odd_rn /= (double)AEC_B;
    mean_rn2 /= (double)AEC_B;

    a->even_mean_ema = 0.95 * a->even_mean_ema + 0.05 * mean_even;
    a->odd_proj_num = 0.98 * a->odd_proj_num + 0.02 * mean_odd_rn;
    a->odd_proj_den = 0.98 * a->odd_proj_den + 0.02 * mean_rn2;
    double beta = a->odd_proj_num / (a->odd_proj_den + 1e-8);

    for (int i = 0; i < AEC_B; i++) {
        even_sig[i] = (raw_even[i] - a->even_mean_ema) * scale;
        odd_sig[i] = (raw_odd[i] - beta * rn[i]) * scale;
    }
}

/* Process one 128-sample block: mics_blk[B * M], ref_blk[B] -> err_out[B * M], echo_out[B * M]. */
static void aec_process_block(
    MultiChannelKalmanAEC *a,
    const double *mics_blk,
    const double *ref_blk,
    double *err_out,
    double *echo_out
) {
    int M = a->num_mics;
    int P_tot = a->P_tot;

    double ref_rms2 = 0.0, prev_rms2 = 0.0;
    for (int i = 0; i < AEC_B; i++) {
        ref_rms2 += ref_blk[i] * ref_blk[i];
        prev_rms2 += a->ref_prev[i] * a->ref_prev[i];
    }
    double ref_rms = sqrt(ref_rms2 / (double)AEC_B);
    double prev_rms = sqrt(prev_rms2 / (double)AEC_B);

    /* Fast idle pass-through once the entire 32-block linear tail has drained silent:
     * skips 3 FFTs, 32 KB partition shifts, and NL-AEC while keeping converged H_main/H_shadow intact. */
    if (ref_rms < a->cfg.ref_active_thresh) {
        if (a->silent_blocks <= AEC_P_LIN + 3) a->silent_blocks++;
        if (a->silent_blocks > AEC_P_LIN + 2) {
            memcpy(err_out, mics_blk, (size_t)(AEC_B * M) * sizeof(double));
            memset(echo_out, 0, (size_t)(AEC_B * M) * sizeof(double));
            return;
        }
    } else {
        if (a->silent_blocks > AEC_P_LIN + 2) {
            memset(a->X_all, 0, sizeof(a->X_all));
            memset(a->ref_prev, 0, sizeof(a->ref_prev));
            memset(a->even_prev, 0, sizeof(a->even_prev));
            memset(a->odd_prev, 0, sizeof(a->odd_prev));
            prev_rms = 0.0;
        }
        a->silent_blocks = 0;
    }

    /* Shift linear reference partition buffer */
    real_t r_cat[AEC_N];
    for (int i = 0; i < AEC_B; i++) {
        r_cat[i] = (real_t)a->ref_prev[i];
        r_cat[AEC_B + i] = (real_t)ref_blk[i];
    }
    memcpy(a->ref_prev, ref_blk, AEC_B * sizeof(double));

    for (int p = AEC_P_LIN - 1; p >= 1; p--) {
        memcpy(a->X_all[p], a->X_all[p - 1], AEC_K * sizeof(c64));
    }
    rfft_forward(&a->fft, r_cat, a->X_all[0]);

    if (a->P_nl > 0) {
        double even_blk[AEC_B], odd_blk[AEC_B];
        aec_make_nl_signals(a, ref_blk, even_blk, odd_blk);
        real_t e_cat[AEC_N], o_cat[AEC_N];
        for (int i = 0; i < AEC_B; i++) {
            e_cat[i] = (real_t)a->even_prev[i];
            e_cat[AEC_B + i] = (real_t)even_blk[i];
            o_cat[i] = (real_t)a->odd_prev[i];
            o_cat[AEC_B + i] = (real_t)odd_blk[i];
        }
        memcpy(a->even_prev, even_blk, AEC_B * sizeof(double));
        memcpy(a->odd_prev, odd_blk, AEC_B * sizeof(double));

        int base_e = AEC_P_LIN;
        int base_o = AEC_P_LIN + a->P_nl;
        for (int p = a->P_nl - 1; p >= 1; p--) {
            memcpy(a->X_all[base_e + p], a->X_all[base_e + p - 1], AEC_K * sizeof(c64));
            memcpy(a->X_all[base_o + p], a->X_all[base_o + p - 1], AEC_K * sizeof(c64));
        }
        rfft_forward(&a->fft, e_cat, a->X_all[base_e]);
        rfft_forward(&a->fft, o_cat, a->X_all[base_o]);
    }

    /* Exact pass-through when reference history is silent */
    if (ref_rms < a->cfg.ref_active_thresh && prev_rms < a->cfg.ref_active_thresh) {
        double x_total_pwr = 0.0;
        for (int p = 0; p < AEC_P_LIN; p++) {
            for (int k = 0; k < AEC_K; k++) {
                x_total_pwr += (double)c64_abs2(a->X_all[p][k]);
            }
        }
        x_total_pwr /= (double)(AEC_P_LIN * AEC_K);
        if (x_total_pwr < 1e-12) {
            memcpy(err_out, mics_blk, (size_t)(AEC_B * M) * sizeof(double));
            memset(echo_out, 0, (size_t)(AEC_B * M) * sizeof(double));
            return;
        }
    }

    bool frozen = a->freeze_adapt;
    if (!frozen) a->block_count++;
    real_t A = (real_t)a->cfg.state_transition;
    real_t A2 = A * A;
    real_t one_m_A2 = (real_t)1.0 - A2;
    real_t q_min = (real_t)a->cfg.process_noise_min;
    double ref_db = 10.0 * log10(a->ref_pwr_ema + 1e-15);
    bool nl_active = (a->P_nl > 0) && (ref_db > a->cfg.nl_ref_thresh_db);
    real_t alpha_s = (real_t)a->cfg.near_end_smooth;
    real_t one_m_as = (real_t)1.0 - alpha_s;

    real_t X_abs2[AEC_P_TOT][AEC_K];
    if (!frozen) {
        for (int p = 0; p < P_tot; p++) {
            const c64 *Xp = a->X_all[p];
            real_t *Xa = X_abs2[p];
            int k = 0;
#if AEC_HAVE_NEON
            const float *xpf = &Xp[0].r;
            for (; k + 4 <= AEC_K; k += 4) {
                float32x4x2_t xp = vld2q_f32(xpf + 2 * k);
                vst1q_f32(Xa + k, vmlaq_f32(vmulq_f32(xp.val[0], xp.val[0]), xp.val[1], xp.val[1]));
            }
#endif
            for (; k < AEC_K; k++) {
                Xa[k] = Xp[k].r * Xp[k].r + Xp[k].i * Xp[k].i;
            }
        }
    }

#if AEC_HAVE_NEON
    float32x4_t vA2 = vdupq_n_f32(A2);
    float32x4_t v1mA2 = vdupq_n_f32(one_m_A2);
    float32x4_t vq_min = vdupq_n_f32(q_min);
    float32x4_t vA = vdupq_n_f32(A);
    float32x4_t v1 = vdupq_n_f32(1.0f);
    float32x4_t v05 = vdupq_n_f32(0.5f);
    float32x4_t v01 = vdupq_n_f32(0.1f);
    float32x4_t v1e7 = vdupq_n_f32(1e-7f);
    float32x4_t v1e3 = vdupq_n_f32(1e-3f);
#endif

    double e_shad_all[MAX_MICS][AEC_B];
    double e_main_all[MAX_MICS][AEC_B];
    double d_shad_all[MAX_MICS][AEC_B];
    double d_main_all[MAX_MICS][AEC_B];
    double tot_em_blk = 0.0, tot_es_blk = 0.0;

    for (int m = 0; m < M; m++) {
        /* 1. Shadow & Main echo predictions (fused p-outer, k-inner so X_all[p] is loaded once!) */
        c64 D_shad[AEC_K], D_main[AEC_K];
        memset(D_shad, 0, sizeof(D_shad));
        real_t d_shad_full[AEC_N], d_main_full[AEC_N];
        const real_t *d_shad = d_shad_full + AEC_B;
        const real_t *d_main = d_shad;

        if (a->cfg.use_shadow_filter) {
            memset(D_main, 0, sizeof(D_main));
            for (int p = 0; p < P_tot; p++) {
                const c64 *Hs = a->H_shadow[m][p];
                const c64 *Hm = a->H_main[m][p];
                const c64 *Xp = a->X_all[p];
                int k = 0;
#if AEC_HAVE_NEON
                const float *hsf = &Hs[0].r;
                const float *hmf = &Hm[0].r;
                const float *xpf = &Xp[0].r;
                float *dsf = &D_shad[0].r;
                float *dmf = &D_main[0].r;
                for (; k + 4 <= AEC_K; k += 4) {
                    float32x4x2_t xp = vld2q_f32(xpf + 2 * k);
                    float32x4x2_t hs = vld2q_f32(hsf + 2 * k);
                    float32x4x2_t ds = vld2q_f32(dsf + 2 * k);
                    ds.val[0] = vmlsq_f32(vmlaq_f32(ds.val[0], hs.val[0], xp.val[0]), hs.val[1], xp.val[1]);
                    ds.val[1] = vmlaq_f32(vmlaq_f32(ds.val[1], hs.val[0], xp.val[1]), hs.val[1], xp.val[0]);
                    vst2q_f32(dsf + 2 * k, ds);

                    float32x4x2_t hm = vld2q_f32(hmf + 2 * k);
                    float32x4x2_t dm = vld2q_f32(dmf + 2 * k);
                    dm.val[0] = vmlsq_f32(vmlaq_f32(dm.val[0], hm.val[0], xp.val[0]), hm.val[1], xp.val[1]);
                    dm.val[1] = vmlaq_f32(vmlaq_f32(dm.val[1], hm.val[0], xp.val[1]), hm.val[1], xp.val[0]);
                    vst2q_f32(dmf + 2 * k, dm);
                }
#endif
                for (; k < AEC_K; k++) {
                    real_t xr = Xp[k].r, xi = Xp[k].i;
                    D_shad[k].r += Hs[k].r * xr - Hs[k].i * xi;
                    D_shad[k].i += Hs[k].r * xi + Hs[k].i * xr;
                    D_main[k].r += Hm[k].r * xr - Hm[k].i * xi;
                    D_main[k].i += Hm[k].r * xi + Hm[k].i * xr;
                }
            }
            rfft_inverse(&a->fft, D_shad, d_shad_full);
            rfft_inverse(&a->fft, D_main, d_main_full);
            d_main = d_main_full + AEC_B;
        } else {
            for (int p = 0; p < P_tot; p++) {
                const c64 *Hs = a->H_shadow[m][p];
                const c64 *Xp = a->X_all[p];
                int k = 0;
#if AEC_HAVE_NEON
                const float *hsf = &Hs[0].r;
                const float *xpf = &Xp[0].r;
                float *dsf = &D_shad[0].r;
                for (; k + 4 <= AEC_K; k += 4) {
                    float32x4x2_t xp = vld2q_f32(xpf + 2 * k);
                    float32x4x2_t hs = vld2q_f32(hsf + 2 * k);
                    float32x4x2_t ds = vld2q_f32(dsf + 2 * k);
                    ds.val[0] = vmlsq_f32(vmlaq_f32(ds.val[0], hs.val[0], xp.val[0]), hs.val[1], xp.val[1]);
                    ds.val[1] = vmlaq_f32(vmlaq_f32(ds.val[1], hs.val[0], xp.val[1]), hs.val[1], xp.val[0]);
                    vst2q_f32(dsf + 2 * k, ds);
                }
#endif
                for (; k < AEC_K; k++) {
                    D_shad[k].r += Hs[k].r * Xp[k].r - Hs[k].i * Xp[k].i;
                    D_shad[k].i += Hs[k].r * Xp[k].i + Hs[k].i * Xp[k].r;
                }
            }
            rfft_inverse(&a->fft, D_shad, d_shad_full);
        }

        double *e_shad = e_shad_all[m];
        double *e_main = e_main_all[m];
        real_t e_pad[AEC_N];
        memset(e_pad, 0, AEC_B * sizeof(real_t));
        double em_blk = 0.0, es_blk = 0.0, y_blk = 0.0;
        for (int i = 0; i < AEC_B; i++) {
            double ym = mics_blk[i * M + m];
            d_shad_all[m][i] = (double)d_shad[i];
            d_main_all[m][i] = (double)d_main[i];
            e_shad[i] = ym - d_shad_all[m][i];
            e_main[i] = ym - d_main_all[m][i];
            e_pad[AEC_B + i] = (real_t)e_shad[i];
            es_blk += e_shad[i] * e_shad[i];
            em_blk += e_main[i] * e_main[i];
            y_blk += ym * ym;
        }
        es_blk /= (double)AEC_B;
        em_blk /= (double)AEC_B;
        y_blk /= (double)AEC_B;
        tot_em_blk += em_blk;
        tot_es_blk += es_blk;

        if (frozen) {
            continue;
        }

        c64 E_shad[AEC_K];
        rfft_forward(&a->fft, e_pad, E_shad);

        /* 4-7. Kalman gain, weight update (round-robin gradient constraint), posterior cov */
        real_t P_pred[AEC_P_TOT][AEC_K];
        real_t uncert[AEC_K];
        memset(uncert, 0, sizeof(uncert));
        for (int p = 0; p < P_tot; p++) {
            if (p >= AEC_P_LIN && !nl_active) {
                memset(P_pred[p], 0, AEC_K * sizeof(real_t));
                continue;
            }
            const c64 *Hp = a->H_shadow[m][p];
            const real_t *Pc = a->P_cov[m][p];
            const real_t *Xa = X_abs2[p];
            real_t *Pp = P_pred[p];
            int k = 0;
#if AEC_HAVE_NEON
            const float *hpf = &Hp[0].r;
            for (; k + 4 <= AEC_K; k += 4) {
                float32x4x2_t h = vld2q_f32(hpf + 2 * k);
                float32x4_t h2 = vmlaq_f32(vmulq_f32(h.val[0], h.val[0]), h.val[1], h.val[1]);
                float32x4_t pc = vld1q_f32(Pc + k);
                float32x4_t pp = vmlaq_f32(vmlaq_f32(vq_min, vA2, pc), v1mA2, h2);
                vst1q_f32(Pp + k, pp);
                float32x4_t xa = vld1q_f32(Xa + k);
                float32x4_t uc = vld1q_f32(uncert + k);
                vst1q_f32(uncert + k, vmlaq_f32(uc, pp, xa));
            }
#endif
            for (; k < AEC_K; k++) {
                real_t h2 = Hp[k].r * Hp[k].r + Hp[k].i * Hp[k].i;
                real_t pp = A2 * Pc[k] + one_m_A2 * h2 + q_min;
                Pp[k] = pp;
                uncert[k] += pp * Xa[k];
            }
        }

        real_t inv_S_inn[AEC_K];
        for (int k = 0; k < AEC_K; k++) {
            real_t e2 = E_shad[k].r * E_shad[k].r + E_shad[k].i * E_shad[k].i;
            if (a->block_count == 1) {
                a->psi_s[m][k] = (real_t)0.5 * e2 + (real_t)1e-10;
            } else {
                a->psi_s[m][k] = alpha_s * a->psi_s[m][k] + one_m_as * e2;
            }
            real_t psi_eff = a->psi_s[m][k] > (real_t)1e-12 ? a->psi_s[m][k] : (real_t)1e-12;
            inv_S_inn[k] = (real_t)1.0 / (uncert[k] + (real_t)2.0 * psi_eff + (real_t)1e-12);
        }

        for (int p = 0; p < P_tot; p++) {
            c64 *Hp = a->H_shadow[m][p];
            real_t *Pc = a->P_cov[m][p];
            if (p >= AEC_P_LIN && !nl_active) {
                /* Linear scaling preserves zero-padding in time domain: skip 2x FFT! */
                int k = 0;
#if AEC_HAVE_NEON
                float *hpf = &Hp[0].r;
                for (; k + 4 <= AEC_K; k += 4) {
                    vst1q_f32(hpf + 2 * k, vmulq_f32(vld1q_f32(hpf + 2 * k), vA));
                    vst1q_f32(hpf + 2 * k + 4, vmulq_f32(vld1q_f32(hpf + 2 * k + 4), vA));
                    vst1q_f32(Pc + k, v1e7);
                }
#endif
                for (; k < AEC_K; k++) {
                    Hp[k].r *= A;
                    Hp[k].i *= A;
                    Pc[k] = (real_t)1e-7;
                }
                continue;
            }
            const c64 *Xp = a->X_all[p];
            const real_t *Pp = P_pred[p];
            const real_t *Xa = X_abs2[p];
            /* Round-robin overlap-save constraint: always constrain direct-path p<4,
             * and constrain remaining partitions every 4th block (~32 ms) -> 3x fewer AEC FFTs! */
            bool do_constrain = (p < 4) || (((a->block_count + p) & 3) == 0);
            c64 H_new[AEC_K];
            c64 *H_dst = do_constrain ? H_new : Hp;
            int k = 0;
#if AEC_HAVE_NEON
            const float *xpf = &Xp[0].r;
            const float *esf = &E_shad[0].r;
            const float *hpf = &Hp[0].r;
            float *hdf = &H_dst[0].r;
            for (; k + 4 <= AEC_K; k += 4) {
                float32x4_t pp = vld1q_f32(Pp + k);
                float32x4_t mu = vmulq_f32(pp, vld1q_f32(inv_S_inn + k));
                float32x4x2_t xp = vld2q_f32(xpf + 2 * k);
                float32x4x2_t es = vld2q_f32(esf + 2 * k);
                float32x4_t gr = vmulq_f32(vmlaq_f32(vmulq_f32(xp.val[0], es.val[0]), xp.val[1], es.val[1]), mu);
                float32x4_t gi = vmulq_f32(vmlsq_f32(vmulq_f32(xp.val[0], es.val[1]), xp.val[1], es.val[0]), mu);
                float32x4x2_t hp = vld2q_f32(hpf + 2 * k);
                float32x4x2_t hd;
                hd.val[0] = vmlaq_f32(gr, hp.val[0], vA);
                hd.val[1] = vmlaq_f32(gi, hp.val[1], vA);
                vst2q_f32(hdf + 2 * k, hd);

                float32x4_t xa = vld1q_f32(Xa + k);
                float32x4_t shrink = vmlsq_f32(v1, vmulq_f32(v05, mu), xa);
                shrink = vminq_f32(vmaxq_f32(shrink, v01), v1);
                float32x4_t p_new = vminq_f32(vmaxq_f32(vmulq_f32(shrink, pp), v1e7), v1);
                vst1q_f32(Pc + k, p_new);
            }
#endif
            for (; k < AEC_K; k++) {
                real_t mu = Pp[k] * inv_S_inn[k];
                /* conj(Xp[k]) * E_shad[k] */
                real_t gr = (Xp[k].r * E_shad[k].r + Xp[k].i * E_shad[k].i) * mu;
                real_t gi = (Xp[k].r * E_shad[k].i - Xp[k].i * E_shad[k].r) * mu;
                H_dst[k].r = Hp[k].r * A + gr;
                H_dst[k].i = Hp[k].i * A + gi;
                real_t shrink = (real_t)1.0 - (real_t)0.5 * mu * Xa[k];
                if (shrink < (real_t)0.1) shrink = (real_t)0.1;
                if (shrink > (real_t)1.0) shrink = (real_t)1.0;
                real_t p_new = shrink * Pp[k];
                if (p_new < (real_t)1e-7) p_new = (real_t)1e-7;
                if (p_new > (real_t)1.0) p_new = (real_t)1.0;
                Pc[k] = p_new;
            }
            if (do_constrain) {
                real_t h_time[AEC_N];
                rfft_inverse(&a->fft, H_new, h_time);
                memset(h_time + AEC_B, 0, AEC_B * sizeof(real_t));
                rfft_forward(&a->fft, h_time, Hp);
            }
        }

        /* 9. Track smoothed error power per mic for array-synchronized two-path decision */
        if (a->cfg.use_shadow_filter) {
            const double sm = 0.90;
            a->e_main_pwr[m] = sm * a->e_main_pwr[m] + (1.0 - sm) * em_blk;
            a->e_shad_pwr[m] = sm * a->e_shad_pwr[m] + (1.0 - sm) * es_blk;
            a->y_pwr[m] = sm * a->y_pwr[m] + (1.0 - sm) * y_blk;
        }
    }

    /* Array-wide synchronized shadow <-> main transfer & hysteretic output selection so
     * all microphones stay phase-coherent for DOA and MVDR/WPD spatial nulling. */
    if (a->cfg.use_shadow_filter) {
        if (!frozen) {
            double tot_em = 0.0, tot_es = 0.0, tot_y = 0.0;
            for (int m = 0; m < M; m++) {
                tot_em += a->e_main_pwr[m];
                tot_es += a->e_shad_pwr[m];
                tot_y += a->y_pwr[m];
            }
            if (tot_es < 0.98 * tot_em && tot_es < 0.85 * tot_y) {
                for (int m = 0; m < M; m++) {
                    memcpy(a->H_main[m], a->H_shadow[m], sizeof(a->H_main[m]));
                    a->e_main_pwr[m] = a->e_shad_pwr[m];
                }
            } else if (tot_es > 2.5 * tot_em && tot_em < 0.5 * tot_y) {
                for (int m = 0; m < M; m++) {
                    memcpy(a->H_shadow[m], a->H_main[m], sizeof(a->H_shadow[m]));
                    a->e_shad_pwr[m] = a->e_main_pwr[m];
                    for (int p = 0; p < P_tot; p++) {
                        real_t *Pc = a->P_cov[m][p];
                        int k = 0;
#if AEC_HAVE_NEON
                        for (; k + 4 <= AEC_K; k += 4) {
                            vst1q_f32(Pc + k, vminq_f32(vld1q_f32(Pc + k), v1e3));
                        }
#endif
                        for (; k < AEC_K; k++) {
                            if (Pc[k] > (real_t)1e-3) Pc[k] = (real_t)1e-3;
                        }
                    }
                }
            }
        }
        if (tot_es_blk < 0.90 * tot_em_blk) {
            a->use_shad_state = true;
        } else if (tot_em_blk <= 0.98 * tot_es_blk) {
            a->use_shad_state = false;
        }
        bool use_shad = a->use_shad_state;
        for (int m = 0; m < M; m++) {
            for (int i = 0; i < AEC_B; i++) {
                err_out[i * M + m] = use_shad ? e_shad_all[m][i] : e_main_all[m][i];
                echo_out[i * M + m] = use_shad ? d_shad_all[m][i] : d_main_all[m][i];
            }
        }
    } else {
        for (int m = 0; m < M; m++) {
            for (int i = 0; i < AEC_B; i++) {
                err_out[i * M + m] = e_shad_all[m][i];
                echo_out[i * M + m] = d_shad_all[m][i];
            }
        }
    }
}

#endif /* ECHO_AEC_C */
