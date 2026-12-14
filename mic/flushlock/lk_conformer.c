/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * lk_conformer.c — Zero-dependency C11 + ARMv8 NEON/SDOT streaming LiveKit Standard Conformer
 *                  wake-word engine.
 *
 * Executes any calibrated LiveKit v2 Standard Conformer model packed via tools/export_lkww.py:
 *   - 512-pt radix-2 FFT log-mel frontend (40 mels, 400-sample right-aligned Hann, hop=160)
 *   - 3x causal stride-2 depthwise-separable Conv2d subsampling (8x downsampling -> T=1/80 ms)
 *   - 4 causal Conformer blocks (d=144, 4 heads, RoPE cache=32, k=15 GLU depthwise conv)
 *   - 16-frame Conv1d (with bit-exact incremental conv0 cache) + 4-head self-attention head
 *
 * Zero heap allocation in the per-chunk inference path and <4 KiB stack usage. Supports FP32,
 * FP16 (NEON vcvt_f32_f16 + vfmaq_f32), and per-row symmetric INT8 (ARMv8.2-A SDOT vdotq_s32
 * with dynamic per-vector symmetric INT8 activation quantization).
 */
#ifndef ECHO_LK_CONFORMER_C
#define ECHO_LK_CONFORMER_C

#include "common.h"
#include "fft.c"

#if defined(__BYTE_ORDER__) && defined(__ORDER_LITTLE_ENDIAN__)
_Static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__, "lk_conformer requires little-endian");
#endif

#if defined(__aarch64__) && (defined(__ARM_NEON) || defined(__ARM_NEON__)) && !defined(FL_FORCE_SCALAR)
#include <arm_neon.h>
#define LK_HAVE_NEON 1
#if defined(__ARM_FEATURE_DOTPROD)
#define LK_HAVE_SDOT 1
#else
#define LK_HAVE_SDOT 0
#endif
#else
#define LK_HAVE_NEON 0
#define LK_HAVE_SDOT 0
#endif

#define LKWW_MAGIC      0x57574B4Cu /* "LKWW" in little-endian */
#define LKWW_VERSION    1u
#define LKWW_FLAG_FP16  (1u << 0)
#define LKWW_FLAG_INT8  (1u << 1)
#define LKWW_HDR_BYTES  80u

#define LK_CHUNK        1280
#define LK_N_FFT        512
#define LK_N_BINS       (LK_N_FFT / 2 + 1) /* 257 */
#define LK_WIN_LEN      400
#define LK_HOP_LEN      160
#define LK_TAIL         (LK_N_FFT - LK_HOP_LEN) /* 352 */
#define LK_N_MELS       40
#define LK_SUB_C        64
#define LK_SUB_F1       20
#define LK_SUB_F2       10
#define LK_SUB_F3       5
#define LK_D_MODEL      144
#define LK_N_LAYERS     4
#define LK_N_HEADS      4
#define LK_D_HEAD       (LK_D_MODEL / LK_N_HEADS) /* 36 */
#define LK_FF_MULT      2
#define LK_FF_DIM       (LK_D_MODEL * LK_FF_MULT) /* 288 */
#define LK_CONV_K       15
#define LK_LEFT_CTX     32
#define LK_ENC_DIM      96
#define LK_N_CTX        16
#define LK_HEAD_DIM     128
#define LK_HEAD_BLOCKS  2
#define LK_HEAD_CONVS   (1 + LK_HEAD_BLOCKS) /* 3 */
#define LK_HEAD_HEADS   4
#define LK_HEAD_DHEAD   (LK_HEAD_DIM / LK_HEAD_HEADS) /* 32 */
#define LK_WARMUP_STEPS 25 /* 2.0 s @ 80 ms/chunk */
#define LK_MAX_K        (3 * LK_HEAD_DIM) /* 384 */

_Static_assert(LK_SUB_C * LK_SUB_F3 <= LK_MAX_K, "lin K fits LK_MAX_K");
_Static_assert(LK_FF_DIM <= LK_MAX_K, "ff K fits LK_MAX_K");
_Static_assert(3 * LK_ENC_DIM <= LK_MAX_K, "head conv0 K fits LK_MAX_K");
_Static_assert(3 * LK_HEAD_DIM <= LK_MAX_K, "head conv K fits LK_MAX_K");

typedef enum {
    LK_DTYPE_FP32 = 0,
    LK_DTYPE_FP16 = 1,
    LK_DTYPE_INT8 = 2,
} LKDtype;

typedef struct {
    const void *data;    /* float*, uint16_t*, or int8_t* */
    const float *scales; /* per-row scales[M] when LK_DTYPE_INT8, else NULL */
} LKMat;

typedef struct {
    const float *ff1_ln_w, *ff1_ln_b;
    LKMat ff1_w1;
    const float *ff1_b1;
    LKMat ff1_w2;
    const float *ff1_b2;

    const float *ln_att_w, *ln_att_b;
    LKMat qkv_w;
    const float *qkv_b;
    LKMat o_w;
    const float *o_b;

    const float *ln_conv_w, *ln_conv_b;
    LKMat pw1_w;
    const float *pw1_b;
    const float *dw_w, *dw_b; /* [D_MODEL, CONV_K] FP32 */
    const float *conv_norm_w, *conv_norm_b;
    LKMat pw2_w;
    const float *pw2_b;

    const float *ff2_ln_w, *ff2_ln_b;
    LKMat ff2_w1;
    const float *ff2_b1;
    LKMat ff2_w2;
    const float *ff2_b2;

    const float *ln_out_w, *ln_out_b;
} LKBlockWeights;

/* Persistent streaming state carried across 80 ms chunks (~143 KiB). */
typedef struct {
    float audio[LK_TAIL];
    float sub0[LK_N_MELS];                  /* [1, 40, 1] */
    float sub1[LK_SUB_C * LK_SUB_F1];       /* [64, 20, 1] */
    float sub2[LK_SUB_C * LK_SUB_F2];       /* [64, 10, 1] */
    float k_cache[LK_N_LAYERS][LK_N_HEADS][LK_LEFT_CTX][LK_D_HEAD];
    float v_cache[LK_N_LAYERS][LK_N_HEADS][LK_LEFT_CTX][LK_D_HEAD];
    float conv_cache[LK_N_LAYERS][LK_D_MODEL][LK_CONV_K - 1];
    float ctx[LK_N_CTX - 1][LK_ENC_DIM];
    float head_conv0[LK_N_CTX][LK_HEAD_DIM]; /* cached pre-LN head.conv.0 output */
    bool head_conv0_valid;
    uint64_t step;
} LKCoreState;

/* Shared activation scratch kept off the pthread stack (~105 KiB). */
typedef struct {
    float x[LK_TAIL + LK_CHUNK];
    float sub0_out[LK_SUB_C][LK_SUB_F1][4];
    float sub1_out[LK_SUB_C * LK_SUB_F2 * 2];
    float sub2_out[LK_SUB_C * LK_SUB_F3];
    float dw_out[LK_SUB_F2 * 2][LK_SUB_C];
    float pw_tmp[LK_SUB_F2 * 2][LK_SUB_C];
    float win[LK_N_CTX][LK_ENC_DIM];
    float pad0[LK_N_CTX + 2][LK_ENC_DIM];
    float buf_a[LK_N_CTX + 2][LK_HEAD_DIM];
    float buf_b[LK_N_CTX + 2][LK_HEAD_DIM];
    float qkv[LK_N_CTX][3 * LK_HEAD_DIM];
    float attn_cat[LK_N_CTX][LK_HEAD_DIM];
    float proj[LK_N_CTX][LK_HEAD_DIM];
} LKScratch;

typedef struct {
    uint8_t *owned_buf;
    size_t owned_len;
    bool valid;
    LKDtype dtype;

    float mel_floor;
    float mel_offset;
    float mel_scale;
    float default_threshold;

    /* Frontend precomputed tables */
    RealFFTPlan fft512;
    float hann[LK_WIN_LEN];
    const float *fb; /* [LK_N_MELS][LK_N_BINS] FP32 */
    int fb_lo[LK_N_MELS];
    int fb_hi[LK_N_MELS];
    float rope_cos[LK_LEFT_CTX + 1][LK_D_HEAD / 2];
    float rope_sin[LK_LEFT_CTX + 1][LK_D_HEAD / 2];

    /* Subsampling */
    LKMat sub0_w;
    const float *sub0_b;
    LKMat sub2_w;
    const float *sub2_b;
    LKMat sub3_w;
    const float *sub3_b;
    LKMat sub5_w;
    const float *sub5_b;
    LKMat sub6_w;
    const float *sub6_b;
    LKMat lin_w;
    const float *lin_b;

    /* Conformer blocks */
    LKBlockWeights blocks[LK_N_LAYERS];

    /* Encoder output + norm */
    LKMat enc_out_w;
    const float *enc_out_b;
    const float *norm_w, *norm_b;

    /* Classifier head */
    LKMat head_conv_w[LK_HEAD_CONVS];
    const float *head_conv_b[LK_HEAD_CONVS];
    const float *head_ln_w[LK_HEAD_CONVS]; /* [LK_N_CTX][LK_HEAD_DIM] */
    const float *head_ln_b[LK_HEAD_CONVS];
    LKMat head_attn_in_w;
    const float *head_attn_in_b;
    LKMat head_attn_out_w;
    const float *head_attn_out_b;
    const float *head_attn_norm_w, *head_attn_norm_b;
    const float *head_out_w, *head_out_b;

    /* Pre-warmed 2.0 s silence state (copied on reset for instant warm start) */
    LKCoreState warm_state;
} LKModel;

/* ---- Portable IEEE-754 binary16 -> binary32 conversion (scalar fallback) ---- */
static inline float lk_f16_to_f32_scalar(uint16_t h) {
    uint32_t sign = (uint32_t)(h & 0x8000u) << 16;
    uint32_t exp = (uint32_t)(h >> 10) & 0x1Fu;
    uint32_t mant = (uint32_t)(h & 0x03FFu);
    uint32_t bits;
    if (exp == 0u) {
        if (mant == 0u) {
            bits = sign;
        } else {
            exp = 127u - 14u;
            while ((mant & 0x0400u) == 0u) {
                mant <<= 1;
                exp--;
            }
            mant &= 0x03FFu;
            bits = sign | (exp << 23) | (mant << 13);
        }
    } else if (exp == 31u) {
        bits = sign | 0x7F800000u | (mant << 13);
    } else {
        bits = sign | ((exp + (127u - 15u)) << 23) | (mant << 13);
    }
    float out;
    memcpy(&out, &bits, sizeof(out));
    return out;
}

static inline float lk_mat_at_rc(LKMat m, LKDtype dt, size_t row, size_t cols, size_t col) {
    size_t idx = row * cols + col;
    if (dt == LK_DTYPE_INT8)
        return (float)((const int8_t *)m.data)[idx] * m.scales[row];
    if (dt == LK_DTYPE_FP16)
        return lk_f16_to_f32_scalar(((const uint16_t *)m.data)[idx]);
    return ((const float *)m.data)[idx];
}

static uint64_t lk_fnv1a_64(const uint8_t *data, size_t len) {
    uint64_t h = 0xCBF29CE484222325ULL;
    for (size_t i = 0; i < len; i++) {
        h ^= (uint64_t)data[i];
        h *= 0x100000001B3ULL;
    }
    return h;
}

static inline uint16_t lk_rd_u16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t lk_rd_u32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static inline uint64_t lk_rd_u64(const uint8_t *p) {
    return (uint64_t)lk_rd_u32(p) | ((uint64_t)lk_rd_u32(p + 4) << 32);
}

static inline float lk_rd_f32(const uint8_t *p) {
    uint32_t u = lk_rd_u32(p);
    float f;
    memcpy(&f, &u, sizeof(f));
    return f;
}

static inline float lk_sigmoid(float x) {
    if (x >= 0.0f) {
        float e = expf(-x);
        return 1.0f / (1.0f + e);
    }
    float e = expf(x);
    return e / (1.0f + e);
}

static inline float lk_silu(float x) {
    return x * lk_sigmoid(x);
}

static bool lk_check_f32_finite(const float *p, size_t count) {
    for (size_t i = 0; i < count; i++) {
        if (!isfinite(p[i]))
            return false;
    }
    return true;
}

static bool lk_check_mat_valid(LKMat m, size_t rows, size_t cols, LKDtype dt) {
    size_t count = rows * cols;
    if (dt == LK_DTYPE_INT8) {
        if (!m.scales)
            return false;
        for (size_t r = 0; r < rows; r++) {
            if (!(m.scales[r] >= 0.0f && isfinite(m.scales[r])))
                return false;
        }
        return true;
    }
    if (dt == LK_DTYPE_FP16) {
        const uint16_t *w16 = (const uint16_t *)m.data;
        for (size_t i = 0; i < count; i++) {
            if ((w16[i] & 0x7C00u) == 0x7C00u)
                return false;
        }
        return true;
    }
    return lk_check_f32_finite((const float *)m.data, count);
}

static bool lk_core_state_finite(const LKCoreState *c) {
    if (!lk_check_f32_finite(c->audio, LK_TAIL))
        return false;
    if (!lk_check_f32_finite(c->sub0, LK_N_MELS))
        return false;
    if (!lk_check_f32_finite(c->sub1, LK_SUB_C * LK_SUB_F1))
        return false;
    if (!lk_check_f32_finite(c->sub2, LK_SUB_C * LK_SUB_F2))
        return false;
    if (!lk_check_f32_finite(&c->k_cache[0][0][0][0],
                             (size_t)LK_N_LAYERS * LK_N_HEADS * LK_LEFT_CTX * LK_D_HEAD))
        return false;
    if (!lk_check_f32_finite(&c->v_cache[0][0][0][0],
                             (size_t)LK_N_LAYERS * LK_N_HEADS * LK_LEFT_CTX * LK_D_HEAD))
        return false;
    if (!lk_check_f32_finite(&c->conv_cache[0][0][0],
                             (size_t)LK_N_LAYERS * LK_D_MODEL * (LK_CONV_K - 1)))
        return false;
    if (!lk_check_f32_finite(&c->ctx[0][0], (size_t)(LK_N_CTX - 1) * LK_ENC_DIM))
        return false;
    if (c->head_conv0_valid &&
        !lk_check_f32_finite(&c->head_conv0[0][0], (size_t)LK_N_CTX * LK_HEAD_DIM))
        return false;
    return true;
}

/* ---- Dynamic per-vector symmetric INT8 quantization (for W8A8 SDOT) ---- */
static inline float lk_quantize_vec_i8(const float *x, int K, int8_t *xq) {
    float amax = 0.0f;
#if LK_HAVE_NEON
    float32x4_t vm = vdupq_n_f32(0.0f);
    int k = 0;
    for (; k + 4 <= K; k += 4)
        vm = vmaxq_f32(vm, vabsq_f32(vld1q_f32(x + k)));
    amax = vmaxvq_f32(vm);
    for (; k < K; k++) {
        float a = fabsf(x[k]);
        if (!isfinite(a))
            return NAN;
        if (a > amax)
            amax = a;
    }
    if (!isfinite(amax))
        return NAN;
#else
    for (int k = 0; k < K; k++) {
        float a = fabsf(x[k]);
        if (!isfinite(a))
            return NAN;
        if (a > amax)
            amax = a;
    }
#endif
    if (amax <= 1e-12f) {
        memset(xq, 0, (size_t)K);
        return 0.0f;
    }
    float sx = amax * (1.0f / 127.0f);
    float inv_sx = 127.0f / amax;
#if LK_HAVE_NEON
    float32x4_t vinv = vdupq_n_f32(inv_sx);
    int32x4_t vhi = vdupq_n_s32(127);
    int32x4_t vlo = vdupq_n_s32(-127);
    int i = 0;
    for (; i + 16 <= K; i += 16) {
        int32x4_t q0 = vmaxq_s32(vlo, vminq_s32(vhi, vcvtnq_s32_f32(vmulq_f32(vld1q_f32(x + i + 0), vinv))));
        int32x4_t q1 = vmaxq_s32(vlo, vminq_s32(vhi, vcvtnq_s32_f32(vmulq_f32(vld1q_f32(x + i + 4), vinv))));
        int32x4_t q2 = vmaxq_s32(vlo, vminq_s32(vhi, vcvtnq_s32_f32(vmulq_f32(vld1q_f32(x + i + 8), vinv))));
        int32x4_t q3 = vmaxq_s32(vlo, vminq_s32(vhi, vcvtnq_s32_f32(vmulq_f32(vld1q_f32(x + i + 12), vinv))));
        int16x8_t p0 = vcombine_s16(vqmovn_s32(q0), vqmovn_s32(q1));
        int16x8_t p1 = vcombine_s16(vqmovn_s32(q2), vqmovn_s32(q3));
        vst1q_s8(xq + i, vcombine_s8(vqmovn_s16(p0), vqmovn_s16(p1)));
    }
    for (; i < K; i++) {
        long q = lrintf(x[i] * inv_sx);
        if (q < -127)
            q = -127;
        else if (q > 127)
            q = 127;
        xq[i] = (int8_t)q;
    }
#else
    for (int i = 0; i < K; i++) {
        long q = lrintf(x[i] * inv_sx);
        if (q < -127)
            q = -127;
        else if (q > 127)
            q = 127;
        xq[i] = (int8_t)q;
    }
#endif
    return sx;
}

/* ---- Core NEON / SDOT / Scalar Kernels ---- */

static void lk_layernorm_1d(const float *x, const float *w, const float *b, int n, float *y) {
    float sum = 0.0f;
#if LK_HAVE_NEON
    float32x4_t vs = vdupq_n_f32(0.0f);
    int i = 0;
    for (; i + 4 <= n; i += 4)
        vs = vaddq_f32(vs, vld1q_f32(x + i));
    sum = vaddvq_f32(vs);
    for (; i < n; i++)
        sum += x[i];
#else
    for (int i = 0; i < n; i++)
        sum += x[i];
#endif
    float mean = sum / (float)n;

    float vsum = 0.0f;
#if LK_HAVE_NEON
    float32x4_t vm = vdupq_n_f32(mean);
    float32x4_t vv = vdupq_n_f32(0.0f);
    i = 0;
    for (; i + 4 <= n; i += 4) {
        float32x4_t d = vsubq_f32(vld1q_f32(x + i), vm);
        vv = vfmaq_f32(vv, d, d);
    }
    vsum = vaddvq_f32(vv);
    for (; i < n; i++) {
        float d = x[i] - mean;
        vsum += d * d;
    }
#else
    for (int i = 0; i < n; i++) {
        float d = x[i] - mean;
        vsum += d * d;
    }
#endif
    float inv_std = 1.0f / sqrtf(vsum / (float)n + 1e-5f);

#if LK_HAVE_NEON
    float32x4_t vis = vdupq_n_f32(inv_std);
    i = 0;
    for (; i + 4 <= n; i += 4) {
        float32x4_t d = vsubq_f32(vld1q_f32(x + i), vm);
        float32x4_t nrm = vmulq_f32(d, vis);
        float32x4_t out = vfmaq_f32(vld1q_f32(b + i), nrm, vld1q_f32(w + i));
        vst1q_f32(y + i, out);
    }
    for (; i < n; i++)
        y[i] = (x[i] - mean) * inv_std * w[i] + b[i];
#else
    for (int i = 0; i < n; i++)
        y[i] = (x[i] - mean) * inv_std * w[i] + b[i];
#endif
}

/* Matrix-vector multiply: y[m] = bias[m] + dot(W[m, 0..K-1], x[0..K-1]) */
static void lk_linear_vec(const float *x, LKMat W, const float *bias, int M, int K, LKDtype dt,
                          float *y) {
    if (dt == LK_DTYPE_INT8) {
        int8_t xq[LK_MAX_K];
        float sx = lk_quantize_vec_i8(x, K, xq);
        if (!isfinite(sx)) {
            for (int m = 0; m < M; m++)
                y[m] = NAN;
            return;
        }
        if (sx == 0.0f) {
            if (bias)
                memcpy(y, bias, (size_t)M * sizeof(float));
            else
                memset(y, 0, (size_t)M * sizeof(float));
            return;
        }
        const int8_t *w8 = (const int8_t *)W.data;
        const float *ws = W.scales;
#if LK_HAVE_SDOT
        int m = 0;
        for (; m + 4 <= M; m += 4) {
            const int8_t *r0 = w8 + (size_t)(m + 0) * (size_t)K;
            const int8_t *r1 = w8 + (size_t)(m + 1) * (size_t)K;
            const int8_t *r2 = w8 + (size_t)(m + 2) * (size_t)K;
            const int8_t *r3 = w8 + (size_t)(m + 3) * (size_t)K;
            int32x4_t a0 = vdupq_n_s32(0), a1 = vdupq_n_s32(0);
            int32x4_t a2 = vdupq_n_s32(0), a3 = vdupq_n_s32(0);
            int k = 0;
            for (; k + 16 <= K; k += 16) {
                int8x16_t xv = vld1q_s8(xq + k);
                a0 = vdotq_s32(a0, vld1q_s8(r0 + k), xv);
                a1 = vdotq_s32(a1, vld1q_s8(r1 + k), xv);
                a2 = vdotq_s32(a2, vld1q_s8(r2 + k), xv);
                a3 = vdotq_s32(a3, vld1q_s8(r3 + k), xv);
            }
            int32_t s0 = vaddvq_s32(a0), s1 = vaddvq_s32(a1);
            int32_t s2 = vaddvq_s32(a2), s3 = vaddvq_s32(a3);
            for (; k < K; k++) {
                int32_t xk = xq[k];
                s0 += (int32_t)r0[k] * xk;
                s1 += (int32_t)r1[k] * xk;
                s2 += (int32_t)r2[k] * xk;
                s3 += (int32_t)r3[k] * xk;
            }
            y[m + 0] = (bias ? bias[m + 0] : 0.0f) + (float)s0 * (ws[m + 0] * sx);
            y[m + 1] = (bias ? bias[m + 1] : 0.0f) + (float)s1 * (ws[m + 1] * sx);
            y[m + 2] = (bias ? bias[m + 2] : 0.0f) + (float)s2 * (ws[m + 2] * sx);
            y[m + 3] = (bias ? bias[m + 3] : 0.0f) + (float)s3 * (ws[m + 3] * sx);
        }
        for (; m < M; m++) {
            const int8_t *r0 = w8 + (size_t)m * (size_t)K;
            int32x4_t a0 = vdupq_n_s32(0);
            int k = 0;
            for (; k + 16 <= K; k += 16)
                a0 = vdotq_s32(a0, vld1q_s8(r0 + k), vld1q_s8(xq + k));
            int32_t s0 = vaddvq_s32(a0);
            for (; k < K; k++)
                s0 += (int32_t)r0[k] * (int32_t)xq[k];
            y[m] = (bias ? bias[m] : 0.0f) + (float)s0 * (ws[m] * sx);
        }
#else
        for (int m = 0; m < M; m++) {
            const int8_t *row = w8 + (size_t)m * (size_t)K;
            int32_t acc = 0;
            for (int k = 0; k < K; k++)
                acc += (int32_t)row[k] * (int32_t)xq[k];
            y[m] = (bias ? bias[m] : 0.0f) + (float)acc * (ws[m] * sx);
        }
#endif
        return;
    }

#if LK_HAVE_NEON
    if (dt == LK_DTYPE_FP16) {
        const uint16_t *w16 = (const uint16_t *)W.data;
        int m = 0;
        for (; m + 4 <= M; m += 4) {
            const uint16_t *r0 = w16 + (size_t)(m + 0) * (size_t)K;
            const uint16_t *r1 = w16 + (size_t)(m + 1) * (size_t)K;
            const uint16_t *r2 = w16 + (size_t)(m + 2) * (size_t)K;
            const uint16_t *r3 = w16 + (size_t)(m + 3) * (size_t)K;
            float32x4_t a0 = vdupq_n_f32(0.0f);
            float32x4_t a1 = vdupq_n_f32(0.0f);
            float32x4_t a2 = vdupq_n_f32(0.0f);
            float32x4_t a3 = vdupq_n_f32(0.0f);
            int k = 0;
            for (; k + 8 <= K; k += 8) {
                float32x4_t x0 = vld1q_f32(x + k);
                float32x4_t x1 = vld1q_f32(x + k + 4);

                float16x8_t h0 = vreinterpretq_f16_u16(vld1q_u16(r0 + k));
                a0 = vfmaq_f32(a0, vcvt_f32_f16(vget_low_f16(h0)), x0);
                a0 = vfmaq_f32(a0, vcvt_f32_f16(vget_high_f16(h0)), x1);

                float16x8_t h1 = vreinterpretq_f16_u16(vld1q_u16(r1 + k));
                a1 = vfmaq_f32(a1, vcvt_f32_f16(vget_low_f16(h1)), x0);
                a1 = vfmaq_f32(a1, vcvt_f32_f16(vget_high_f16(h1)), x1);

                float16x8_t h2 = vreinterpretq_f16_u16(vld1q_u16(r2 + k));
                a2 = vfmaq_f32(a2, vcvt_f32_f16(vget_low_f16(h2)), x0);
                a2 = vfmaq_f32(a2, vcvt_f32_f16(vget_high_f16(h2)), x1);

                float16x8_t h3 = vreinterpretq_f16_u16(vld1q_u16(r3 + k));
                a3 = vfmaq_f32(a3, vcvt_f32_f16(vget_low_f16(h3)), x0);
                a3 = vfmaq_f32(a3, vcvt_f32_f16(vget_high_f16(h3)), x1);
            }
            float s0 = vaddvq_f32(a0);
            float s1 = vaddvq_f32(a1);
            float s2 = vaddvq_f32(a2);
            float s3 = vaddvq_f32(a3);
            for (; k < K; k++) {
                float xk = x[k];
                s0 += lk_f16_to_f32_scalar(r0[k]) * xk;
                s1 += lk_f16_to_f32_scalar(r1[k]) * xk;
                s2 += lk_f16_to_f32_scalar(r2[k]) * xk;
                s3 += lk_f16_to_f32_scalar(r3[k]) * xk;
            }
            y[m + 0] = (bias ? bias[m + 0] : 0.0f) + s0;
            y[m + 1] = (bias ? bias[m + 1] : 0.0f) + s1;
            y[m + 2] = (bias ? bias[m + 2] : 0.0f) + s2;
            y[m + 3] = (bias ? bias[m + 3] : 0.0f) + s3;
        }
        for (; m < M; m++) {
            const uint16_t *r0 = w16 + (size_t)m * (size_t)K;
            float32x4_t a0 = vdupq_n_f32(0.0f);
            int k = 0;
            for (; k + 8 <= K; k += 8) {
                float16x8_t h0 = vreinterpretq_f16_u16(vld1q_u16(r0 + k));
                a0 = vfmaq_f32(a0, vcvt_f32_f16(vget_low_f16(h0)), vld1q_f32(x + k));
                a0 = vfmaq_f32(a0, vcvt_f32_f16(vget_high_f16(h0)), vld1q_f32(x + k + 4));
            }
            float s0 = vaddvq_f32(a0);
            for (; k < K; k++)
                s0 += lk_f16_to_f32_scalar(r0[k]) * x[k];
            y[m] = (bias ? bias[m] : 0.0f) + s0;
        }
        return;
    } else {
        const float *wf = (const float *)W.data;
        int m = 0;
        for (; m + 4 <= M; m += 4) {
            const float *r0 = wf + (size_t)(m + 0) * (size_t)K;
            const float *r1 = wf + (size_t)(m + 1) * (size_t)K;
            const float *r2 = wf + (size_t)(m + 2) * (size_t)K;
            const float *r3 = wf + (size_t)(m + 3) * (size_t)K;
            float32x4_t a0 = vdupq_n_f32(0.0f), a1 = vdupq_n_f32(0.0f);
            float32x4_t a2 = vdupq_n_f32(0.0f), a3 = vdupq_n_f32(0.0f);
            int k = 0;
            for (; k + 4 <= K; k += 4) {
                float32x4_t xv = vld1q_f32(x + k);
                a0 = vfmaq_f32(a0, vld1q_f32(r0 + k), xv);
                a1 = vfmaq_f32(a1, vld1q_f32(r1 + k), xv);
                a2 = vfmaq_f32(a2, vld1q_f32(r2 + k), xv);
                a3 = vfmaq_f32(a3, vld1q_f32(r3 + k), xv);
            }
            float s0 = vaddvq_f32(a0), s1 = vaddvq_f32(a1);
            float s2 = vaddvq_f32(a2), s3 = vaddvq_f32(a3);
            for (; k < K; k++) {
                float xk = x[k];
                s0 += r0[k] * xk;
                s1 += r1[k] * xk;
                s2 += r2[k] * xk;
                s3 += r3[k] * xk;
            }
            y[m + 0] = (bias ? bias[m + 0] : 0.0f) + s0;
            y[m + 1] = (bias ? bias[m + 1] : 0.0f) + s1;
            y[m + 2] = (bias ? bias[m + 2] : 0.0f) + s2;
            y[m + 3] = (bias ? bias[m + 3] : 0.0f) + s3;
        }
        for (; m < M; m++) {
            const float *r0 = wf + (size_t)m * (size_t)K;
            float32x4_t a0 = vdupq_n_f32(0.0f);
            int k = 0;
            for (; k + 4 <= K; k += 4)
                a0 = vfmaq_f32(a0, vld1q_f32(r0 + k), vld1q_f32(x + k));
            float s0 = vaddvq_f32(a0);
            for (; k < K; k++)
                s0 += r0[k] * x[k];
            y[m] = (bias ? bias[m] : 0.0f) + s0;
        }
        return;
    }
#else
    for (int m = 0; m < M; m++) {
        float acc = bias ? bias[m] : 0.0f;
        size_t base = (size_t)m * (size_t)K;
        if (dt == LK_DTYPE_FP16) {
            const uint16_t *row = (const uint16_t *)W.data + base;
            for (int k = 0; k < K; k++)
                acc += lk_f16_to_f32_scalar(row[k]) * x[k];
        } else {
            const float *row = (const float *)W.data + base;
            for (int k = 0; k < K; k++)
                acc += row[k] * x[k];
        }
        y[m] = acc;
    }
#endif
}

/*
 * Strided multi-frame linear / zero-im2col Conv1d GEMM:
 *   Y[t * y_stride + m] = bias[m] + dot(W[m, 0..K-1], X[t * x_stride .. t * x_stride + K - 1])
 * Tiles 4 time steps x 2 output rows so each weight vector is loaded once per 4 frames.
 */
static void lk_linear_mat(const float *X, int T, int x_stride, LKMat W, const float *bias, int M,
                          int K, LKDtype dt, float *Y, int y_stride) {
#if LK_HAVE_SDOT
    if (dt == LK_DTYPE_INT8) {
        const int8_t *w8 = (const int8_t *)W.data;
        const float *ws = W.scales;
        int t = 0;
        for (; t + 4 <= T; t += 4) {
            int8_t xq0[LK_MAX_K], xq1[LK_MAX_K], xq2[LK_MAX_K], xq3[LK_MAX_K];
            float sx0 = lk_quantize_vec_i8(X + (size_t)(t + 0) * (size_t)x_stride, K, xq0);
            float sx1 = lk_quantize_vec_i8(X + (size_t)(t + 1) * (size_t)x_stride, K, xq1);
            float sx2 = lk_quantize_vec_i8(X + (size_t)(t + 2) * (size_t)x_stride, K, xq2);
            float sx3 = lk_quantize_vec_i8(X + (size_t)(t + 3) * (size_t)x_stride, K, xq3);
            if (!isfinite(sx0) || !isfinite(sx1) || !isfinite(sx2) || !isfinite(sx3)) {
                for (int tt = 0; tt < 4; tt++)
                    for (int m = 0; m < M; m++)
                        Y[(size_t)(t + tt) * (size_t)y_stride + (size_t)m] = NAN;
                continue;
            }
            float *y0 = Y + (size_t)(t + 0) * (size_t)y_stride;
            float *y1 = Y + (size_t)(t + 1) * (size_t)y_stride;
            float *y2 = Y + (size_t)(t + 2) * (size_t)y_stride;
            float *y3 = Y + (size_t)(t + 3) * (size_t)y_stride;
            int m = 0;
            for (; m + 2 <= M; m += 2) {
                const int8_t *ra = w8 + (size_t)(m + 0) * (size_t)K;
                const int8_t *rb = w8 + (size_t)(m + 1) * (size_t)K;
                int32x4_t aa0 = vdupq_n_s32(0), aa1 = vdupq_n_s32(0);
                int32x4_t aa2 = vdupq_n_s32(0), aa3 = vdupq_n_s32(0);
                int32x4_t ab0 = vdupq_n_s32(0), ab1 = vdupq_n_s32(0);
                int32x4_t ab2 = vdupq_n_s32(0), ab3 = vdupq_n_s32(0);
                int k = 0;
                for (; k + 16 <= K; k += 16) {
                    int8x16_t wa = vld1q_s8(ra + k);
                    int8x16_t wb = vld1q_s8(rb + k);
                    int8x16_t u0 = vld1q_s8(xq0 + k);
                    int8x16_t u1 = vld1q_s8(xq1 + k);
                    int8x16_t u2 = vld1q_s8(xq2 + k);
                    int8x16_t u3 = vld1q_s8(xq3 + k);
                    aa0 = vdotq_s32(aa0, wa, u0);
                    ab0 = vdotq_s32(ab0, wb, u0);
                    aa1 = vdotq_s32(aa1, wa, u1);
                    ab1 = vdotq_s32(ab1, wb, u1);
                    aa2 = vdotq_s32(aa2, wa, u2);
                    ab2 = vdotq_s32(ab2, wb, u2);
                    aa3 = vdotq_s32(aa3, wa, u3);
                    ab3 = vdotq_s32(ab3, wb, u3);
                }
                int32_t sa0 = vaddvq_s32(aa0), sa1 = vaddvq_s32(aa1);
                int32_t sa2 = vaddvq_s32(aa2), sa3 = vaddvq_s32(aa3);
                int32_t sb0 = vaddvq_s32(ab0), sb1 = vaddvq_s32(ab1);
                int32_t sb2 = vaddvq_s32(ab2), sb3 = vaddvq_s32(ab3);
                for (; k < K; k++) {
                    int32_t fa = ra[k], fb = rb[k];
                    sa0 += fa * xq0[k];
                    sa1 += fa * xq1[k];
                    sa2 += fa * xq2[k];
                    sa3 += fa * xq3[k];
                    sb0 += fb * xq0[k];
                    sb1 += fb * xq1[k];
                    sb2 += fb * xq2[k];
                    sb3 += fb * xq3[k];
                }
                float ba = bias ? bias[m + 0] : 0.0f;
                float bb = bias ? bias[m + 1] : 0.0f;
                float wsa = ws[m + 0], wsb = ws[m + 1];
                y0[m + 0] = ba + (float)sa0 * (wsa * sx0);
                y1[m + 0] = ba + (float)sa1 * (wsa * sx1);
                y2[m + 0] = ba + (float)sa2 * (wsa * sx2);
                y3[m + 0] = ba + (float)sa3 * (wsa * sx3);
                y0[m + 1] = bb + (float)sb0 * (wsb * sx0);
                y1[m + 1] = bb + (float)sb1 * (wsb * sx1);
                y2[m + 1] = bb + (float)sb2 * (wsb * sx2);
                y3[m + 1] = bb + (float)sb3 * (wsb * sx3);
            }
            for (; m < M; m++) {
                const int8_t *ra = w8 + (size_t)m * (size_t)K;
                int32_t s0 = 0, s1 = 0, s2 = 0, s3 = 0;
                for (int k = 0; k < K; k++) {
                    int32_t fa = ra[k];
                    s0 += fa * xq0[k];
                    s1 += fa * xq1[k];
                    s2 += fa * xq2[k];
                    s3 += fa * xq3[k];
                }
                float ba = bias ? bias[m] : 0.0f;
                float wsa = ws[m];
                y0[m] = ba + (float)s0 * (wsa * sx0);
                y1[m] = ba + (float)s1 * (wsa * sx1);
                y2[m] = ba + (float)s2 * (wsa * sx2);
                y3[m] = ba + (float)s3 * (wsa * sx3);
            }
        }
        for (; t < T; t++)
            lk_linear_vec(X + (size_t)t * (size_t)x_stride, W, bias, M, K, LK_DTYPE_INT8,
                          Y + (size_t)t * (size_t)y_stride);
        return;
    }
#endif
#if LK_HAVE_NEON
    if (dt == LK_DTYPE_FP16) {
        const uint16_t *w16 = (const uint16_t *)W.data;
        int t = 0;
        for (; t + 4 <= T; t += 4) {
            const float *x0 = X + (size_t)(t + 0) * (size_t)x_stride;
            const float *x1 = X + (size_t)(t + 1) * (size_t)x_stride;
            const float *x2 = X + (size_t)(t + 2) * (size_t)x_stride;
            const float *x3 = X + (size_t)(t + 3) * (size_t)x_stride;
            float *y0 = Y + (size_t)(t + 0) * (size_t)y_stride;
            float *y1 = Y + (size_t)(t + 1) * (size_t)y_stride;
            float *y2 = Y + (size_t)(t + 2) * (size_t)y_stride;
            float *y3 = Y + (size_t)(t + 3) * (size_t)y_stride;
            int m = 0;
            for (; m + 2 <= M; m += 2) {
                const uint16_t *ra = w16 + (size_t)(m + 0) * (size_t)K;
                const uint16_t *rb = w16 + (size_t)(m + 1) * (size_t)K;
                float32x4_t aa0 = vdupq_n_f32(0.0f), aa1 = vdupq_n_f32(0.0f);
                float32x4_t aa2 = vdupq_n_f32(0.0f), aa3 = vdupq_n_f32(0.0f);
                float32x4_t ab0 = vdupq_n_f32(0.0f), ab1 = vdupq_n_f32(0.0f);
                float32x4_t ab2 = vdupq_n_f32(0.0f), ab3 = vdupq_n_f32(0.0f);
                int k = 0;
                for (; k + 8 <= K; k += 8) {
                    float16x8_t ha = vreinterpretq_f16_u16(vld1q_u16(ra + k));
                    float32x4_t wa_lo = vcvt_f32_f16(vget_low_f16(ha));
                    float32x4_t wa_hi = vcvt_f32_f16(vget_high_f16(ha));

                    float16x8_t hb = vreinterpretq_f16_u16(vld1q_u16(rb + k));
                    float32x4_t wb_lo = vcvt_f32_f16(vget_low_f16(hb));
                    float32x4_t wb_hi = vcvt_f32_f16(vget_high_f16(hb));

                    float32x4_t u0 = vld1q_f32(x0 + k), v0 = vld1q_f32(x0 + k + 4);
                    aa0 = vfmaq_f32(vfmaq_f32(aa0, wa_lo, u0), wa_hi, v0);
                    ab0 = vfmaq_f32(vfmaq_f32(ab0, wb_lo, u0), wb_hi, v0);

                    float32x4_t u1 = vld1q_f32(x1 + k), v1 = vld1q_f32(x1 + k + 4);
                    aa1 = vfmaq_f32(vfmaq_f32(aa1, wa_lo, u1), wa_hi, v1);
                    ab1 = vfmaq_f32(vfmaq_f32(ab1, wb_lo, u1), wb_hi, v1);

                    float32x4_t u2 = vld1q_f32(x2 + k), v2 = vld1q_f32(x2 + k + 4);
                    aa2 = vfmaq_f32(vfmaq_f32(aa2, wa_lo, u2), wa_hi, v2);
                    ab2 = vfmaq_f32(vfmaq_f32(ab2, wb_lo, u2), wb_hi, v2);

                    float32x4_t u3 = vld1q_f32(x3 + k), v3 = vld1q_f32(x3 + k + 4);
                    aa3 = vfmaq_f32(vfmaq_f32(aa3, wa_lo, u3), wa_hi, v3);
                    ab3 = vfmaq_f32(vfmaq_f32(ab3, wb_lo, u3), wb_hi, v3);
                }
                float ba = bias ? bias[m + 0] : 0.0f;
                float bb = bias ? bias[m + 1] : 0.0f;
                float sa0 = ba + vaddvq_f32(aa0), sa1 = ba + vaddvq_f32(aa1);
                float sa2 = ba + vaddvq_f32(aa2), sa3 = ba + vaddvq_f32(aa3);
                float sb0 = bb + vaddvq_f32(ab0), sb1 = bb + vaddvq_f32(ab1);
                float sb2 = bb + vaddvq_f32(ab2), sb3 = bb + vaddvq_f32(ab3);
                for (; k < K; k++) {
                    float fa = lk_f16_to_f32_scalar(ra[k]);
                    float fb = lk_f16_to_f32_scalar(rb[k]);
                    sa0 += fa * x0[k];
                    sa1 += fa * x1[k];
                    sa2 += fa * x2[k];
                    sa3 += fa * x3[k];
                    sb0 += fb * x0[k];
                    sb1 += fb * x1[k];
                    sb2 += fb * x2[k];
                    sb3 += fb * x3[k];
                }
                y0[m + 0] = sa0;
                y1[m + 0] = sa1;
                y2[m + 0] = sa2;
                y3[m + 0] = sa3;
                y0[m + 1] = sb0;
                y1[m + 1] = sb1;
                y2[m + 1] = sb2;
                y3[m + 1] = sb3;
            }
            for (; m < M; m++) {
                const uint16_t *ra = w16 + (size_t)m * (size_t)K;
                float ba = bias ? bias[m] : 0.0f;
                float s0 = ba, s1 = ba, s2 = ba, s3 = ba;
                for (int k = 0; k < K; k++) {
                    float fa = lk_f16_to_f32_scalar(ra[k]);
                    s0 += fa * x0[k];
                    s1 += fa * x1[k];
                    s2 += fa * x2[k];
                    s3 += fa * x3[k];
                }
                y0[m] = s0;
                y1[m] = s1;
                y2[m] = s2;
                y3[m] = s3;
            }
        }
        for (; t < T; t++)
            lk_linear_vec(X + (size_t)t * (size_t)x_stride, W, bias, M, K, LK_DTYPE_FP16,
                          Y + (size_t)t * (size_t)y_stride);
        return;
    } else if (dt == LK_DTYPE_FP32) {
        const float *wf = (const float *)W.data;
        int t = 0;
        for (; t + 4 <= T; t += 4) {
            const float *x0 = X + (size_t)(t + 0) * (size_t)x_stride;
            const float *x1 = X + (size_t)(t + 1) * (size_t)x_stride;
            const float *x2 = X + (size_t)(t + 2) * (size_t)x_stride;
            const float *x3 = X + (size_t)(t + 3) * (size_t)x_stride;
            float *y0 = Y + (size_t)(t + 0) * (size_t)y_stride;
            float *y1 = Y + (size_t)(t + 1) * (size_t)y_stride;
            float *y2 = Y + (size_t)(t + 2) * (size_t)y_stride;
            float *y3 = Y + (size_t)(t + 3) * (size_t)y_stride;
            int m = 0;
            for (; m + 2 <= M; m += 2) {
                const float *ra = wf + (size_t)(m + 0) * (size_t)K;
                const float *rb = wf + (size_t)(m + 1) * (size_t)K;
                float32x4_t aa0 = vdupq_n_f32(0.0f), aa1 = vdupq_n_f32(0.0f);
                float32x4_t aa2 = vdupq_n_f32(0.0f), aa3 = vdupq_n_f32(0.0f);
                float32x4_t ab0 = vdupq_n_f32(0.0f), ab1 = vdupq_n_f32(0.0f);
                float32x4_t ab2 = vdupq_n_f32(0.0f), ab3 = vdupq_n_f32(0.0f);
                int k = 0;
                for (; k + 4 <= K; k += 4) {
                    float32x4_t wa = vld1q_f32(ra + k);
                    float32x4_t wb = vld1q_f32(rb + k);
                    float32x4_t u0 = vld1q_f32(x0 + k);
                    float32x4_t u1 = vld1q_f32(x1 + k);
                    float32x4_t u2 = vld1q_f32(x2 + k);
                    float32x4_t u3 = vld1q_f32(x3 + k);
                    aa0 = vfmaq_f32(aa0, wa, u0);
                    ab0 = vfmaq_f32(ab0, wb, u0);
                    aa1 = vfmaq_f32(aa1, wa, u1);
                    ab1 = vfmaq_f32(ab1, wb, u1);
                    aa2 = vfmaq_f32(aa2, wa, u2);
                    ab2 = vfmaq_f32(ab2, wb, u2);
                    aa3 = vfmaq_f32(aa3, wa, u3);
                    ab3 = vfmaq_f32(ab3, wb, u3);
                }
                float ba = bias ? bias[m + 0] : 0.0f;
                float bb = bias ? bias[m + 1] : 0.0f;
                float sa0 = ba + vaddvq_f32(aa0), sa1 = ba + vaddvq_f32(aa1);
                float sa2 = ba + vaddvq_f32(aa2), sa3 = ba + vaddvq_f32(aa3);
                float sb0 = bb + vaddvq_f32(ab0), sb1 = bb + vaddvq_f32(ab1);
                float sb2 = bb + vaddvq_f32(ab2), sb3 = bb + vaddvq_f32(ab3);
                for (; k < K; k++) {
                    float fa = ra[k], fb = rb[k];
                    sa0 += fa * x0[k];
                    sa1 += fa * x1[k];
                    sa2 += fa * x2[k];
                    sa3 += fa * x3[k];
                    sb0 += fb * x0[k];
                    sb1 += fb * x1[k];
                    sb2 += fb * x2[k];
                    sb3 += fb * x3[k];
                }
                y0[m + 0] = sa0;
                y1[m + 0] = sa1;
                y2[m + 0] = sa2;
                y3[m + 0] = sa3;
                y0[m + 1] = sb0;
                y1[m + 1] = sb1;
                y2[m + 1] = sb2;
                y3[m + 1] = sb3;
            }
            for (; m < M; m++) {
                const float *ra = wf + (size_t)m * (size_t)K;
                float ba = bias ? bias[m] : 0.0f;
                float s0 = ba, s1 = ba, s2 = ba, s3 = ba;
                for (int k = 0; k < K; k++) {
                    float fa = ra[k];
                    s0 += fa * x0[k];
                    s1 += fa * x1[k];
                    s2 += fa * x2[k];
                    s3 += fa * x3[k];
                }
                y0[m] = s0;
                y1[m] = s1;
                y2[m] = s2;
                y3[m] = s3;
            }
        }
        for (; t < T; t++)
            lk_linear_vec(X + (size_t)t * (size_t)x_stride, W, bias, M, K, LK_DTYPE_FP32,
                          Y + (size_t)t * (size_t)y_stride);
        return;
    }
#endif
    for (int t = 0; t < T; t++)
        lk_linear_vec(X + (size_t)t * (size_t)x_stride, W, bias, M, K, dt,
                      Y + (size_t)t * (size_t)y_stride);
}

/* ---- Causal Subsampling Conv2d ---- */

/* sub.0: cin=1, cout=64, k=(3,3), stride=(2,2), fpad=1, tpad=1 (cache [40]) */
static void lk_sub0_conv(const float mel_ft[LK_N_MELS][8], float cache[LK_N_MELS], LKMat w,
                         const float *bias, LKDtype dt, float out[LK_SUB_C][LK_SUB_F1][4]) {
    float xc[LK_N_MELS][9];
    for (int f = 0; f < LK_N_MELS; f++) {
        xc[f][0] = cache[f];
        memcpy(&xc[f][1], mel_ft[f], 8 * sizeof(float));
        cache[f] = xc[f][8];
    }
    for (int co = 0; co < LK_SUB_C; co++) {
        float kw[9];
        for (int j = 0; j < 9; j++)
            kw[j] = lk_mat_at_rc(w, dt, (size_t)co, 9u, (size_t)j);
        float b = bias[co];
        for (int fo = 0; fo < LK_SUB_F1; fo++) {
            int f_base = 2 * fo - 1;
            for (int to = 0; to < 4; to++) {
                int t_base = 2 * to;
                float acc = b;
                for (int kf = 0; kf < 3; kf++) {
                    int fi = f_base + kf;
                    if (fi >= 0 && fi < LK_N_MELS) {
                        const float *row = xc[fi] + t_base;
                        acc += kw[kf * 3 + 0] * row[0] + kw[kf * 3 + 1] * row[1] +
                               kw[kf * 3 + 2] * row[2];
                    }
                }
                out[co][fo][to] = acc > 0.0f ? acc : 0.0f;
            }
        }
    }
}

/* Depthwise causal Conv2d (groups=C, k=(3,3), stride=(2,2), fpad=1, tpad=1) + 1x1 pointwise + ReLU */
static void lk_sub_dw_pw(const float *in, int F_in, int T_in, float *cache, LKMat dw_w,
                         const float *dw_b, LKMat pw_w, const float *pw_b, LKDtype dt,
                         LKScratch *sc, float *out) {
    const int F_out = (F_in + 1) / 2;
    const int T_out = (T_in + 1 - 3) / 2 + 1;
    for (int c = 0; c < LK_SUB_C; c++) {
        float kw[9];
        for (int j = 0; j < 9; j++)
            kw[j] = lk_mat_at_rc(dw_w, dt, (size_t)c, 9u, (size_t)j);
        float b = dw_b[c];
        const float *in_c = in + (size_t)c * (size_t)F_in * (size_t)T_in;
        float *ca_c = cache + (size_t)c * (size_t)F_in;

        float xc[LK_SUB_F1][5];
        for (int f = 0; f < F_in; f++) {
            xc[f][0] = ca_c[f];
            memcpy(&xc[f][1], in_c + (size_t)f * (size_t)T_in, (size_t)T_in * sizeof(float));
            ca_c[f] = xc[f][T_in];
        }
        for (int fo = 0; fo < F_out; fo++) {
            int f_base = 2 * fo - 1;
            for (int to = 0; to < T_out; to++) {
                int t_base = 2 * to;
                float acc = b;
                for (int kf = 0; kf < 3; kf++) {
                    int fi = f_base + kf;
                    if (fi >= 0 && fi < F_in) {
                        const float *row = xc[fi] + t_base;
                        acc += kw[kf * 3 + 0] * row[0] + kw[kf * 3 + 1] * row[1] +
                               kw[kf * 3 + 2] * row[2];
                    }
                }
                sc->dw_out[fo * T_out + to][c] = acc;
            }
        }
    }

    int n_pos = F_out * T_out;
    lk_linear_mat(&sc->dw_out[0][0], n_pos, LK_SUB_C, pw_w, pw_b, LK_SUB_C, LK_SUB_C, dt,
                  &sc->pw_tmp[0][0], LK_SUB_C);
    for (int fo = 0; fo < F_out; fo++) {
        for (int to = 0; to < T_out; to++) {
            const float *src = sc->pw_tmp[fo * T_out + to];
            for (int c = 0; c < LK_SUB_C; c++) {
                float v = src[c];
                out[((size_t)c * (size_t)F_out + (size_t)fo) * (size_t)T_out + (size_t)to] =
                    v > 0.0f ? v : 0.0f;
            }
        }
    }
}

/* ---- Single Conformer Block (T=1) ---- */
static void lk_conformer_block(const LKModel *m, int layer, LKCoreState *st, float z[LK_D_MODEL]) {
    const LKBlockWeights *bw = &m->blocks[layer];
    const LKDtype dt = m->dtype;
    float h[LK_D_MODEL];
    float ff_mid[LK_FF_DIM];
    float tmp[LK_D_MODEL];

    /* 1. First half-step FFN */
    lk_layernorm_1d(z, bw->ff1_ln_w, bw->ff1_ln_b, LK_D_MODEL, h);
    lk_linear_vec(h, bw->ff1_w1, bw->ff1_b1, LK_FF_DIM, LK_D_MODEL, dt, ff_mid);
    for (int i = 0; i < LK_FF_DIM; i++)
        ff_mid[i] = lk_silu(ff_mid[i]);
    lk_linear_vec(ff_mid, bw->ff1_w2, bw->ff1_b2, LK_D_MODEL, LK_FF_DIM, dt, tmp);
    for (int i = 0; i < LK_D_MODEL; i++)
        z[i] += 0.5f * tmp[i];

    /* 2. Causal multi-head self-attention with window-relative RoPE */
    lk_layernorm_1d(z, bw->ln_att_w, bw->ln_att_b, LK_D_MODEL, h);
    float qkv[3 * LK_D_MODEL];
    lk_linear_vec(h, bw->qkv_w, bw->qkv_b, 3 * LK_D_MODEL, LK_D_MODEL, dt, qkv);
    const float *q_all = qkv;
    const float *k_new = qkv + LK_D_MODEL;
    const float *v_new = qkv + 2 * LK_D_MODEL;

    int first_valid = (st->step >= (uint64_t)LK_LEFT_CTX) ? 0 : (LK_LEFT_CTX - (int)st->step);
    const float scale = 1.0f / 6.0f; /* 1 / sqrt(36) */
    float att_out[LK_D_MODEL];

    for (int hd = 0; hd < LK_N_HEADS; hd++) {
        const float *qh = q_all + hd * LK_D_HEAD;
        const float *kh = k_new + hd * LK_D_HEAD;
        const float *vh = v_new + hd * LK_D_HEAD;

        float qr[LK_D_HEAD];
        const float *cq = m->rope_cos[LK_LEFT_CTX];
        const float *sq = m->rope_sin[LK_LEFT_CTX];
        for (int j = 0; j < LK_D_HEAD / 2; j++) {
            float x1 = qh[2 * j], x2 = qh[2 * j + 1];
            qr[2 * j] = x1 * cq[j] - x2 * sq[j];
            qr[2 * j + 1] = x1 * sq[j] + x2 * cq[j];
        }

        float logits[LK_LEFT_CTX + 1];
        float max_l = -1e30f;
        for (int t = first_valid; t <= LK_LEFT_CTX; t++) {
            const float *kt = (t < LK_LEFT_CTX) ? st->k_cache[layer][hd][t] : kh;
            const float *ck = m->rope_cos[t];
            const float *sk = m->rope_sin[t];
            float dot = 0.0f;
            for (int j = 0; j < LK_D_HEAD / 2; j++) {
                float k1 = kt[2 * j], k2 = kt[2 * j + 1];
                float kr1 = k1 * ck[j] - k2 * sk[j];
                float kr2 = k1 * sk[j] + k2 * ck[j];
                dot += qr[2 * j] * kr1 + qr[2 * j + 1] * kr2;
            }
            float l = dot * scale;
            logits[t] = l;
            if (l > max_l)
                max_l = l;
        }

        float wsum = 0.0f;
        for (int t = first_valid; t <= LK_LEFT_CTX; t++) {
            logits[t] = expf(logits[t] - max_l);
            wsum += logits[t];
        }
        float inv_w = 1.0f / (wsum > 1e-30f ? wsum : 1e-30f);

        float *oh = att_out + hd * LK_D_HEAD;
        memset(oh, 0, LK_D_HEAD * sizeof(float));
        for (int t = first_valid; t <= LK_LEFT_CTX; t++) {
            float wt = logits[t] * inv_w;
            const float *vt = (t < LK_LEFT_CTX) ? st->v_cache[layer][hd][t] : vh;
#if LK_HAVE_NEON
            float32x4_t vw = vdupq_n_f32(wt);
            for (int d = 0; d < LK_D_HEAD; d += 4)
                vst1q_f32(oh + d, vfmaq_f32(vld1q_f32(oh + d), vw, vld1q_f32(vt + d)));
#else
            for (int d = 0; d < LK_D_HEAD; d++)
                oh[d] += wt * vt[d];
#endif
        }

        memmove(st->k_cache[layer][hd][0], st->k_cache[layer][hd][1],
                (size_t)(LK_LEFT_CTX - 1) * LK_D_HEAD * sizeof(float));
        memcpy(st->k_cache[layer][hd][LK_LEFT_CTX - 1], kh, LK_D_HEAD * sizeof(float));

        memmove(st->v_cache[layer][hd][0], st->v_cache[layer][hd][1],
                (size_t)(LK_LEFT_CTX - 1) * LK_D_HEAD * sizeof(float));
        memcpy(st->v_cache[layer][hd][LK_LEFT_CTX - 1], vh, LK_D_HEAD * sizeof(float));
    }

    lk_linear_vec(att_out, bw->o_w, bw->o_b, LK_D_MODEL, LK_D_MODEL, dt, tmp);
    for (int i = 0; i < LK_D_MODEL; i++)
        z[i] += tmp[i];

    /* 3. Causal depthwise convolution module */
    lk_layernorm_1d(z, bw->ln_conv_w, bw->ln_conv_b, LK_D_MODEL, h);
    float pw1_out[2 * LK_D_MODEL];
    lk_linear_vec(h, bw->pw1_w, bw->pw1_b, 2 * LK_D_MODEL, LK_D_MODEL, dt, pw1_out);

    float dw_y[LK_D_MODEL];
    for (int c = 0; c < LK_D_MODEL; c++) {
        float g = pw1_out[c] * lk_sigmoid(pw1_out[LK_D_MODEL + c]);
        float *cc = st->conv_cache[layer][c];
        const float *dw = bw->dw_w + (size_t)c * LK_CONV_K;
        float acc = bw->dw_b[c] + g * dw[LK_CONV_K - 1];
        for (int j = 0; j < LK_CONV_K - 1; j++)
            acc += cc[j] * dw[j];
        memmove(cc, cc + 1, (LK_CONV_K - 2) * sizeof(float));
        cc[LK_CONV_K - 2] = g;
        dw_y[c] = acc;
    }
    lk_layernorm_1d(dw_y, bw->conv_norm_w, bw->conv_norm_b, LK_D_MODEL, h);
    for (int i = 0; i < LK_D_MODEL; i++)
        h[i] = lk_silu(h[i]);
    lk_linear_vec(h, bw->pw2_w, bw->pw2_b, LK_D_MODEL, LK_D_MODEL, dt, tmp);
    for (int i = 0; i < LK_D_MODEL; i++)
        z[i] += tmp[i];

    /* 4. Second half-step FFN + final LayerNorm */
    lk_layernorm_1d(z, bw->ff2_ln_w, bw->ff2_ln_b, LK_D_MODEL, h);
    lk_linear_vec(h, bw->ff2_w1, bw->ff2_b1, LK_FF_DIM, LK_D_MODEL, dt, ff_mid);
    for (int i = 0; i < LK_FF_DIM; i++)
        ff_mid[i] = lk_silu(ff_mid[i]);
    lk_linear_vec(ff_mid, bw->ff2_w2, bw->ff2_b2, LK_D_MODEL, LK_FF_DIM, dt, tmp);
    for (int i = 0; i < LK_D_MODEL; i++)
        z[i] += 0.5f * tmp[i];

    lk_layernorm_1d(z, bw->ln_out_w, bw->ln_out_b, LK_D_MODEL, z);
}

/* ---- Classifier Head (16-frame Conv1d + 4-head Self-Attention) ---- */
static float lk_head_forward(const LKModel *m, LKCoreState *cs, LKScratch *sc) {
    const LKDtype dt = m->dtype;

    /*
     * Conv stage 0 (96 -> 128, k=3, padding=1) with bit-exact incremental cache:
     * Since win shifts left by 1 frame per step, interior frames t=1..13 have identical
     * 3-frame neighborhoods to previous t=2..14; only t=0 (new zero left-pad), t=14
     * (new right neighbor), and t=15 (new frame) need recomputation.
     */
    memset(sc->pad0[0], 0, sizeof(sc->pad0[0]));
    memcpy(sc->pad0[1], sc->win, LK_N_CTX * LK_ENC_DIM * sizeof(float));
    memset(sc->pad0[LK_N_CTX + 1], 0, sizeof(sc->pad0[0]));

    if (!cs->head_conv0_valid) {
        lk_linear_mat(&sc->pad0[0][0], LK_N_CTX, LK_ENC_DIM, m->head_conv_w[0], m->head_conv_b[0],
                      LK_HEAD_DIM, 3 * LK_ENC_DIM, dt, &cs->head_conv0[0][0], LK_HEAD_DIM);
        cs->head_conv0_valid = true;
    } else {
        memmove(cs->head_conv0[1], cs->head_conv0[2],
                (size_t)(LK_N_CTX - 3) * LK_HEAD_DIM * sizeof(float));
        lk_linear_vec(&sc->pad0[0][0], m->head_conv_w[0], m->head_conv_b[0], LK_HEAD_DIM,
                      3 * LK_ENC_DIM, dt, cs->head_conv0[0]);
        lk_linear_vec(&sc->pad0[LK_N_CTX - 2][0], m->head_conv_w[0], m->head_conv_b[0], LK_HEAD_DIM,
                      3 * LK_ENC_DIM, dt, cs->head_conv0[LK_N_CTX - 2]);
        lk_linear_vec(&sc->pad0[LK_N_CTX - 1][0], m->head_conv_w[0], m->head_conv_b[0], LK_HEAD_DIM,
                      3 * LK_ENC_DIM, dt, cs->head_conv0[LK_N_CTX - 1]);
    }

    memset(sc->buf_a[0], 0, sizeof(sc->buf_a[0]));
    memset(sc->buf_a[LK_N_CTX + 1], 0, sizeof(sc->buf_a[0]));
    lk_layernorm_1d(&cs->head_conv0[0][0], m->head_ln_w[0], m->head_ln_b[0], LK_N_CTX * LK_HEAD_DIM,
                    &sc->buf_a[1][0]);
    for (int t = 1; t <= LK_N_CTX; t++)
        for (int c = 0; c < LK_HEAD_DIM; c++)
            if (sc->buf_a[t][c] < 0.0f)
                sc->buf_a[t][c] = 0.0f;

    /* Conv stages 1 & 2: 128 -> 128 */
    float (*src)[LK_HEAD_DIM] = sc->buf_a;
    float (*dst)[LK_HEAD_DIM] = sc->buf_b;
    for (int s = 1; s < LK_HEAD_CONVS; s++) {
        memset(dst[0], 0, sizeof(dst[0]));
        memset(dst[LK_N_CTX + 1], 0, sizeof(dst[0]));
        lk_linear_mat(&src[0][0], LK_N_CTX, LK_HEAD_DIM, m->head_conv_w[s], m->head_conv_b[s],
                      LK_HEAD_DIM, 3 * LK_HEAD_DIM, dt, &dst[1][0], LK_HEAD_DIM);
        lk_layernorm_1d(&dst[1][0], m->head_ln_w[s], m->head_ln_b[s], LK_N_CTX * LK_HEAD_DIM,
                        &dst[1][0]);
        for (int t = 1; t <= LK_N_CTX; t++)
            for (int c = 0; c < LK_HEAD_DIM; c++)
                if (dst[t][c] < 0.0f)
                    dst[t][c] = 0.0f;
        float (*swap)[LK_HEAD_DIM] = src;
        src = dst;
        dst = swap;
    }

    /* Bidirectional 4-head Self-Attention over x = src[1..16] (shape [16, 128]) */
    const float (*x)[LK_HEAD_DIM] = (const float (*)[LK_HEAD_DIM]) & src[1][0];
    lk_linear_mat(&x[0][0], LK_N_CTX, LK_HEAD_DIM, m->head_attn_in_w, m->head_attn_in_b,
                  3 * LK_HEAD_DIM, LK_HEAD_DIM, dt, &sc->qkv[0][0], 3 * LK_HEAD_DIM);

    const float scale = 1.0f / sqrtf((float)LK_HEAD_DHEAD);
    for (int hd = 0; hd < LK_HEAD_HEADS; hd++) {
        int off = hd * LK_HEAD_DHEAD;
        for (int tq = 0; tq < LK_N_CTX; tq++) {
            const float *qt = &sc->qkv[tq][off];
            float logits[LK_N_CTX];
            float max_l = -1e30f;
            for (int tk = 0; tk < LK_N_CTX; tk++) {
                const float *kt = &sc->qkv[tk][LK_HEAD_DIM + off];
                float dot = 0.0f;
#if LK_HAVE_NEON
                float32x4_t vd = vdupq_n_f32(0.0f);
                for (int d = 0; d < LK_HEAD_DHEAD; d += 4)
                    vd = vfmaq_f32(vd, vld1q_f32(qt + d), vld1q_f32(kt + d));
                dot = vaddvq_f32(vd);
#else
                for (int d = 0; d < LK_HEAD_DHEAD; d++)
                    dot += qt[d] * kt[d];
#endif
                float l = dot * scale;
                logits[tk] = l;
                if (l > max_l)
                    max_l = l;
            }
            float wsum = 0.0f;
            for (int tk = 0; tk < LK_N_CTX; tk++) {
                logits[tk] = expf(logits[tk] - max_l);
                wsum += logits[tk];
            }
            float inv_w = 1.0f / (wsum > 1e-30f ? wsum : 1e-30f);
            float *out_h = &sc->attn_cat[tq][off];
            memset(out_h, 0, LK_HEAD_DHEAD * sizeof(float));
            for (int tk = 0; tk < LK_N_CTX; tk++) {
                float wt = logits[tk] * inv_w;
                const float *vt = &sc->qkv[tk][2 * LK_HEAD_DIM + off];
#if LK_HAVE_NEON
                float32x4_t vw = vdupq_n_f32(wt);
                for (int d = 0; d < LK_HEAD_DHEAD; d += 4)
                    vst1q_f32(out_h + d, vfmaq_f32(vld1q_f32(out_h + d), vw, vld1q_f32(vt + d)));
#else
                for (int d = 0; d < LK_HEAD_DHEAD; d++)
                    out_h[d] += wt * vt[d];
#endif
            }
        }
    }

    lk_linear_mat(&sc->attn_cat[0][0], LK_N_CTX, LK_HEAD_DIM, m->head_attn_out_w, m->head_attn_out_b,
                  LK_HEAD_DIM, LK_HEAD_DIM, dt, &sc->proj[0][0], LK_HEAD_DIM);

    /* Residual + LayerNorm(128) + mean pool over 16 frames */
    float pooled[LK_HEAD_DIM];
    memset(pooled, 0, sizeof(pooled));
    for (int t = 0; t < LK_N_CTX; t++) {
        float sum_t[LK_HEAD_DIM];
        for (int c = 0; c < LK_HEAD_DIM; c++)
            sum_t[c] = x[t][c] + sc->proj[t][c];
        lk_layernorm_1d(sum_t, m->head_attn_norm_w, m->head_attn_norm_b, LK_HEAD_DIM, sum_t);
        for (int c = 0; c < LK_HEAD_DIM; c++)
            pooled[c] += sum_t[c];
    }
    const float inv_t = 1.0f / (float)LK_N_CTX;
    float logit = m->head_out_b[0];
    for (int c = 0; c < LK_HEAD_DIM; c++)
        logit += (pooled[c] * inv_t) * m->head_out_w[c];
    return lk_sigmoid(logit);
}

static void lk_state_reset_warm(const LKModel *m, LKCoreState *cs);

/* Internal raw step (shared by warmup and streaming). Does not reset on NaN. */
static float lk_conformer_step_raw(const LKModel *m, LKCoreState *cs, LKScratch *sc,
                                   const float chunk[LK_CHUNK]) {

    /* 1. Causal log-mel frontend (sanitize non-finite input samples so state cannot be poisoned) */
    memcpy(sc->x, cs->audio, LK_TAIL * sizeof(float));
    for (int i = 0; i < LK_CHUNK; i++) {
        float v = chunk[i];
        sc->x[LK_TAIL + i] = isfinite(v) ? v : 0.0f;
    }
    memcpy(cs->audio, sc->x + LK_CHUNK, LK_TAIL * sizeof(float));

    float mel_ft[LK_N_MELS][8];
    const float inv_scale = 1.0f / m->mel_scale;
    const int win_pad = LK_N_FFT - LK_WIN_LEN; /* 112 */

    for (int fr = 0; fr < 8; fr++) {
        real_t fft_in[LK_N_FFT];
        memset(fft_in, 0, (size_t)win_pad * sizeof(real_t));
        const float *src = sc->x + fr * LK_HOP_LEN + win_pad;
        for (int i = 0; i < LK_WIN_LEN; i++)
            fft_in[win_pad + i] = (real_t)(src[i] * m->hann[i]);

        c64 spec[LK_N_BINS];
        rfft_forward(&m->fft512, fft_in, spec);

        float pwr[LK_N_BINS];
        for (int k = 0; k < LK_N_BINS; k++)
            pwr[k] = (float)(spec[k].r * spec[k].r + spec[k].i * spec[k].i);

        for (int mb = 0; mb < LK_N_MELS; mb++) {
            const float *fb_row = m->fb + (size_t)mb * LK_N_BINS;
            float acc = 0.0f;
            int lo = m->fb_lo[mb], hi = m->fb_hi[mb];
            for (int k = lo; k < hi; k++)
                acc += pwr[k] * fb_row[k];
            mel_ft[mb][fr] = (logf(acc + m->mel_floor) + m->mel_offset) * inv_scale;
        }
    }

    /* 2. 8x causal Conv2d subsampling -> (64, 5, 1) -> Linear(320 -> 144) */
    lk_sub0_conv(mel_ft, cs->sub0, m->sub0_w, m->sub0_b, m->dtype, sc->sub0_out);
    lk_sub_dw_pw(&sc->sub0_out[0][0][0], LK_SUB_F1, 4, cs->sub1, m->sub2_w, m->sub2_b, m->sub3_w,
                 m->sub3_b, m->dtype, sc, sc->sub1_out);
    lk_sub_dw_pw(sc->sub1_out, LK_SUB_F2, 2, cs->sub2, m->sub5_w, m->sub5_b, m->sub6_w, m->sub6_b,
                 m->dtype, sc, sc->sub2_out);

    float z[LK_D_MODEL];
    lk_linear_vec(sc->sub2_out, m->lin_w, m->lin_b, LK_D_MODEL, LK_SUB_C * LK_SUB_F3, m->dtype, z);

    /* 3. Four Conformer blocks at T=1 */
    for (int l = 0; l < LK_N_LAYERS; l++)
        lk_conformer_block(m, l, cs, z);

    /* 4. Encoder output projection + LayerNorm -> 16-frame context window */
    float frame_raw[LK_ENC_DIM];
    float frame[LK_ENC_DIM];
    lk_linear_vec(z, m->enc_out_w, m->enc_out_b, LK_ENC_DIM, LK_D_MODEL, m->dtype, frame_raw);
    lk_layernorm_1d(frame_raw, m->norm_w, m->norm_b, LK_ENC_DIM, frame);

    memcpy(sc->win[0], cs->ctx[0], (LK_N_CTX - 1) * LK_ENC_DIM * sizeof(float));
    memcpy(sc->win[LK_N_CTX - 1], frame, LK_ENC_DIM * sizeof(float));
    memcpy(cs->ctx[0], sc->win[1], (LK_N_CTX - 1) * LK_ENC_DIM * sizeof(float));
    cs->step++;

    /* 5. Classifier head */
    return lk_head_forward(m, cs, sc);
}

/* ---- Streaming 80 ms Step ---- */
static float lk_conformer_step(const LKModel *m, LKCoreState *cs, LKScratch *sc,
                               const float chunk[LK_CHUNK]) {
    if (!m || !m->valid || !cs || !sc)
        return 0.0f;
    float score = lk_conformer_step_raw(m, cs, sc, chunk);
    if (!isfinite(score)) {
        lk_state_reset_warm(m, cs);
        return 0.0f;
    }
    return score;
}

/* ---- Model Loading, Validation & State Management ---- */

static void lk_state_reset_warm(const LKModel *m, LKCoreState *cs) {
    if (!cs)
        return;
    if (m && m->valid)
        memcpy(cs, &m->warm_state, sizeof(*cs));
    else
        memset(cs, 0, sizeof(*cs));
}

static inline bool lk_buffer_is_lkww(const uint8_t *buf, size_t len) {
    return buf && len >= 4u && lk_rd_u32(buf) == LKWW_MAGIC;
}

static inline const char *lk_dtype_name(LKDtype dt) {
    if (dt == LK_DTYPE_INT8)
        return "int8";
    if (dt == LK_DTYPE_FP16)
        return "fp16";
    return "fp32";
}

static void lk_model_free(LKModel *m) {
    if (!m)
        return;
    free(m->owned_buf);
    memset(m, 0, sizeof(*m));
}

static const uint8_t *lk_take(const uint8_t **cur, const uint8_t *end, size_t nbytes, size_t align) {
    if (align > 1u && (((uintptr_t)(*cur)) & (align - 1u)) != 0u)
        return NULL;
    if ((size_t)(end - *cur) < nbytes)
        return NULL;
    const uint8_t *p = *cur;
    *cur += nbytes;
    return p;
}

static int lk_model_load_owned_buffer(LKModel *m, uint8_t *owned_buf, size_t len) {
    memset(m, 0, sizeof(*m));
    if (!owned_buf || len < LKWW_HDR_BYTES) {
        free(owned_buf);
        return -1;
    }

    uint32_t magic = lk_rd_u32(owned_buf + 0);
    uint32_t version = lk_rd_u32(owned_buf + 4);
    uint32_t flags = lk_rd_u32(owned_buf + 8);
    uint32_t payload_bytes = lk_rd_u32(owned_buf + 12);
    uint64_t want_fnv = lk_rd_u64(owned_buf + 16);

    const uint32_t known_flags = LKWW_FLAG_FP16 | LKWW_FLAG_INT8;
    if (magic != LKWW_MAGIC || version != LKWW_VERSION || (flags & ~known_flags) != 0u ||
        (flags & known_flags) == known_flags || (size_t)payload_bytes != len - LKWW_HDR_BYTES) {
        free(owned_buf);
        return -1;
    }

    LKDtype dt = (flags & LKWW_FLAG_INT8)
                     ? LK_DTYPE_INT8
                     : ((flags & LKWW_FLAG_FP16) ? LK_DTYPE_FP16 : LK_DTYPE_FP32);

    uint16_t dims[16];
    for (int i = 0; i < 16; i++)
        dims[i] = lk_rd_u16(owned_buf + 24 + (size_t)i * 2u);

    static const uint16_t expect[16] = {
        LK_N_MELS,   LK_N_FFT,    LK_WIN_LEN, LK_HOP_LEN,    LK_SUB_C,      LK_D_MODEL,
        LK_N_LAYERS, LK_N_HEADS,  LK_FF_MULT, LK_CONV_K,     LK_LEFT_CTX,   LK_ENC_DIM,
        LK_N_CTX,    LK_HEAD_DIM, LK_HEAD_BLOCKS, LK_HEAD_HEADS,
    };
    for (int i = 0; i < 16; i++) {
        if (dims[i] != expect[i]) {
            free(owned_buf);
            return -1;
        }
    }

    float mel_floor = lk_rd_f32(owned_buf + 56);
    float mel_offset = lk_rd_f32(owned_buf + 60);
    float mel_scale = lk_rd_f32(owned_buf + 64);
    float default_th = lk_rd_f32(owned_buf + 68);
    uint32_t res0 = lk_rd_u32(owned_buf + 72);
    uint32_t res1 = lk_rd_u32(owned_buf + 76);

    if (!(mel_floor > 0.0f && isfinite(mel_floor)) || !isfinite(mel_offset) ||
        !(mel_scale > 0.0f && isfinite(mel_scale)) ||
        !(default_th >= 0.01f && default_th <= 0.99f) || res0 != 0u || res1 != 0u) {
        free(owned_buf);
        return -1;
    }

    const uint8_t *payload = owned_buf + LKWW_HDR_BYTES;
    if (lk_fnv1a_64(payload, (size_t)payload_bytes) != want_fnv) {
        free(owned_buf);
        return -1;
    }

    size_t elem_sz = (dt == LK_DTYPE_INT8) ? 1u : ((dt == LK_DTYPE_FP16) ? 2u : 4u);
    const uint8_t *cur = payload;
    const uint8_t *end = payload + payload_bytes;

#define TAKE_F32(dst, count)                                                                       \
    do {                                                                                           \
        const uint8_t *_p = lk_take(&cur, end, (size_t)(count) * sizeof(float), 4u);               \
        if (!_p || !lk_check_f32_finite((const float *)_p, (size_t)(count)))                       \
            goto fail;                                                                             \
        (dst) = (const float *)_p;                                                                 \
    } while (0)

#define TAKE_MAT(dst, rows, cols)                                                                  \
    do {                                                                                           \
        const uint8_t *_p = lk_take(&cur, end, (size_t)(rows) * (size_t)(cols) * elem_sz, elem_sz); \
        if (!_p)                                                                                   \
            goto fail;                                                                             \
        (dst).data = _p;                                                                           \
        if (dt == LK_DTYPE_INT8) {                                                                 \
            const uint8_t *_s = lk_take(&cur, end, (size_t)(rows) * sizeof(float), 4u);            \
            if (!_s)                                                                               \
                goto fail;                                                                         \
            (dst).scales = (const float *)_s;                                                      \
        } else {                                                                                   \
            (dst).scales = NULL;                                                                   \
        }                                                                                          \
        if (!lk_check_mat_valid((dst), (size_t)(rows), (size_t)(cols), dt))                        \
            goto fail;                                                                             \
    } while (0)

    TAKE_F32(m->fb, LK_N_MELS * LK_N_BINS);

    TAKE_MAT(m->sub0_w, LK_SUB_C, 9);
    TAKE_F32(m->sub0_b, LK_SUB_C);
    TAKE_MAT(m->sub2_w, LK_SUB_C, 9);
    TAKE_F32(m->sub2_b, LK_SUB_C);
    TAKE_MAT(m->sub3_w, LK_SUB_C, LK_SUB_C);
    TAKE_F32(m->sub3_b, LK_SUB_C);
    TAKE_MAT(m->sub5_w, LK_SUB_C, 9);
    TAKE_F32(m->sub5_b, LK_SUB_C);
    TAKE_MAT(m->sub6_w, LK_SUB_C, LK_SUB_C);
    TAKE_F32(m->sub6_b, LK_SUB_C);
    TAKE_MAT(m->lin_w, LK_D_MODEL, LK_SUB_C * LK_SUB_F3);
    TAKE_F32(m->lin_b, LK_D_MODEL);

    for (int l = 0; l < LK_N_LAYERS; l++) {
        LKBlockWeights *bw = &m->blocks[l];
        TAKE_F32(bw->ff1_ln_w, LK_D_MODEL);
        TAKE_F32(bw->ff1_ln_b, LK_D_MODEL);
        TAKE_MAT(bw->ff1_w1, LK_FF_DIM, LK_D_MODEL);
        TAKE_F32(bw->ff1_b1, LK_FF_DIM);
        TAKE_MAT(bw->ff1_w2, LK_D_MODEL, LK_FF_DIM);
        TAKE_F32(bw->ff1_b2, LK_D_MODEL);

        TAKE_F32(bw->ln_att_w, LK_D_MODEL);
        TAKE_F32(bw->ln_att_b, LK_D_MODEL);
        TAKE_MAT(bw->qkv_w, 3 * LK_D_MODEL, LK_D_MODEL);
        TAKE_F32(bw->qkv_b, 3 * LK_D_MODEL);
        TAKE_MAT(bw->o_w, LK_D_MODEL, LK_D_MODEL);
        TAKE_F32(bw->o_b, LK_D_MODEL);

        TAKE_F32(bw->ln_conv_w, LK_D_MODEL);
        TAKE_F32(bw->ln_conv_b, LK_D_MODEL);
        TAKE_MAT(bw->pw1_w, 2 * LK_D_MODEL, LK_D_MODEL);
        TAKE_F32(bw->pw1_b, 2 * LK_D_MODEL);
        TAKE_F32(bw->dw_w, LK_D_MODEL * LK_CONV_K);
        TAKE_F32(bw->dw_b, LK_D_MODEL);
        TAKE_F32(bw->conv_norm_w, LK_D_MODEL);
        TAKE_F32(bw->conv_norm_b, LK_D_MODEL);
        TAKE_MAT(bw->pw2_w, LK_D_MODEL, LK_D_MODEL);
        TAKE_F32(bw->pw2_b, LK_D_MODEL);

        TAKE_F32(bw->ff2_ln_w, LK_D_MODEL);
        TAKE_F32(bw->ff2_ln_b, LK_D_MODEL);
        TAKE_MAT(bw->ff2_w1, LK_FF_DIM, LK_D_MODEL);
        TAKE_F32(bw->ff2_b1, LK_FF_DIM);
        TAKE_MAT(bw->ff2_w2, LK_D_MODEL, LK_FF_DIM);
        TAKE_F32(bw->ff2_b2, LK_D_MODEL);

        TAKE_F32(bw->ln_out_w, LK_D_MODEL);
        TAKE_F32(bw->ln_out_b, LK_D_MODEL);
    }

    TAKE_MAT(m->enc_out_w, LK_ENC_DIM, LK_D_MODEL);
    TAKE_F32(m->enc_out_b, LK_ENC_DIM);
    TAKE_F32(m->norm_w, LK_ENC_DIM);
    TAKE_F32(m->norm_b, LK_ENC_DIM);

    for (int s = 0; s < LK_HEAD_CONVS; s++) {
        int cin = (s == 0) ? LK_ENC_DIM : LK_HEAD_DIM;
        TAKE_MAT(m->head_conv_w[s], LK_HEAD_DIM, 3 * cin);
        TAKE_F32(m->head_conv_b[s], LK_HEAD_DIM);
        TAKE_F32(m->head_ln_w[s], LK_N_CTX * LK_HEAD_DIM);
        TAKE_F32(m->head_ln_b[s], LK_N_CTX * LK_HEAD_DIM);
    }

    TAKE_MAT(m->head_attn_in_w, 3 * LK_HEAD_DIM, LK_HEAD_DIM);
    TAKE_F32(m->head_attn_in_b, 3 * LK_HEAD_DIM);
    TAKE_MAT(m->head_attn_out_w, LK_HEAD_DIM, LK_HEAD_DIM);
    TAKE_F32(m->head_attn_out_b, LK_HEAD_DIM);
    TAKE_F32(m->head_attn_norm_w, LK_HEAD_DIM);
    TAKE_F32(m->head_attn_norm_b, LK_HEAD_DIM);
    TAKE_F32(m->head_out_w, LK_HEAD_DIM);
    TAKE_F32(m->head_out_b, 1);

#undef TAKE_F32
#undef TAKE_MAT

    if (cur != end)
        goto fail;

    m->owned_buf = owned_buf;
    m->owned_len = len;
    m->dtype = dt;
    m->mel_floor = mel_floor;
    m->mel_offset = mel_offset;
    m->mel_scale = mel_scale;
    m->default_threshold = default_th;

    /* Precompute 512-pt FFT plan, right-aligned 400-sample Hann window, sparse mel bounds, RoPE */
    rfft_init(&m->fft512, LK_N_FFT);
    for (int i = 0; i < LK_WIN_LEN; i++)
        m->hann[i] = (float)(0.5 - 0.5 * cos(2.0 * M_PI * (double)(i + 1) / (double)(LK_WIN_LEN + 1)));

    for (int mb = 0; mb < LK_N_MELS; mb++) {
        const float *row = m->fb + (size_t)mb * LK_N_BINS;
        int lo = LK_N_BINS, hi = 0;
        for (int k = 0; k < LK_N_BINS; k++) {
            if (!(row[k] >= 0.0f && isfinite(row[k])))
                goto fail;
            if (row[k] > 0.0f) {
                if (k < lo)
                    lo = k;
                hi = k + 1;
            }
        }
        if (lo > hi)
            lo = hi = 0;
        m->fb_lo[mb] = lo;
        m->fb_hi[mb] = hi;
    }

    for (int j = 0; j < LK_D_HEAD / 2; j++) {
        double inv = 1.0 / pow(10000.0, (double)(2 * j) / (double)LK_D_HEAD);
        for (int t = 0; t <= LK_LEFT_CTX; t++) {
            double ang = (double)t * inv;
            m->rope_cos[t][j] = (float)cos(ang);
            m->rope_sin[t][j] = (float)sin(ang);
        }
    }

    /* Compute 2.0 s digital-silence warm_state once at load time (heap scratch keeps stack tiny) */
    LKCoreState *wcs = (LKCoreState *)calloc(1, sizeof(LKCoreState));
    LKScratch *wsc = (LKScratch *)calloc(1, sizeof(LKScratch));
    if (!wcs || !wsc) {
        free(wcs);
        free(wsc);
        goto fail;
    }
    float zeros[LK_CHUNK];
    memset(zeros, 0, sizeof(zeros));
    float last_sc = 0.0f;
    for (int s = 0; s < LK_WARMUP_STEPS; s++)
        last_sc = lk_conformer_step_raw(m, wcs, wsc, zeros);
    bool ok = isfinite(last_sc) && lk_core_state_finite(wcs);
    if (ok)
        memcpy(&m->warm_state, wcs, sizeof(m->warm_state));
    free(wcs);
    free(wsc);
    if (!ok)
        goto fail;

    m->valid = true;
    return 0;

fail:
    free(owned_buf);
    memset(m, 0, sizeof(*m));
    return -1;
}

#endif /* ECHO_LK_CONFORMER_C */
