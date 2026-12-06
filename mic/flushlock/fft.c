/* Power-of-two real FFT / iFFT (double precision), exact match to numpy.fft.rfft/irfft. */
#ifndef ECHO_FFT_C
#define ECHO_FFT_C

#include "common.h"

#if (defined(__ARM_NEON) || defined(__ARM_NEON__)) && !defined(ECHO_USE_DOUBLE) && !defined(FFT_FORCE_SCALAR)
#include <arm_neon.h>
#define FFT_HAVE_NEON 1
static inline float32x4_t fft_rev4_f32(float32x4_t v) {
    float32x4_t r = vrev64q_f32(v);
    return vextq_f32(r, r, 2);
}
#else
#define FFT_HAVE_NEON 0
#endif

typedef struct {
    int n;          /* real FFT length (power of 2, e.g. 256 or 1024) */
    int nc;         /* complex FFT length = n / 2 */
    int log2_nc;
    int bitrev[STFT_N / 2];
    c64 tw_fwd[STFT_N / 2];   /* exp(-2pi i k / nc) */
    c64 tw_inv[STFT_N / 2];   /* exp(+2pi i k / nc) */
    c64 rtw_fwd[STFT_N / 2];  /* exp(-2pi i k / n) for k=0..nc-1 */
    c64 rtw_inv[STFT_N / 2];  /* exp(+2pi i k / n) for k=0..nc-1 */
    /* Pre-packed contiguous radix-4 stage twiddles (w1, w2, w3 per stage) for NEON vld2q */
    c64 st_w1_fwd[STFT_N / 2], st_w2_fwd[STFT_N / 2], st_w3_fwd[STFT_N / 2];
    c64 st_w1_inv[STFT_N / 2], st_w2_inv[STFT_N / 2], st_w3_inv[STFT_N / 2];
} RealFFTPlan;

static void rfft_init(RealFFTPlan *p, int n) {
    memset(p, 0, sizeof(*p));
    p->n = n;
    p->nc = n / 2;
    int lg = 0;
    while ((1 << lg) < p->nc) lg++;
    p->log2_nc = lg;

    for (int i = 0; i < p->nc; i++) {
        int x = i, r = 0;
        for (int b = 0; b < lg; b++) {
            r = (r << 1) | (x & 1);
            x >>= 1;
        }
        p->bitrev[i] = r;
        double ang = -2.0 * M_PI * (double)i / (double)p->nc;
        p->tw_fwd[i] = c64_make(cos(ang), sin(ang));
        p->tw_inv[i] = c64_make(cos(ang), -sin(ang));
        double rang = -2.0 * M_PI * (double)i / (double)n;
        p->rtw_fwd[i] = c64_make(cos(rang), sin(rang));
        p->rtw_inv[i] = c64_make(cos(rang), -sin(rang));
    }

    int len = (p->log2_nc & 1) ? 8 : 16;
    int off = 0;
    for (; len <= p->nc; len <<= 2) {
        int q = len >> 2;
        int step = p->nc / len;
        for (int k = 0; k < q; k++) {
            int s1 = k * step;
            p->st_w1_fwd[off + k] = p->tw_fwd[s1];
            p->st_w2_fwd[off + k] = p->tw_fwd[s1 * 2];
            p->st_w3_fwd[off + k] = p->tw_fwd[s1 * 3];
            p->st_w1_inv[off + k] = p->tw_inv[s1];
            p->st_w2_inv[off + k] = p->tw_inv[s1 * 2];
            p->st_w3_inv[off + k] = p->tw_inv[s1 * 3];
        }
        off += q;
    }
}

static void cfft_exec(const RealFFTPlan *p, c64 *buf, bool inverse) {
    int nc = p->nc;
    for (int i = 0; i < nc; i++) {
        int j = p->bitrev[i];
        if (i < j) {
            c64 tmp = buf[i];
            buf[i] = buf[j];
            buf[j] = tmp;
        }
    }
    const c64 *st_w1 = inverse ? p->st_w1_inv : p->st_w1_fwd;
    const c64 *st_w2 = inverse ? p->st_w2_inv : p->st_w2_fwd;
    const c64 *st_w3 = inverse ? p->st_w3_inv : p->st_w3_fwd;

    /* Stage 1 (len=2): twiddle is always 1 */
#if FFT_HAVE_NEON
    if (nc >= 8) {
        float *bf = &buf[0].r;
        for (int i = 0; i < nc; i += 8) {
            /* 4 radix-2 butterflies = 8 complex = 16 floats:
             * val[0]=u.r, val[1]=u.i, val[2]=v.r, val[3]=v.i */
            float32x4x4_t x = vld4q_f32(bf + 2 * i);
            float32x4x4_t y;
            y.val[0] = vaddq_f32(x.val[0], x.val[2]);
            y.val[1] = vaddq_f32(x.val[1], x.val[3]);
            y.val[2] = vsubq_f32(x.val[0], x.val[2]);
            y.val[3] = vsubq_f32(x.val[1], x.val[3]);
            vst4q_f32(bf + 2 * i, y);
        }
    } else
#endif
    {
        for (int i = 0; i < nc; i += 2) {
            c64 u = buf[i], v = buf[i + 1];
            buf[i] = c64_add(u, v);
            buf[i + 1] = c64_sub(u, v);
        }
    }

    int len;
    if (p->log2_nc & 1) {
        len = 8;
    } else if (nc >= 4) {
        real_t sgn = inverse ? (real_t)1.0 : (real_t)-1.0;
        for (int i = 0; i < nc; i += 4) {
            c64 u0 = buf[i], v0 = buf[i + 2];
            buf[i]     = c64_add(u0, v0);
            buf[i + 2] = c64_sub(u0, v0);
            c64 u1 = buf[i + 1], v1 = buf[i + 3];
            c64 jv = { -sgn * v1.i, sgn * v1.r };
            buf[i + 1] = c64_add(u1, jv);
            buf[i + 3] = c64_sub(u1, jv);
        }
        len = 16;
    } else {
        len = nc + 1;
    }

    /* Radix-4 stages: 4-complex NEON butterflies when q >= 4 (len >= 16) */
    real_t j_sgn = inverse ? (real_t)1.0 : (real_t)-1.0;
    int st_off = 0;
    for (; len <= nc; len <<= 2) {
        int q = len >> 2;
        const c64 *w1_tab = st_w1 + st_off;
        const c64 *w2_tab = st_w2 + st_off;
        const c64 *w3_tab = st_w3 + st_off;
        st_off += q;

#if FFT_HAVE_NEON
        if (q >= 4) {
            const float *w1f = &w1_tab[0].r;
            const float *w2f = &w2_tab[0].r;
            const float *w3f = &w3_tab[0].r;
            for (int i = 0; i < nc; i += len) {
                float *b0 = &(buf + i)[0].r;
                float *b1 = &(buf + i + q)[0].r;
                float *b2 = &(buf + i + 2 * q)[0].r;
                float *b3 = &(buf + i + 3 * q)[0].r;
                for (int k = 0; k < q; k += 4) {
                    float32x4x2_t x0 = vld2q_f32(b0 + 2 * k);
                    float32x4x2_t y1 = vld2q_f32(b1 + 2 * k);
                    float32x4x2_t y2 = vld2q_f32(b2 + 2 * k);
                    float32x4x2_t y3 = vld2q_f32(b3 + 2 * k);
                    float32x4x2_t w1 = vld2q_f32(w1f + 2 * k);
                    float32x4x2_t w2 = vld2q_f32(w2f + 2 * k);
                    float32x4x2_t w3 = vld2q_f32(w3f + 2 * k);

                    /* x1 = y1 * w2, x2 = y2 * w1, x3 = y3 * w3 */
                    float32x4_t x1r = vmlsq_f32(vmulq_f32(y1.val[0], w2.val[0]), y1.val[1], w2.val[1]);
                    float32x4_t x1i = vmlaq_f32(vmulq_f32(y1.val[0], w2.val[1]), y1.val[1], w2.val[0]);
                    float32x4_t x2r = vmlsq_f32(vmulq_f32(y2.val[0], w1.val[0]), y2.val[1], w1.val[1]);
                    float32x4_t x2i = vmlaq_f32(vmulq_f32(y2.val[0], w1.val[1]), y2.val[1], w1.val[0]);
                    float32x4_t x3r = vmlsq_f32(vmulq_f32(y3.val[0], w3.val[0]), y3.val[1], w3.val[1]);
                    float32x4_t x3i = vmlaq_f32(vmulq_f32(y3.val[0], w3.val[1]), y3.val[1], w3.val[0]);

                    float32x4_t t0r = vaddq_f32(x0.val[0], x1r);
                    float32x4_t t0i = vaddq_f32(x0.val[1], x1i);
                    float32x4_t t1r = vsubq_f32(x0.val[0], x1r);
                    float32x4_t t1i = vsubq_f32(x0.val[1], x1i);
                    float32x4_t t2r = vaddq_f32(x2r, x3r);
                    float32x4_t t2i = vaddq_f32(x2i, x3i);
                    float32x4_t t3r = vsubq_f32(x2r, x3r);
                    float32x4_t t3i = vsubq_f32(x2i, x3i);

                    float32x4x2_t o0, o1, o2, o3;
                    o0.val[0] = vaddq_f32(t0r, t2r);
                    o0.val[1] = vaddq_f32(t0i, t2i);
                    o2.val[0] = vsubq_f32(t0r, t2r);
                    o2.val[1] = vsubq_f32(t0i, t2i);
                    if (inverse) {
                        /* jt3 = (-t3i, +t3r) */
                        o1.val[0] = vsubq_f32(t1r, t3i);
                        o1.val[1] = vaddq_f32(t1i, t3r);
                        o3.val[0] = vaddq_f32(t1r, t3i);
                        o3.val[1] = vsubq_f32(t1i, t3r);
                    } else {
                        /* jt3 = (+t3i, -t3r) */
                        o1.val[0] = vaddq_f32(t1r, t3i);
                        o1.val[1] = vsubq_f32(t1i, t3r);
                        o3.val[0] = vsubq_f32(t1r, t3i);
                        o3.val[1] = vaddq_f32(t1i, t3r);
                    }
                    vst2q_f32(b0 + 2 * k, o0);
                    vst2q_f32(b1 + 2 * k, o1);
                    vst2q_f32(b2 + 2 * k, o2);
                    vst2q_f32(b3 + 2 * k, o3);
                }
            }
            continue;
        }
#endif
        for (int i = 0; i < nc; i += len) {
            c64 *b0 = buf + i;
            c64 *b1 = b0 + q;
            c64 *b2 = b1 + q;
            c64 *b3 = b2 + q;
            /* k = 0: all twiddles are 1 */
            {
                c64 x0 = b0[0], x1 = b1[0], x2 = b2[0], x3 = b3[0];
                c64 t0 = c64_add(x0, x1), t1 = c64_sub(x0, x1);
                c64 t2 = c64_add(x2, x3), t3 = c64_sub(x2, x3);
                c64 jt3 = { -j_sgn * t3.i, j_sgn * t3.r };
                b0[0] = c64_add(t0, t2);
                b2[0] = c64_sub(t0, t2);
                b1[0] = c64_add(t1, jt3);
                b3[0] = c64_sub(t1, jt3);
            }
            for (int k = 1; k < q; k++) {
                c64 x0 = b0[k];
                c64 x1 = c64_mul(b1[k], w2_tab[k]);
                c64 x2 = c64_mul(b2[k], w1_tab[k]);
                c64 x3 = c64_mul(b3[k], w3_tab[k]);
                c64 t0 = c64_add(x0, x1), t1 = c64_sub(x0, x1);
                c64 t2 = c64_add(x2, x3), t3 = c64_sub(x2, x3);
                c64 jt3 = { -j_sgn * t3.i, j_sgn * t3.r };
                b0[k] = c64_add(t0, t2);
                b2[k] = c64_sub(t0, t2);
                b1[k] = c64_add(t1, jt3);
                b3[k] = c64_sub(t1, jt3);
            }
        }
    }

    if (inverse) {
        real_t inv_nc = (real_t)(1.0 / (double)nc);
#if FFT_HAVE_NEON
        float32x4_t vinv = vdupq_n_f32(inv_nc);
        float *bf = &buf[0].r;
        for (int i = 0; i < 2 * nc; i += 4) {
            vst1q_f32(bf + i, vmulq_f32(vld1q_f32(bf + i), vinv));
        }
#else
        for (int i = 0; i < nc; i++) {
            buf[i].r *= inv_nc;
            buf[i].i *= inv_nc;
        }
#endif
    }
}

/* Real forward FFT: in[0..n-1] -> out[0..n/2] */
static void rfft_forward(const RealFFTPlan *p, const real_t *in, c64 *out) {
    int nc = p->nc;
    c64 tmp[STFT_N / 2];
    for (int i = 0; i < nc; i++) {
        tmp[i].r = in[2 * i];
        tmp[i].i = in[2 * i + 1];
    }
    cfft_exec(p, tmp, false);

    out[0] = c64_make(tmp[0].r + tmp[0].i, 0.0);
    out[nc] = c64_make(tmp[0].r - tmp[0].i, 0.0);

    const real_t half = (real_t)0.5;
    int k = 1;
#if FFT_HAVE_NEON
    {
        const float *tf = &tmp[0].r;
        const float *wf = &p->rtw_fwd[0].r;
        float *of = &out[0].r;
        float32x4_t vhalf = vdupq_n_f32(0.5f);
        for (; k + 4 <= nc; k += 4) {
            float32x4x2_t zk = vld2q_f32(tf + 2 * k);
            float32x4x2_t zrev = vld2q_f32(tf + 2 * (nc - k - 3));
            float32x4_t zmkr = fft_rev4_f32(zrev.val[0]);
            float32x4_t zmki = vnegq_f32(fft_rev4_f32(zrev.val[1]));
            float32x4_t xer = vmulq_f32(vaddq_f32(zk.val[0], zmkr), vhalf);
            float32x4_t xei = vmulq_f32(vaddq_f32(zk.val[1], zmki), vhalf);
            float32x4_t dr = vsubq_f32(zk.val[0], zmkr);
            float32x4_t di = vsubq_f32(zk.val[1], zmki);
            float32x4_t xor_ = vmulq_f32(vhalf, di);
            float32x4_t xoi = vnegq_f32(vmulq_f32(vhalf, dr));
            float32x4x2_t w = vld2q_f32(wf + 2 * k);
            float32x4x2_t res;
            res.val[0] = vmlsq_f32(vmlaq_f32(xer, w.val[0], xor_), w.val[1], xoi);
            res.val[1] = vmlaq_f32(vmlaq_f32(xei, w.val[0], xoi), w.val[1], xor_);
            vst2q_f32(of + 2 * k, res);
        }
    }
#endif
    for (; k < nc; k++) {
        c64 zk = tmp[k];
        c64 zmk = c64_conj(tmp[nc - k]);
        c64 xe = { (zk.r + zmk.r) * half, (zk.i + zmk.i) * half };
        c64 diff = c64_sub(zk, zmk);
        c64 xo = { half * diff.i, -half * diff.r };
        c64 w = p->rtw_fwd[k];
        out[k] = c64_add(xe, c64_mul(w, xo));
    }
}

/* Real inverse FFT: in[0..n/2] -> out[0..n-1] (matches np.fft.irfft scaling 1/N) */
static void rfft_inverse(const RealFFTPlan *p, const c64 *in, real_t *out) {
    int nc = p->nc;
    c64 tmp[STFT_N / 2];
    const real_t half = (real_t)0.5;
    tmp[0].r = half * (in[0].r + in[nc].r);
    tmp[0].i = half * (in[0].r - in[nc].r);

    int k = 1;
#if FFT_HAVE_NEON
    {
        const float *inf = &in[0].r;
        const float *wf = &p->rtw_inv[0].r;
        float *tf = &tmp[0].r;
        float32x4_t vhalf = vdupq_n_f32(0.5f);
        for (; k + 4 <= nc; k += 4) {
            float32x4x2_t xk = vld2q_f32(inf + 2 * k);
            float32x4x2_t xrev = vld2q_f32(inf + 2 * (nc - k - 3));
            float32x4_t xmkr = fft_rev4_f32(xrev.val[0]);
            float32x4_t xmki = vnegq_f32(fft_rev4_f32(xrev.val[1]));
            float32x4_t xer = vmulq_f32(vaddq_f32(xk.val[0], xmkr), vhalf);
            float32x4_t xei = vmulq_f32(vaddq_f32(xk.val[1], xmki), vhalf);
            float32x4_t xdr = vmulq_f32(vsubq_f32(xk.val[0], xmkr), vhalf);
            float32x4_t xdi = vmulq_f32(vsubq_f32(xk.val[1], xmki), vhalf);
            float32x4x2_t w = vld2q_f32(wf + 2 * k);
            float32x4_t xor_ = vmlsq_f32(vmulq_f32(xdr, w.val[0]), xdi, w.val[1]);
            float32x4_t xoi = vmlaq_f32(vmulq_f32(xdr, w.val[1]), xdi, w.val[0]);
            float32x4x2_t res;
            res.val[0] = vsubq_f32(xer, xoi);
            res.val[1] = vaddq_f32(xei, xor_);
            vst2q_f32(tf + 2 * k, res);
        }
    }
#endif
    for (; k < nc; k++) {
        c64 xk = in[k];
        c64 xmk = c64_conj(in[nc - k]);
        c64 xe = { (xk.r + xmk.r) * half, (xk.i + xmk.i) * half };
        c64 xdiff = { (xk.r - xmk.r) * half, (xk.i - xmk.i) * half };
        c64 xo = c64_mul(xdiff, p->rtw_inv[k]);
        tmp[k].r = xe.r - xo.i;
        tmp[k].i = xe.i + xo.r;
    }
    cfft_exec(p, tmp, true);

    for (int i = 0; i < nc; i++) {
        out[2 * i] = tmp[i].r;
        out[2 * i + 1] = tmp[i].i;
    }
}

/* 4-beam vertical NEON real inverse FFT: computes 4 independent 1024-pt real iFFTs simultaneously.
 * Pure vld1q/vst1q across all stages (no vld2q deinterleave, 4x fewer twiddle loads, fused bit-rev). */
static void rfft_inverse_x4(
    const RealFFTPlan *p,
    const c64 *in0, const c64 *in1, const c64 *in2, const c64 *in3,
    real_t *out0, real_t *out1, real_t *out2, real_t *out3
) {
#if FFT_HAVE_NEON
    int nc = p->nc;
    float br[STFT_N / 2][4];
    float bi[STFT_N / 2][4];

    /* Fused rfft pre-pack + bit-reversal (k = 0..nc-1) */
    {
        float x0r[4] = { in0[0].r, in1[0].r, in2[0].r, in3[0].r };
        float xnr[4] = { in0[nc].r, in1[nc].r, in2[nc].r, in3[nc].r };
        float32x4_t v0 = vld1q_f32(x0r), vn = vld1q_f32(xnr), vh = vdupq_n_f32(0.5f);
        vst1q_f32(br[0], vmulq_f32(vh, vaddq_f32(v0, vn)));
        vst1q_f32(bi[0], vmulq_f32(vh, vsubq_f32(v0, vn)));
    }
    float32x4_t vhalf = vdupq_n_f32(0.5f);
    for (int k = 1; k < nc; k++) {
        int j = p->bitrev[k];
        int mk = nc - k;
        float xkr[4]  = { in0[k].r,  in1[k].r,  in2[k].r,  in3[k].r  };
        float xki[4]  = { in0[k].i,  in1[k].i,  in2[k].i,  in3[k].i  };
        float xmkr[4] = { in0[mk].r, in1[mk].r, in2[mk].r, in3[mk].r };
        float xmki[4] = { -in0[mk].i, -in1[mk].i, -in2[mk].i, -in3[mk].i };
        float32x4_t vr  = vld1q_f32(xkr);
        float32x4_t vi  = vld1q_f32(xki);
        float32x4_t vmr = vld1q_f32(xmkr);
        float32x4_t vmi = vld1q_f32(xmki);
        float32x4_t xer = vmulq_f32(vhalf, vaddq_f32(vr, vmr));
        float32x4_t xei = vmulq_f32(vhalf, vaddq_f32(vi, vmi));
        float32x4_t xdr = vmulq_f32(vhalf, vsubq_f32(vr, vmr));
        float32x4_t xdi = vmulq_f32(vhalf, vsubq_f32(vi, vmi));
        float32x4_t wr  = vdupq_n_f32(p->rtw_inv[k].r);
        float32x4_t wi  = vdupq_n_f32(p->rtw_inv[k].i);
        float32x4_t xor_ = vmlsq_f32(vmulq_f32(xdr, wr), xdi, wi);
        float32x4_t xoi_ = vmlaq_f32(vmulq_f32(xdr, wi), xdi, wr);
        vst1q_f32(br[j], vsubq_f32(xer, xoi_));
        vst1q_f32(bi[j], vaddq_f32(xei, xor_));
    }

    /* Stage 1 (len = 2): pure NEON, zero multiplies */
    for (int i = 0; i < nc; i += 2) {
        float32x4_t ur = vld1q_f32(br[i]),     ui = vld1q_f32(bi[i]);
        float32x4_t vr = vld1q_f32(br[i + 1]), vi = vld1q_f32(bi[i + 1]);
        vst1q_f32(br[i],     vaddq_f32(ur, vr));
        vst1q_f32(bi[i],     vaddq_f32(ui, vi));
        vst1q_f32(br[i + 1], vsubq_f32(ur, vr));
        vst1q_f32(bi[i + 1], vsubq_f32(ui, vi));
    }

    int len;
    if (p->log2_nc & 1) {
        len = 8;
    } else if (nc >= 4) {
        for (int i = 0; i < nc; i += 4) {
            float32x4_t u0r = vld1q_f32(br[i]),     u0i = vld1q_f32(bi[i]);
            float32x4_t v0r = vld1q_f32(br[i + 2]), v0i = vld1q_f32(bi[i + 2]);
            vst1q_f32(br[i],     vaddq_f32(u0r, v0r));
            vst1q_f32(bi[i],     vaddq_f32(u0i, v0i));
            vst1q_f32(br[i + 2], vsubq_f32(u0r, v0r));
            vst1q_f32(bi[i + 2], vsubq_f32(u0i, v0i));
            float32x4_t u1r = vld1q_f32(br[i + 1]), u1i = vld1q_f32(bi[i + 1]);
            float32x4_t v1r = vld1q_f32(br[i + 3]), v1i = vld1q_f32(bi[i + 3]);
            /* inverse: jv = (-v1i, +v1r) */
            vst1q_f32(br[i + 1], vsubq_f32(u1r, v1i));
            vst1q_f32(bi[i + 1], vaddq_f32(u1i, v1r));
            vst1q_f32(br[i + 3], vaddq_f32(u1r, v1i));
            vst1q_f32(bi[i + 3], vsubq_f32(u1i, v1r));
        }
        len = 16;
    } else {
        len = nc + 1;
    }

    /* All radix-4 stages (len = 8, 32, 128, 512) 100% pure NEON with shared twiddles! */
    int st_off = 0;
    for (; len <= nc; len <<= 2) {
        int q = len >> 2;
        const c64 *w1_tab = p->st_w1_inv + st_off;
        const c64 *w2_tab = p->st_w2_inv + st_off;
        const c64 *w3_tab = p->st_w3_inv + st_off;
        st_off += q;

        for (int i = 0; i < nc; i += len) {
            int i0 = i, i1 = i + q, i2 = i + 2 * q, i3 = i + 3 * q;
            /* k = 0: all twiddles = (1, 0) */
            {
                float32x4_t x0r = vld1q_f32(br[i0]), x0i = vld1q_f32(bi[i0]);
                float32x4_t x1r = vld1q_f32(br[i1]), x1i = vld1q_f32(bi[i1]);
                float32x4_t x2r = vld1q_f32(br[i2]), x2i = vld1q_f32(bi[i2]);
                float32x4_t x3r = vld1q_f32(br[i3]), x3i = vld1q_f32(bi[i3]);
                float32x4_t t0r = vaddq_f32(x0r, x1r), t0i = vaddq_f32(x0i, x1i);
                float32x4_t t1r = vsubq_f32(x0r, x1r), t1i = vsubq_f32(x0i, x1i);
                float32x4_t t2r = vaddq_f32(x2r, x3r), t2i = vaddq_f32(x2i, x3i);
                float32x4_t t3r = vsubq_f32(x2r, x3r), t3i = vsubq_f32(x2i, x3i);
                vst1q_f32(br[i0], vaddq_f32(t0r, t2r));
                vst1q_f32(bi[i0], vaddq_f32(t0i, t2i));
                vst1q_f32(br[i2], vsubq_f32(t0r, t2r));
                vst1q_f32(bi[i2], vsubq_f32(t0i, t2i));
                vst1q_f32(br[i1], vsubq_f32(t1r, t3i));
                vst1q_f32(bi[i1], vaddq_f32(t1i, t3r));
                vst1q_f32(br[i3], vaddq_f32(t1r, t3i));
                vst1q_f32(bi[i3], vsubq_f32(t1i, t3r));
            }
            for (int k = 1; k < q; k++) {
                float32x4_t x0r = vld1q_f32(br[i0 + k]), x0i = vld1q_f32(bi[i0 + k]);
                float32x4_t y1r = vld1q_f32(br[i1 + k]), y1i = vld1q_f32(bi[i1 + k]);
                float32x4_t y2r = vld1q_f32(br[i2 + k]), y2i = vld1q_f32(bi[i2 + k]);
                float32x4_t y3r = vld1q_f32(br[i3 + k]), y3i = vld1q_f32(bi[i3 + k]);

                float32x4_t w2r = vdupq_n_f32(w2_tab[k].r), w2i = vdupq_n_f32(w2_tab[k].i);
                float32x4_t w1r = vdupq_n_f32(w1_tab[k].r), w1i = vdupq_n_f32(w1_tab[k].i);
                float32x4_t w3r = vdupq_n_f32(w3_tab[k].r), w3i = vdupq_n_f32(w3_tab[k].i);

                float32x4_t x1r = vmlsq_f32(vmulq_f32(y1r, w2r), y1i, w2i);
                float32x4_t x1i = vmlaq_f32(vmulq_f32(y1r, w2i), y1i, w2r);
                float32x4_t x2r = vmlsq_f32(vmulq_f32(y2r, w1r), y2i, w1i);
                float32x4_t x2i = vmlaq_f32(vmulq_f32(y2r, w1i), y2i, w1r);
                float32x4_t x3r = vmlsq_f32(vmulq_f32(y3r, w3r), y3i, w3i);
                float32x4_t x3i = vmlaq_f32(vmulq_f32(y3r, w3i), y3i, w3r);

                float32x4_t t0r = vaddq_f32(x0r, x1r), t0i = vaddq_f32(x0i, x1i);
                float32x4_t t1r = vsubq_f32(x0r, x1r), t1i = vsubq_f32(x0i, x1i);
                float32x4_t t2r = vaddq_f32(x2r, x3r), t2i = vaddq_f32(x2i, x3i);
                float32x4_t t3r = vsubq_f32(x2r, x3r), t3i = vsubq_f32(x2i, x3i);

                vst1q_f32(br[i0 + k], vaddq_f32(t0r, t2r));
                vst1q_f32(bi[i0 + k], vaddq_f32(t0i, t2i));
                vst1q_f32(br[i2 + k], vsubq_f32(t0r, t2r));
                vst1q_f32(bi[i2 + k], vsubq_f32(t0i, t2i));
                vst1q_f32(br[i1 + k], vsubq_f32(t1r, t3i));
                vst1q_f32(bi[i1 + k], vaddq_f32(t1i, t3r));
                vst1q_f32(br[i3 + k], vaddq_f32(t1r, t3i));
                vst1q_f32(bi[i3 + k], vsubq_f32(t1i, t3r));
            }
        }
    }

    float inv_nc = (float)(1.0 / (double)nc);
    float32x4_t vinv = vdupq_n_f32(inv_nc);
    for (int i = 0; i < nc; i++) {
        float32x4_t vr = vmulq_f32(vld1q_f32(br[i]), vinv);
        float32x4_t vi = vmulq_f32(vld1q_f32(bi[i]), vinv);
        float sr[4], si[4];
        vst1q_f32(sr, vr);
        vst1q_f32(si, vi);
        out0[2 * i] = sr[0]; out0[2 * i + 1] = si[0];
        out1[2 * i] = sr[1]; out1[2 * i + 1] = si[1];
        out2[2 * i] = sr[2]; out2[2 * i + 1] = si[2];
        out3[2 * i] = sr[3]; out3[2 * i + 1] = si[3];
    }
#else
    rfft_inverse(p, in0, out0);
    rfft_inverse(p, in1, out1);
    rfft_inverse(p, in2, out2);
    rfft_inverse(p, in3, out3);
#endif
}

#endif /* ECHO_FFT_C */
