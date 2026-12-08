/* Dual-Ring SpatialFrontEnd:
 *   - High-Res STFT (N=1024, H=256, COLA sqrt-Hann)
 *   - 8-Beam 4-Tap Convolutional WPD Scanner on raw ring _Y_ring (+ Scan RES)
 *   - Whitened Capon DOA + Online Diffraction-Aware CW-RTF
 *   - Causal Multi-Channel RLS-WPE -> Locked 4-Tap Convolutional WPD on _Z_wpe_ring
 *   - Exact w_norm2 < 1.5/M null tracking, 1.2-4 kHz DT freeze, mirror-safe SRP-PHAT, gentle RES
 * Exact C11 translation of src/beamformer.py. */
#ifndef ECHO_BEAMFORMER_C
#define ECHO_BEAMFORMER_C

#include "common.h"
#include "fft.c"
#include "geometry.c"
#include "linalg.c"
#include "wpe.c"

#if (defined(__ARM_NEON) || defined(__ARM_NEON__)) && !defined(ECHO_USE_DOUBLE)
#include <arm_neon.h>
#define BF_HAVE_NEON 1
#if defined(__ARM_FP16_FORMAT_IEEE) || defined(__aarch64__) || defined(__ARM_VFPV4__)
#define BF_HAVE_FP16 1
#else
#define BF_HAVE_FP16 0
#endif
#else
#define BF_HAVE_NEON 0
#define BF_HAVE_FP16 0
#endif

#if BF_HAVE_NEON
static inline void bf_rank1_neon4(float *rf, float32x4x2_t yv, float32x4_t vyir, float32x4_t vyii, float32x4_t valpha) {
    float32x4x2_t rv = vld2q_f32(rf);
    float32x4_t or_ = vmlaq_f32(vmulq_f32(vyir, yv.val[0]), vyii, yv.val[1]);
    float32x4_t oi_ = vmlsq_f32(vmulq_f32(vyii, yv.val[0]), vyir, yv.val[1]);
    rv.val[0] = vmlaq_f32(or_, rv.val[0], valpha);
    rv.val[1] = vmlaq_f32(oi_, rv.val[1], valpha);
    vst2q_f32(rf, rv);
}

static inline c64 bf_dot12_neon(
    float32x4_t w0r, float32x4_t w0i, float32x4_t w1r, float32x4_t w1i, float32x4_t w2r, float32x4_t w2i,
    float32x4x2_t y0, float32x4x2_t y1, float32x4x2_t y2
) {
    float32x4_t ar = vmlaq_f32(vmulq_f32(w0r, y0.val[0]), w0i, y0.val[1]);
    float32x4_t ai = vmlsq_f32(vmulq_f32(w0r, y0.val[1]), w0i, y0.val[0]);
    ar = vmlaq_f32(ar, w1r, y1.val[0]);
    ar = vmlaq_f32(ar, w1i, y1.val[1]);
    ai = vmlaq_f32(ai, w1r, y1.val[1]);
    ai = vmlsq_f32(ai, w1i, y1.val[0]);
    ar = vmlaq_f32(ar, w2r, y2.val[0]);
    ar = vmlaq_f32(ar, w2i, y2.val[1]);
    ai = vmlaq_f32(ai, w2r, y2.val[1]);
    ai = vmlsq_f32(ai, w2i, y2.val[0]);
    float32x2_t r2 = vadd_f32(vget_low_f32(ar), vget_high_f32(ar));
    float32x2_t i2 = vadd_f32(vget_low_f32(ai), vget_high_f32(ai));
    c64 z = { vget_lane_f32(r2, 0) + vget_lane_f32(r2, 1), vget_lane_f32(i2, 0) + vget_lane_f32(i2, 1) };
    return z;
}
#endif

/* Lower-triangle Hermitian rank-1 EMA update:
 * R[i*K + j] = R[i*K + j] * alpha + (step_scale * y[i]) * conj(y[j])  for 0 <= j <= i < K */
static inline void bf_herm_rank1_lower(int K, c64 *R, const c64 *y, real_t alpha, real_t step_scale) {
#if BF_HAVE_NEON
    float32x4_t valpha = vdupq_n_f32(alpha);
    const float *yf = &y[0].r;
    if (K == 12) {
        /* Zero-tail 4-wide NEON for K=12: pads each row j loop to 4/8/12 (<= K, upper-tri unused!) */
        float32x4x2_t y0 = vld2q_f32(yf);
        float32x4x2_t y1 = vld2q_f32(yf + 8);
        float32x4x2_t y2 = vld2q_f32(yf + 16);
        for (int i = 0; i < 12; i++) {
            float *rf = &(R + i * 12)[0].r;
            float32x4_t vyir = vdupq_n_f32(y[i].r * step_scale);
            float32x4_t vyii = vdupq_n_f32(y[i].i * step_scale);
            bf_rank1_neon4(rf, y0, vyir, vyii, valpha);
            if (i >= 4) bf_rank1_neon4(rf + 8, y1, vyir, vyii, valpha);
            if (i >= 8) bf_rank1_neon4(rf + 16, y2, vyir, vyii, valpha);
        }
        return;
    }
    for (int i = 0; i < K; i++) {
        c64 *row = R + i * K;
        float yir = y[i].r * step_scale;
        float yii = y[i].i * step_scale;
        float32x4_t vyir = vdupq_n_f32(yir);
        float32x4_t vyii = vdupq_n_f32(yii);
        float *rf = &row[0].r;
        int j = 0;
        for (; j + 4 <= i + 1; j += 4) {
            bf_rank1_neon4(rf + 2 * j, vld2q_f32(yf + 2 * j), vyir, vyii, valpha);
        }
        for (; j <= i; j++) {
            real_t or_ = yir * y[j].r + yii * y[j].i;
            real_t oi_ = yii * y[j].r - yir * y[j].i;
            row[j].r = row[j].r * alpha + or_;
            row[j].i = row[j].i * alpha + oi_;
        }
    }
#else
    for (int i = 0; i < K; i++) {
        c64 *row = R + i * K;
        real_t yir = y[i].r * step_scale, yii = y[i].i * step_scale;
        for (int j = 0; j <= i; j++) {
            real_t or_ = yir * y[j].r + yii * y[j].i;
            real_t oi_ = yii * y[j].r - yir * y[j].i;
            row[j].r = row[j].r * alpha + or_;
            row[j].i = row[j].i * alpha + oi_;
        }
    }
#endif
}

#define Z_SCAN_STRIDE (STFT_F + 8)

/* Compute B scan beams at bin f: Z_scan[b][f] = sum_{k=0..Ks-1} conj(W[b][k]) * y[k] */
static inline void bf_scan_beams_bin(
    int B, int Ks,
    const c64 W[MAX_SCAN_BEAMS][MAX_WPD_DIM],
    const c64 *y,
    c64 Z_scan[MAX_SCAN_BEAMS][Z_SCAN_STRIDE],
    int f
) {
#if BF_HAVE_NEON
    if (Ks == 12) {
        const float *yf = &y[0].r;
        float32x4x2_t y0 = vld2q_f32(yf), y1 = vld2q_f32(yf + 8), y2 = vld2q_f32(yf + 16);
        for (int b = 0; b < B; b++) {
            const float *wf = &W[b][0].r;
            float32x4x2_t w0 = vld2q_f32(wf), w1 = vld2q_f32(wf + 8), w2 = vld2q_f32(wf + 16);
            Z_scan[b][f] = bf_dot12_neon(w0.val[0], w0.val[1], w1.val[0], w1.val[1], w2.val[0], w2.val[1], y0, y1, y2);
        }
        return;
    }
#endif
    for (int b = 0; b < B; b++) {
        c64 z = c64_make(0.0, 0.0);
        for (int k = 0; k < Ks; k++) z = c64_add(z, c64_mul_conj_a(W[b][k], y[k]));
        Z_scan[b][f] = z;
    }
}

#if BF_HAVE_FP16
/* Deinterleaved FP16 8-beam apply: 197 KB W_scan_f16 fits completely inside 256 KB L2 cache!
 * Zero vld2q deinterleave overhead, hardware single-instruction vcvt_f32_f16 decode. */
static inline void bf_scan_beams_bin_f16(
    int B,
    const __fp16 W_f16[MAX_SCAN_BEAMS][2][12],
    const c64 *y,
    c64 Z_scan[MAX_SCAN_BEAMS][Z_SCAN_STRIDE],
    int f
) {
    const float *yf = &y[0].r;
    float32x4x2_t y0 = vld2q_f32(yf), y1 = vld2q_f32(yf + 8), y2 = vld2q_f32(yf + 16);
    for (int b = 0; b < B; b++) {
        const __fp16 *wr = W_f16[b][0], *wi = W_f16[b][1];
        Z_scan[b][f] = bf_dot12_neon(
            vcvt_f32_f16(vld1_f16(wr)),     vcvt_f32_f16(vld1_f16(wi)),
            vcvt_f32_f16(vld1_f16(wr + 4)), vcvt_f32_f16(vld1_f16(wi + 4)),
            vcvt_f32_f16(vld1_f16(wr + 8)), vcvt_f32_f16(vld1_f16(wi + 8)),
            y0, y1, y2);
    }
}
#endif

/* Contiguous OLA multiply-accumulate: ola[0..n-1] += td[0..n-1] * win_f[0..n-1] */
static inline void bf_ola_mac(real_t *ola, const real_t *td, const real_t *win_f, int n) {
#if BF_HAVE_NEON
    int i = 0;
    for (; i + 4 <= n; i += 4) {
        float32x4_t vo = vld1q_f32(ola + i);
        float32x4_t vt = vld1q_f32(td + i);
        float32x4_t vw = vld1q_f32(win_f + i);
        vst1q_f32(ola + i, vmlaq_f32(vo, vt, vw));
    }
    for (; i < n; i++) ola[i] += td[i] * win_f[i];
#else
    for (int i = 0; i < n; i++) ola[i] += td[i] * win_f[i];
#endif
}

typedef struct {
    int num_scan_beams;
    int scan_lags[MAX_WPD_TAPS];
    int locked_lags[MAX_WPD_TAPS];
    int n_scan_lags;
    int n_locked_lags;
    double bg_delay_s;
    double bg_smooth;
    double ww_window_s;
    double ww_end_margin_s;
    double doa_fmin_hz;
    double doa_fmax_hz;
    double wng_min_db_low;
    double wng_min_db_scan;
    double wng_min_db_mid;
    double diffuse_reg;
    double diag_reg_low;
    double diag_reg_mid;
    bool use_cw_rtf;
    double cw_shrinkage_xi0;
    double cw_cos_gate;
    bool track_rnn_when_locked;
    double locked_rnn_alpha;
    bool use_locked_res;
    double locked_res_floor_low;
    double locked_res_floor_mid;
    bool use_wpe;
    WPEConfig wpe;
    double pf_target_leak;
    double pf_res_echo_scale;
} BeamformerConfig;

typedef struct {
    double azimuth_deg;
    double diffraction_scale;
    c64 rtf[STFT_F][MAX_MICS];
    double confidence;
} DOAEstimate;

typedef struct {
    ArrayGeometry geom;
    BeamformerConfig cfg;
    RealFFTPlan fft;
    RealFFTPlan fft_bg;
    int M;
    int K_scan;
    int K_locked;
    int max_lag;
    int delay_frames;
    int ring_len;

    double freqs[STFT_F];
    double win[STFT_N];
    real_t win_f[STFT_N];
    double scan_azimuths_deg[MAX_SCAN_BEAMS];
    double doa_grid_deg[DOA_GRID_N];
    c64 D_scan[STFT_F][MAX_SCAN_BEAMS][MAX_MICS];
    c64 D_grid[STFT_F][DOA_GRID_N][MAX_MICS];
    c64 gamma_diff[STFT_F][MAX_MICS * MAX_MICS];

    double max_norm2[STFT_F];
    double max_norm2_scan[STFT_F];
    double diag_reg[STFT_F];

    int srp_f0, srp_f1;
    int sb_f0, sb_f1;
    int hb_f0, hb_f1;
    double alias_fmax_hz;
    double omni_cross_hz;
    int omni_ref_mic;

    /* Streaming STFT buffers */
    double in_buf[STFT_N][MAX_MICS];
    double echo_in_buf[STFT_N][MAX_MICS];
    int echo_active_hops;
    real_t scan_ola[MAX_SCAN_BEAMS][STFT_N];
    real_t out_ola[STFT_N];

    /* Dual STFT ring buffers (owned by BG scan thread in async mode) */
    c64 Y_ring[STFT_RING_LEN][STFT_F][MAX_MICS];
    c64 Z_wpe_ring[STFT_RING_LEN][STFT_F][MAX_MICS];
    double echo_pwr_ring[STFT_RING_LEN][STFT_F];
    int ring_ptr;
    int64_t frame_count;            /* 64-bit: 32-bit hop counters overflow after ~397 days */

    /* Compact RT ring for locked WPD lags (owned exclusively by RT thread in async mode) */
    c64 Z_wpe_rt_ring[16][STFT_F][MAX_MICS];
    int rt_ring_ptr;
    int64_t rt_frame_count;

    CausalMultiChannelWPE wpe;

    /* Background covariances */
    c64 R_bg_1[STFT_F][MAX_MICS * MAX_MICS];
    c64 R_bg_wpe_1[STFT_F][MAX_MICS * MAX_MICS];
#if MAX_MICS <= 4
    c64 R_bg_wpd_scan_buf[STFT_F * MAX_WPD_DIM * MAX_WPD_DIM];
    c64 R_bg_wpd_locked_buf[STFT_F * MAX_WPD_DIM * MAX_WPD_DIM];
    c64 R_nn_locked_buf[STFT_F * MAX_WPD_DIM * MAX_WPD_DIM];
#else
    c64 *R_arena;
#endif
    c64 *R_bg_wpd_scan;   /* [STFT_F * Ks * Ks] tightly packed (lower triangle maintained) */
    c64 *R_bg_wpd_locked; /* [STFT_F * Kl * Kl] tightly packed (lower triangle maintained) */

    c64 R_echo_1[STFT_F][MAX_MICS * MAX_MICS];
    int64_t echo_resid_updates;
    double scan_res_gain[STFT_F][MAX_SCAN_BEAMS];
    double scan_echo_ema[STFT_F];
    int64_t bg_updates;
    int64_t bg_elevated_frames;

    c64 W_scan[STFT_F][MAX_SCAN_BEAMS][MAX_WPD_DIM];
#if BF_HAVE_FP16
    __fp16 W_scan_f16[STFT_F][MAX_SCAN_BEAMS][2][12]; /* 197 KB deinterleaved FP16 cache-resident weights */
#endif
    int scan_upd_phase;
    c64 w_omni[STFT_F][MAX_MICS];

    /* Locked extractor state */
    bool is_locked;
    DOAEstimate last_doa;
    c64 a_target[STFT_F][MAX_MICS];
    c64 B_blk[STFT_F][MAX_MICS * MAX_MICS]; /* (M x (M-1)) stored with stride (M-1) */
    c64 *R_nn_locked;     /* [STFT_F * Kl * Kl] tightly packed (lower triangle maintained) */
    c64 R_nn_locked_1[STFT_F][MAX_MICS * MAX_MICS];
    c64 w_locked[STFT_F][MAX_WPD_DIM];
    double rho_blk[STFT_F];

    double pf_stat_psd[STFT_F];
    double pf_res_echo_gain[STFT_F];
    double pf_echo_ema[STFT_F];
    double pf_gain_sm[STFT_F];
    double pf_prev_s2[STFT_F];

    c64 srp_cov[STFT_F][MAX_MICS * MAX_MICS];
    double last_off_axis_prob;
    double last_tar_rel;
    int on_axis_hangover;
    int64_t off_axis_sustained_frames;
    int off_axis_sustained_thresh;
    double w_norm2_med;

    /* Hop-rate invariant scalars */
    double hop_ratio;
    double bg_alpha_nom, bg_alpha_clamp, bg_alpha_fast, bg_alpha_drop;
    int bg_elev_thresh, min_bg_init;
    int scan_upd_cadence, srp_cadence, rnn_upd_cadence, locked_w_cadence;
    double srp_ema, scan_echo_alpha, pf_echo_alpha;

    /* Thread-1-owned passive SRP-PHAT DOA for unlocked/idle room compass */
    c64 bg_srp_cov[STFT_F][MAX_MICS * MAX_MICS];
    double passive_doa_deg;
    bool passive_doa_valid;
    int passive_doa_hold;
    double tr_bg_sb_cache;
    bool wpe_was_skipped;
    bool bg_was_quiet;
} SpatialFrontEnd;

static BeamformerConfig beamformer_default_config(void) {
    BeamformerConfig c;
    memset(&c, 0, sizeof(c));
    c.num_scan_beams = 8;
    static const int def_scan_lags[4] = {0, 2, 4, 6};
    static const int def_locked_lags[4] = {0, 2, 3, 4};
    int ntaps = MAX_WPD_TAPS < 4 ? MAX_WPD_TAPS : 4;
    c.n_scan_lags = ntaps;
    c.n_locked_lags = ntaps;
    for (int t = 0; t < ntaps; t++) {
        c.scan_lags[t] = def_scan_lags[t];
        c.locked_lags[t] = def_locked_lags[t];
    }
    c.bg_delay_s = 0.85;
    c.bg_smooth = 0.990;
    c.ww_window_s = 0.72;
    c.ww_end_margin_s = 0.08;
    c.doa_fmin_hz = 400.0;
    c.doa_fmax_hz = 4500.0;
    c.wng_min_db_low = -8.0;
    c.wng_min_db_scan = -12.0;
    c.wng_min_db_mid = -14.0;
    c.diffuse_reg = 0.002;
    c.diag_reg_low = 0.003;
    c.diag_reg_mid = 0.003;
    c.use_cw_rtf = true;
    c.cw_shrinkage_xi0 = 3.5;
    c.cw_cos_gate = 0.80;
    c.track_rnn_when_locked = true;
    c.locked_rnn_alpha = 0.990;
    c.use_locked_res = true;
    c.locked_res_floor_low = 0.08;
    c.locked_res_floor_mid = 0.20;
    c.use_wpe = true;
    c.wpe = wpe_default_config();
    c.pf_target_leak = 0.45;
    c.pf_res_echo_scale = 0.65;
    return c;
}

static int cmp_double_asc(const void *a, const void *b) {
    double da = *(const double *)a;
    double db = *(const double *)b;
    return (da < db) ? -1 : (da > db ? 1 : 0);
}

static double median_d(double *arr, int n) {
    if (n <= 0) return 0.0;
    qsort(arr, (size_t)n, sizeof(double), cmp_double_asc);
    if (n & 1) return arr[n / 2];
    return 0.5 * (arr[n / 2 - 1] + arr[n / 2]);
}

/* Compute orthonormal blocking matrix B (M x (M-1)) with B^H * a = 0 via modified Gram-Schmidt. */
static void compute_blocking_matrix_bin(int M, const c64 *a, c64 *B_out) {
    int Bm = M - 1;
    double nrm2 = 0.0;
    int max_i = 0;
    double max_a = -1.0;
    for (int m = 0; m < M; m++) {
        double v = c64_abs2(a[m]);
        nrm2 += v;
        if (v > max_a) {
            max_a = v;
            max_i = m;
        }
    }
    if (nrm2 < 1e-24) {
        for (int r = 0; r < M; r++) {
            for (int c = 0; c < Bm; c++) {
                B_out[r * Bm + c] = (r == c) ? c64_make(1.0, 0.0) : c64_make(0.0, 0.0);
            }
        }
        return;
    }
    double inv_nrm = 1.0 / sqrt(nrm2);
    c64 u0[MAX_MICS];
    for (int m = 0; m < M; m++) u0[m] = c64_scale(a[m], inv_nrm);

    c64 cols[MAX_MICS][MAX_MICS]; /* cols[col][row] */
    int col = 0;
    for (int e = 0; e < M && col < Bm; e++) {
        if (e == max_i) continue;
        c64 v[MAX_MICS];
        for (int r = 0; r < M; r++) v[r] = (r == e) ? c64_make(1.0, 0.0) : c64_make(0.0, 0.0);
        /* Orthogonalize against u0 */
        c64 ip0 = c64_make(0.0, 0.0);
        for (int r = 0; r < M; r++) ip0 = c64_add(ip0, c64_mul_conj_a(u0[r], v[r]));
        for (int r = 0; r < M; r++) v[r] = c64_sub(v[r], c64_mul(u0[r], ip0));
        /* Orthogonalize against previous cols */
        for (int pc = 0; pc < col; pc++) {
            c64 ip = c64_make(0.0, 0.0);
            for (int r = 0; r < M; r++) ip = c64_add(ip, c64_mul_conj_a(cols[pc][r], v[r]));
            for (int r = 0; r < M; r++) v[r] = c64_sub(v[r], c64_mul(cols[pc][r], ip));
        }
        double vn = 0.0;
        for (int r = 0; r < M; r++) vn += c64_abs2(v[r]);
        double inv_vn = 1.0 / (sqrt(vn) + 1e-18);
        for (int r = 0; r < M; r++) {
            cols[col][r] = c64_scale(v[r], inv_vn);
            B_out[r * Bm + col] = cols[col][r];
        }
        col++;
    }
}

/* Solve WNG-constrained WPD/MVDR weights for one frequency bin across B beams simultaneously.
 * R_in: K x K Hermitian (only lower triangle read); D_in: B x M steering vectors; W_out: B x K weights. */
static void solve_wng_wpd_bin(
    int K,
    int M,
    int B,
    const c64 *R_in,
    const c64 *D_in, /* [B * M] */
    double max_norm2,
    double diag_reg,
    const c64 *gamma_diff, /* [M * M] */
    double diffuse_reg,
    c64 *W_out /* [B * K] */
) {
    c64 R_base[MAX_WPD_DIM * MAX_WPD_DIM];
    double tr = 0.0;
    for (int i = 0; i < K; i++) {
        const c64 *Ri = R_in + i * K;
        c64 *Rb = R_base + i * K;
        for (int j = 0; j <= i; j++) Rb[j] = Ri[j];
        tr += Ri[i].r;
    }
    tr /= (double)K;
    if (tr < 1e-12) tr = 1e-12;

    if (gamma_diff != NULL && diffuse_reg > 0.0) {
        double tr_m = 0.0;
        for (int m = 0; m < M; m++) tr_m += R_in[m * K + m].r;
        tr_m /= (double)M;
        if (tr_m < 1e-12) tr_m = 1e-12;
        double om_d = 1.0 - diffuse_reg;
        double d_tr = diffuse_reg * tr_m;
        for (int i = 0; i < M; i++) {
            for (int j = 0; j <= i; j++) {
                c64 g = c64_scale(gamma_diff[i * M + j], d_tr);
                R_base[i * K + j] = c64_add(c64_scale(R_base[i * K + j], om_d), g);
            }
        }
    }

    /* Anisotropy-adaptive loading on lag-0 block (lower triangle of Hermitian R_in) */
    double tr0 = 0.0, frob0 = 0.0;
    for (int i = 0; i < M; i++) {
        double di = R_in[i * K + i].r;
        tr0 += di;
        frob0 += di * di;
        for (int j = 0; j < i; j++) {
            frob0 += 2.0 * c64_abs2(R_in[i * K + j]);
        }
    }
    if (tr0 < 1e-18) tr0 = 1e-18;
    double eta_dir = clamp_d(((double)M * frob0 / (tr0 * tr0 + 1e-36) - 1.0) / (double)(M > 1 ? M - 1 : 1), 0.0, 1.0);
    double u_iso = clamp_d(1.0 - eta_dir / 0.32, 0.0, 1.0);
    double iso_boost = 0.50 * u_iso * u_iso;
    double base_reg = diag_reg + iso_boost;

    real_t base_diag[MAX_WPD_DIM];
    for (int i = 0; i < K; i++) base_diag[i] = R_base[i * K + i].r;

    c64 L[MAX_WPD_DIM * MAX_WPD_DIM];
    real_t inv_diag[MAX_WPD_DIM];
    c64 U_cols[MAX_MICS * MAX_WPD_DIM];
    double extra = base_reg;

    for (int attempt = 0; attempt <= 6; attempt++) {
        for (int i = 0; i < K; i++) {
            double sc = (attempt == 0 && K > M && i >= M) ? 2.0 : 1.0;
            R_base[i * K + i].r = base_diag[i] + (real_t)(extra * tr * sc);
        }
        int ok = (cholesky_herm_invd(K, R_base, K, L, K, inv_diag) == 0);
        bool any_bad = !ok;
        if (ok) {
            /* Compute first M columns of R_reg^-1 once, then form v = U * d_b for all B beams */
            cholesky_solve_basis_cols(K, M, L, K, inv_diag, U_cols);
#if BF_HAVE_NEON
            if (K == 12 && M == 3) {
                const float *u0f = &U_cols[0].r;
                const float *u1f = &U_cols[12].r;
                const float *u2f = &U_cols[24].r;
                float32x4x2_t u0_0 = vld2q_f32(u0f),      u0_1 = vld2q_f32(u0f + 8),  u0_2 = vld2q_f32(u0f + 16);
                float32x4x2_t u1_0 = vld2q_f32(u1f),      u1_1 = vld2q_f32(u1f + 8),  u1_2 = vld2q_f32(u1f + 16);
                float32x4x2_t u2_0 = vld2q_f32(u2f),      u2_1 = vld2q_f32(u2f + 8),  u2_2 = vld2q_f32(u2f + 16);
                for (int b = 0; b < B; b++) {
                    const c64 *db = D_in + b * 3;
                    float32x4_t d0r = vdupq_n_f32(db[0].r), d0i = vdupq_n_f32(db[0].i);
                    float32x4_t d1r = vdupq_n_f32(db[1].r), d1i = vdupq_n_f32(db[1].i);
                    float32x4_t d2r = vdupq_n_f32(db[2].r), d2i = vdupq_n_f32(db[2].i);

                    float32x4_t v0r = vmlsq_f32(vmulq_f32(u0_0.val[0], d0r), u0_0.val[1], d0i);
                    float32x4_t v0i = vmlaq_f32(vmulq_f32(u0_0.val[0], d0i), u0_0.val[1], d0r);
                    v0r = vmlaq_f32(v0r, u1_0.val[0], d1r); v0r = vmlsq_f32(v0r, u1_0.val[1], d1i);
                    v0i = vmlaq_f32(v0i, u1_0.val[0], d1i); v0i = vmlaq_f32(v0i, u1_0.val[1], d1r);
                    v0r = vmlaq_f32(v0r, u2_0.val[0], d2r); v0r = vmlsq_f32(v0r, u2_0.val[1], d2i);
                    v0i = vmlaq_f32(v0i, u2_0.val[0], d2i); v0i = vmlaq_f32(v0i, u2_0.val[1], d2r);

                    float32x4_t v1r = vmlsq_f32(vmulq_f32(u0_1.val[0], d0r), u0_1.val[1], d0i);
                    float32x4_t v1i = vmlaq_f32(vmulq_f32(u0_1.val[0], d0i), u0_1.val[1], d0r);
                    v1r = vmlaq_f32(v1r, u1_1.val[0], d1r); v1r = vmlsq_f32(v1r, u1_1.val[1], d1i);
                    v1i = vmlaq_f32(v1i, u1_1.val[0], d1i); v1i = vmlaq_f32(v1i, u1_1.val[1], d1r);
                    v1r = vmlaq_f32(v1r, u2_1.val[0], d2r); v1r = vmlsq_f32(v1r, u2_1.val[1], d2i);
                    v1i = vmlaq_f32(v1i, u2_1.val[0], d2i); v1i = vmlaq_f32(v1i, u2_1.val[1], d2r);

                    float32x4_t v2r = vmlsq_f32(vmulq_f32(u0_2.val[0], d0r), u0_2.val[1], d0i);
                    float32x4_t v2i = vmlaq_f32(vmulq_f32(u0_2.val[0], d0i), u0_2.val[1], d0r);
                    v2r = vmlaq_f32(v2r, u1_2.val[0], d1r); v2r = vmlsq_f32(v2r, u1_2.val[1], d1i);
                    v2i = vmlaq_f32(v2i, u1_2.val[0], d1i); v2i = vmlaq_f32(v2i, u1_2.val[1], d1r);
                    v2r = vmlaq_f32(v2r, u2_2.val[0], d2r); v2r = vmlsq_f32(v2r, u2_2.val[1], d2i);
                    v2i = vmlaq_f32(v2i, u2_2.val[0], d2i); v2i = vmlaq_f32(v2i, u2_2.val[1], d2r);

                    float v0ra[4], v0ia[4];
                    vst1q_f32(v0ra, v0r);
                    vst1q_f32(v0ia, v0i);
                    float den = 1e-12f
                              + db[0].r * v0ra[0] + db[0].i * v0ia[0]
                              + db[1].r * v0ra[1] + db[1].i * v0ia[1]
                              + db[2].r * v0ra[2] + db[2].i * v0ia[2];
                    float inv_den = 1.0f / den;
                    float32x4_t vid = vdupq_n_f32(inv_den);
                    float32x4x2_t w0 = {{ vmulq_f32(v0r, vid), vmulq_f32(v0i, vid) }};
                    float32x4x2_t w1 = {{ vmulq_f32(v1r, vid), vmulq_f32(v1i, vid) }};
                    float32x4x2_t w2 = {{ vmulq_f32(v2r, vid), vmulq_f32(v2i, vid) }};
                    float *wbf = &(W_out + b * 12)[0].r;
                    vst2q_f32(wbf,      w0);
                    vst2q_f32(wbf + 8,  w1);
                    vst2q_f32(wbf + 16, w2);

                    float32x4_t n2v = vmlaq_f32(vmulq_f32(w0.val[0], w0.val[0]), w0.val[1], w0.val[1]);
                    n2v = vmlaq_f32(n2v, w1.val[0], w1.val[0]);
                    n2v = vmlaq_f32(n2v, w1.val[1], w1.val[1]);
                    n2v = vmlaq_f32(n2v, w2.val[0], w2.val[0]);
                    n2v = vmlaq_f32(n2v, w2.val[1], w2.val[1]);
                    float32x2_t n2p = vadd_f32(vget_low_f32(n2v), vget_high_f32(n2v));
                    float n2 = vget_lane_f32(n2p, 0) + vget_lane_f32(n2p, 1);
                    if (!(n2 <= (float)max_norm2)) {
                        any_bad = true;
                        break;
                    }
                }
            } else
#endif
            for (int b = 0; b < B; b++) {
                const c64 *db = D_in + b * M;
                c64 v[MAX_WPD_DIM];
                for (int k = 0; k < K; k++) {
                    real_t vr = (real_t)0.0, vi = (real_t)0.0;
                    for (int m = 0; m < M; m++) {
                        c64 u = U_cols[m * K + k];
                        c64 d = db[m];
                        vr += u.r * d.r - u.i * d.i;
                        vi += u.r * d.i + u.i * d.r;
                    }
                    v[k].r = vr;
                    v[k].i = vi;
                }
                /* den = d_b^H v[0:M] is purely real positive for HPD R_reg */
                real_t den = (real_t)1e-12;
                for (int m = 0; m < M; m++) {
                    den += db[m].r * v[m].r + db[m].i * v[m].i;
                }
                real_t inv_den = (real_t)1.0 / den;
                real_t n2 = (real_t)0.0;
                c64 *wb = W_out + b * K;
                for (int k = 0; k < K; k++) {
                    real_t wr = v[k].r * inv_den;
                    real_t wi = v[k].i * inv_den;
                    wb[k].r = wr;
                    wb[k].i = wi;
                    n2 += wr * wr + wi * wi;
                }
                if (!(n2 <= (real_t)max_norm2)) {
                    any_bad = true;
                    break;
                }
            }
        }
        if (!any_bad) return;
        extra *= 3.5;
    }

    /* Delay-and-Sum fallback if WNG still violated */
    for (int b = 0; b < B; b++) {
        double dn2 = 1e-12;
        for (int m = 0; m < M; m++) dn2 += c64_abs2(D_in[b * M + m]);
        double inv_dn2 = 1.0 / dn2;
        for (int m = 0; m < M; m++) W_out[b * K + m] = c64_scale(D_in[b * M + m], inv_dn2);
        for (int k = M; k < K; k++) W_out[b * K + k] = c64_make(0.0, 0.0);
    }
}

static void spatial_stack_from_ring(
    const SpatialFrontEnd *s,
    const c64 ring[STFT_RING_LEN][STFT_F][MAX_MICS],
    int base_ptr,
    const int *lags,
    int n_lags,
    int f,
    c64 *out
) {
    int M = s->M;
    for (int t = 0; t < n_lags; t++) {
        int idx = (base_ptr - lags[t]) % s->ring_len;
        if (idx < 0) idx += s->ring_len;
        const c64 *src = ring[idx][f];
        for (int m = 0; m < M; m++) out[t * M + m] = src[m];
    }
}

static void spatial_pack_scan_f16_bin(SpatialFrontEnd *s, int f) {
#if BF_HAVE_FP16
    if (s->K_scan != 12) return;
    int B = s->cfg.num_scan_beams;
    for (int b = 0; b < B; b++) {
        const float *wf = &s->W_scan[f][b][0].r;
        float32x4x2_t w0 = vld2q_f32(wf);
        float32x4x2_t w1 = vld2q_f32(wf + 8);
        float32x4x2_t w2 = vld2q_f32(wf + 16);
        vst1_f16(&s->W_scan_f16[f][b][0][0], vcvt_f16_f32(w0.val[0]));
        vst1_f16(&s->W_scan_f16[f][b][1][0], vcvt_f16_f32(w0.val[1]));
        vst1_f16(&s->W_scan_f16[f][b][0][4], vcvt_f16_f32(w1.val[0]));
        vst1_f16(&s->W_scan_f16[f][b][1][4], vcvt_f16_f32(w1.val[1]));
        vst1_f16(&s->W_scan_f16[f][b][0][8], vcvt_f16_f32(w2.val[0]));
        vst1_f16(&s->W_scan_f16[f][b][1][8], vcvt_f16_f32(w2.val[1]));
    }
#else
    (void)s; (void)f;
#endif
}

/* Update scan weights across all bins (step=1, start=0) or interleaved even/odd bins (step=2). */
static void spatial_update_scan_weights_ex(SpatialFrontEnd *s, int f_start, int f_step) {
    int M = s->M, B = s->cfg.num_scan_beams, Ks = s->K_scan;
    size_t ks2 = (size_t)Ks * (size_t)Ks;
    c64 d_one[MAX_MICS];
    for (int m = 0; m < M; m++) d_one[m] = c64_make(1.0, 0.0);
    bool direct_io = (M == MAX_MICS && Ks == MAX_WPD_DIM);
    for (int f = f_start; f < STFT_F; f += f_step) {
        if (direct_io) {
            solve_wng_wpd_bin(Ks, M, B, s->R_bg_wpd_scan + (size_t)f * ks2,
                              &s->D_scan[f][0][0], s->max_norm2_scan[f],
                              s->diag_reg[f], s->gamma_diff[f], s->cfg.diffuse_reg,
                              &s->W_scan[f][0][0]);
        } else {
            c64 D_f[MAX_SCAN_BEAMS * MAX_MICS];
            c64 W_f[MAX_SCAN_BEAMS * MAX_WPD_DIM];
            for (int b = 0; b < B; b++) {
                for (int m = 0; m < M; m++) D_f[b * M + m] = s->D_scan[f][b][m];
            }
            solve_wng_wpd_bin(Ks, M, B, s->R_bg_wpd_scan + (size_t)f * ks2, D_f, s->max_norm2_scan[f],
                              s->diag_reg[f], s->gamma_diff[f], s->cfg.diffuse_reg, W_f);
            for (int b = 0; b < B; b++) {
                for (int k = 0; k < Ks; k++) s->W_scan[f][b][k] = W_f[b * Ks + k];
            }
        }
        spatial_pack_scan_f16_bin(s, f);
        /* Idle omni beam: broadside MVDR below c/(4*d_max) where max inter-mic phase < pi/2,
         * smoothly crossing over to single centroid-nearest mic above c/(4*d_max) so lateral
         * talkers never hit a broadside spatial null (e.g. 4.39 kHz on churro). */
        double hz = s->freqs[f];
        double fc = s->omni_cross_hz;
        double f0 = 0.85 * fc;
        if (hz >= fc) {
            for (int m = 0; m < M; m++) {
                s->w_omni[f][m] = (m == s->omni_ref_mic) ? c64_make(1.0, 0.0) : c64_make(0.0, 0.0);
            }
        } else {
            solve_wng_wpd_bin(M, M, 1, s->R_bg_1[f], d_one, s->max_norm2_scan[f],
                              s->diag_reg[f], s->gamma_diff[f], s->cfg.diffuse_reg, s->w_omni[f]);
            if (hz > f0 && fc > f0) {
                double t = (hz - f0) / (fc - f0);
                for (int m = 0; m < M; m++) {
                    c64 er = (m == s->omni_ref_mic) ? c64_make(1.0, 0.0) : c64_make(0.0, 0.0);
                    s->w_omni[f][m] = c64_add(c64_scale(s->w_omni[f][m], 1.0 - t), c64_scale(er, t));
                }
            }
        }
    }
}

static void spatial_update_scan_weights(SpatialFrontEnd *s) {
    spatial_update_scan_weights_ex(s, 0, 1);
}

static double spatial_trace_brb(int M, const c64 *R, const c64 *B_blk) {
    int Bm = M - 1;
    double tr = 0.0;
    for (int col = 0; col < Bm; col++) {
        for (int i = 0; i < M; i++) {
            c64 Rb = c64_make(0.0, 0.0);
            for (int j = 0; j < M; j++) Rb = c64_add(Rb, c64_mul(R[i * M + j], B_blk[j * Bm + col]));
            c64 bi = B_blk[i * Bm + col];
            tr += bi.r * Rb.r + bi.i * Rb.i;
        }
    }
    return tr;
}

static void spatial_update_locked_weights(SpatialFrontEnd *s) {
    int M = s->M, Kl = s->K_locked;
    size_t kl2 = (size_t)Kl * (size_t)Kl;
    double norms[STFT_F];
    int n_sb = 0;
    for (int f = 0; f < STFT_F; f++) {
        const c64 *Rnn_f = s->R_nn_locked + (size_t)f * kl2;
        solve_wng_wpd_bin(Kl, M, 1, Rnn_f, s->a_target[f], s->max_norm2[f],
                          s->diag_reg[f], s->gamma_diff[f], s->cfg.diffuse_reg, s->w_locked[f]);

        /* rho(f) = (w^H R_nn_locked w) / tr(B^H R_nn_locked_1 B) */
        double wRw = quad_herm_lower(Kl, Rnn_f, s->w_locked[f]);
        double tr_BRB = spatial_trace_brb(M, s->R_nn_locked_1[f], s->B_blk[f]);
        s->rho_blk[f] = clamp_d(wRw / (tr_BRB + 1e-15), 0.02, 2.5);

        if (s->freqs[f] >= 400.0 && s->freqs[f] <= 3500.0) {
            double n2 = 0.0;
            for (int k = 0; k < Kl; k++) n2 += c64_abs2(s->w_locked[f][k]);
            norms[n_sb++] = n2;
        }
    }
    s->w_norm2_med = median_d(norms, n_sb);
}

static void spatial_reset(SpatialFrontEnd *s) {
    int M = s->M, Ks = s->K_scan, Kl = s->K_locked;
    size_t ks2 = (size_t)Ks * (size_t)Ks;
    size_t kl2 = (size_t)Kl * (size_t)Kl;
    memset(s->in_buf, 0, sizeof(s->in_buf));
    memset(s->echo_in_buf, 0, sizeof(s->echo_in_buf));
    s->echo_active_hops = 0;
    memset(s->scan_ola, 0, sizeof(s->scan_ola));
    memset(s->out_ola, 0, sizeof(s->out_ola));
    memset(s->Y_ring, 0, sizeof(s->Y_ring));
    memset(s->Z_wpe_ring, 0, sizeof(s->Z_wpe_ring));
    memset(s->echo_pwr_ring, 0, sizeof(s->echo_pwr_ring));
    s->ring_ptr = 0;
    s->frame_count = 0;
    memset(s->Z_wpe_rt_ring, 0, sizeof(s->Z_wpe_rt_ring));
    s->rt_ring_ptr = 0;
    s->rt_frame_count = 0;

    wpe_reset(&s->wpe);

    memset(s->R_bg_wpd_scan, 0, (size_t)STFT_F * ks2 * sizeof(c64));
    memset(s->R_bg_wpd_locked, 0, (size_t)STFT_F * kl2 * sizeof(c64));
    memset(s->R_nn_locked, 0, (size_t)STFT_F * kl2 * sizeof(c64));
    memset(s->R_echo_1, 0, sizeof(s->R_echo_1));
    memset(s->scan_res_gain, 0, sizeof(s->scan_res_gain));
    memset(s->srp_cov, 0, sizeof(s->srp_cov));
    memset(s->bg_srp_cov, 0, sizeof(s->bg_srp_cov));
    memset(s->w_locked, 0, sizeof(s->w_locked));

    for (int f = 0; f < STFT_F; f++) {
        for (int i = 0; i < M * M; i++) {
            s->R_bg_1[f][i] = c64_scale(s->gamma_diff[f][i], 1e-8);
            s->R_bg_wpe_1[f][i] = s->R_bg_1[f][i];
            s->R_nn_locked_1[f][i] = s->R_bg_1[f][i];
        }
        c64 *Rsc = s->R_bg_wpd_scan + (size_t)f * ks2;
        c64 *Rlk = s->R_bg_wpd_locked + (size_t)f * kl2;
        c64 *Rnn = s->R_nn_locked + (size_t)f * kl2;
        for (int k = 0; k < Ks; k++) Rsc[k * Ks + k] = c64_make(1e-8, 0.0);
        for (int k = 0; k < Kl; k++) Rlk[k * Kl + k] = c64_make(1e-8, 0.0);
        memcpy(Rnn, Rlk, kl2 * sizeof(c64));

        s->scan_echo_ema[f] = 1e-12;
        s->pf_stat_psd[f] = 1e-10;
        s->pf_res_echo_gain[f] = 0.0;
        s->pf_echo_ema[f] = 1e-12;
        s->pf_gain_sm[f] = 1.0;
        s->pf_prev_s2[f] = 1e-10;
        s->rho_blk[f] = 1.0 / (double)M;
        for (int m = 0; m < M; m++) {
            s->a_target[f][m] = c64_make(1.0, 0.0);
            s->w_locked[f][m] = c64_make(1.0 / (double)M, 0.0);
            s->w_omni[f][m] = c64_make(1.0 / (double)M, 0.0);
        }
        compute_blocking_matrix_bin(M, s->a_target[f], s->B_blk[f]);
    }

    s->echo_resid_updates = 0;
    s->bg_updates = 0;
    s->scan_upd_phase = 0;
    s->bg_elevated_frames = 0;
    s->is_locked = false;
    memset(&s->last_doa, 0, sizeof(s->last_doa));
    s->last_off_axis_prob = 0.0;
    s->last_tar_rel = 0.5;
    s->on_axis_hangover = 0;
    s->off_axis_sustained_frames = 0;
    s->w_norm2_med = 1.0 / (double)M;
    s->passive_doa_deg = 0.0;
    s->passive_doa_valid = false;
    s->passive_doa_hold = 0;
    s->tr_bg_sb_cache = 1e-18;
    s->wpe_was_skipped = false;
    s->bg_was_quiet = false;

    spatial_update_scan_weights(s);
}

static void spatial_init(SpatialFrontEnd *s, const ArrayGeometry *geom, BeamformerConfig cfg) {
    memset(s, 0, sizeof(*s));
    s->geom = *geom;
    s->cfg = cfg;
    s->M = geom->num_mics;
    s->K_scan = s->M * cfg.n_scan_lags;
    s->K_locked = s->M * cfg.n_locked_lags;
    int ml = 0;
    for (int i = 0; i < cfg.n_scan_lags; i++) if (cfg.scan_lags[i] > ml) ml = cfg.scan_lags[i];
    for (int i = 0; i < cfg.n_locked_lags; i++) if (cfg.locked_lags[i] > ml) ml = cfg.locked_lags[i];
    s->max_lag = ml;

    rfft_init(&s->fft, STFT_N);
    rfft_init(&s->fft_bg, STFT_N);
    wpe_init(&s->wpe, STFT_F, s->M, cfg.wpe);

#if MAX_MICS <= 4
    s->R_bg_wpd_scan = s->R_bg_wpd_scan_buf;
    s->R_bg_wpd_locked = s->R_bg_wpd_locked_buf;
    s->R_nn_locked = s->R_nn_locked_buf;
#else
    size_t n_sc = (size_t)STFT_F * (size_t)s->K_scan * (size_t)s->K_scan;
    size_t n_lk = (size_t)STFT_F * (size_t)s->K_locked * (size_t)s->K_locked;
    s->R_arena = (c64 *)calloc(n_sc + 2u * n_lk, sizeof(c64));
    s->R_bg_wpd_scan = s->R_arena;
    s->R_bg_wpd_locked = s->R_arena + n_sc;
    s->R_nn_locked = s->R_arena + n_sc + n_lk;
#endif

    /* Exact COLA sqrt-Hann window */
    double hann[STFT_N];
    for (int n = 0; n < STFT_N; n++) {
        hann[n] = 0.5 - 0.5 * cos(2.0 * M_PI * (double)n / (double)STFT_N);
    }
    int ov = STFT_N / STFT_H;
    double mean_den = 0.0;
    for (int k = 0; k < STFT_H; k++) {
        double d = 0.0;
        for (int o = 0; o < ov; o++) d += hann[o * STFT_H + k];
        mean_den += d;
    }
    double scale = sqrt(1.0 / (mean_den / (double)STFT_H));
    for (int n = 0; n < STFT_N; n++) {
        s->win[n] = sqrt(hann[n]) * scale;
        s->win_f[n] = (real_t)s->win[n];
    }

    double d_max = geometry_max_spacing(geom);
    s->alias_fmax_hz = (d_max > 1e-6) ? (0.95 * geom->c_sound / (2.0 * d_max)) : 8000.0;
    s->omni_cross_hz = (d_max > 1e-6) ? (geom->c_sound / (4.0 * d_max)) : 8000.0;
    s->omni_ref_mic = 0;
    double best_r2 = 1e30;
    for (int m = 0; m < s->M; m++) {
        double r2 = geom->pos[m][0] * geom->pos[m][0] + geom->pos[m][1] * geom->pos[m][1];
        if (r2 < best_r2) { best_r2 = r2; s->omni_ref_mic = m; }
    }
    if (s->cfg.doa_fmax_hz > s->alias_fmax_hz) s->cfg.doa_fmax_hz = s->alias_fmax_hz;
    double srp_fmax_hz = (4200.0 < s->alias_fmax_hz) ? 4200.0 : s->alias_fmax_hz;

    s->srp_f0 = s->sb_f0 = s->hb_f0 = STFT_F;
    s->srp_f1 = s->sb_f1 = s->hb_f1 = 0;
    for (int f = 0; f < STFT_F; f++) {
        double hz = (double)f * (double)geom->sample_rate / (double)STFT_N;
        s->freqs[f] = hz;
        if (hz >= 500.0 && hz <= srp_fmax_hz) { if (f < s->srp_f0) s->srp_f0 = f; s->srp_f1 = f + 1; }
        if (hz >= 300.0 && hz <= 3500.0) { if (f < s->sb_f0) s->sb_f0 = f; s->sb_f1 = f + 1; }
        if (hz >= 1200.0 && hz <= 4000.0) { if (f < s->hb_f0) s->hb_f0 = f; s->hb_f1 = f + 1; }

        double ramp = clamp_d((hz - 200.0) / 300.0, 0.0, 1.0);
        /* Frequency-shaped WNG on locked extractor (Chen et al., TASLP 2021): tighter WNG
         * below 1.4 kHz where small-aperture kr << 1 amplifies mic/steering error, full -14 dB
         * spatial nulling above 1.4 kHz. Keep scan beams at original -10 -> -12 dB. */
        double ramp_wng = clamp_d((hz - 300.0) / 1100.0, 0.0, 1.0);
        double wng_l = (1.0 - ramp_wng) * cfg.wng_min_db_low + ramp_wng * cfg.wng_min_db_mid;
        double wng_s = (1.0 - ramp) * (-10.0) + ramp * cfg.wng_min_db_scan;
        s->max_norm2[f] = pow(10.0, -wng_l / 10.0);
        s->max_norm2_scan[f] = pow(10.0, -wng_s / 10.0);
        s->diag_reg[f] = (1.0 - ramp) * cfg.diag_reg_low + ramp * cfg.diag_reg_mid;
    }

    c64 tmp_sv[STFT_F * MAX_MICS];
    for (int b = 0; b < cfg.num_scan_beams; b++) {
        s->scan_azimuths_deg[b] = 360.0 * (double)b / (double)cfg.num_scan_beams;
        geometry_steering_vec(&s->geom, s->freqs, STFT_F, s->scan_azimuths_deg[b], 1.0, tmp_sv);
        for (int f = 0; f < STFT_F; f++) {
            for (int m = 0; m < s->M; m++) s->D_scan[f][b][m] = tmp_sv[f * s->M + m];
        }
    }
    for (int g = 0; g < DOA_GRID_N; g++) {
        s->doa_grid_deg[g] = 5.0 * (double)g;
        geometry_steering_vec(&s->geom, s->freqs, STFT_F, s->doa_grid_deg[g], 1.0, tmp_sv);
        for (int f = 0; f < STFT_F; f++) {
            for (int m = 0; m < s->M; m++) s->D_grid[f][g][m] = tmp_sv[f * s->M + m];
        }
    }
    c64 tmp_gd[STFT_F * MAX_MICS * MAX_MICS];
    geometry_diffuse_coherence(&s->geom, s->freqs, STFT_F, 1e-2, tmp_gd);
    for (int f = 0; f < STFT_F; f++) {
        memcpy(s->gamma_diff[f], &tmp_gd[f * s->M * s->M], (size_t)(s->M * s->M) * sizeof(c64));
    }

    s->delay_frames = (int)llround(cfg.bg_delay_s * (double)geom->sample_rate / (double)STFT_H);
    if (s->delay_frames < 1) s->delay_frames = 1;
    s->ring_len = s->delay_frames + s->max_lag + (int)llround(1.0 * (double)geom->sample_rate / (double)STFT_H);
    if (s->ring_len > STFT_RING_LEN) s->ring_len = STFT_RING_LEN;

    s->hop_ratio = (double)STFT_H / 128.0;
    s->bg_alpha_nom = pow(cfg.bg_smooth, s->hop_ratio);
    s->bg_alpha_clamp = pow(0.992, s->hop_ratio);
    s->bg_alpha_fast = pow(0.94, s->hop_ratio);
    s->bg_alpha_drop = pow(0.95, s->hop_ratio);
    s->bg_elev_thresh = (int)llround(1.10 * (double)geom->sample_rate / (double)STFT_H);
    if (s->bg_elev_thresh < 12) s->bg_elev_thresh = 12;
    s->min_bg_init = (int)llround(20.0 / s->hop_ratio);
    if (s->min_bg_init < 8) s->min_bg_init = 8;
    s->scan_upd_cadence = (int)llround(0.128 * (double)geom->sample_rate / (double)STFT_H);
    if (s->scan_upd_cadence < 2) s->scan_upd_cadence = 2;
    s->srp_cadence = (int)llround(0.064 * (double)geom->sample_rate / (double)STFT_H);
    if (s->srp_cadence < 1) s->srp_cadence = 1;
    s->srp_ema = pow(0.85, s->hop_ratio);
    s->rnn_upd_cadence = (int)llround(0.032 * (double)geom->sample_rate / (double)STFT_H);
    if (s->rnn_upd_cadence < 1) s->rnn_upd_cadence = 1;
    s->locked_w_cadence = (int)llround(0.128 * (double)geom->sample_rate / (double)STFT_H);
    if (s->locked_w_cadence < 2) s->locked_w_cadence = 2;
    s->scan_echo_alpha = pow(0.65, s->hop_ratio);
    s->pf_echo_alpha = pow(0.70, s->hop_ratio);
    s->off_axis_sustained_thresh = (int)llround(1.0 * (double)geom->sample_rate / (double)STFT_H);

    spatial_reset(s);
}

static void spatial_free(SpatialFrontEnd *s) {
    wpe_free(&s->wpe);
#if MAX_MICS > 4
    if (s->R_arena) { free(s->R_arena); s->R_arena = NULL; }
#endif
    s->R_bg_wpd_scan = NULL;
    s->R_bg_wpd_locked = NULL;
    s->R_nn_locked = NULL;
}

#ifndef ASP_DAEMON_ONLY
static void spatial_commit_lock(SpatialFrontEnd *s, const DOAEstimate *est) {
    int M = s->M, Kl = s->K_locked;
    size_t kl2 = (size_t)Kl * (size_t)Kl;
    s->is_locked = true;
    s->last_doa = *est;
    memcpy(s->a_target, est->rtf, sizeof(s->a_target));
    memcpy(s->R_nn_locked, s->R_bg_wpd_locked, (size_t)STFT_F * kl2 * sizeof(c64));
    for (int f = 0; f < STFT_F; f++) {
        compute_blocking_matrix_bin(M, s->a_target[f], s->B_blk[f]);
        memcpy(s->R_nn_locked_1[f], s->R_bg_wpe_1[f], (size_t)(M * M) * sizeof(c64));
    }
    spatial_update_locked_weights(s);
    for (int f = 0; f < STFT_F; f++) {
        double wRw = quad_herm_lower(Kl, s->R_nn_locked + (size_t)f * kl2, s->w_locked[f]);
        s->pf_stat_psd[f] = wRw > 1e-12 ? wRw : 1e-12;
    }
}
#endif

/* Estimate DOA + CW-RTF causally from the raw ring buffer _Y_ring at wake-word trigger. */
static DOAEstimate spatial_lock_from_wakeword(
    SpatialFrontEnd *s,
    int winning_beam_idx,
    int pause_frames_after_peak,
    bool commit
) {
    int M = s->M, Ks = s->K_scan;
    size_t ks2 = (size_t)Ks * (size_t)Ks;
    int ww_frames = (int)llround(s->cfg.ww_window_s * (double)s->geom.sample_rate / (double)STFT_H);
    int end_margin = (int)llround(s->cfg.ww_end_margin_s * (double)s->geom.sample_rate / (double)STFT_H) + pause_frames_after_peak;
    int avail = s->frame_count < (s->ring_len - s->max_lag) ? (int)s->frame_count : (s->ring_len - s->max_lag);
    int max_eo = avail - 8;
    if (max_eo < 0) max_eo = 0;
    int end_offset = end_margin < max_eo ? end_margin : max_eo;
    int n_use = avail - end_offset;
    if (n_use > ww_frames) n_use = ww_frames;
    if (n_use < 4) n_use = 4;
    if (n_use > STFT_RING_LEN) n_use = STFT_RING_LEN;

    int idxs[STFT_RING_LEN];
    for (int k = 0; k < n_use; k++) {
        int idx = (s->ring_ptr - 1 - end_offset - k) % s->ring_len;
        if (idx < 0) idx += s->ring_len;
        idxs[k] = idx;
    }

    /* Frame SNR weights using winning WPD scan beam */
    double bg_win_pwr[STFT_F];
    for (int f = s->sb_f0; f < s->sb_f1; f++) {
        double p = quad_herm_lower(Ks, s->R_bg_wpd_scan + (size_t)f * ks2, s->W_scan[f][winning_beam_idx]);
        bg_win_pwr[f] = p + 1e-15;
    }

    double weights[STFT_RING_LEN];
    int pos_cnt = 0;
    double w_sum = 0.0;
    for (int ti = 0; ti < n_use; ti++) {
        double snr_sum = 0.0;
        for (int f = s->sb_f0; f < s->sb_f1; f++) {
            c64 y_st[MAX_WPD_DIM];
            spatial_stack_from_ring(s, s->Y_ring, idxs[ti], s->cfg.scan_lags, s->cfg.n_scan_lags, f, y_st);
            c64 z = c64_make(0.0, 0.0);
            for (int k = 0; k < Ks; k++) {
                z = c64_add(z, c64_mul_conj_a(s->W_scan[f][winning_beam_idx][k], y_st[k]));
            }
            snr_sum += c64_abs2(z) / bg_win_pwr[f];
        }
        double fsnr = snr_sum / (double)(s->sb_f1 - s->sb_f0);
        double wv = fsnr > 0.8 ? (fsnr - 0.8) : 0.0;
        weights[ti] = wv;
        if (wv > 0.0) pos_cnt++;
        w_sum += wv;
    }
    if (pos_cnt < 6) {
        w_sum = (double)n_use;
        for (int ti = 0; ti < n_use; ti++) weights[ti] = 1.0;
    }
    for (int ti = 0; ti < n_use; ti++) weights[ti] /= (w_sum + 1e-12);

    double spectrum[DOA_GRID_N];
    memset(spectrum, 0, sizeof(spectrum));
    c64 d_cw[STFT_F][MAX_MICS];
    double xi_bins[STFT_F];
    double total_w = 0.0;

    for (int f = 0; f < STFT_F; f++) {
        /* R_ww[f] = sum_t w[t] * y y^H */
        c64 R_ww[MAX_MICS * MAX_MICS];
        memset(R_ww, 0, (size_t)(M * M) * sizeof(c64));
        double p_ww_mean = 0.0;
        for (int ti = 0; ti < n_use; ti++) {
            const c64 *y = s->Y_ring[idxs[ti]][f];
            double wt = weights[ti];
            for (int i = 0; i < M; i++) {
                p_ww_mean += c64_abs2(y[i]);
                for (int j = 0; j < M; j++) {
                    c64 outer = c64_mul_conj_b(y[i], y[j]);
                    R_ww[i * M + j] = c64_add(R_ww[i * M + j], c64_scale(outer, wt));
                }
            }
        }
        p_ww_mean /= (double)(n_use * M);
        if (p_ww_mean < 1e-12) p_ww_mean = 1e-12;

        c64 R_nn[MAX_MICS * MAX_MICS];
        if (s->bg_updates < 5) {
            for (int i = 0; i < M * M; i++) R_nn[i] = c64_scale(s->gamma_diff[f][i], 0.10 * p_ww_mean);
        } else {
            memcpy(R_nn, s->R_bg_1[f], (size_t)(M * M) * sizeof(c64));
        }
        double max_echo_now = 0.0;
        for (int ff = s->sb_f0; ff < s->sb_f1; ff++) {
            if (s->scan_echo_ema[ff] > max_echo_now) max_echo_now = s->scan_echo_ema[ff];
        }
        bool echo_whiten_on = (s->echo_resid_updates > 10 && max_echo_now > 1e-8);
        if (echo_whiten_on) {
            for (int i = 0; i < M * M; i++) {
                R_nn[i] = c64_add(R_nn[i], c64_scale(s->R_echo_1[f][i], 0.5));
            }
        }
        double tr = 0.0;
        for (int i = 0; i < M; i++) tr += R_nn[i * M + i].r;
        tr /= (double)M;
        if (tr < 1e-12) tr = 1e-12;

        c64 R_nn_reg[MAX_MICS * MAX_MICS];
        for (int i = 0; i < M; i++) {
            for (int j = 0; j < M; j++) {
                c64 v = c64_add(
                    c64_scale(R_nn[i * M + j], 1.0 - s->cfg.diffuse_reg),
                    c64_scale(s->gamma_diff[f][i * M + j], s->cfg.diffuse_reg * tr)
                );
                if (i == j) v.r += 0.01 * tr;
                R_nn_reg[i * M + j] = v;
            }
        }

        c64 L[MAX_MICS * MAX_MICS], Li[MAX_MICS * MAX_MICS];
        if (cholesky_herm(M, R_nn_reg, M, L, M) != 0) {
            for (int i = 0; i < M; i++) R_nn_reg[i * M + i].r += 1e-6;
            cholesky_herm(M, R_nn_reg, M, L, M);
        }
        invert_lower(M, L, M, Li, M);

        /* Phi_w = Li * R_ww * Li^H */
        c64 tmpM[MAX_MICS * MAX_MICS], Phi_w[MAX_MICS * MAX_MICS];
        for (int i = 0; i < M; i++) {
            for (int j = 0; j < M; j++) {
                c64 acc = c64_make(0.0, 0.0);
                for (int k = 0; k < M; k++) acc = c64_add(acc, c64_mul(Li[i * M + k], R_ww[k * M + j]));
                tmpM[i * M + j] = acc;
            }
        }
        for (int i = 0; i < M; i++) {
            for (int j = 0; j < M; j++) {
                c64 acc = c64_make(0.0, 0.0);
                for (int k = 0; k < M; k++) acc = c64_add(acc, c64_mul_conj_b(tmpM[i * M + k], Li[j * M + k]));
                Phi_w[i * M + j] = acc;
            }
        }

        double evals[MAX_MICS];
        c64 evecs[MAX_MICS * MAX_MICS];
        eigh_herm(M, Phi_w, M, evals, evecs, M);
        double xi = evals[M - 1] > 1.0 ? (evals[M - 1] - 1.0) : 0.0;
        xi_bins[f] = xi;

        /* vec = L * evecs[:, M-1] */
        double vn2 = 0.0;
        for (int i = 0; i < M; i++) {
            c64 acc = c64_make(0.0, 0.0);
            for (int k = 0; k <= i; k++) acc = c64_add(acc, c64_mul(L[i * M + k], evecs[k * M + (M - 1)]));
            d_cw[f][i] = acc;
            vn2 += c64_abs2(acc);
        }
        if (vn2 > 1e-24) {
            double sc = sqrt((double)M / vn2);
            for (int i = 0; i < M; i++) d_cw[f][i] = c64_scale(d_cw[f][i], sc);
        }

        if (s->freqs[f] >= s->cfg.doa_fmin_hz && s->freqs[f] <= s->cfg.doa_fmax_hz && xi > 0.25) {
            double wf = log1p(xi);
            c64 Phi_reg[MAX_MICS * MAX_MICS], Phi_inv[MAX_MICS * MAX_MICS];
            for (int i = 0; i < M; i++) {
                for (int j = 0; j < M; j++) {
                    c64 v = c64_scale(c64_add(Phi_w[i * M + j], c64_conj(Phi_w[j * M + i])), 0.5);
                    if (i == j) { v.r += 0.05; v.i = 0.0; }
                    Phi_reg[i * M + j] = v;
                }
            }
            if (invert_hpd(M, Phi_reg, M, Phi_inv, M) == 0) {
                for (int g = 0; g < DOA_GRID_N; g++) {
                    c64 dw[MAX_MICS];
                    double dn2 = 0.0;
                    for (int i = 0; i < M; i++) {
                        c64 acc = c64_make(0.0, 0.0);
                        for (int k = 0; k <= i; k++) acc = c64_add(acc, c64_mul(Li[i * M + k], s->D_grid[f][g][k]));
                        dw[i] = acc;
                        dn2 += c64_abs2(acc);
                    }
                    double inv_dn = 1.0 / (sqrt(dn2) + 1e-12);
                    for (int i = 0; i < M; i++) dw[i] = c64_scale(dw[i], inv_dn);

                    double quad = 0.0;
                    for (int i = 0; i < M; i++) {
                        c64 pv = c64_make(0.0, 0.0);
                        for (int j = 0; j < M; j++) pv = c64_add(pv, c64_mul(Phi_inv[i * M + j], dw[j]));
                        quad += dw[i].r * pv.r + dw[i].i * pv.i;
                    }
                    double cap = 1.0 / (quad + 1e-12);
                    spectrum[g] += wf * log(cap > 1e-30 ? cap : 1e-30);
                }
                total_w += wf;
            }
        }
    }

    if (total_w > 0.0) {
        for (int g = 0; g < DOA_GRID_N; g++) spectrum[g] /= total_w;
    }

    int best_g = 0;
    double best_v = spectrum[0];
    double spec_copy[DOA_GRID_N];
    for (int g = 0; g < DOA_GRID_N; g++) {
        spec_copy[g] = spectrum[g];
        if (spectrum[g] > best_v) {
            best_v = spectrum[g];
            best_g = g;
        }
    }
    double ym = spectrum[(best_g - 1 + DOA_GRID_N) % DOA_GRID_N];
    double y0 = spectrum[best_g];
    double yp = spectrum[(best_g + 1) % DOA_GRID_N];
    double den_p = ym - 2.0 * y0 + yp;
    double delta = (fabs(den_p) > 1e-12) ? clamp_d(0.5 * (ym - yp) / den_p, -0.5, 0.5) : 0.0;
    double theta_hat = fmod(s->doa_grid_deg[best_g] + delta * 5.0 + 360.0, 360.0);
    double conf = best_v - median_d(spec_copy, DOA_GRID_N);

    c64 d_geom_flat[STFT_F * MAX_MICS];
    geometry_steering_vec(&s->geom, s->freqs, STFT_F, theta_hat, 1.0, d_geom_flat);
    double kappa_hat = s->geom.diffraction_scale;

    DOAEstimate est;
    memset(&est, 0, sizeof(est));
    est.azimuth_deg = theta_hat;
    est.confidence = conf;

    if (s->cfg.use_cw_rtf) {
        double kappa_fmax = (3500.0 < s->alias_fmax_hz) ? 3500.0 : s->alias_fmax_hz;
        int n_fit = 0;
        for (int f = 0; f < STFT_F; f++) {
            c64 ip = c64_make(0.0, 0.0);
            for (int m = 0; m < M; m++) ip = c64_add(ip, c64_mul_conj_a(d_geom_flat[f * M + m], d_cw[f][m]));
            double ph = -atan2(ip.i, ip.r);
            c64 rot = c64_make(cos(ph), sin(ph));
            for (int m = 0; m < M; m++) d_cw[f][m] = c64_mul(d_cw[f][m], rot);
            if (s->freqs[f] >= 600.0 && s->freqs[f] <= kappa_fmax && xi_bins[f] > 2.0) n_fit++;
        }

        if (n_fit >= 12) {
            double best_ks = -1.0;
            c64 d_k_flat[STFT_F * MAX_MICS];
            for (int ki = 0; ki < 12; ki++) {
                double kv = 1.00 + 0.22 * (double)ki / 11.0;
                geometry_steering_vec(&s->geom, s->freqs, STFT_F, theta_hat, kv, d_k_flat);
                double sc = 0.0;
                for (int f = 0; f < STFT_F; f++) {
                    if (s->freqs[f] < 600.0 || s->freqs[f] > kappa_fmax || xi_bins[f] <= 2.0) continue;
                    c64 ip = c64_make(0.0, 0.0);
                    for (int m = 0; m < M; m++) ip = c64_add(ip, c64_mul_conj_a(d_k_flat[f * M + m], d_cw[f][m]));
                    double coh = c64_abs(ip) / (double)M;
                    sc += xi_bins[f] * coh * coh;
                }
                if (sc > best_ks) {
                    best_ks = sc;
                    kappa_hat = kv;
                }
            }
        }

        c64 d_prior_flat[STFT_F * MAX_MICS];
        geometry_steering_vec(&s->geom, s->freqs, STFT_F, theta_hat, kappa_hat, d_prior_flat);
        for (int f = 0; f < STFT_F; f++) {
            c64 ip = c64_make(0.0, 0.0);
            for (int m = 0; m < M; m++) ip = c64_add(ip, c64_mul_conj_a(d_prior_flat[f * M + m], d_cw[f][m]));
            double ph = -atan2(ip.i, ip.r);
            c64 rot = c64_make(cos(ph), sin(ph));
            double cos_sim = c64_abs(ip) / (double)M;
            double cgate = (s->freqs[f] > 2000.0 && xi_bins[f] > 3.0) ? 0.60 : s->cfg.cw_cos_gate;
            double gam = (s->freqs[f] < 250.0 || cos_sim < cgate)
                             ? 0.0
                             : (xi_bins[f] / (xi_bins[f] + s->cfg.cw_shrinkage_xi0));
            double n2 = 0.0;
            for (int m = 0; m < M; m++) {
                c64 dp = d_prior_flat[f * M + m];
                c64 dc = c64_mul(d_cw[f][m], rot);
                c64 rtf = c64_add(c64_scale(dp, 1.0 - gam), c64_scale(dc, gam));
                est.rtf[f][m] = rtf;
                n2 += c64_abs2(rtf);
            }
            double sc = sqrt((double)M) / (sqrt(n2) + 1e-12);
            for (int m = 0; m < M; m++) est.rtf[f][m] = c64_scale(est.rtf[f][m], sc);
        }
    } else {
        for (int f = 0; f < STFT_F; f++) {
            for (int m = 0; m < M; m++) est.rtf[f][m] = d_geom_flat[f * M + m];
        }
    }
    est.diffraction_scale = kappa_hat;

#ifndef ASP_DAEMON_ONLY
    if (commit) spatial_commit_lock(s, &est);
#else
    (void)commit;
#endif
    return est;
}

/* Estimate DOA + CW-RTF on demand for an external (e.g. local non-Alexa wake word) lock pulse:
 * picks the scan beam with highest recent speech-band SNR over the last ~0.72 s and delegates
 * to spatial_lock_from_wakeword(). */
static DOAEstimate spatial_lock_from_external_trigger(SpatialFrontEnd *s) {
    int B = s->cfg.num_scan_beams;
    int Ks = s->K_scan;
    size_t ks2 = (size_t)Ks * (size_t)Ks;
    int ww_frames = (int)llround(s->cfg.ww_window_s * (double)s->geom.sample_rate / (double)STFT_H);
    int avail = s->frame_count < (s->ring_len - s->max_lag) ? (int)s->frame_count : (s->ring_len - s->max_lag);
    int n_use = avail < ww_frames ? avail : ww_frames;
    if (n_use < 4) {
        DOAEstimate empty;
        memset(&empty, 0, sizeof(empty));
        return empty;
    }
    if (n_use > STFT_RING_LEN) n_use = STFT_RING_LEN;

    int best_b = 0;
    double best_snr = -1.0;
    for (int b = 0; b < B; b++) {
        double bg_p[STFT_F];
        for (int f = s->sb_f0; f < s->sb_f1; f++) {
            bg_p[f] = quad_herm_lower(Ks, s->R_bg_wpd_scan + (size_t)f * ks2, s->W_scan[f][b]) + 1e-15;
        }
        double total_snr = 0.0;
        for (int k = 0; k < n_use; k += 2) {
            int idx = (s->ring_ptr - 1 - k) % s->ring_len;
            if (idx < 0) idx += s->ring_len;
            for (int f = s->sb_f0; f < s->sb_f1; f += 2) {
                c64 y_st[MAX_WPD_DIM];
                spatial_stack_from_ring(s, s->Y_ring, idx, s->cfg.scan_lags, s->cfg.n_scan_lags, f, y_st);
                c64 z = c64_make(0.0, 0.0);
                for (int kk = 0; kk < Ks; kk++) {
                    z = c64_add(z, c64_mul_conj_a(s->W_scan[f][b][kk], y_st[kk]));
                }
                total_snr += c64_abs2(z) / bg_p[f];
            }
        }
        if (total_snr > best_snr) {
            best_snr = total_snr;
            best_b = b;
        }
    }
    return spatial_lock_from_wakeword(s, best_b, 0, false);
}

/* Evaluate 72-angle SRP-PHAT grid on cov over [srp_f0, srp_f1). Returns false when power < 5e-7. */
static bool spatial_eval_srp_grid(
    const SpatialFrontEnd *s,
    const c64 cov[STFT_F][MAX_MICS * MAX_MICS],
    double ref_deg,
    int *best_g_out,
    double *contrast_out,
    double *tar_rel_out
) {
    int M = s->M;
    double srp_pwr = 0.0;
    for (int f = s->srp_f0; f < s->srp_f1; f++) {
        double tr = 0.0;
        for (int m = 0; m < M; m++) tr += cov[f][m * M + m].r;
        srp_pwr += tr / (double)M;
    }
    srp_pwr /= (double)(s->srp_f1 - s->srp_f0);
    if (srp_pwr < 5e-7) {
        return false;
    }

    double srp[DOA_GRID_N];
    memset(srp, 0, sizeof(srp));
    for (int f = s->srp_f0; f < s->srp_f1; f++) {
        c64 Cph[MAX_MICS * MAX_MICS];
        for (int i = 0; i < M * M; i++) {
            double mag = c64_abs(cov[f][i]) + 1e-12;
            Cph[i] = c64_div_real(cov[f][i], mag);
        }
        for (int g = 0; g < DOA_GRID_N; g++) {
            double val = 0.0;
            const c64 *dg = s->D_grid[f][g];
            for (int i = 0; i < M; i++) {
                c64 cd = c64_make(0.0, 0.0);
                for (int j = 0; j < M; j++) cd = c64_add(cd, c64_mul(Cph[i * M + j], dg[j]));
                val += dg[i].r * cd.r + dg[i].i * cd.i;
            }
            srp[g] += val;
        }
    }
    int best_g = 0, tar_g = 0;
    double srp_max = srp[0], mean_s = 0.0, best_tar_d = 999.0;
    double srp_cp[DOA_GRID_N];
    for (int g = 0; g < DOA_GRID_N; g++) {
        srp_cp[g] = srp[g];
        mean_s += srp[g];
        if (srp[g] > srp_max) { srp_max = srp[g]; best_g = g; }
        double ad = fabs(angular_distance_deg(s->doa_grid_deg[g], ref_deg));
        if (ad < best_tar_d) { best_tar_d = ad; tar_g = g; }
    }
    mean_s /= (double)DOA_GRID_N;
    double var_s = 0.0;
    for (int g = 0; g < DOA_GRID_N; g++) var_s += (srp[g] - mean_s) * (srp[g] - mean_s);
    double std_s = sqrt(var_s / (double)DOA_GRID_N);
    double srp_med = median_d(srp_cp, DOA_GRID_N);
    *best_g_out = best_g;
    *contrast_out = (srp_max - srp_med) / (std_s + 1e-6);
    if (tar_rel_out) {
        *tar_rel_out = (srp[tar_g] - srp_med) / (srp_max - srp_med + 1e-9);
    }
    return true;
}

/* Unified ASR-optimal postfilter (shared by sync spatial_process_hop and async spatial_rt_step):
 * - When internal playback is active: double-talk-safe square-root Wiener RES with OA floor.
 * - Always: gentle Rank-1 SDW-MWF with Observation Adding (Wang et al.; Ochiai & Iwamoto,
 *   IEEE/ACM TASLP 2024) + asymmetric temporal gain smoothing to lift low-SNR speech and
 *   suppress off-axis leakage without deleting consonants or introducing musical noise. */
static void spatial_apply_locked_res(
    SpatialFrontEnd *s,
    const c64 Z_bf[STFT_F],
    const double bf_pwr[STFT_F],
    const double phi_res_echo[STFT_F],
    const double p_tar[STFT_F],
    bool echo_active,
    c64 S_hat[STFT_F]
) {
    double G_r[STFT_F], G_sm[STFT_F];

    if (echo_active) {
        /* Double-talk-safe reference-driven square-root Wiener RES with OA floor
         * (Ochiai & Iwamoto, IEEE/ACM TASLP 2024). */
        for (int f = 0; f < STFT_F; f++) {
            double zp = bf_pwr[f] + 1e-15;
            double pt = p_tar[f];
            double fl_base = s->freqs[f] < 250.0 ? s->cfg.locked_res_floor_low : s->cfg.locked_res_floor_mid;
            double fl = fl_base + (0.45 - fl_base) * pt;
            if (fl < fl_base) fl = fl_base;
            double eff_phi = phi_res_echo[f] * (1.0 - 0.45 * pt);
            double num = zp > eff_phi ? (zp - eff_phi) : 0.0;
            G_r[f] = clamp_d(sqrt(num / zp), fl, 1.0);
        }
    } else {
        /* Noise-level-gated Rank-1 SDW-MWF + Observation Adding (Wang et al.; Ochiai & Iwamoto,
         * IEEE/ACM TASLP 2024): pure linear bypass (G=1.0) in quiet rooms & quiet lead-ins
         * (preserving AGC noise floor and consonant attacks), ramping smoothly into gentle
         * SDW-MWF only when post-beamformer stationary noise floor is elevated. */
        double stat_sb = 0.0;
        for (int f = s->sb_f0; f < s->sb_f1; f++) stat_sb += s->pf_stat_psd[f];
        stat_sb /= (double)(s->sb_f1 - s->sb_f0);
        double nr_wet = clamp_d((stat_sb - 1.2e-6) / 2.8e-6, 0.0, 1.0);
        if (nr_wet <= 1e-4) {
            for (int f = 0; f < STFT_F; f++) {
                s->pf_gain_sm[f] = 0.25 * s->pf_gain_sm[f] + 0.75;
                S_hat[f] = Z_bf[f];
                s->pf_prev_s2[f] = bf_pwr[f];
            }
            return;
        }
        for (int f = 0; f < STFT_F; f++) {
            double zp = bf_pwr[f] + 1e-15;
            double phi_n = s->pf_stat_psd[f] + 1e-15;
            double gamma_post = zp / phi_n;
            double inst_xi = gamma_post > 1.0 ? (gamma_post - 1.0) : 0.0;
            double xi = 0.85 * (s->pf_prev_s2[f] / phi_n) + 0.15 * inst_xi;
            if (xi < 0.0) xi = 0.0;
            double mu = (s->freqs[f] >= 300.0 && s->freqs[f] <= 3500.0) ? 0.34 : 0.60;
            double g_sdw = xi / (xi + mu);
            const double omega_oa = 0.24;
            double g_full = clamp_d((1.0 - omega_oa) * g_sdw + omega_oa, omega_oa, 1.0);
            G_r[f] = (1.0 - nr_wet) + nr_wet * g_full;
        }
    }

    G_sm[0] = G_r[0];
    G_sm[STFT_F - 1] = G_r[STFT_F - 1];
    for (int f = 1; f < STFT_F - 1; f++) {
        G_sm[f] = 0.2 * G_r[f - 1] + 0.6 * G_r[f] + 0.2 * G_r[f + 1];
    }
    for (int f = 0; f < STFT_F; f++) {
        double a_t = (G_sm[f] > s->pf_gain_sm[f]) ? 0.25 : 0.72;
        s->pf_gain_sm[f] = a_t * s->pf_gain_sm[f] + (1.0 - a_t) * G_sm[f];
        S_hat[f] = c64_scale(Z_bf[f], s->pf_gain_sm[f]);
        s->pf_prev_s2[f] = s->pf_gain_sm[f] * s->pf_gain_sm[f] * bf_pwr[f];
    }
}

/* ============================================================================
 * Async 3-Thread Spatial Helpers (strictly partitioned mutable state!)
 *   Thread 0 (RT): spatial_rt_step() + spatial_apply_lock_payload()
 *   Thread 1 (BG): spatial_bg_step() + spatial_prepare_lock_payload()
 * ============================================================================ */

typedef struct {
    DOAEstimate doa;
    c64 a_target[STFT_F][MAX_MICS];
    c64 B_blk[STFT_F][MAX_MICS * MAX_MICS];
    c64 R_nn_locked[STFT_F * MAX_WPD_DIM * MAX_WPD_DIM];
    c64 R_nn_locked_1[STFT_F][MAX_MICS * MAX_MICS];
    c64 w_locked[STFT_F][MAX_WPD_DIM];
    double rho_blk[STFT_F];
    double pf_stat_psd[STFT_F];
    double w_norm2_med;
} SpatialLockPayload;

/* Precompute full locked-beam WPD weights on Thread 1 so Thread 0 applies lock in <0.05 ms! */
static void spatial_prepare_lock_payload(
    const SpatialFrontEnd *s,
    const DOAEstimate *est,
    SpatialLockPayload *out
) {
    int M = s->M, Kl = s->K_locked;
    size_t kl2 = (size_t)Kl * (size_t)Kl;
    out->doa = *est;
    memcpy(out->a_target, est->rtf, sizeof(out->a_target));
    memcpy(out->R_nn_locked, s->R_bg_wpd_locked, (size_t)STFT_F * kl2 * sizeof(c64));

    double norms[STFT_F];
    int n_sb = 0;
    for (int f = 0; f < STFT_F; f++) {
        compute_blocking_matrix_bin(M, out->a_target[f], out->B_blk[f]);
        memcpy(out->R_nn_locked_1[f], s->R_bg_wpe_1[f], (size_t)(M * M) * sizeof(c64));

        const c64 *Rnn_f = out->R_nn_locked + (size_t)f * kl2;
        solve_wng_wpd_bin(Kl, M, 1, Rnn_f, out->a_target[f], s->max_norm2[f],
                          s->diag_reg[f], s->gamma_diff[f], s->cfg.diffuse_reg, out->w_locked[f]);

        double wRw = quad_herm_lower(Kl, Rnn_f, out->w_locked[f]);
        double tr_BRB = spatial_trace_brb(M, out->R_nn_locked_1[f], out->B_blk[f]);
        out->rho_blk[f] = clamp_d(wRw / (tr_BRB + 1e-15), 0.02, 2.5);
        out->pf_stat_psd[f] = wRw > 1e-12 ? wRw : 1e-12;

        if (s->freqs[f] >= 400.0 && s->freqs[f] <= 3500.0) {
            double n2 = 0.0;
            for (int k = 0; k < Kl; k++) n2 += c64_abs2(out->w_locked[f][k]);
            norms[n_sb++] = n2;
        }
    }
    out->w_norm2_med = median_d(norms, n_sb);
}

/* Fast memcpy-only lock commit on Thread 0 (zero Cholesky solves!).
 * When keep_pf_stat is true (regime-shift bootstrap), keeps existing lock target & pf_stat_psd. */
static void spatial_apply_lock_payload(SpatialFrontEnd *s, const SpatialLockPayload *pl, bool keep_pf_stat) {
    int M = s->M, Kl = s->K_locked;
    size_t kl2 = (size_t)Kl * (size_t)Kl;
    if (!keep_pf_stat) {
        s->is_locked = true;
        s->last_doa = pl->doa;
        memcpy(s->a_target, pl->a_target, sizeof(s->a_target));
        memcpy(s->B_blk, pl->B_blk, sizeof(s->B_blk));
        memcpy(s->pf_stat_psd, pl->pf_stat_psd, sizeof(s->pf_stat_psd));
    }
    memcpy(s->R_nn_locked, pl->R_nn_locked, (size_t)STFT_F * kl2 * sizeof(c64));
    for (int f = 0; f < STFT_F; f++) {
        memcpy(s->R_nn_locked_1[f], pl->R_nn_locked_1[f], (size_t)(M * M) * sizeof(c64));
    }
    memcpy(s->w_locked, pl->w_locked, sizeof(s->w_locked));
    memcpy(s->rho_blk, pl->rho_blk, sizeof(s->rho_blk));
    s->w_norm2_med = pl->w_norm2_med;
}

static void spatial_stack_from_rt_ring(
    const SpatialFrontEnd *s,
    int base_ptr,
    const int *lags,
    int n_lags,
    int f,
    c64 *out
) {
    int M = s->M;
    for (int t = 0; t < n_lags; t++) {
        int idx = (base_ptr - lags[t]) & 15;
        const c64 *src = s->Z_wpe_rt_ring[idx][f];
        for (int m = 0; m < M; m++) out[t * M + m] = src[m];
    }
}

/* Thread 0 (Real-Time Audio Fast Path):
 * Runs STFT + WPE + Locked WPD (or omni fallback) + iFFT -> target_audio.
 * Exclusively accesses RT-owned fields; reads bg snapshots passed in by value. */
static void spatial_rt_step(
    SpatialFrontEnd *s,
    const double *mics_hop,
    const double *echo_hop,
    bool freeze_bg,
    bool skip_wpe,
    int64_t bg_updates_snap,
    int64_t echo_resid_updates_snap,
    const c64 w_omni_snap[STFT_F][MAX_MICS],
    double tr_bg_sb_snap,
    int *boot_req_out, /* 0=none, 1=full boot, 2=0.25 blend */
    c64 Y_out[STFT_F][MAX_MICS],
    c64 Y_wpe_out[STFT_F][MAX_MICS],
    double echo_pwr_out[STFT_F],
    double *target_audio
) {
    int M = s->M, Kl = s->K_locked;
    *boot_req_out = 0;

    /* Shift STFT input windows & compute rfft */
    memmove(&s->in_buf[0][0], &s->in_buf[STFT_H][0], (size_t)((STFT_N - STFT_H) * MAX_MICS) * sizeof(double));
    for (int n = 0; n < STFT_H; n++) {
        for (int m = 0; m < M; m++) s->in_buf[STFT_N - STFT_H + n][m] = mics_hop[n * M + m];
    }

    real_t win_in[STFT_N];
    c64 fft_tmp[STFT_F];
    for (int m = 0; m < M; m++) {
        for (int n = 0; n < STFT_N; n++) win_in[n] = (real_t)(s->in_buf[n][m] * s->win[n]);
        rfft_forward(&s->fft, win_in, fft_tmp);
        for (int f = 0; f < STFT_F; f++) Y_out[f][m] = fft_tmp[f];
    }

    memset(echo_pwr_out, 0, STFT_F * sizeof(double));
    if (echo_hop != NULL) {
        double e_peak = 0.0;
        for (int i = 0; i < STFT_H * M; i++) {
            double ae = fabs(echo_hop[i]);
            if (ae > e_peak) e_peak = ae;
        }
        if (e_peak > 0.0) s->echo_active_hops = STFT_N / STFT_H;
        if (s->echo_active_hops > 0) {
            memmove(&s->echo_in_buf[0][0], &s->echo_in_buf[STFT_H][0], (size_t)((STFT_N - STFT_H) * MAX_MICS) * sizeof(double));
            for (int n = 0; n < STFT_H; n++) {
                for (int m = 0; m < M; m++) s->echo_in_buf[STFT_N - STFT_H + n][m] = echo_hop[n * M + m];
            }
            for (int m = 0; m < M; m++) {
                for (int n = 0; n < STFT_N; n++) win_in[n] = (real_t)(s->echo_in_buf[n][m] * s->win[n]);
                rfft_forward(&s->fft, win_in, fft_tmp);
                for (int f = 0; f < STFT_F; f++) echo_pwr_out[f] += (double)c64_abs2(fft_tmp[f]);
            }
            for (int f = 0; f < STFT_F; f++) echo_pwr_out[f] /= (double)M;
            if (e_peak == 0.0) s->echo_active_hops--;
        }
    }

    if (s->cfg.use_wpe && !skip_wpe) {
        if (s->wpe_was_skipped) {
            memset(s->wpe.ring, 0, sizeof(s->wpe.ring));
            s->wpe_was_skipped = false;
        }
        /* Gate WPE RLS adaptation only during active playback residual echo so tonal
         * music residuals do not train G into subtracting speech harmonics. */
        bool wpe_adapt = (s->echo_active_hops == 0);
        wpe_process_frame(&s->wpe, Y_out, Y_wpe_out, wpe_adapt);
    } else {
        if (skip_wpe) s->wpe_was_skipped = true;
        memcpy(Y_wpe_out, Y_out, (size_t)STFT_F * MAX_MICS * sizeof(c64));
    }

    int cur_rt = s->rt_ring_ptr;
    for (int f = 0; f < STFT_F; f++) {
        for (int m = 0; m < M; m++) s->Z_wpe_rt_ring[cur_rt][f][m] = Y_wpe_out[f][m];
    }
    s->rt_ring_ptr = (cur_rt + 1) & 15;
    s->rt_frame_count++;

    c64 S_hat[STFT_F];
    if (s->is_locked && !skip_wpe) {
        double srp_a = s->srp_ema, srp_oma = 1.0 - srp_a;
        for (int f = s->srp_f0; f < s->srp_f1; f++) {
            for (int i = 0; i < M; i++) {
                for (int j = 0; j < M; j++) {
                    c64 o = c64_mul_conj_b(Y_out[f][i], Y_out[f][j]);
                    s->srp_cov[f][i * M + j] = c64_add(c64_scale(s->srp_cov[f][i * M + j], srp_a), c64_scale(o, srp_oma));
                }
            }
        }

        if (s->rt_frame_count % s->srp_cadence == 0) {
            int best_g = 0;
            double srp_contrast = 0.0, tar_rel = 0.0;
            if (freeze_bg || !spatial_eval_srp_grid(s, (const c64 (*)[MAX_MICS * MAX_MICS])s->srp_cov, s->last_doa.azimuth_deg, &best_g, &srp_contrast, &tar_rel)) {
                s->last_off_axis_prob *= 0.5;
                if (s->on_axis_hangover > 0) s->on_axis_hangover--;
            } else {
                s->last_tar_rel = clamp_d(tar_rel, 0.0, 1.0);
                double ang_off = fabs(angular_distance_deg(s->doa_grid_deg[best_g], s->last_doa.azimuth_deg));
                if (srp_contrast > 1.15 && (ang_off < 35.0 || tar_rel > 0.82)) {
                    s->last_off_axis_prob = 0.0;
                    s->on_axis_hangover = 4;
                } else if (srp_contrast > 1.45 && ang_off > 45.0 && tar_rel < 0.60) {
                    s->last_off_axis_prob = clamp_d((ang_off - 42.0) / 35.0, 0.0, 1.0);
                    if (s->on_axis_hangover > 0) s->on_axis_hangover--;
                } else {
                    s->last_off_axis_prob *= 0.85;
                    if (s->on_axis_hangover > 0) s->on_axis_hangover--;
                }
            }
        }

        c64 Z_bf[STFT_F];
        double bf_pwr[STFT_F], p_tar[STFT_F], hb_ratios[STFT_F];
        int n_hb = 0;
        double bb_tar_sum = 0.0;
        int Bm = M - 1;
        c64 Y_cur_lock[STFT_F][MAX_WPD_DIM];

        for (int f = 0; f < STFT_F; f++) {
            spatial_stack_from_rt_ring(s, cur_rt, s->cfg.locked_lags, s->cfg.n_locked_lags, f, Y_cur_lock[f]);
            c64 z = c64_make(0.0, 0.0);
            for (int k = 0; k < Kl; k++) z = c64_add(z, c64_mul_conj_a(s->w_locked[f][k], Y_cur_lock[f][k]));
            Z_bf[f] = z;
            bf_pwr[f] = c64_abs2(z);

            double blk_p = 0.0;
            for (int col = 0; col < Bm; col++) {
                c64 ub = c64_make(0.0, 0.0);
                for (int m = 0; m < M; m++) ub = c64_add(ub, c64_mul_conj_a(s->B_blk[f][m * Bm + col], Y_wpe_out[f][m]));
                blk_p += c64_abs2(ub);
            }
            double phi_blk_net = s->rho_blk[f] * blk_p - s->cfg.pf_target_leak * bf_pwr[f];
            if (phi_blk_net < 0.0) phi_blk_net = 0.0;
            double ref_n = s->pf_stat_psd[f] > (0.7 * phi_blk_net) ? s->pf_stat_psd[f] : (0.7 * phi_blk_net);
            double pt = clamp_d((bf_pwr[f] / (ref_n + 1e-15) - 1.3) / 3.0, 0.0, 1.0);
            if (s->last_off_axis_prob > 0.35 && s->on_axis_hangover == 0) {
                pt *= (1.0 - 0.85 * s->last_off_axis_prob);
            }
            p_tar[f] = pt;
            if (f >= s->sb_f0 && f < s->sb_f1) bb_tar_sum += pt;
            if (f >= s->hb_f0 && f < s->hb_f1) {
                hb_ratios[n_hb++] = bf_pwr[f] / (s->rho_blk[f] * blk_p + 1e-15);
            }
        }
        double broadband_tar = bb_tar_sum / (double)(s->sb_f1 - s->sb_f0);
        double spatial_ratio_med = median_d(hb_ratios, n_hb);

        double max_pf_ec = 0.0;
        for (int f = 0; f < STFT_F; f++) if (s->pf_echo_ema[f] > max_pf_ec) max_pf_ec = s->pf_echo_ema[f];
        bool echo_now_active = (echo_resid_updates_snap > 5) && (max_pf_ec > 1e-8);
        if (echo_now_active) s->on_axis_hangover = 0;

        bool is_unnulled = s->w_norm2_med < (1.5 / (double)M);
        bool pure_off_axis = (s->last_off_axis_prob > 0.55) && (s->last_tar_rel < 0.40) && (s->on_axis_hangover == 0);
        if (pure_off_axis && !freeze_bg) s->off_axis_sustained_frames++;
        else s->off_axis_sustained_frames = 0;
        bool sustained_off_axis = s->off_axis_sustained_frames >= s->off_axis_sustained_thresh;

        /* Regime-Shift Bootstrap check (signals caller if rare BG covariance copy needed) */
        if (s->cfg.track_rnn_when_locked && !freeze_bg && bg_updates_snap > s->min_bg_init) {
            if (s->rt_frame_count % s->locked_w_cadence == 0) {
                double tr_nn_sb = 0.0;
                for (int f = s->sb_f0; f < s->sb_f1; f++) {
                    double tn = 0.0;
                    for (int m = 0; m < M; m++) tn += s->R_nn_locked_1[f][m * M + m].r;
                    tr_nn_sb += tn / (double)M;
                }
                tr_nn_sb = tr_nn_sb / (double)(s->sb_f1 - s->sb_f0) + 1e-18;
                double ratio = tr_bg_sb_snap / tr_nn_sb;
                bool needs_boot = (ratio > 2.2 && (is_unnulled || echo_now_active)) || (ratio > 3.5 && sustained_off_axis);
                if (needs_boot && s->on_axis_hangover == 0) {
                    *boot_req_out = 1;
                } else if (ratio < 0.20) {
                    *boot_req_out = 2;
                }
            }
        }

        /* Double-talk-safe off-axis R_nn_locked tracking */
        bool unnulled_new = pure_off_axis && is_unnulled;
        bool on_axis_speaking = (s->on_axis_hangover > 0) || ((spatial_ratio_med > 1.40) && !unnulled_new);
        if (s->cfg.track_rnn_when_locked && !freeze_bg && !on_axis_speaking && s->rt_frame_count > s->max_lag) {
            double base_step = (s->last_off_axis_prob > 0.55)
                                   ? (0.03 * s->hop_ratio)
                                   : (1.0 - pow(s->cfg.locked_rnn_alpha, s->hop_ratio));
            if (s->rt_frame_count % s->rnn_upd_cadence == 0) {
                double sc_huber = 1.0;
                if (s->last_off_axis_prob < 0.55) {
                    double py = 0.0, pr = 0.0;
                    for (int f = s->sb_f0; f < s->sb_f1; f++) {
                        for (int m = 0; m < M; m++) {
                            py += c64_abs2(Y_wpe_out[f][m]);
                            pr += s->R_nn_locked_1[f][m * M + m].r;
                        }
                    }
                    py = py / (double)((s->sb_f1 - s->sb_f0) * M) + 1e-18;
                    pr = pr / (double)((s->sb_f1 - s->sb_f0) * M) + 1e-15;
                    if (py > 3.0 * pr) sc_huber = sqrt(3.0 * pr / py);
                }
                double h2 = sc_huber * sc_huber;

                size_t kl2 = (size_t)Kl * (size_t)Kl;
                for (int f = 0; f < STFT_F; f++) {
                    double ntw = (1.0 - p_tar[f]) * (1.0 - p_tar[f]);
                    if (broadband_tar > 0.25 && s->last_off_axis_prob < 0.40) {
                        ntw = (p_tar[f] > 0.08) ? 0.0 : (ntw * 0.12);
                    }
                    double st2 = (double)s->rnn_upd_cadence * base_step * ntw;
                    if (st2 > 0.12) st2 = 0.12;
                    if (st2 <= 0.0) continue;
                    double oms = 1.0 - st2;
                    real_t r_oms = (real_t)oms;
                    real_t r_st2_h2 = (real_t)(st2 * h2);
                    bf_herm_rank1_lower(Kl, s->R_nn_locked + (size_t)f * kl2, Y_cur_lock[f], r_oms, r_st2_h2);
                    for (int i = 0; i < M; i++) {
                        for (int j = 0; j < M; j++) {
                            c64 o = c64_scale(c64_mul_conj_b(Y_wpe_out[f][i], Y_wpe_out[f][j]), h2);
                            s->R_nn_locked_1[f][i * M + j] = c64_add(c64_scale(s->R_nn_locked_1[f][i * M + j], oms), c64_scale(o, st2));
                        }
                    }
                }
            }
            if (s->rt_frame_count % s->locked_w_cadence == 0) {
                spatial_update_locked_weights(s);
            }
        }

        /* Stationary PSD + residual echo coupling */
        double stat_rate = ((s->last_off_axis_prob > 0.5) ? 0.08 : 0.04) * s->hop_ratio;
        if (stat_rate > 0.16) stat_rate = 0.16;
        double ec_rate = 0.06 * s->hop_ratio;
        if (ec_rate > 0.12) ec_rate = 0.12;

        double max_ec_now = 0.0;
        double phi_res_echo[STFT_F];
        for (int f = 0; f < STFT_F; f++) {
            double ntw = (1.0 - p_tar[f]) * (1.0 - p_tar[f]);
            if (!on_axis_speaking) {
                double ss = stat_rate * ntw;
                s->pf_stat_psd[f] = (1.0 - ss) * s->pf_stat_psd[f] + ss * bf_pwr[f];
            }
            s->pf_echo_ema[f] = s->pf_echo_alpha * s->pf_echo_ema[f] + (1.0 - s->pf_echo_alpha) * echo_pwr_out[f];
            if (s->pf_echo_ema[f] > max_ec_now) max_ec_now = s->pf_echo_ema[f];
            if (s->pf_echo_ema[f] > 1e-9 && !on_axis_speaking) {
                double ecs = ec_rate * ntw;
                double ic = clamp_d(bf_pwr[f] / (s->pf_echo_ema[f] + 1e-12), 0.0, 0.5);
                s->pf_res_echo_gain[f] = (1.0 - ecs) * s->pf_res_echo_gain[f] + ecs * ic;
            }
            phi_res_echo[f] = s->cfg.pf_res_echo_scale * s->pf_res_echo_gain[f] * s->pf_echo_ema[f];
        }

        bool res_on = s->cfg.use_locked_res && echo_resid_updates_snap > 5 && max_ec_now > 1e-8;
        spatial_apply_locked_res(s, Z_bf, bf_pwr, phi_res_echo, p_tar, res_on, S_hat);
    } else {
        for (int f = 0; f < STFT_F; f++) {
            c64 z = c64_make(0.0, 0.0);
            for (int m = 0; m < M; m++) z = c64_add(z, c64_mul_conj_a(w_omni_snap[f][m], Y_wpe_out[f][m]));
            S_hat[f] = z;
        }
    }

    real_t ifft_tmp[STFT_N];
    rfft_inverse(&s->fft, S_hat, ifft_tmp);
    bf_ola_mac(s->out_ola, ifft_tmp, s->win_f, STFT_N);
    for (int n = 0; n < STFT_H; n++) target_audio[n] = (double)s->out_ola[n];
    memmove(s->out_ola, s->out_ola + STFT_H, (STFT_N - STFT_H) * sizeof(real_t));
    memset(s->out_ola + (STFT_N - STFT_H), 0, STFT_H * sizeof(real_t));
}

/* Thread 1 (Background Covariance + 8-Beam Scanner):
 * Exclusively accesses BG-owned fields (Y_ring, Z_wpe_ring, R_bg_*, W_scan, scan_ola, fft_bg). */
static void spatial_bg_step(
    SpatialFrontEnd *s,
    const c64 Y[STFT_F][MAX_MICS],
    const c64 Y_wpe[STFT_F][MAX_MICS],
    const double echo_pwr[STFT_F],
    bool freeze_bg,
    bool quiet_idle,
    bool is_locked_snap,
    int on_axis_hangover_snap,
    double *scan_audio,
    bool *w_omni_updated_out,
    double *tr_bg_sb_out,
    double *passive_doa_deg_out,
    bool *passive_doa_valid_out
) {
    int M = s->M, B = s->cfg.num_scan_beams, Ks = s->K_scan, Kl = s->K_locked;
    *w_omni_updated_out = false;

    int cur_ptr = s->ring_ptr;
    for (int f = 0; f < STFT_F; f++) {
        for (int m = 0; m < M; m++) {
            s->Y_ring[cur_ptr][f][m] = Y[f][m];
            s->Z_wpe_ring[cur_ptr][f][m] = Y_wpe[f][m];
        }
        s->echo_pwr_ring[cur_ptr][f] = echo_pwr[f];
    }
    s->ring_ptr = (cur_ptr + 1) % s->ring_len;
    s->frame_count++;

    /* 1. Delayed Huber-robust background covariance update */
    if (!freeze_bg && s->frame_count > (s->delay_frames + s->max_lag)) {
        int old_ptr = (cur_ptr - s->delay_frames) % s->ring_len;
        if (old_ptr < 0) old_ptr += s->ring_len;

        s->bg_updates++;
        double p_cur_bb = 0.0, p_bg_bb = 0.0, echo_old_bb = 0.0;
        int n_sb = s->sb_f1 - s->sb_f0;
        for (int f = s->sb_f0; f < s->sb_f1; f++) {
            double pc = 0.0, pb = 0.0;
            for (int m = 0; m < M; m++) {
                pc += c64_abs2(s->Y_ring[old_ptr][f][m]);
                pb += s->R_bg_1[f][m * M + m].r;
            }
            p_cur_bb += pc / (double)M + 1e-18;
            pb /= (double)M;
            p_bg_bb += pb > 1e-15 ? pb : 1e-15;
            echo_old_bb += s->echo_pwr_ring[old_ptr][f];
        }
        p_cur_bb /= (double)n_sb;
        p_bg_bb /= (double)n_sb;
        echo_old_bb /= (double)n_sb;
        bool echo_old_active = echo_old_bb > 1e-7;

        double amp_scale = 1.0;
        double alpha;
        if (s->bg_updates > s->min_bg_init) {
            double ratio_bb = p_cur_bb / (p_bg_bb + 1e-15);
            if (is_locked_snap && !echo_old_active && on_axis_hangover_snap > 0 && ratio_bb > 1.5) {
                amp_scale = sqrt(1.5 / ratio_bb);
                alpha = s->bg_alpha_clamp;
            } else if (ratio_bb > 2.5) {
                s->bg_elevated_frames++;
                if (s->bg_elevated_frames >= s->bg_elev_thresh) {
                    alpha = s->bg_alpha_fast;
                } else {
                    amp_scale = sqrt(2.5 / ratio_bb);
                    alpha = s->bg_alpha_clamp;
                }
            } else {
                s->bg_elevated_frames = s->bg_elevated_frames > 3 ? (s->bg_elevated_frames - 3) : 0;
                alpha = (ratio_bb < 0.25) ? s->bg_alpha_drop : s->bg_alpha_nom;
            }
        } else {
            alpha = 1.0 - 1.0 / (double)(s->bg_updates + 1);
        }
        double oma = 1.0 - alpha;
        double sc2 = amp_scale * amp_scale;

        double a_ec = 0.0, a_sc = 0.0;
        if (echo_old_active) {
            s->echo_resid_updates++;
            double a1 = pow(0.992, s->hop_ratio);
            double a2 = 1.0 - 1.0 / (double)(s->echo_resid_updates + 2);
            a_ec = a1 < a2 ? a1 : a2;
            a_sc = pow(0.96, s->hop_ratio);
        }

        bool do_wpd_bg = (s->bg_updates <= s->min_bg_init) || ((s->bg_updates & 1) == 0);
        double alpha_w = (s->bg_updates <= s->min_bg_init) ? alpha : (alpha * alpha);
        double oma_w_sc2 = (1.0 - alpha_w) * sc2;
        real_t r_alpha_w = (real_t)alpha_w;
        real_t r_oma_w_sc2 = (real_t)oma_w_sc2;
        size_t ks2 = (size_t)Ks * (size_t)Ks;
        size_t kl2 = (size_t)Kl * (size_t)Kl;
        for (int f = 0; f < STFT_F; f++) {
            const c64 *yo = s->Y_ring[old_ptr][f];
            const c64 *yow = s->Z_wpe_ring[old_ptr][f];

            for (int i = 0; i < M; i++) {
                for (int j = 0; j < M; j++) {
                    c64 o1 = c64_scale(c64_mul_conj_b(yo[i], yo[j]), sc2);
                    c64 ow1 = c64_scale(c64_mul_conj_b(yow[i], yow[j]), sc2);
                    s->R_bg_1[f][i * M + j] = c64_add(c64_scale(s->R_bg_1[f][i * M + j], alpha), c64_scale(o1, oma));
                    s->R_bg_wpe_1[f][i * M + j] = c64_add(c64_scale(s->R_bg_wpe_1[f][i * M + j], alpha), c64_scale(ow1, oma));
                    if (echo_old_active) {
                        s->R_echo_1[f][i * M + j] = c64_add(c64_scale(s->R_echo_1[f][i * M + j], a_ec), c64_scale(o1, 1.0 - a_ec));
                    }
                }
            }
            if (do_wpd_bg || echo_old_active) {
                c64 y_sc[MAX_WPD_DIM];
                spatial_stack_from_ring(s, s->Y_ring, old_ptr, s->cfg.scan_lags, s->cfg.n_scan_lags, f, y_sc);
                if (do_wpd_bg) {
                    c64 y_lk[MAX_WPD_DIM];
                    spatial_stack_from_ring(s, s->Z_wpe_ring, old_ptr, s->cfg.locked_lags, s->cfg.n_locked_lags, f, y_lk);
                    bf_herm_rank1_lower(Ks, s->R_bg_wpd_scan + (size_t)f * ks2, y_sc, r_alpha_w, r_oma_w_sc2);
                    bf_herm_rank1_lower(Kl, s->R_bg_wpd_locked + (size_t)f * kl2, y_lk, r_alpha_w, r_oma_w_sc2);
                }
                if (echo_old_active) {
                    double e_old_f = s->echo_pwr_ring[old_ptr][f] + 1e-12;
                    for (int b = 0; b < B; b++) {
                        c64 z = c64_make(0.0, 0.0);
                        for (int k = 0; k < Ks; k++) {
                            z = c64_add(z, c64_mul_conj_a(s->W_scan[f][b][k], c64_scale(y_sc[k], amp_scale)));
                        }
                        double ic = clamp_d(c64_abs2(z) / e_old_f, 0.0, 0.5);
                        s->scan_res_gain[f][b] = a_sc * s->scan_res_gain[f][b] + (1.0 - a_sc) * ic;
                    }
                }
            }
        }

        int scan_cad = quiet_idle ? (s->scan_upd_cadence * 4) : s->scan_upd_cadence;
        if ((s->bg_updates <= s->min_bg_init && ((s->bg_updates & 1) == 0 || s->bg_updates == s->min_bg_init))
            || (s->bg_updates % scan_cad == 0)) {
            spatial_update_scan_weights(s);
            *w_omni_updated_out = true;
        }
    }

    /* Publish speech-band background trace for Thread 0's regime-shift bootstrap check */
    double tr_bg_sb = 0.0;
    for (int f = s->sb_f0; f < s->sb_f1; f++) {
        double tb = 0.0;
        for (int m = 0; m < M; m++) tb += s->R_bg_wpe_1[f][m * M + m].r;
        tr_bg_sb += tb / (double)M;
    }
    *tr_bg_sb_out = tr_bg_sb / (double)(s->sb_f1 - s->sb_f0) + 1e-18;

    /* Quiet-room idle gate: skip 8-beam WPD apply, 8x iFFT, and SRP-PHAT while room is silent */
    if (quiet_idle) {
        if (!s->bg_was_quiet) {
            memset(s->scan_ola, 0, sizeof(s->scan_ola));
            s->bg_was_quiet = true;
        }
        s->passive_doa_valid = false;
        s->passive_doa_hold = 0;
        if (passive_doa_deg_out) *passive_doa_deg_out = s->passive_doa_deg;
        if (passive_doa_valid_out) *passive_doa_valid_out = false;
        return;
    }
    s->bg_was_quiet = false;

    /* 2. Apply B adaptive scan beams on raw ring _Y_ring (+ Scan RES if ref active) */
    c64 Z_scan[MAX_SCAN_BEAMS][Z_SCAN_STRIDE];
    double max_scan_ec = 0.0;
    int sc_idx[MAX_WPD_TAPS];
    int n_sl = s->cfg.n_scan_lags;
    for (int t = 0; t < n_sl; t++) {
        int idx = (cur_ptr - s->cfg.scan_lags[t]) % s->ring_len;
        if (idx < 0) idx += s->ring_len;
        sc_idx[t] = idx;
    }
    for (int f = 0; f < STFT_F; f++) {
        s->scan_echo_ema[f] = s->scan_echo_alpha * s->scan_echo_ema[f] + (1.0 - s->scan_echo_alpha) * echo_pwr[f];
        if (s->scan_echo_ema[f] > max_scan_ec) max_scan_ec = s->scan_echo_ema[f];
        c64 y_cur_sc[MAX_WPD_DIM];
        for (int t = 0; t < n_sl; t++) {
            const c64 *src = s->Y_ring[sc_idx[t]][f];
            for (int m = 0; m < M; m++) y_cur_sc[t * M + m] = src[m];
        }
#if BF_HAVE_FP16
        if (Ks == 12) {
#if defined(__GNUC__) || defined(__clang__)
            if (f + 1 < STFT_F) __builtin_prefetch(&s->W_scan_f16[f + 1][0][0][0], 0, 0);
#endif
            bf_scan_beams_bin_f16(B, s->W_scan_f16[f], y_cur_sc, Z_scan, f);
        } else
#endif
        {
            bf_scan_beams_bin(B, Ks, s->W_scan[f], y_cur_sc, Z_scan, f);
        }
    }
    if (s->echo_resid_updates > 5 && max_scan_ec > 1e-8) {
        double G_res[STFT_F], G_sm[STFT_F];
        for (int b = 0; b < B; b++) {
            for (int f = 0; f < STFT_F; f++) {
                double phi_r = 1.25 * s->scan_res_gain[f][b] * s->scan_echo_ema[f];
                double zp = c64_abs2(Z_scan[b][f]) + 1e-15;
                double fl = s->freqs[f] < 250.0 ? 0.04 : 0.16;
                double g = (zp > phi_r) ? ((zp - phi_r) / zp) : 0.0;
                G_res[f] = clamp_d(g, fl, 1.0);
            }
            G_sm[0] = G_res[0];
            G_sm[STFT_F - 1] = G_res[STFT_F - 1];
            for (int f = 1; f < STFT_F - 1; f++) {
                G_sm[f] = 0.2 * G_res[f - 1] + 0.6 * G_res[f] + 0.2 * G_res[f + 1];
            }
            for (int f = 0; f < STFT_F; f++) Z_scan[b][f] = c64_scale(Z_scan[b][f], G_sm[f]);
        }
    }
    real_t ifft_tmp[STFT_N];
    {
        int b = 0;
        for (; b + 4 <= B; b += 4) {
            real_t t0[STFT_N], t1[STFT_N], t2[STFT_N], t3[STFT_N];
            rfft_inverse_x4(&s->fft_bg, Z_scan[b], Z_scan[b + 1], Z_scan[b + 2], Z_scan[b + 3], t0, t1, t2, t3);
            real_t *ts[4] = { t0, t1, t2, t3 };
            for (int u = 0; u < 4; u++) {
                int bi = b + u;
                bf_ola_mac(s->scan_ola[bi], ts[u], s->win_f, STFT_N);
                for (int n = 0; n < STFT_H; n++) scan_audio[n * B + bi] = (double)s->scan_ola[bi][n];
                memmove(s->scan_ola[bi], s->scan_ola[bi] + STFT_H, (size_t)(STFT_N - STFT_H) * sizeof(real_t));
                memset(s->scan_ola[bi] + (STFT_N - STFT_H), 0, (size_t)STFT_H * sizeof(real_t));
            }
        }
        for (; b < B; b++) {
            rfft_inverse(&s->fft_bg, Z_scan[b], ifft_tmp);
            bf_ola_mac(s->scan_ola[b], ifft_tmp, s->win_f, STFT_N);
            for (int n = 0; n < STFT_H; n++) scan_audio[n * B + b] = (double)s->scan_ola[b][n];
            memmove(s->scan_ola[b], s->scan_ola[b] + STFT_H, (size_t)(STFT_N - STFT_H) * sizeof(real_t));
            memset(s->scan_ola[b] + (STFT_N - STFT_H), 0, (size_t)STFT_H * sizeof(real_t));
        }
    }

    /* 3. Passive SRP-PHAT DOA on Thread 1 for Room Compass before first wake / while idle */
    if (!freeze_bg && max_scan_ec <= 1e-8) {
        double srp_a = s->srp_ema, srp_oma = 1.0 - srp_a;
        for (int f = s->srp_f0; f < s->srp_f1; f++) {
            for (int i = 0; i < M; i++) {
                for (int j = 0; j < M; j++) {
                    c64 o = c64_mul_conj_b(Y[f][i], Y[f][j]);
                    s->bg_srp_cov[f][i * M + j] = c64_add(
                        c64_scale(s->bg_srp_cov[f][i * M + j], srp_a),
                        c64_scale(o, srp_oma));
                }
            }
        }
        if (s->frame_count % s->srp_cadence == 0) {
            int best_g = 0;
            double srp_contrast = 0.0;
            if (spatial_eval_srp_grid(s, (const c64 (*)[MAX_MICS * MAX_MICS])s->bg_srp_cov, 0.0, &best_g, &srp_contrast, NULL)
                && srp_contrast > 1.35) {
                s->passive_doa_deg = s->doa_grid_deg[best_g];
                s->passive_doa_valid = true;
                s->passive_doa_hold = (int)(188 / s->srp_cadence);
                if (s->passive_doa_hold < 1) s->passive_doa_hold = 1;
            } else if (s->passive_doa_hold > 0) {
                s->passive_doa_hold--;
                if (s->passive_doa_hold == 0) s->passive_doa_valid = false;
            }
        }
    } else if (s->passive_doa_hold > 0) {
        s->passive_doa_hold--;
        if (s->passive_doa_hold == 0) s->passive_doa_valid = false;
    }
    if (passive_doa_deg_out) *passive_doa_deg_out = s->passive_doa_deg;
    if (passive_doa_valid_out) *passive_doa_valid_out = s->passive_doa_valid;
}


#ifndef ASP_DAEMON_ONLY
/* Synchronous single-thread hop: delegates directly to spatial_rt_step + spatial_bg_step. */
static void spatial_process_hop(
    SpatialFrontEnd *s,
    const double *mics_hop,
    const double *echo_hop,
    bool freeze_bg,
    double *scan_audio,
    double *target_audio
) {
    c64 Y[STFT_F][MAX_MICS];
    c64 Y_wpe[STFT_F][MAX_MICS];
    double echo_pwr[STFT_F];
    int boot_req = 0;

    spatial_rt_step(s, mics_hop, echo_hop, freeze_bg, false,
                    s->bg_updates, s->echo_resid_updates,
                    (const c64 (*)[MAX_MICS])s->w_omni, s->tr_bg_sb_cache, &boot_req,
                    Y, Y_wpe, echo_pwr, target_audio);

    bool w_omni_upd = false;
    double tr_bg_sb = s->tr_bg_sb_cache;
    spatial_bg_step(s, Y, Y_wpe, echo_pwr, freeze_bg, false,
                    s->is_locked, s->on_axis_hangover,
                    scan_audio, &w_omni_upd, &tr_bg_sb, NULL, NULL);
    s->tr_bg_sb_cache = tr_bg_sb;

    if (boot_req == 1 && s->is_locked) {
        size_t kl2 = (size_t)s->K_locked * (size_t)s->K_locked;
        memcpy(s->R_nn_locked, s->R_bg_wpd_locked, (size_t)STFT_F * kl2 * sizeof(c64));
        for (int f = 0; f < STFT_F; f++) {
            memcpy(s->R_nn_locked_1[f], s->R_bg_wpe_1[f], (size_t)(s->M * s->M) * sizeof(c64));
        }
        spatial_update_locked_weights(s);
    } else if (boot_req == 2 && s->is_locked) {
        size_t kl2 = (size_t)s->K_locked * (size_t)s->K_locked;
        size_t tot_kl = (size_t)STFT_F * kl2;
        for (size_t k = 0; k < tot_kl; k++) {
            s->R_nn_locked[k].r = (real_t)(0.75 * s->R_nn_locked[k].r + 0.25 * s->R_bg_wpd_locked[k].r);
            s->R_nn_locked[k].i = (real_t)(0.75 * s->R_nn_locked[k].i + 0.25 * s->R_bg_wpd_locked[k].i);
        }
        for (int f = 0; f < STFT_F; f++) {
            for (int k = 0; k < s->M * s->M; k++) {
                s->R_nn_locked_1[f][k] = c64_add(c64_scale(s->R_nn_locked_1[f][k], 0.75), c64_scale(s->R_bg_wpe_1[f][k], 0.25));
            }
        }
        spatial_update_locked_weights(s);
    }
}
#endif

#endif /* ECHO_BEAMFORMER_C */
