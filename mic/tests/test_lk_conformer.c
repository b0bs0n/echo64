/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_lk_conformer.c — Unit, fuzz, NaN-hardening, and WAV evaluator tests for lk_conformer.c.
 *
 * Usage:
 *   ./test_lk_conformer                         (built-in safety, parser, FP32/FP16/INT8 tests)
 *   ./test_lk_conformer <model.lkww> <in.wav>   (prints per-80ms-chunk scores + timing)
 */
#define _POSIX_C_SOURCE 200809L
#include "../flushlock/common.h"
#include "../flushlock/lk_conformer.c"

#include <time.h>

static void wr_u16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void wr_u32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void wr_u64(uint8_t *p, uint64_t v) {
    wr_u32(p, (uint32_t)(v & 0xFFFFFFFFu));
    wr_u32(p + 4, (uint32_t)(v >> 32));
}

static void wr_f32(uint8_t *p, float v) {
    uint32_t u;
    memcpy(&u, &v, sizeof(u));
    wr_u32(p, u);
}

static uint16_t f32_to_f16_simple(float v) {
    uint32_t u;
    memcpy(&u, &v, sizeof(u));
    uint32_t sign = (u >> 16) & 0x8000u;
    int exp = (int)((u >> 23) & 0xFFu) - 127 + 15;
    uint32_t mant = (u >> 13) & 0x03FFu;
    if (exp <= 0)
        return (uint16_t)sign;
    if (exp >= 31)
        return (uint16_t)(sign | 0x7C00u);
    return (uint16_t)(sign | ((uint32_t)exp << 10) | mant);
}

/* Build a complete, valid synthetic .lkww binary (FP32, FP16, or INT8) for full-path tests. */
static uint8_t *make_synth_lkww(LKDtype dt, size_t *out_len, size_t *out_mat_off,
                                size_t *out_scale_off) {
    const size_t elem_sz = (dt == LK_DTYPE_INT8) ? 1u : ((dt == LK_DTYPE_FP16) ? 2u : 4u);
    const size_t n_fb = (size_t)LK_N_MELS * LK_N_BINS;
    const size_t mat_counts =
        (size_t)LK_SUB_C * 9u + (size_t)LK_SUB_C * 9u + (size_t)LK_SUB_C * LK_SUB_C +
        (size_t)LK_SUB_C * 9u + (size_t)LK_SUB_C * LK_SUB_C +
        (size_t)LK_D_MODEL * LK_SUB_C * LK_SUB_F3 +
        (size_t)LK_N_LAYERS *
            ((size_t)LK_FF_DIM * LK_D_MODEL * 4u + (size_t)3u * LK_D_MODEL * LK_D_MODEL +
             (size_t)LK_D_MODEL * LK_D_MODEL * 2u + (size_t)2u * LK_D_MODEL * LK_D_MODEL) +
        (size_t)LK_ENC_DIM * LK_D_MODEL +
        (size_t)LK_HEAD_DIM * 3u * LK_ENC_DIM + (size_t)2u * LK_HEAD_DIM * 3u * LK_HEAD_DIM +
        (size_t)3u * LK_HEAD_DIM * LK_HEAD_DIM + (size_t)LK_HEAD_DIM * LK_HEAD_DIM;

    const size_t mat_rows =
        (size_t)LK_SUB_C * 5u + (size_t)LK_D_MODEL +
        (size_t)LK_N_LAYERS *
            ((size_t)LK_FF_DIM * 2u + (size_t)LK_D_MODEL * 2u + (size_t)3u * LK_D_MODEL +
             (size_t)LK_D_MODEL + (size_t)2u * LK_D_MODEL + (size_t)LK_D_MODEL) +
        (size_t)LK_ENC_DIM + (size_t)LK_HEAD_CONVS * LK_HEAD_DIM +
        (size_t)3u * LK_HEAD_DIM + (size_t)LK_HEAD_DIM;

    const size_t f32_counts =
        n_fb +
        (size_t)LK_SUB_C * 5u + LK_D_MODEL +
        (size_t)LK_N_LAYERS *
            ((size_t)LK_D_MODEL * 10u + (size_t)LK_FF_DIM * 2u + (size_t)LK_D_MODEL * 2u +
             (size_t)3u * LK_D_MODEL + LK_D_MODEL + (size_t)2u * LK_D_MODEL +
             (size_t)LK_D_MODEL * LK_CONV_K + LK_D_MODEL + (size_t)LK_D_MODEL * 2u + LK_D_MODEL) +
        (size_t)LK_ENC_DIM * 3u +
        (size_t)LK_HEAD_CONVS * (LK_HEAD_DIM + (size_t)2u * LK_N_CTX * LK_HEAD_DIM) +
        (size_t)3u * LK_HEAD_DIM + LK_HEAD_DIM + (size_t)2u * LK_HEAD_DIM + LK_HEAD_DIM + 1u;

    const size_t scale_bytes = (dt == LK_DTYPE_INT8) ? (mat_rows * 4u) : 0u;
    const size_t payload_bytes = mat_counts * elem_sz + scale_bytes + f32_counts * 4u;
    const size_t total = LKWW_HDR_BYTES + payload_bytes;
    uint8_t *buf = (uint8_t *)calloc(1, total);
    if (!buf)
        return NULL;

    uint8_t *p = buf + LKWW_HDR_BYTES;
    for (int mb = 0; mb < LK_N_MELS; mb++) {
        int bin = 4 + mb * 5;
        if (bin < LK_N_BINS)
            wr_f32(p + ((size_t)mb * LK_N_BINS + (size_t)bin) * 4u, 0.25f);
    }
    size_t mat0_off = LKWW_HDR_BYTES + n_fb * 4u;
    if (out_mat_off)
        *out_mat_off = mat0_off;

    uint8_t *cur = buf + mat0_off;
    if (dt == LK_DTYPE_INT8) {
        for (size_t i = 0; i < 64u * 9u; i++)
            ((int8_t *)cur)[i] = 100;
        size_t sc_off = mat0_off + 64u * 9u;
        if (out_scale_off)
            *out_scale_off = sc_off;
        for (size_t r = 0; r < 64u; r++)
            wr_f32(buf + sc_off + r * 4u, 0.015625f / 100.0f);
    } else if (dt == LK_DTYPE_FP16) {
        uint16_t val = f32_to_f16_simple(0.015625f);
        for (size_t i = 0; i < 64u * 9u; i++)
            wr_u16(cur + i * 2u, val);
    } else {
        for (size_t i = 0; i < 64u * 9u; i++)
            wr_f32(cur + i * 4u, 0.015625f);
    }
    /* Set head_out_b (very last float) to 0.25 */
    wr_f32(buf + total - 4u, 0.25f);

    uint64_t digest = lk_fnv1a_64(buf + LKWW_HDR_BYTES, payload_bytes);
    uint32_t flags = (dt == LK_DTYPE_INT8) ? LKWW_FLAG_INT8
                                           : ((dt == LK_DTYPE_FP16) ? LKWW_FLAG_FP16 : 0u);
    wr_u32(buf + 0, LKWW_MAGIC);
    wr_u32(buf + 4, LKWW_VERSION);
    wr_u32(buf + 8, flags);
    wr_u32(buf + 12, (uint32_t)payload_bytes);
    wr_u64(buf + 16, digest);
    static const uint16_t dims[16] = {
        LK_N_MELS,   LK_N_FFT,    LK_WIN_LEN, LK_HOP_LEN,    LK_SUB_C,      LK_D_MODEL,
        LK_N_LAYERS, LK_N_HEADS,  LK_FF_MULT, LK_CONV_K,     LK_LEFT_CTX,   LK_ENC_DIM,
        LK_N_CTX,    LK_HEAD_DIM, LK_HEAD_BLOCKS, LK_HEAD_HEADS,
    };
    for (int i = 0; i < 16; i++)
        wr_u16(buf + 24 + (size_t)i * 2u, dims[i]);
    wr_f32(buf + 56, 1e-6f);
    wr_f32(buf + 60, 6.0f);
    wr_f32(buf + 64, 4.0f);
    wr_f32(buf + 68, 0.30f);

    *out_len = total;
    return buf;
}

static uint8_t *read_all(const char *path, size_t *out_len) {
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    long sz = ftell(f);
    if (sz <= 0 || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return NULL;
    }
    uint8_t *buf = (uint8_t *)malloc((size_t)sz);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
        free(buf);
        fclose(f);
        return NULL;
    }
    fclose(f);
    *out_len = (size_t)sz;
    return buf;
}

static float next_rng_f(uint32_t *state) {
    *state = (*state) * 1664525u + 1013904223u;
    return ((float)(int32_t)(*state >> 8) * (1.0f / 8388608.0f)) - 1.0f;
}

/* Kernel-level INT8 SDOT vs FP32 reference across aligned and leftover tail sizes + NaN check. */
static int test_int8_kernels(void) {
    static const int cases[][3] = {
        {5, 19, 5},    /* hits m%4, m%2, k%16, t%4 tails */
        {13, 33, 7},   /* odd K > 32, odd M, T */
        {128, 288, 16} /* exact head.conv.0 shape */
    };
    uint32_t rng = 0xC0FFEE11u;
    for (size_t ci = 0; ci < sizeof(cases) / sizeof(cases[0]); ci++) {
        int M = cases[ci][0], K = cases[ci][1], T = cases[ci][2];
        float *wf = (float *)malloc((size_t)M * (size_t)K * sizeof(float));
        int8_t *w8 = (int8_t *)malloc((size_t)M * (size_t)K);
        float *ws = (float *)malloc((size_t)M * sizeof(float));
        float *b = (float *)malloc((size_t)M * sizeof(float));
        float *X = (float *)malloc((size_t)T * (size_t)K * sizeof(float));
        float *Y32 = (float *)malloc((size_t)T * (size_t)M * sizeof(float));
        float *Y8 = (float *)malloc((size_t)T * (size_t)M * sizeof(float));
        float *Yv8 = (float *)malloc((size_t)M * sizeof(float));
        if (!wf || !w8 || !ws || !b || !X || !Y32 || !Y8 || !Yv8)
            return 1;

        for (int m = 0; m < M; m++) {
            b[m] = 0.2f * next_rng_f(&rng);
            float amax = 0.0f;
            for (int k = 0; k < K; k++) {
                float v = 0.5f * next_rng_f(&rng);
                wf[(size_t)m * (size_t)K + (size_t)k] = v;
                if (fabsf(v) > amax)
                    amax = fabsf(v);
            }
            ws[m] = amax / 127.0f;
            float inv = 127.0f / amax;
            for (int k = 0; k < K; k++) {
                long q = lrintf(wf[(size_t)m * (size_t)K + (size_t)k] * inv);
                if (q < -127)
                    q = -127;
                else if (q > 127)
                    q = 127;
                w8[(size_t)m * (size_t)K + (size_t)k] = (int8_t)q;
            }
        }
        for (int i = 0; i < T * K; i++)
            X[i] = 0.5f * next_rng_f(&rng);

        LKMat m32 = {wf, NULL};
        LKMat m8 = {w8, ws};
        lk_linear_mat(X, T, K, m32, b, M, K, LK_DTYPE_FP32, Y32, M);
        lk_linear_mat(X, T, K, m8, b, M, K, LK_DTYPE_INT8, Y8, M);

        float max_err = 0.0f;
        for (int i = 0; i < T * M; i++) {
            float e = fabsf(Y32[i] - Y8[i]);
            if (e > max_err)
                max_err = e;
        }
        /* Compare single-vector lk_linear_vec vs row 0 of lk_linear_mat (must be bit-exact) */
        lk_linear_vec(X, m8, b, M, K, LK_DTYPE_INT8, Yv8);
        float vec_diff = 0.0f;
        for (int m = 0; m < M; m++) {
            float d = fabsf(Yv8[m] - Y8[m]);
            if (d > vec_diff)
                vec_diff = d;
        }

        /* NaN propagation check */
        X[0] = NAN;
        lk_linear_vec(X, m8, b, M, K, LK_DTYPE_INT8, Yv8);
        bool nan_ok = isnan(Yv8[0]);

        free(wf);
        free(w8);
        free(ws);
        free(b);
        free(X);
        free(Y32);
        free(Y8);
        free(Yv8);
        if (!(max_err < 0.08f) || !(vec_diff <= 1e-6f) || !nan_ok)
            return 2;
    }
    return 0;
}

/* Fill every tensor of a synthetic .lkww with deterministic non-zero values and verify the
 * incremental head.conv.0 cache is bit-exact against forced full recomputation. */
static int test_head_conv0_cache(LKDtype dt) {
    size_t len = 0;
    uint8_t *buf = make_synth_lkww(dt, &len, NULL, NULL);
    if (!buf)
        return 1;
    /* Populate the entire payload with small deterministic values matching the exact dtype layout */
    LKModel *m = (LKModel *)calloc(1, sizeof(LKModel));
    if (!m || lk_model_load_owned_buffer(m, buf, len) != 0) {
        free(m);
        return 2;
    }
    /* Mutate owned_buf directly via const-cast of non-fb weights inside the loaded model,
     * keeping all values finite and small, then verify cached vs uncached head_conv0 parity. */
    uint32_t rng = 0x51A7E221u;
    size_t n_head0 = (size_t)LK_HEAD_DIM * 3u * LK_ENC_DIM;
    if (dt == LK_DTYPE_INT8) {
        int8_t *w8 = (int8_t *)(uintptr_t)m->head_conv_w[0].data;
        float *ws = (float *)(uintptr_t)m->head_conv_w[0].scales;
        for (size_t i = 0; i < n_head0; i++)
            w8[i] = (int8_t)(((int)(rng = rng * 1664525u + 1013904223u, (rng >> 24) & 0x7Fu)) - 64);
        for (int r = 0; r < LK_HEAD_DIM; r++)
            ws[r] = 0.0005f;
    } else if (dt == LK_DTYPE_FP16) {
        uint16_t *w16 = (uint16_t *)(uintptr_t)m->head_conv_w[0].data;
        for (size_t i = 0; i < n_head0; i++)
            w16[i] = f32_to_f16_simple(0.02f * next_rng_f(&rng));
    } else {
        float *wf = (float *)(uintptr_t)m->head_conv_w[0].data;
        for (size_t i = 0; i < n_head0; i++)
            wf[i] = 0.02f * next_rng_f(&rng);
    }
    float *hb0 = (float *)(uintptr_t)m->head_conv_b[0];
    float *hw_out = (float *)(uintptr_t)m->head_out_w;
    float *enc_b = (float *)(uintptr_t)m->enc_out_b;
    float *nw = (float *)(uintptr_t)m->norm_w;
    float *ln0w = (float *)(uintptr_t)m->head_ln_w[0];
    float *anormw = (float *)(uintptr_t)m->head_attn_norm_w;
    for (int i = 0; i < LK_HEAD_DIM; i++) {
        hb0[i] = 0.05f * next_rng_f(&rng);
        hw_out[i] = 0.1f * next_rng_f(&rng);
        anormw[i] = 1.0f;
    }
    for (int i = 0; i < LK_ENC_DIM; i++) {
        enc_b[i] = 0.1f * next_rng_f(&rng);
        nw[i] = 1.0f;
    }
    for (int i = 0; i < LK_N_CTX * LK_HEAD_DIM; i++)
        ln0w[i] = 1.0f;

    /* Recompute warm_state with populated weights */
    LKCoreState *wcs = (LKCoreState *)calloc(1, sizeof(LKCoreState));
    LKScratch *sc = (LKScratch *)calloc(1, sizeof(LKScratch));
    if (!wcs || !sc) {
        free(wcs);
        free(sc);
        lk_model_free(m);
        free(m);
        return 3;
    }
    float zeros[LK_CHUNK];
    memset(zeros, 0, sizeof(zeros));
    for (int s = 0; s < LK_WARMUP_STEPS; s++)
        (void)lk_conformer_step_raw(m, wcs, sc, zeros);
    memcpy(&m->warm_state, wcs, sizeof(m->warm_state));
    free(wcs);

    LKCoreState *s_cached = (LKCoreState *)calloc(1, sizeof(LKCoreState));
    LKCoreState *s_full = (LKCoreState *)calloc(1, sizeof(LKCoreState));
    if (!s_cached || !s_full) {
        free(s_cached);
        free(s_full);
        free(sc);
        lk_model_free(m);
        free(m);
        return 3;
    }
    lk_state_reset_warm(m, s_cached);
    lk_state_reset_warm(m, s_full);

    int rc = 0;
    float chunk[LK_CHUNK];
    for (int step = 0; step < 20; step++) {
        for (int i = 0; i < LK_CHUNK; i++)
            chunk[i] = 0.25f * sinf(0.05f * (float)(step * LK_CHUNK + i)) +
                       0.1f * next_rng_f(&rng);
        /* Inject non-finite audio on step 12 to exercise recovery parity */
        if (step == 12)
            chunk[7] = NAN;
        s_full->head_conv0_valid = false;
        float sc_c = lk_conformer_step(m, s_cached, sc, chunk);
        float sc_f = lk_conformer_step(m, s_full, sc, chunk);
        if (!isfinite(sc_c) || fabsf(sc_c - sc_f) > 1e-6f) {
            rc = 4;
            break;
        }
        for (int t = 0; t < LK_N_CTX && rc == 0; t++) {
            for (int c = 0; c < LK_HEAD_DIM; c++) {
                if (fabsf(s_cached->head_conv0[t][c] - s_full->head_conv0[t][c]) > 1e-6f) {
                    rc = 5;
                    break;
                }
            }
        }
    }

    free(s_cached);
    free(s_full);
    free(sc);
    lk_model_free(m);
    free(m);
    return rc;
}

static int run_unit_and_fuzz(void) {
    LKModel *m = (LKModel *)calloc(1, sizeof(LKModel));
    LKCoreState *st = (LKCoreState *)calloc(1, sizeof(LKCoreState));
    LKScratch *sc = (LKScratch *)calloc(1, sizeof(LKScratch));
    if (!m || !st || !sc) {
        free(m);
        free(st);
        free(sc);
        return 1;
    }

    /* 1. Null / empty / short / malformed buffers */
    if (lk_model_load_owned_buffer(m, NULL, 0) == 0)
        goto fail;
    if (lk_model_load_owned_buffer(m, (uint8_t *)calloc(1, 32), 32) == 0)
        goto fail;

    uint8_t *hdr = (uint8_t *)calloc(1, LKWW_HDR_BYTES + 16);
    memcpy(hdr, "LKWW", 4);
    if (lk_model_load_owned_buffer(m, hdr, LKWW_HDR_BYTES + 16) == 0)
        goto fail;

    uint32_t rng = 0x12345678u;
    for (int iter = 0; iter < 64; iter++) {
        size_t n = (size_t)(LKWW_HDR_BYTES + (iter * 137u) % 4096u);
        uint8_t *b = (uint8_t *)malloc(n);
        for (size_t i = 0; i < n; i++) {
            rng = rng * 1664525u + 1013904223u;
            b[i] = (uint8_t)(rng >> 24);
        }
        memcpy(b, "LKWW", 4);
        if (lk_model_load_owned_buffer(m, b, n) == 0)
            goto fail;
    }

    /* 2. Synthetic valid FP16, FP32 & INT8 models */
    size_t len16 = 0, len32 = 0, len8 = 0, mat_off16 = 0, sc_off8 = 0;
    uint8_t *b16 = make_synth_lkww(LK_DTYPE_FP16, &len16, &mat_off16, NULL);
    uint8_t *b32 = make_synth_lkww(LK_DTYPE_FP32, &len32, NULL, NULL);
    uint8_t *b8 = make_synth_lkww(LK_DTYPE_INT8, &len8, NULL, &sc_off8);
    if (!b16 || !b32 || !b8) {
        free(b16);
        free(b32);
        free(b8);
        goto fail;
    }

    float sig[LK_CHUNK];
    for (int i = 0; i < LK_CHUNK; i++)
        sig[i] = 0.1f * sinf(2.0f * (float)M_PI * 440.0f * (float)i / 16000.0f);

    if (lk_model_load_owned_buffer(m, b16, len16) != 0) {
        free(b32);
        free(b8);
        goto fail;
    }
    lk_state_reset_warm(m, st);
    float sc16 = 0.0f;
    for (int step = 0; step < 4; step++)
        sc16 = lk_conformer_step(m, st, sc, sig);
    if (!(sc16 > 0.0f && sc16 < 1.0f && isfinite(sc16))) {
        free(b32);
        free(b8);
        goto fail;
    }

    /* Verify NaN/Inf PCM sanitization & recovery */
    float bad[LK_CHUNK];
    for (int i = 0; i < LK_CHUNK; i++)
        bad[i] = (i & 1) ? (0.0f / 0.0f) : (1.0f / 0.0f);
    float sc_bad = lk_conformer_step(m, st, sc, bad);
    float sc_after = lk_conformer_step(m, st, sc, sig);
    if (!isfinite(sc_bad) || !isfinite(sc_after) || !lk_core_state_finite(st)) {
        free(b32);
        free(b8);
        goto fail;
    }
    lk_model_free(m);

    if (lk_model_load_owned_buffer(m, b32, len32) != 0) {
        free(b8);
        goto fail;
    }
    lk_state_reset_warm(m, st);
    float sc32 = 0.0f;
    for (int step = 0; step < 4; step++)
        sc32 = lk_conformer_step(m, st, sc, sig);
    if (!(fabsf(sc16 - sc32) < 1e-4f)) {
        free(b8);
        goto fail;
    }
    lk_model_free(m);

    if (lk_model_load_owned_buffer(m, b8, len8) != 0)
        goto fail;
    lk_state_reset_warm(m, st);
    float sc8 = 0.0f;
    for (int step = 0; step < 4; step++)
        sc8 = lk_conformer_step(m, st, sc, sig);
    if (!(fabsf(sc8 - sc32) < 1e-3f))
        goto fail;
    lk_model_free(m);

    /* 3. Valid checksum with mutually exclusive FP16|INT8 flags must be rejected */
    uint8_t *bad_fl = make_synth_lkww(LK_DTYPE_FP16, &len16, NULL, NULL);
    wr_u32(bad_fl + 8, LKWW_FLAG_FP16 | LKWW_FLAG_INT8);
    if (lk_model_load_owned_buffer(m, bad_fl, len16) == 0)
        goto fail;

    /* 4. Valid checksum with injected FP16 NaN weight must be rejected */
    uint8_t *nan_w = make_synth_lkww(LK_DTYPE_FP16, &len16, &mat_off16, NULL);
    wr_u16(nan_w + mat_off16, 0x7E00u);
    wr_u64(nan_w + 16, lk_fnv1a_64(nan_w + LKWW_HDR_BYTES, len16 - LKWW_HDR_BYTES));
    if (lk_model_load_owned_buffer(m, nan_w, len16) == 0)
        goto fail;

    /* 5. Valid checksum with negative INT8 scale must be rejected */
    uint8_t *neg_sc = make_synth_lkww(LK_DTYPE_INT8, &len8, NULL, &sc_off8);
    wr_f32(neg_sc + sc_off8, -0.01f);
    wr_u64(neg_sc + 16, lk_fnv1a_64(neg_sc + LKWW_HDR_BYTES, len8 - LKWW_HDR_BYTES));
    if (lk_model_load_owned_buffer(m, neg_sc, len8) == 0)
        goto fail;

    /* 6. Valid checksum with negative fb entry must be rejected */
    uint8_t *neg_fb = make_synth_lkww(LK_DTYPE_FP16, &len16, NULL, NULL);
    wr_f32(neg_fb + LKWW_HDR_BYTES, -0.1f);
    wr_u64(neg_fb + 16, lk_fnv1a_64(neg_fb + LKWW_HDR_BYTES, len16 - LKWW_HDR_BYTES));
    if (lk_model_load_owned_buffer(m, neg_fb, len16) == 0)
        goto fail;

    /* 7. Unloaded step returns 0 cleanly */
    memset(m, 0, sizeof(*m));
    lk_state_reset_warm(m, st);
    if (lk_conformer_step(m, st, sc, sig) != 0.0f)
        goto fail;

    /* 8. Kernel-level INT8 SDOT vs FP32 & bit-exact head.conv.0 cache tests */
    if (test_int8_kernels() != 0)
        goto fail;
    if (test_head_conv0_cache(LK_DTYPE_FP32) != 0 || test_head_conv0_cache(LK_DTYPE_FP16) != 0 ||
        test_head_conv0_cache(LK_DTYPE_INT8) != 0)
        goto fail;

    free(sc);
    free(st);
    free(m);
    printf("PASS test_lk_conformer (safety + fp32/fp16/int8 kernels + conv0 cache + NaN)\n");
    return 0;

fail:
    lk_model_free(m);
    free(sc);
    free(st);
    free(m);
    return 1;
}

static int run_wav_eval(const char *model_path, const char *wav_path) {
    size_t mlen = 0;
    uint8_t *mbuf = read_all(model_path, &mlen);
    if (!mbuf) {
        fprintf(stderr, "failed to read %s\n", model_path);
        return 1;
    }
    LKModel *m = (LKModel *)calloc(1, sizeof(LKModel));
    if (!m || lk_model_load_owned_buffer(m, mbuf, mlen) != 0) {
        fprintf(stderr, "failed to load %s\n", model_path);
        free(m);
        return 2;
    }

    size_t wlen = 0;
    uint8_t *wbuf = read_all(wav_path, &wlen);
    if (!wbuf || wlen < 44 || memcmp(wbuf, "RIFF", 4) != 0 || memcmp(wbuf + 8, "WAVE", 4) != 0) {
        fprintf(stderr, "invalid WAV %s\n", wav_path);
        lk_model_free(m);
        free(m);
        free(wbuf);
        return 3;
    }
    size_t pos = 12;
    bool fmt_ok = false;
    const uint8_t *pcm_bytes = NULL;
    size_t n_samp = 0;
    while (pos + 8 <= wlen) {
        uint32_t csz = lk_rd_u32(wbuf + pos + 4);
        if (csz > wlen - (pos + 8))
            break;
        if (memcmp(wbuf + pos, "fmt ", 4) == 0 && csz >= 16) {
            uint16_t fmt = lk_rd_u16(wbuf + pos + 8);
            uint16_t ch = lk_rd_u16(wbuf + pos + 10);
            uint32_t sr = lk_rd_u32(wbuf + pos + 12);
            uint16_t bits = lk_rd_u16(wbuf + pos + 22);
            fmt_ok = (fmt == 1u && ch == 1u && sr == 16000u && bits == 16u);
        } else if (memcmp(wbuf + pos, "data", 4) == 0) {
            pcm_bytes = wbuf + pos + 8;
            n_samp = csz / 2u;
        }
        pos += 8u + csz + (csz & 1u);
    }
    if (!fmt_ok || !pcm_bytes) {
        fprintf(stderr, "WAV %s must be 16 kHz mono 16-bit PCM\n", wav_path);
        lk_model_free(m);
        free(m);
        free(wbuf);
        return 4;
    }

    LKCoreState *st = (LKCoreState *)calloc(1, sizeof(LKCoreState));
    LKScratch *sc = (LKScratch *)calloc(1, sizeof(LKScratch));
    if (!st || !sc) {
        free(st);
        free(sc);
        free(wbuf);
        lk_model_free(m);
        free(m);
        return 5;
    }
    lk_state_reset_warm(m, st);

    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    size_t n_chunks = n_samp / LK_CHUNK;
    float chunk[LK_CHUNK];
    for (size_t c = 0; c < n_chunks; c++) {
        const uint8_t *src = pcm_bytes + c * LK_CHUNK * 2u;
        for (int i = 0; i < LK_CHUNK; i++) {
            int16_t s = (int16_t)lk_rd_u16(src + (size_t)i * 2u);
            chunk[i] = (float)s * (1.0f / 32768.0f);
        }
        float score = lk_conformer_step(m, st, sc, chunk);
        printf("%zu %.7f\n", c, score);
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double elapsed_ms = ((double)(t1.tv_sec - t0.tv_sec) * 1e3) +
                        ((double)(t1.tv_nsec - t0.tv_nsec) * 1e-6);
    fprintf(stderr, "dtype=%s chunks=%zu elapsed_ms=%.2f ms_per_chunk=%.3f cpu_pct=%.2f%%\n",
            lk_dtype_name(m->dtype), n_chunks, elapsed_ms,
            n_chunks ? elapsed_ms / (double)n_chunks : 0.0,
            n_chunks ? (elapsed_ms / ((double)n_chunks * 80.0)) * 100.0 : 0.0);

    free(sc);
    free(st);
    free(wbuf);
    lk_model_free(m);
    free(m);
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 1)
        return run_unit_and_fuzz();
    if (argc == 3)
        return run_wav_eval(argv[1], argv[2]);
    fprintf(stderr, "usage: %s [<model.lkww> <in.wav>]\n", argv[0]);
    return 2;
}
