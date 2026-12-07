/* mww_frontend.c - Bit-exact fixed-point TFLite Micro audio frontend for microWakeWord.
 *
 * Settings: 16 kHz, 30 ms Hann window (480 samples), 10 ms step (160 samples),
 * 512-pt 16-bit fixed-point KISS real FFT, 40 mel filterbanks (125..7500 Hz),
 * noise reduction (smoothing_bits=10, even=0.025, odd=0.06, min_signal=0.05),
 * PCAN gain control (strength=0.95, offset=80.0, gain_bits=21), log scale (shift=6).
 *
 * Algorithm derived from TFLite Micro microfrontend (Apache-2.0) and
 * KISS FFT fixed-point real FFT (BSD-3-Clause).
 */

#ifndef ECHO_MWW_FRONTEND_C
#define ECHO_MWW_FRONTEND_C

#include "common.h"

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#define MWW_FE_HAVE_NEON 1
#else
#define MWW_FE_HAVE_NEON 0
#endif

#define MWW_FE_CHANNELS         40
#define MWW_FE_SAMPLE_RATE      16000
#define MWW_FE_WINDOW_SAMPLES   480
#define MWW_FE_STEP_SAMPLES     160
#define MWW_FE_WINDOW_BITS      12
#define MWW_FE_FILTERBANK_BITS  12
#define MWW_FE_NR_BITS          14
#define MWW_FE_NR_SMOOTH_BITS   10
#define MWW_FE_PCAN_SNR_BITS    12
#define MWW_FE_PCAN_OUT_BITS    6
#define MWW_FE_LOG_SCALE_LOG2   16
#define MWW_FE_LOG_SEG_LOG2     7
#define MWW_FE_LOG_COEFF        45426u
#define MWW_FE_LOG_SCALE_SHIFT  6
#define MWW_FE_FFT_N            512
#define MWW_FE_FFT_C            256
#define MWW_FE_NR_EVEN          409u
#define MWW_FE_NR_ODD           983u
#define MWW_FE_NR_MIN_REM       819u

/* Scale converting raw uint16 frontend output to pymicro-features float values:
 * 1 / 25.6 = 5 / 128 = 0.0390625f. */
#define MWW_FE_FLOAT_SCALE      0.0390625f

typedef struct {
    int16_t r;
    int16_t i;
} mww_cpx16;

typedef struct {
    int initialized;
    int16_t coef[MWW_FE_WINDOW_SAMPLES];

    int start_bin;
    int end_bin;
    int16_t chan_freq_start[MWW_FE_CHANNELS + 1];
    int16_t chan_weight_start[MWW_FE_CHANNELS + 1];
    int16_t chan_width[MWW_FE_CHANNELS + 1];
    int16_t weights[512];
    int16_t unweights[512];

    int16_t gain_lut[4 * 32 - 3];
    unsigned snr_shift;
    unsigned correction;

    mww_cpx16 twiddles[MWW_FE_FFT_C];
    mww_cpx16 super_tw[MWW_FE_FFT_C / 2];
    /* Pre-packed contiguous radix-4 stage twiddles for bit-exact NEON butterflies */
    mww_cpx16 tw_m4[3][4];
    mww_cpx16 tw_m16[3][16];
    mww_cpx16 tw_m64[3][64];
} MWWFrontendTables;

static MWWFrontendTables g_mww_fe_tab;

static const uint16_t k_mww_log_lut[129] = {
    0, 224, 442, 654, 861, 1063, 1259, 1450, 1636, 1817, 1992, 2163, 2329, 2490, 2646, 2797, 2944, 3087, 3224,
    3358, 3487, 3611, 3732, 3848, 3960, 4068, 4172, 4272, 4368, 4460, 4549, 4633, 4714, 4791, 4864, 4934, 5001, 5063,
    5123, 5178, 5231, 5280, 5326, 5368, 5408, 5444, 5477, 5507, 5533, 5557, 5578, 5595, 5610, 5622, 5631, 5637, 5640,
    5641, 5638, 5633, 5626, 5615, 5602, 5586, 5568, 5547, 5524, 5498, 5470, 5439, 5406, 5370, 5332, 5291, 5249, 5203,
    5156, 5106, 5054, 5000, 4944, 4885, 4825, 4762, 4697, 4630, 4561, 4490, 4416, 4341, 4264, 4184, 4103, 4020, 3935,
    3848, 3759, 3668, 3575, 3481, 3384, 3286, 3186, 3084, 2981, 2875, 2768, 2659, 2549, 2437, 2323, 2207, 2090, 1971,
    1851, 1729, 1605, 1480, 1353, 1224, 1094, 963, 830, 695, 559, 421, 282, 142, 0
};

static inline int mww_msb32(uint32_t x) {
    if (x == 0u) return 0;
#if defined(__GNUC__) || defined(__clang__)
    return 32 - __builtin_clz(x);
#else
    int n = 0;
    while (x != 0u) { x >>= 1; n++; }
    return n;
#endif
}

static inline int mww_msb64(uint64_t x) {
    if (x == 0u) return 0;
#if defined(__GNUC__) || defined(__clang__)
    return 64 - __builtin_clzll(x);
#else
    if ((x >> 32) != 0u) return 32 + mww_msb32((uint32_t)(x >> 32));
    return mww_msb32((uint32_t)x);
#endif
}

static inline uint32_t mww_sqrt32(uint32_t num) {
    if (num == 0u) return 0u;
    /* Hardware double sqrt is exact for all 32-bit integers; match TFLM rounding (num - r*r > r). */
    uint32_t r = (uint32_t)sqrt((double)num);
    uint64_t rem = (uint64_t)num - (uint64_t)r * (uint64_t)r;
    if (rem > (uint64_t)r && r != 0xFFFFu) r++;
    return r;
}

static inline uint32_t mww_sqrt64(uint64_t num) {
    if ((num >> 32) == 0u) return mww_sqrt32((uint32_t)num);
    /* Hardware double sqrt gives >= 52-bit mantissa -> exact to within +/-1 for 64-bit input;
     * adjust cleanly to match bit-by-bit restoring sqrt + round-up exact semantics. */
    uint64_t r = (uint64_t)sqrt((double)num);
    while ((r + 1u) <= 0xFFFFFFFFu && (r + 1u) * (r + 1u) <= num) r++;
    while (r * r > num) r--;
    uint64_t rem = num - r * r;
    if (rem > r && r != 0xFFFFFFFFu) r++;
    return (uint32_t)r;
}

static uint32_t mww_log_scaled(uint32_t x) {
    uint32_t integer = (uint32_t)mww_msb32(x) - 1u;
    int32_t frac = (int32_t)((int64_t)x - ((int64_t)1 << integer));
    if (integer < MWW_FE_LOG_SCALE_LOG2) {
        frac <<= (MWW_FE_LOG_SCALE_LOG2 - integer);
    } else {
        frac >>= (integer - MWW_FE_LOG_SCALE_LOG2);
    }
    uint32_t base = ((uint32_t)frac) >> (MWW_FE_LOG_SCALE_LOG2 - MWW_FE_LOG_SEG_LOG2);
    const uint32_t unit = (1u << MWW_FE_LOG_SCALE_LOG2) >> MWW_FE_LOG_SEG_LOG2;
    int32_t c0 = (int32_t)k_mww_log_lut[base];
    int32_t c1 = (int32_t)k_mww_log_lut[base + 1u];
    int32_t seg = (int32_t)(unit * base);
    int32_t rel = ((c1 - c0) * (frac - seg)) >> MWW_FE_LOG_SCALE_LOG2;
    uint32_t fraction = (uint32_t)(frac + c0 + rel);
    uint32_t log2_val = (integer << MWW_FE_LOG_SCALE_LOG2) + fraction;
    const uint32_t round_val = 1u << (MWW_FE_LOG_SCALE_LOG2 - 1);
    uint32_t loge = (uint32_t)(((uint64_t)MWW_FE_LOG_COEFF * (uint64_t)log2_val + round_val) >> MWW_FE_LOG_SCALE_LOG2);
    return ((loge << MWW_FE_LOG_SCALE_SHIFT) + round_val) >> MWW_FE_LOG_SCALE_LOG2;
}

static int16_t mww_wide_dynamic(uint32_t x) {
    const int16_t *lut = g_mww_fe_tab.gain_lut;
    if (x <= 2u) return lut[x];
    int16_t iv = (int16_t)mww_msb32(x);
    lut += 4 * (int)iv - 6;
    int16_t frac;
    if (iv < 11) {
        frac = (int16_t)((x << (11 - iv)) & 0x3FFu);
    } else {
        frac = (int16_t)((x >> (iv - 11)) & 0x3FFu);
    }
    int32_t r = ((int32_t)lut[2] * (int32_t)frac) >> 5;
    r += (int32_t)((uint32_t)(int32_t)lut[1] << 5);
    r *= (int32_t)frac;
    r = (r + (1 << 14)) >> 15;
    r += (int32_t)lut[0];
    return (int16_t)r;
}

/* Fixed-point 16-bit KISS FFT helpers */
static inline int16_t mww_sround(int32_t x) {
    return (int16_t)((x + (1 << 14)) >> 15);
}

static inline void mww_fixdiv(mww_cpx16 *c, int32_t k) {
    int32_t s = 32767 / k;
    c->r = mww_sround((int32_t)c->r * s);
    c->i = mww_sround((int32_t)c->i * s);
}

static inline mww_cpx16 mww_cmul(mww_cpx16 a, mww_cpx16 b) {
    mww_cpx16 out;
    out.r = mww_sround((int32_t)a.r * (int32_t)b.r - (int32_t)a.i * (int32_t)b.i);
    out.i = mww_sround((int32_t)a.r * (int32_t)b.i + (int32_t)a.i * (int32_t)b.r);
    return out;
}

#if MWW_FE_HAVE_NEON
static inline int16x4_t mww_fixdiv4_v4(int16x4_t x) {
    return vshrn_n_s32(vaddq_s32(vmull_s16(x, vdup_n_s16(8191)), vdupq_n_s32(16384)), 15);
}

static inline int16x4_t mww_fixdiv2_v4(int16x4_t x) {
    return vshrn_n_s32(vaddq_s32(vmull_s16(x, vdup_n_s16(16383)), vdupq_n_s32(16384)), 15);
}

static inline int16x4x2_t mww_cmul_v4(int16x4x2_t a, int16x4x2_t b) {
    int32x4_t rnd = vdupq_n_s32(16384);
    int32x4_t rr = vmlsl_s16(vmull_s16(a.val[0], b.val[0]), a.val[1], b.val[1]);
    int32x4_t ri = vmlal_s16(vmull_s16(a.val[0], b.val[1]), a.val[1], b.val[0]);
    int16x4x2_t out;
    out.val[0] = vshrn_n_s32(vaddq_s32(rr, rnd), 15);
    out.val[1] = vshrn_n_s32(vaddq_s32(ri, rnd), 15);
    return out;
}
#endif

static void mww_bfly4(mww_cpx16 *out, int fstride, int m) {
    if (m == 1) {
        /* k=0 only: tw[0] == (32767, 0); after fixdiv4, |o|<=8191 so cmul(o, (32767,0)) == o bit-exactly! */
        mww_fixdiv(&out[0], 4);
        mww_fixdiv(&out[1], 4);
        mww_fixdiv(&out[2], 4);
        mww_fixdiv(&out[3], 4);
        mww_cpx16 s0 = out[1], s1 = out[2], s2 = out[3];
        mww_cpx16 s5 = { (int16_t)(out[0].r - s1.r), (int16_t)(out[0].i - s1.i) };
        int16_t a0r = (int16_t)(out[0].r + s1.r);
        int16_t a0i = (int16_t)(out[0].i + s1.i);
        mww_cpx16 s3 = { (int16_t)(s0.r + s2.r), (int16_t)(s0.i + s2.i) };
        mww_cpx16 s4 = { (int16_t)(s0.r - s2.r), (int16_t)(s0.i - s2.i) };
        out[2].r = (int16_t)(a0r - s3.r);
        out[2].i = (int16_t)(a0i - s3.i);
        out[0].r = (int16_t)(a0r + s3.r);
        out[0].i = (int16_t)(a0i + s3.i);
        out[1].r = (int16_t)(s5.r + s4.i);
        out[1].i = (int16_t)(s5.i - s4.r);
        out[3].r = (int16_t)(s5.r - s4.i);
        out[3].i = (int16_t)(s5.i + s4.r);
        return;
    }
#if MWW_FE_HAVE_NEON
    const mww_cpx16 *tw1 = NULL, *tw2 = NULL, *tw3 = NULL;
    if (m == 4 && fstride == 16)       { tw1 = g_mww_fe_tab.tw_m4[0];  tw2 = g_mww_fe_tab.tw_m4[1];  tw3 = g_mww_fe_tab.tw_m4[2];  }
    else if (m == 16 && fstride == 4)  { tw1 = g_mww_fe_tab.tw_m16[0]; tw2 = g_mww_fe_tab.tw_m16[1]; tw3 = g_mww_fe_tab.tw_m16[2]; }
    else if (m == 64 && fstride == 1)  { tw1 = g_mww_fe_tab.tw_m64[0]; tw2 = g_mww_fe_tab.tw_m64[1]; tw3 = g_mww_fe_tab.tw_m64[2]; }
    if (tw1 != NULL) {
        int16_t *p0 = &out[0].r;
        int16_t *p1 = &out[m].r;
        int16_t *p2 = &out[2 * m].r;
        int16_t *p3 = &out[3 * m].r;
        for (int k = 0; k < m; k += 4) {
            int16x4x2_t o0 = vld2_s16(p0 + 2 * k);
            int16x4x2_t o1 = vld2_s16(p1 + 2 * k);
            int16x4x2_t o2 = vld2_s16(p2 + 2 * k);
            int16x4x2_t o3 = vld2_s16(p3 + 2 * k);
            o0.val[0] = mww_fixdiv4_v4(o0.val[0]); o0.val[1] = mww_fixdiv4_v4(o0.val[1]);
            o1.val[0] = mww_fixdiv4_v4(o1.val[0]); o1.val[1] = mww_fixdiv4_v4(o1.val[1]);
            o2.val[0] = mww_fixdiv4_v4(o2.val[0]); o2.val[1] = mww_fixdiv4_v4(o2.val[1]);
            o3.val[0] = mww_fixdiv4_v4(o3.val[0]); o3.val[1] = mww_fixdiv4_v4(o3.val[1]);

            int16x4x2_t s0 = mww_cmul_v4(o1, vld2_s16(&tw1[k].r));
            int16x4x2_t s1 = mww_cmul_v4(o2, vld2_s16(&tw2[k].r));
            int16x4x2_t s2 = mww_cmul_v4(o3, vld2_s16(&tw3[k].r));

            int16x4_t s5r = vsub_s16(o0.val[0], s1.val[0]);
            int16x4_t s5i = vsub_s16(o0.val[1], s1.val[1]);
            int16x4_t a0r = vadd_s16(o0.val[0], s1.val[0]);
            int16x4_t a0i = vadd_s16(o0.val[1], s1.val[1]);
            int16x4_t s3r = vadd_s16(s0.val[0], s2.val[0]);
            int16x4_t s3i = vadd_s16(s0.val[1], s2.val[1]);
            int16x4_t s4r = vsub_s16(s0.val[0], s2.val[0]);
            int16x4_t s4i = vsub_s16(s0.val[1], s2.val[1]);

            int16x4x2_t r0 = {{ vadd_s16(a0r, s3r), vadd_s16(a0i, s3i) }};
            int16x4x2_t r2 = {{ vsub_s16(a0r, s3r), vsub_s16(a0i, s3i) }};
            int16x4x2_t r1 = {{ vadd_s16(s5r, s4i), vsub_s16(s5i, s4r) }};
            int16x4x2_t r3 = {{ vsub_s16(s5r, s4i), vadd_s16(s5i, s4r) }};
            vst2_s16(p0 + 2 * k, r0);
            vst2_s16(p1 + 2 * k, r1);
            vst2_s16(p2 + 2 * k, r2);
            vst2_s16(p3 + 2 * k, r3);
        }
        return;
    }
#endif
    const mww_cpx16 *tw = g_mww_fe_tab.twiddles;
    for (int k = 0; k < m; k++) {
        mww_cpx16 *o = out + k;
        mww_fixdiv(&o[0], 4);
        mww_fixdiv(&o[m], 4);
        mww_fixdiv(&o[2 * m], 4);
        mww_fixdiv(&o[3 * m], 4);
        mww_cpx16 s0 = mww_cmul(o[m], tw[k * fstride]);
        mww_cpx16 s1 = mww_cmul(o[2 * m], tw[2 * k * fstride]);
        mww_cpx16 s2 = mww_cmul(o[3 * m], tw[3 * k * fstride]);
        mww_cpx16 s5 = { (int16_t)(o[0].r - s1.r), (int16_t)(o[0].i - s1.i) };
        o[0].r = (int16_t)(o[0].r + s1.r);
        o[0].i = (int16_t)(o[0].i + s1.i);
        mww_cpx16 s3 = { (int16_t)(s0.r + s2.r), (int16_t)(s0.i + s2.i) };
        mww_cpx16 s4 = { (int16_t)(s0.r - s2.r), (int16_t)(s0.i - s2.i) };
        o[2 * m].r = (int16_t)(o[0].r - s3.r);
        o[2 * m].i = (int16_t)(o[0].i - s3.i);
        o[0].r = (int16_t)(o[0].r + s3.r);
        o[0].i = (int16_t)(o[0].i + s3.i);
        o[m].r = (int16_t)(s5.r + s4.i);
        o[m].i = (int16_t)(s5.i - s4.r);
        o[3 * m].r = (int16_t)(s5.r - s4.i);
        o[3 * m].i = (int16_t)(s5.i + s4.r);
    }
}

static void mww_kf_work(mww_cpx16 *out, const int16_t *in, int fi, int fstride, int m) {
    if (m == 1) {
        for (int k = 0; k < 4; k++) {
            out[k].r = in[2 * fi];
            out[k].i = in[2 * fi + 1];
            fi += fstride;
        }
    } else {
        for (int k = 0; k < 4; k++) {
            mww_kf_work(out + k * m, in, fi, fstride * 4, m / 4);
            fi += fstride;
        }
    }
    mww_bfly4(out, fstride, m);
}

/* Single-precision helpers preventing FMA contraction mismatch vs TFLite Micro */
static float mww_f32_mul(float a, float b) {
    volatile float p = a * b;
    return p;
}

static float mww_f32_mel(float hz) {
    float x = (float)log1p((double)(hz / 700.0f));
    return mww_f32_mul(1127.0f, x);
}

static mww_cpx16 mww_cexp(double phase) {
    mww_cpx16 c;
    c.r = (int16_t)floor(0.5 + 32767.0 * cos(phase));
    c.i = (int16_t)floor(0.5 + 32767.0 * sin(phase));
    return c;
}

static int16_t mww_pcan_gain(int input_bits, uint32_t x) {
    const float strength = 0.95f;
    const float offset = 80.0f;
    const int gain_bits = 21;
    float xf = (float)x / (float)(1u << input_bits);
    float pw = (float)pow((double)(xf + offset), (double)(-strength));
    float g = mww_f32_mul((float)(1u << gain_bits), pw);
    if (g > 32767.0f) return 32767;
    return (int16_t)(g + 0.5f);
}

static void mww_frontend_init_tables(void) {
    if (g_mww_fe_tab.initialized) return;
    MWWFrontendTables *t = &g_mww_fe_tab;
    memset(t, 0, sizeof(*t));

    const double pi = 3.141592653589793238462643383279502884197169399375105820974944;
    for (int i = 0; i < MWW_FE_FFT_C; i++) {
        t->twiddles[i] = mww_cexp(-2.0 * pi * (double)i / (double)MWW_FE_FFT_C);
    }
    for (int i = 0; i < MWW_FE_FFT_C / 2; i++) {
        t->super_tw[i] = mww_cexp(-3.14159265358979323846264338327 * ((double)(i + 1) / (double)MWW_FE_FFT_C + 0.5));
    }
    for (int k = 0; k < 4; k++) {
        t->tw_m4[0][k] = t->twiddles[k * 16];
        t->tw_m4[1][k] = t->twiddles[2 * k * 16];
        t->tw_m4[2][k] = t->twiddles[3 * k * 16];
    }
    for (int k = 0; k < 16; k++) {
        t->tw_m16[0][k] = t->twiddles[k * 4];
        t->tw_m16[1][k] = t->twiddles[2 * k * 4];
        t->tw_m16[2][k] = t->twiddles[3 * k * 4];
    }
    for (int k = 0; k < 64; k++) {
        t->tw_m64[0][k] = t->twiddles[k];
        t->tw_m64[1][k] = t->twiddles[2 * k];
        t->tw_m64[2][k] = t->twiddles[3 * k];
    }

    float arg = (float)M_PI * 2.0f / (float)MWW_FE_WINDOW_SAMPLES;
    for (int i = 0; i < MWW_FE_WINDOW_SAMPLES; i++) {
        float c = (float)cos((double)mww_f32_mul(arg, (float)i + 0.5f));
        float h = 0.5f - mww_f32_mul(0.5f, c);
        float scaled = mww_f32_mul(h, (float)(1 << MWW_FE_WINDOW_BITS)) + 0.5f;
        t->coef[i] = (int16_t)floor((double)scaled);
    }

    /* Filterbank */
    const int n1 = MWW_FE_CHANNELS + 1;
    const int align = 2;
    const int block = 4;
    const float lower = 125.0f;
    const float upper = 7500.0f;
    float center[MWW_FE_CHANNELS + 1];
    int16_t starts[MWW_FE_CHANNELS + 1];
    int16_t widths[MWW_FE_CHANNELS + 1];

    float mel_low = mww_f32_mel(lower);
    float mel_spacing = (mww_f32_mel(upper) - mel_low) / (float)n1;
    for (int i = 0; i < n1; i++) {
        center[i] = mel_low + mww_f32_mul(mel_spacing, (float)(i + 1));
    }
    float hz_per_bin = (0.5f * 16000.0f) / (float)(MWW_FE_FFT_C);
    t->start_bin = (int)(1.5 + (double)(lower / hz_per_bin));
    t->end_bin = 0;

    int freq_start = t->start_bin;
    int weight_start = 0;
    int zeros = 0;
    for (int c = 0; c < n1; c++) {
        int fi = freq_start;
        while (mww_f32_mel(mww_f32_mul((float)fi, hz_per_bin)) <= center[c]) {
            fi++;
        }
        int width = fi - freq_start;
        starts[c] = (int16_t)freq_start;
        widths[c] = (int16_t)width;
        if (width == 0) {
            t->chan_freq_start[c] = 0;
            t->chan_weight_start[c] = 0;
            t->chan_width[c] = block;
            if (!zeros) {
                zeros = 1;
                for (int j = 0; j < c; j++) {
                    t->chan_weight_start[j] = (int16_t)(t->chan_weight_start[j] + block);
                }
                weight_start += block;
            }
        } else {
            int aligned = (freq_start / align) * align;
            int aw = freq_start - aligned + width;
            int padded = ((aw - 1) / block + 1) * block;
            t->chan_freq_start[c] = (int16_t)aligned;
            t->chan_weight_start[c] = (int16_t)weight_start;
            t->chan_width[c] = (int16_t)padded;
            weight_start += padded;
        }
        freq_start = fi;
    }

    for (int c = 0; c < n1; c++) {
        int freq = (int)starts[c];
        int off = freq - (int)t->chan_freq_start[c];
        int ws = (int)t->chan_weight_start[c];
        float denom = (c > 0) ? center[c - 1] : mel_low;
        for (int j = 0; j < (int)widths[c]; j++) {
            float w = (center[c] - mww_f32_mel(mww_f32_mul((float)freq, hz_per_bin))) / (center[c] - denom);
            float ws1 = mww_f32_mul(w, (float)(1 << MWW_FE_FILTERBANK_BITS)) + 0.5f;
            float ws2 = mww_f32_mul(1.0f - w, (float)(1 << MWW_FE_FILTERBANK_BITS)) + 0.5f;
            t->weights[ws + off + j] = (int16_t)floor((double)ws1);
            t->unweights[ws + off + j] = (int16_t)floor((double)ws2);
            freq++;
        }
        if (freq > t->end_bin) t->end_bin = freq;
    }

    /* PCAN LUT */
    int correction = mww_msb32(MWW_FE_FFT_N) - 1 - MWW_FE_FILTERBANK_BITS / 2;
    int input_bits = MWW_FE_NR_SMOOTH_BITS - correction;
    t->correction = (unsigned)correction;
    t->snr_shift = (unsigned)(21 - correction - MWW_FE_PCAN_SNR_BITS);
    t->gain_lut[0] = mww_pcan_gain(input_bits, 0u);
    t->gain_lut[1] = mww_pcan_gain(input_bits, 1u);
    for (int iv = 2; iv <= 32; iv++) {
        uint32_t x0 = 1u << (iv - 1);
        uint32_t x1 = x0 + (x0 >> 1);
        uint32_t x2 = (iv == 32) ? (x0 + (x0 - 1u)) : (2u * x0);
        int16_t y0 = mww_pcan_gain(input_bits, x0);
        int16_t y1 = mww_pcan_gain(input_bits, x1);
        int16_t y2 = mww_pcan_gain(input_bits, x2);
        int32_t d1 = (int32_t)y1 - (int32_t)y0;
        int32_t d2 = (int32_t)y2 - (int32_t)y0;
        int32_t a1 = 4 * d1 - d2;
        int32_t a2 = d2 - a1;
        t->gain_lut[4 * iv - 6] = y0;
        t->gain_lut[4 * iv - 5] = (int16_t)a1;
        t->gain_lut[4 * iv - 4] = (int16_t)a2;
    }

    t->initialized = 1;
}

typedef struct {
    uint32_t estimate[MWW_FE_CHANNELS];
    int16_t pcm_buf[MWW_FE_WINDOW_SAMPLES];
    int pcm_fill;

    int16_t win[MWW_FE_FFT_N];
    mww_cpx16 tmp[MWW_FE_FFT_C];
    mww_cpx16 fq[MWW_FE_FFT_C + 1];
    int32_t nrg[MWW_FE_FFT_C + 1];
} MWWFrontend;

static void mww_frontend_init(MWWFrontend *f) {
    mww_frontend_init_tables();
    memset(f, 0, sizeof(*f));
}

static void mww_frontend_reset(MWWFrontend *f) {
    memset(f->estimate, 0, sizeof(f->estimate));
    memset(f->pcm_buf, 0, sizeof(f->pcm_buf));
    f->pcm_fill = 0;
}

static void mww_frontend_fftr(MWWFrontend *f) {
    mww_cpx16 *tmp = f->tmp;
    mww_cpx16 *freq = f->fq;
    mww_kf_work(tmp, f->win, 0, 1, MWW_FE_FFT_C / 4);
    mww_cpx16 tdc = tmp[0];
    mww_fixdiv(&tdc, 2);
    freq[0].r = (int16_t)(tdc.r + tdc.i);
    freq[0].i = 0;
    freq[MWW_FE_FFT_C].r = (int16_t)(tdc.r - tdc.i);
    freq[MWW_FE_FFT_C].i = 0;
#if MWW_FE_HAVE_NEON
    for (int k = 1; k <= MWW_FE_FFT_C / 2; k += 4) {
        int16x4x2_t fpk = vld2_s16(&tmp[k].r);
        int16x4x2_t fpnk_raw = vld2_s16(&tmp[MWW_FE_FFT_C - k - 3].r);
        int16x4x2_t fpnk;
        fpnk.val[0] = vrev64_s16(fpnk_raw.val[0]);
        fpnk.val[1] = vneg_s16(vrev64_s16(fpnk_raw.val[1]));
        fpk.val[0]  = mww_fixdiv2_v4(fpk.val[0]);  fpk.val[1]  = mww_fixdiv2_v4(fpk.val[1]);
        fpnk.val[0] = mww_fixdiv2_v4(fpnk.val[0]); fpnk.val[1] = mww_fixdiv2_v4(fpnk.val[1]);
        int16x4x2_t f1k = {{ vadd_s16(fpk.val[0], fpnk.val[0]), vadd_s16(fpk.val[1], fpnk.val[1]) }};
        int16x4x2_t f2k = {{ vsub_s16(fpk.val[0], fpnk.val[0]), vsub_s16(fpk.val[1], fpnk.val[1]) }};
        int16x4x2_t tw = mww_cmul_v4(f2k, vld2_s16(&g_mww_fe_tab.super_tw[k - 1].r));
        int16x4x2_t lo = {{ vhadd_s16(f1k.val[0], tw.val[0]), vhadd_s16(f1k.val[1], tw.val[1]) }};
        int16x4x2_t hi = {{ vrev64_s16(vhsub_s16(f1k.val[0], tw.val[0])),
                            vrev64_s16(vhsub_s16(tw.val[1], f1k.val[1])) }};
        vst2_s16(&freq[k].r, lo);
        vst2_s16(&freq[MWW_FE_FFT_C - k - 3].r, hi);
    }
#else
    for (int k = 1; k <= MWW_FE_FFT_C / 2; k++) {
        mww_cpx16 fpk = tmp[k];
        mww_cpx16 fpnk = { tmp[MWW_FE_FFT_C - k].r, (int16_t)(-tmp[MWW_FE_FFT_C - k].i) };
        mww_fixdiv(&fpk, 2);
        mww_fixdiv(&fpnk, 2);
        mww_cpx16 f1k = { (int16_t)(fpk.r + fpnk.r), (int16_t)(fpk.i + fpnk.i) };
        mww_cpx16 f2k = { (int16_t)(fpk.r - fpnk.r), (int16_t)(fpk.i - fpnk.i) };
        mww_cpx16 tw = mww_cmul(f2k, g_mww_fe_tab.super_tw[k - 1]);
        freq[k].r = (int16_t)(((int32_t)f1k.r + (int32_t)tw.r) >> 1);
        freq[k].i = (int16_t)(((int32_t)f1k.i + (int32_t)tw.i) >> 1);
        freq[MWW_FE_FFT_C - k].r = (int16_t)(((int32_t)f1k.r - (int32_t)tw.r) >> 1);
        freq[MWW_FE_FFT_C - k].i = (int16_t)(((int32_t)tw.i - (int32_t)f1k.i) >> 1);
    }
#endif
}

/* Process one 480-sample window -> 40 raw uint16 features (0..~670). */
static void mww_frontend_process_window(MWWFrontend *f, const int16_t *samples, uint16_t out[MWW_FE_CHANNELS]) {
    const MWWFrontendTables *t = &g_mww_fe_tab;

    int16_t maxabs = 0;
#if MWW_FE_HAVE_NEON
    int16x8_t vmax = vdupq_n_s16(0);
    for (int i = 0; i < MWW_FE_WINDOW_SAMPLES; i += 8) {
        int16x8_t vs = vld1q_s16(samples + i);
        int16x8_t vc = vld1q_s16(t->coef + i);
        int32x4_t p_lo = vmull_s16(vget_low_s16(vs), vget_low_s16(vc));
        int32x4_t p_hi = vmull_s16(vget_high_s16(vs), vget_high_s16(vc));
        int16x8_t vv = vcombine_s16(vshrn_n_s32(p_lo, MWW_FE_WINDOW_BITS),
                                    vshrn_n_s32(p_hi, MWW_FE_WINDOW_BITS));
        vst1q_s16(f->win + i, vv);
        vmax = vmaxq_s16(vmax, vabsq_s16(vv));
    }
    int16x4_t vm4 = vmax_s16(vget_low_s16(vmax), vget_high_s16(vmax));
    int16x4_t vm2 = vpmax_s16(vm4, vm4);
    vm2 = vpmax_s16(vm2, vm2);
    maxabs = vget_lane_s16(vm2, 0);
    int shift = 15 - mww_msb32((uint32_t)(uint16_t)maxabs);
    int16x8_t vsh = vdupq_n_s16((int16_t)shift);
    for (int i = 0; i < MWW_FE_WINDOW_SAMPLES; i += 8) {
        int16x8_t vv = vld1q_s16(f->win + i);
        vst1q_s16(f->win + i, vshlq_s16(vv, vsh));
    }
#else
    for (int i = 0; i < MWW_FE_WINDOW_SAMPLES; i++) {
        int16_t v = (int16_t)(((int32_t)samples[i] * (int32_t)t->coef[i]) >> MWW_FE_WINDOW_BITS);
        f->win[i] = v;
        int16_t av = (v < 0) ? (int16_t)(-v) : v;
        if (av > maxabs) maxabs = av;
    }
    int shift = 15 - mww_msb32((uint32_t)(uint16_t)maxabs);
    for (int i = 0; i < MWW_FE_WINDOW_SAMPLES; i++) {
        f->win[i] = (int16_t)((uint16_t)f->win[i] << shift);
    }
#endif
    for (int i = MWW_FE_WINDOW_SAMPLES; i < MWW_FE_FFT_N; i++) {
        f->win[i] = 0;
    }

    mww_frontend_fftr(f);

    memset(f->nrg, 0, sizeof(f->nrg));
#if MWW_FE_HAVE_NEON
    {
        int i = t->start_bin;
        for (; i + 4 <= t->end_bin; i += 4) {
            int16x4x2_t z = vld2_s16(&f->fq[i].r);
            int32x4_t e = vmlal_s16(vmull_s16(z.val[0], z.val[0]), z.val[1], z.val[1]);
            vst1q_s32(f->nrg + i, e);
        }
        for (; i < t->end_bin; i++) {
            int32_t re = (int32_t)f->fq[i].r;
            int32_t im = (int32_t)f->fq[i].i;
            f->nrg[i] = (int32_t)((uint32_t)(re * re) + (uint32_t)(im * im));
        }
    }
#else
    for (int i = t->start_bin; i < t->end_bin; i++) {
        int32_t re = (int32_t)f->fq[i].r;
        int32_t im = (int32_t)f->fq[i].i;
        f->nrg[i] = (int32_t)((uint32_t)(re * re) + (uint32_t)(im * im));
    }
#endif

    uint64_t work[MWW_FE_CHANNELS + 1];
    uint64_t wacc = 0u, uacc = 0u;
    for (int c = 0; c < MWW_FE_CHANNELS + 1; c++) {
        int fs = (int)t->chan_freq_start[c];
        int ws = (int)t->chan_weight_start[c];
        int cw = (int)t->chan_width[c];
        int j = 0;
#if MWW_FE_HAVE_NEON
        if (cw >= 4) {
            int64x2_t vw_acc = vdupq_n_s64(0);
            int64x2_t vu_acc = vdupq_n_s64(0);
            for (; j + 4 <= cw; j += 4) {
                int32x4_t vn = vld1q_s32(f->nrg + fs + j);
                int32x4_t vw = vmovl_s16(vld1_s16(t->weights + ws + j));
                int32x4_t vu = vmovl_s16(vld1_s16(t->unweights + ws + j));
                vw_acc = vmlal_s32(vw_acc, vget_low_s32(vw), vget_low_s32(vn));
                vw_acc = vmlal_s32(vw_acc, vget_high_s32(vw), vget_high_s32(vn));
                vu_acc = vmlal_s32(vu_acc, vget_low_s32(vu), vget_low_s32(vn));
                vu_acc = vmlal_s32(vu_acc, vget_high_s32(vu), vget_high_s32(vn));
            }
            wacc += (uint64_t)(vgetq_lane_s64(vw_acc, 0) + vgetq_lane_s64(vw_acc, 1));
            uacc += (uint64_t)(vgetq_lane_s64(vu_acc, 0) + vgetq_lane_s64(vu_acc, 1));
        }
#endif
        for (; j < cw; j++) {
            uint64_t mag = (uint64_t)(int64_t)f->nrg[fs + j];
            wacc += (uint64_t)(int64_t)t->weights[ws + j] * mag;
            uacc += (uint64_t)(int64_t)t->unweights[ws + j] * mag;
        }
        work[c] = wacc;
        wacc = uacc;
        uacc = 0u;
    }

    uint32_t sig[MWW_FE_CHANNELS];
    for (int c = 0; c < MWW_FE_CHANNELS; c++) {
        sig[c] = mww_sqrt64(work[c + 1]) >> shift;
    }

    /* Noise reduction */
    for (int c = 0; c < MWW_FE_CHANNELS; c++) {
        uint32_t sm = (c & 1) ? MWW_FE_NR_ODD : MWW_FE_NR_EVEN;
        uint32_t up = sig[c] << MWW_FE_NR_SMOOTH_BITS;
        uint32_t est = (uint32_t)(((uint64_t)up * (uint64_t)sm
                                 + (uint64_t)f->estimate[c] * (uint64_t)((1u << MWW_FE_NR_BITS) - sm)) >> MWW_FE_NR_BITS);
        f->estimate[c] = est;
        if (est > up) est = up;
        uint32_t floor_v = (uint32_t)(((uint64_t)sig[c] * (uint64_t)MWW_FE_NR_MIN_REM) >> MWW_FE_NR_BITS);
        uint32_t sub = (up - est) >> MWW_FE_NR_SMOOTH_BITS;
        sig[c] = (sub > floor_v) ? sub : floor_v;
    }

    /* PCAN */
    for (int c = 0; c < MWW_FE_CHANNELS; c++) {
        uint32_t gain = (uint32_t)(int32_t)mww_wide_dynamic(f->estimate[c]);
        uint32_t snr = (uint32_t)(((uint64_t)sig[c] * (uint64_t)gain) >> t->snr_shift);
        if (snr < (2u << MWW_FE_PCAN_SNR_BITS)) {
            sig[c] = (snr * snr) >> (2 + 2 * MWW_FE_PCAN_SNR_BITS - MWW_FE_PCAN_OUT_BITS);
        } else {
            sig[c] = (snr >> (MWW_FE_PCAN_SNR_BITS - MWW_FE_PCAN_OUT_BITS)) - (1u << MWW_FE_PCAN_OUT_BITS);
        }
    }

    /* Log scale */
    for (int c = 0; c < MWW_FE_CHANNELS; c++) {
        uint32_t v = sig[c] << t->correction;
        if (v > 1u) {
            v = mww_log_scaled(v);
        } else {
            v = 0u;
        }
        out[c] = (v > 0xFFFFu) ? 0xFFFFu : (uint16_t)v;
    }
}

/* Streaming step: feed 160 int16 samples (10 ms).
 * Matches pymicro_features.MicroFrontend:
 *   - Buffers until 480 samples (30 ms) are present.
 *   - Produces one 40-element raw uint16 frame and shifts by 160 samples.
 * Returns 1 if a feature frame was produced, 0 otherwise. */
static int mww_frontend_feed_160(MWWFrontend *f, const int16_t samples[MWW_FE_STEP_SAMPLES],
                                 uint16_t out[MWW_FE_CHANNELS]) {
    if (f->pcm_fill < MWW_FE_WINDOW_SAMPLES) {
        int space = MWW_FE_WINDOW_SAMPLES - f->pcm_fill;
        int n = (MWW_FE_STEP_SAMPLES < space) ? MWW_FE_STEP_SAMPLES : space;
        memcpy(f->pcm_buf + f->pcm_fill, samples, (size_t)n * sizeof(int16_t));
        f->pcm_fill += n;
        if (f->pcm_fill < MWW_FE_WINDOW_SAMPLES) {
            return 0;
        }
        mww_frontend_process_window(f, f->pcm_buf, out);
        /* Shift left by 160 samples so next 160 samples complete the next 480-sample window */
        memmove(f->pcm_buf, f->pcm_buf + MWW_FE_STEP_SAMPLES,
                (size_t)(MWW_FE_WINDOW_SAMPLES - MWW_FE_STEP_SAMPLES) * sizeof(int16_t));
        f->pcm_fill = MWW_FE_WINDOW_SAMPLES - MWW_FE_STEP_SAMPLES;
        return 1;
    }
    return 0;
}

#endif /* ECHO_MWW_FRONTEND_C */
