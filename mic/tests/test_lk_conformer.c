/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_lk_conformer.c — Unit, fuzz, NaN-hardening, and WAV evaluator tests for lk_conformer.c.
 *
 * Usage:
 *   ./test_lk_conformer                         (built-in safety, parser, NaN & FP16/FP32 tests)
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

/* Build a complete, valid synthetic .lkww binary (FP16 or FP32) for full-path parser & math tests. */
static uint8_t *make_synth_lkww(bool fp16, size_t *out_len, size_t *out_mat_off) {
    const size_t elem_sz = fp16 ? 2u : 4u;
    const size_t n_fb = (size_t)LK_N_MELS * LK_N_BINS;
    const size_t mat_counts =
        /* subsampling */
        (size_t)LK_SUB_C * 9u + (size_t)LK_SUB_C * 9u + (size_t)LK_SUB_C * LK_SUB_C +
        (size_t)LK_SUB_C * 9u + (size_t)LK_SUB_C * LK_SUB_C +
        (size_t)LK_D_MODEL * LK_SUB_C * LK_SUB_F3 +
        /* 4 conformer blocks */
        (size_t)LK_N_LAYERS *
            ((size_t)LK_FF_DIM * LK_D_MODEL * 4u + (size_t)3u * LK_D_MODEL * LK_D_MODEL +
             (size_t)LK_D_MODEL * LK_D_MODEL * 2u + (size_t)2u * LK_D_MODEL * LK_D_MODEL) +
        /* enc_out */
        (size_t)LK_ENC_DIM * LK_D_MODEL +
        /* head convs */
        (size_t)LK_HEAD_DIM * 3u * LK_ENC_DIM + (size_t)2u * LK_HEAD_DIM * 3u * LK_HEAD_DIM +
        /* head attn */
        (size_t)3u * LK_HEAD_DIM * LK_HEAD_DIM + (size_t)LK_HEAD_DIM * LK_HEAD_DIM;

    const size_t f32_counts =
        n_fb +
        /* sub biases + lin_b */
        (size_t)LK_SUB_C * 5u + LK_D_MODEL +
        /* 4 conformer blocks f32 params */
        (size_t)LK_N_LAYERS *
            ((size_t)LK_D_MODEL * 10u + /* 5x LN w+b */
             (size_t)LK_FF_DIM * 2u + (size_t)LK_D_MODEL * 2u + /* ff1/2 b1,b2 */
             (size_t)3u * LK_D_MODEL + LK_D_MODEL + /* qkv_b, o_b */
             (size_t)2u * LK_D_MODEL + (size_t)LK_D_MODEL * LK_CONV_K + LK_D_MODEL +
             (size_t)LK_D_MODEL * 2u + LK_D_MODEL) + /* pw1_b, dw_w/b, conv_norm, pw2_b */
        /* enc_out_b + norm w/b */
        (size_t)LK_ENC_DIM * 3u +
        /* head conv biases + LNs */
        (size_t)LK_HEAD_CONVS * (LK_HEAD_DIM + (size_t)2u * LK_N_CTX * LK_HEAD_DIM) +
        /* head attn biases + norm + out */
        (size_t)3u * LK_HEAD_DIM + LK_HEAD_DIM + (size_t)2u * LK_HEAD_DIM + LK_HEAD_DIM + 1u;

    const size_t payload_bytes = mat_counts * elem_sz + f32_counts * 4u;
    const size_t total = LKWW_HDR_BYTES + payload_bytes;
    uint8_t *buf = (uint8_t *)calloc(1, total);
    if (!buf)
        return NULL;

    uint8_t *p = buf + LKWW_HDR_BYTES;
    /* Populate non-negative mel filterbank */
    for (int mb = 0; mb < LK_N_MELS; mb++) {
        int bin = 4 + mb * 5;
        if (bin < LK_N_BINS)
            wr_f32(p + ((size_t)mb * LK_N_BINS + (size_t)bin) * 4u, 0.25f);
    }
    if (out_mat_off)
        *out_mat_off = LKWW_HDR_BYTES + n_fb * 4u;

    /* Set a small deterministic non-zero pattern across matrices (safe in FP16) */
    uint8_t *cur = p + n_fb * 4u;
    if (fp16) {
        uint16_t val = f32_to_f16_simple(0.015625f); /* exact power of two in FP16 & FP32 */
        for (size_t i = 0; i < 64u * 9u; i++)
            wr_u16(cur + i * 2u, val);
    } else {
        for (size_t i = 0; i < 64u * 9u; i++)
            wr_f32(cur + i * 4u, 0.015625f);
    }
    /* Set head_out_b (very last float) to 0.25 so sigmoid(0.25) != 0.5 */
    wr_f32(buf + total - 4u, 0.25f);

    uint64_t digest = lk_fnv1a_64(buf + LKWW_HDR_BYTES, payload_bytes);
    wr_u32(buf + 0, LKWW_MAGIC);
    wr_u32(buf + 4, LKWW_VERSION);
    wr_u32(buf + 8, fp16 ? LKWW_FLAG_FP16 : 0u);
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

static int run_unit_and_fuzz(void) {
    LKModel *m = (LKModel *)calloc(1, sizeof(LKModel));
    LKState *st = (LKState *)calloc(1, sizeof(LKState));
    if (!m || !st) {
        free(m);
        free(st);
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

    /* 2. Synthetic valid FP16 & FP32 models: load, stream, compare, and test NaN PCM recovery */
    size_t len16 = 0, len32 = 0, mat_off16 = 0;
    uint8_t *b16 = make_synth_lkww(true, &len16, &mat_off16);
    uint8_t *b32 = make_synth_lkww(false, &len32, NULL);
    if (!b16 || !b32) {
        free(b16);
        free(b32);
        goto fail;
    }

    if (lk_model_load_owned_buffer(m, b16, len16) != 0) {
        free(b32);
        goto fail;
    }
    lk_state_reset_warm(m, st);
    float sig[LK_CHUNK];
    for (int i = 0; i < LK_CHUNK; i++)
        sig[i] = 0.1f * sinf(2.0f * (float)M_PI * 440.0f * (float)i / 16000.0f);
    float sc16 = lk_conformer_step(m, st, sig);
    if (!(sc16 > 0.0f && sc16 < 1.0f && isfinite(sc16))) {
        free(b32);
        goto fail;
    }

    /* Feed NaN/Inf PCM and confirm state stays finite & healthy afterwards */
    float bad[LK_CHUNK];
    for (int i = 0; i < LK_CHUNK; i++)
        bad[i] = (i & 1) ? (0.0f / 0.0f) : (1.0f / 0.0f);
    float sc_bad = lk_conformer_step(m, st, bad);
    float sc_after = lk_conformer_step(m, st, sig);
    if (!isfinite(sc_bad) || !isfinite(sc_after) || !lk_core_state_finite(&st->core)) {
        free(b32);
        goto fail;
    }
    lk_model_free(m);

    if (lk_model_load_owned_buffer(m, b32, len32) != 0)
        goto fail;
    lk_state_reset_warm(m, st);
    float sc32 = lk_conformer_step(m, st, sig);
    if (!(fabsf(sc16 - sc32) < 1e-4f))
        goto fail;
    lk_model_free(m);

    /* 3. Valid checksum with injected FP16 NaN weight must be rejected */
    uint8_t *nan_w = make_synth_lkww(true, &len16, &mat_off16);
    wr_u16(nan_w + mat_off16, 0x7E00u); /* FP16 qNaN */
    wr_u64(nan_w + 16, lk_fnv1a_64(nan_w + LKWW_HDR_BYTES, len16 - LKWW_HDR_BYTES));
    if (lk_model_load_owned_buffer(m, nan_w, len16) == 0)
        goto fail;

    /* 4. Valid checksum with negative fb entry must be rejected */
    uint8_t *neg_fb = make_synth_lkww(true, &len16, NULL);
    wr_f32(neg_fb + LKWW_HDR_BYTES, -0.1f);
    wr_u64(neg_fb + 16, lk_fnv1a_64(neg_fb + LKWW_HDR_BYTES, len16 - LKWW_HDR_BYTES));
    if (lk_model_load_owned_buffer(m, neg_fb, len16) == 0)
        goto fail;

    /* 5. Unloaded step returns 0 cleanly */
    memset(m, 0, sizeof(*m));
    lk_state_reset_warm(m, st);
    if (lk_conformer_step(m, st, sig) != 0.0f)
        goto fail;

    free(st);
    free(m);
    printf("PASS test_lk_conformer (safety + synth fp16/fp32 + NaN rejection/recovery)\n");
    return 0;

fail:
    lk_model_free(m);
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

    LKState *st = (LKState *)calloc(1, sizeof(LKState));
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
        float sc = lk_conformer_step(m, st, chunk);
        printf("%zu %.7f\n", c, sc);
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double elapsed_ms = ((double)(t1.tv_sec - t0.tv_sec) * 1e3) +
                        ((double)(t1.tv_nsec - t0.tv_nsec) * 1e-6);
    fprintf(stderr, "chunks=%zu elapsed_ms=%.2f ms_per_chunk=%.3f cpu_pct=%.2f%%\n", n_chunks,
            elapsed_ms, n_chunks ? elapsed_ms / (double)n_chunks : 0.0,
            n_chunks ? (elapsed_ms / ((double)n_chunks * 80.0)) * 100.0 : 0.0);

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
