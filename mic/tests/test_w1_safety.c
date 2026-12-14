/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_w1_safety.c — Long-uptime counter and untrusted .tflite safety tests.
 *
 *   1. Counter wrap: FlushLock hop/frame counters are bumped to INT32_MAX - 10 and the
 *      pipeline runs past INT32_MAX (built with -fno-sanitize-recover, so any UB aborts).
 *   2. .tflite bounds: hand-built edge cases plus 12,000 deterministic random and mutated
 *      buffers through mww_model_load_buffer; every accepted model is also run.
 *      ECHO_MIC_MODEL=<real.tflite> additionally loads that model and runs 2,000 mutants.
 *   3. Hot-swap: 200 parse/infer/free cycles per model plus 200 daemon-path model swaps
 *      (real model if given, else the minimal one); sizeof(MWWModel) must stay < 256 KB.
 *   4. Low-volume playback AGC cap, loud-playback CANCELING latch, and smooth focus decay.
 *
 * Includes the FlushLock unity TU so it can reach static engine state.
 */
#include "../echo_mic_flushlock.c"

#include <limits.h>

static int g_fail = 0;

#define CHECK(cond, ...)                                                                           \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                                   \
            fprintf(stderr, __VA_ARGS__);                                                          \
            fprintf(stderr, "\n");                                                                 \
            g_fail = 1;                                                                            \
        }                                                                                          \
    } while (0)

static uint64_t g_rng = 0x9E3779B97F4A7C15ull;

static uint32_t rng_u32(void) {
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 7;
    g_rng ^= g_rng << 17;
    return (uint32_t)(g_rng >> 16);
}

static double rng_unit(void) {
    return (double)rng_u32() / 4294967296.0 * 2.0 - 1.0;
}

static void test_dot4(void) {
    /* Exercise full tiles, eight-byte tails and scalar remainders. The fast
     * convolution path excludes -128 weights but accepts -128 activations. */
    int8_t x[161], w[4][161];
    for (int i = 0; i < 161; i++) {
        x[i] = i < 32 ? -128 : (int8_t)((i * 43) % 256 - 128);
        for (int j = 0; j < 4; j++)
            w[j][i] = j == 0 ? 127 : (int8_t)((i * 71 + j * 53) % 255 - 127);
    }
    int32_t expected[4] = {0};
    for (int n = 1; n <= 161; n++) {
        int32_t got[4];
        tfl_dot4_s8_raw(x, w[0], w[1], w[2], w[3], n, got);
        for (int j = 0; j < 4; j++) {
            expected[j] += (int32_t)x[n - 1] * w[j][n - 1];
            CHECK(got[j] == expected[j], "dot4 len=%d ch=%d got=%d want=%d",
                  n, j, got[j], expected[j]);
        }
    }
}

/* ==================== Test 1: counter wrap ==================== */

static void fill_block(double *mics, double *ref, uint64_t *t) {
    for (uint32_t i = 0; i < ECHO_MIC_CLEAN_BLOCK; i++, (*t)++) {
        double ph = (double)*t / 16000.0;
        double r = 0.05 * sin(2.0 * M_PI * 440.0 * ph);
        ref[i] = r;
        for (int m = 0; m < MAX_MICS; m++)
            mics[i * MAX_MICS + (uint32_t)m] =
                0.3 * r + 0.002 * rng_unit() + 0.01 * sin(2.0 * M_PI * 1000.0 * ph + 0.4 * m);
    }
}

static void test_counter_wrap(void) {
    CHECK(echo_mic_fl_init(ECHO_MIC_BOARD_CANNOLI) == 0, "echo_mic_fl_init");
    static double mics[ECHO_MIC_CLEAN_BLOCK * MAX_MICS];
    static double ref[ECHO_MIC_CLEAN_BLOCK];
    int16_t out[ECHO_MIC_CLEAN_BLOCK];
    echo_mic_fl_out_t meta;
    echo_mic_fl_ctrl_t ctrl;
    memset(&ctrl, 0, sizeof(ctrl));
    ctrl.aec_adapt = 1;
    ctrl.leveling = 1;
    ctrl.mic_gain_db = 20;
    uint64_t t = 0;

    /* Warm up so background covariances and echo statistics are initialized. */
    for (int b = 0; b < 150; b++) {
        fill_block(mics, ref, &t);
        echo_mic_fl_process(mics, ref, 1, &ctrl, out, &meta);
    }

    const int64_t start = (int64_t)INT32_MAX - 10;
    int64_t echo0 = g_fl.echo_updates;
    g_fl.hop_count = start;
    g_fl.bg_updates = start;
    g_fl.echo_updates = start;
    g_fl.bg_elev_hops = start;
    g_fl.aec.blk_cnt = start;

    /* 30 blocks = 60 hops past the bump. */
    int peak = 0;
    for (int b = 0; b < 30; b++) {
        fill_block(mics, ref, &t);
        echo_mic_fl_process(mics, ref, 1, &ctrl, out, &meta);
        CHECK(isfinite(meta.gain_db) && isfinite(meta.doa_deg) && isfinite(meta.score),
              "non-finite meta at block %d", b);
        for (uint32_t i = 0; i < ECHO_MIC_CLEAN_BLOCK; i++) {
            int a = out[i] < 0 ? -out[i] : out[i];
            if (a > peak)
                peak = a;
        }
    }
    CHECK(isfinite(g_fl.out_agc.gain), "non-finite AGC gain");
    CHECK(isfinite(g_fl.R_bg1[80][0].r) && isfinite(g_fl.R_bg1[80][0].i), "non-finite R_bg");
    CHECK(peak > 0, "silent output after counter bump");
    CHECK(g_fl.hop_count > INT32_MAX, "hop_count did not pass INT32_MAX (%lld)",
          (long long)g_fl.hop_count);
    CHECK(g_fl.bg_updates > INT32_MAX, "bg_updates did not pass INT32_MAX (%lld)",
          (long long)g_fl.bg_updates);
    CHECK(g_fl.aec.blk_cnt > INT32_MAX, "aec.blk_cnt did not pass INT32_MAX (%lld)",
          (long long)g_fl.aec.blk_cnt);
    CHECK(echo0 > 0 && g_fl.echo_updates > INT32_MAX,
          "echo_updates did not pass INT32_MAX (warmup %lld, now %lld)", (long long)echo0,
          (long long)g_fl.echo_updates);
    printf("counter wrap: hop=%lld bg=%lld echo=%lld aec=%lld peak=%d\n",
           (long long)g_fl.hop_count, (long long)g_fl.bg_updates, (long long)g_fl.echo_updates,
           (long long)g_fl.aec.blk_cnt, peak);
    echo_mic_fl_deinit();
}

/* ==================== Test 2: .tflite bounds ==================== */

/* Minimal front-to-back FlatBuffer writer: parents first, children linked by forward uoffsets. */
typedef struct {
    uint8_t b[8192];
    size_t n;
} MiniFb;

static void mf_pad4(MiniFb *f) {
    while (f->n & 3u)
        f->b[f->n++] = 0;
}

static size_t mf_put32(MiniFb *f, uint32_t v) {
    size_t p = f->n;
    for (int i = 0; i < 4; i++)
        f->b[f->n++] = (uint8_t)(v >> (8 * i));
    return p;
}

static void mf_set32(MiniFb *f, size_t p, uint32_t v) {
    for (int i = 0; i < 4; i++)
        f->b[p + (size_t)i] = (uint8_t)(v >> (8 * i));
}

static void mf_link(MiniFb *f, size_t field, size_t target) {
    mf_set32(f, field, (uint32_t)(target - field));
}

/* Table with one 4-byte slot per present field (bit i of `present` = field id i). */
static size_t mf_table(MiniFb *f, int nf, unsigned present, const uint32_t *val, size_t *slot) {
    mf_pad4(f);
    size_t vt = f->n;
    int cnt = 0;
    for (int i = 0; i < nf; i++)
        cnt += (present >> i) & 1u;
    uint16_t hdr[2] = {(uint16_t)(4 + 2 * nf), (uint16_t)(4 + 4 * cnt)};
    memcpy(f->b + f->n, hdr, 4);
    f->n += 4;
    for (int i = 0, k = 0; i < nf; i++) {
        uint16_t fo = ((present >> i) & 1u) ? (uint16_t)(4 + 4 * k++) : 0u;
        memcpy(f->b + f->n, &fo, 2);
        f->n += 2;
    }
    mf_pad4(f);
    size_t t = f->n;
    mf_put32(f, (uint32_t)(t - vt));
    for (int i = 0; i < nf; i++) {
        if ((present >> i) & 1u) {
            if (slot)
                slot[i] = f->n;
            mf_put32(f, val ? val[i] : 0u);
        } else if (slot) {
            slot[i] = 0;
        }
    }
    return t;
}

static size_t mf_vec32(MiniFb *f, uint32_t n, const uint32_t *v) {
    mf_pad4(f);
    size_t p = mf_put32(f, n);
    for (uint32_t i = 0; i < n; i++)
        mf_put32(f, v ? v[i] : 0u);
    return p;
}

static size_t mf_vec_bytes(MiniFb *f, const void *d, uint32_t n) {
    mf_pad4(f);
    size_t p = mf_put32(f, n);
    memcpy(f->b + f->n, d, n);
    f->n += n;
    return p;
}

static size_t mf_vec64(MiniFb *f, uint32_t n, const int64_t *v) {
    mf_pad4(f);
    size_t p = mf_put32(f, n);
    for (uint32_t i = 0; i < n; i++) {
        mf_put32(f, (uint32_t)(uint64_t)v[i]);
        mf_put32(f, (uint32_t)((uint64_t)v[i] >> 32));
    }
    return p;
}

static uint32_t f32_bits(float x) {
    uint32_t u;
    memcpy(&u, &x, 4);
    return u;
}

typedef struct {
    int op_builtin; /* 9 = FULLY_CONNECTED */
    int op_in[3];
    int op_out;
    int in_rank;
    int in_dims[5];
    uint32_t w_scales; /* weight scale count */
    uint32_t bias_bytes;
    int32_t bias_val;
    int64_t in_zp;
} MiniCfg;

static MiniCfg mini_default(void) {
    MiniCfg c = {9, {0, 1, 2}, 3, 3, {1, 3, 40, 0, 0}, 1u, 4u, 1000, -128};
    return c;
}

/* microWakeWord-shaped model: int8 [1,3,40] -> FULLY_CONNECTED(120 -> 1) -> int8 [1,1]. */
static size_t mini_build(MiniFb *f, const MiniCfg *c) {
    memset(f, 0, sizeof(*f));
    mf_put32(f, 0);
    memcpy(f->b + 4, "TFL3", 4);
    f->n = 8;

    size_t ms[5];
    uint32_t mv[5] = {3u, 0, 0, 0, 0};
    size_t mt = mf_table(f, 5, 0x17u, mv, ms);
    mf_link(f, 0, mt);

    size_t ocv = mf_vec32(f, 1, NULL);
    mf_link(f, ms[1], ocv);
    uint32_t ocval[4] = {(uint32_t)(c->op_builtin < 127 ? c->op_builtin : 127), 0, 0,
                         (uint32_t)c->op_builtin};
    mf_link(f, ocv + 4, mf_table(f, 4, 0x9u, ocval, NULL));

    size_t bv = mf_vec32(f, 3, NULL);
    mf_link(f, ms[4], bv);
    mf_link(f, bv + 4, mf_table(f, 1, 0u, NULL, NULL));
    int8_t w[120];
    for (int i = 0; i < 120; i++)
        w[i] = (int8_t)((i * 37) % 255 - 127);
    size_t bs[1];
    mf_link(f, bv + 8, mf_table(f, 1, 1u, NULL, bs));
    mf_link(f, bs[0], mf_vec_bytes(f, w, sizeof(w)));
    uint8_t bias[8];
    memcpy(bias, &c->bias_val, 4);
    memcpy(bias + 4, &c->bias_val, 4);
    mf_link(f, bv + 12, mf_table(f, 1, 1u, NULL, bs));
    mf_link(f, bs[0], mf_vec_bytes(f, bias, c->bias_bytes));

    size_t sv = mf_vec32(f, 1, NULL);
    mf_link(f, ms[2], sv);
    size_t ss[4];
    mf_link(f, sv + 4, mf_table(f, 4, 0xFu, NULL, ss));

    struct {
        int type, buf, rank;
        const int *dims;
        float scale;
        int64_t zp;
    } tens[4];
    static const int wd[2] = {1, 120}, bd[1] = {1}, od[2] = {1, 1};
    tens[0].type = TFL_INT8;
    tens[0].buf = 0;
    tens[0].rank = c->in_rank;
    tens[0].dims = c->in_dims;
    tens[0].scale = 0.1f;
    tens[0].zp = c->in_zp;
    tens[1].type = TFL_INT8;
    tens[1].buf = 1;
    tens[1].rank = 2;
    tens[1].dims = wd;
    tens[1].scale = 0.01f;
    tens[1].zp = 0;
    tens[2].type = TFL_INT32;
    tens[2].buf = 2;
    tens[2].rank = 1;
    tens[2].dims = bd;
    tens[2].scale = 0.001f;
    tens[2].zp = 0;
    tens[3].type = TFL_INT8;
    tens[3].buf = 0;
    tens[3].rank = 2;
    tens[3].dims = od;
    tens[3].scale = 1.0f / 256.0f;
    tens[3].zp = -128;

    size_t tv = mf_vec32(f, 4, NULL);
    mf_link(f, ss[0], tv);
    for (int i = 0; i < 4; i++) {
        size_t ts[5];
        uint32_t tval[5] = {0, (uint32_t)tens[i].type, (uint32_t)tens[i].buf, 0, 0};
        mf_link(f, tv + 4 + 4 * (size_t)i, mf_table(f, 5, 0x17u, tval, ts));
        uint32_t dims[5];
        for (int d = 0; d < tens[i].rank; d++)
            dims[d] = (uint32_t)tens[i].dims[d];
        mf_link(f, ts[0], mf_vec32(f, (uint32_t)tens[i].rank, dims));
        size_t qs[7];
        mf_link(f, ts[4], mf_table(f, 7, 0xCu, NULL, qs));
        uint32_t ns = (i == 1) ? c->w_scales : 1u;
        static uint32_t sc[512];
        static int64_t zp[512];
        for (uint32_t k = 0; k < ns; k++) {
            sc[k] = f32_bits(tens[i].scale);
            zp[k] = tens[i].zp;
        }
        mf_link(f, qs[2], mf_vec32(f, ns, sc));
        mf_link(f, qs[3], mf_vec64(f, ns, zp));
    }
    uint32_t sin_v = 0, sout_v = 3;
    mf_link(f, ss[1], mf_vec32(f, 1, &sin_v));
    mf_link(f, ss[2], mf_vec32(f, 1, &sout_v));

    size_t opv = mf_vec32(f, 1, NULL);
    mf_link(f, ss[3], opv);
    size_t os[3];
    mf_link(f, opv + 4, mf_table(f, 3, 0x7u, NULL, os));
    uint32_t ins[3] = {(uint32_t)c->op_in[0], (uint32_t)c->op_in[1], (uint32_t)c->op_in[2]};
    uint32_t outv = (uint32_t)c->op_out;
    mf_link(f, os[1], mf_vec32(f, 3, ins));
    mf_link(f, os[2], mf_vec32(f, 1, &outv));
    return f->n;
}

static MWWModel *g_model;
static MWWInstance g_inst;
static long g_accepted;

/* Copy and parse an untrusted .tflite buffer; the caller keeps ownership of data. */
static int mww_model_load_buffer(MWWModel *m, const uint8_t *data, size_t len) {
    memset(m, 0, sizeof(*m));
    if (!data || len < 64u || len > 0x7FFFFFFFu)
        return -1;
    uint8_t *copy = malloc(len);
    if (!copy)
        return -1;
    memcpy(copy, data, len);
    return mww_model_load_owned_buffer(m, copy, len);
}

/* Load an untrusted buffer; if accepted, run streaming inference like the wake path. */
static int load_and_run(const uint8_t *buf, size_t len) {
    if (mww_model_load_buffer(g_model, buf, len) != 0)
        return -1;
    g_accepted++;
    if (mww_instance_init(&g_inst, g_model) == 0) {
        uint16_t feats[8 * MWW_CHANNELS];
        for (int i = 0; i < 8 * MWW_CHANNELS; i++)
            feats[i] = (uint16_t)(rng_u32() & 0x3FFu);
        for (int k = 0; k < 4; k++)
            (void)mww_instance_invoke_raw_u16(&g_inst, feats);
        memset(feats, 0, sizeof(feats));
        for (int k = 0; k < 8; k++)
            (void)mww_instance_invoke_raw_u16(&g_inst, feats);
        mww_instance_reset(&g_inst);
        (void)mww_instance_invoke_raw_u16(&g_inst, feats);
    }
    mww_instance_free(&g_inst);
    mww_model_free(g_model);
    return 0;
}

static void mutate(uint8_t *b, size_t len, size_t *out_len) {
    static const uint32_t interesting[] = {
        0u,          1u,          3u,      4u,       0x7Fu,       0x80u,       0xFFu,
        0x100u,      0x7FFFu,     0xFFFFu, 0x10000u, 0x7FFFFFFFu, 0x80000000u, 0xFFFFFFFFu,
        0xFFFFFFFCu, 0xFFFF8000u, 120u,    256u,     257u};
    *out_len = len;
    int n = 1 + (int)(rng_u32() % 4u);
    for (int i = 0; i < n && len >= 8; i++) {
        size_t p = rng_u32() % len;
        switch (rng_u32() % 5u) {
        case 0:
            b[p] ^= (uint8_t)(1u << (rng_u32() % 8u));
            break;
        case 1:
            b[p] = (uint8_t)rng_u32();
            break;
        case 2: {
            p &= ~(size_t)3u;
            if (p + 4 > len)
                break;
            uint32_t v = interesting[rng_u32() % (sizeof(interesting) / sizeof(interesting[0]))];
            for (int k = 0; k < 4; k++)
                b[p + (size_t)k] = (uint8_t)(v >> (8 * k));
            break;
        }
        case 3: {
            p &= ~(size_t)1u;
            if (p + 2 > len)
                break;
            uint16_t v =
                (uint16_t)interesting[rng_u32() % (sizeof(interesting) / sizeof(interesting[0]))];
            memcpy(b + p, &v, 2);
            break;
        }
        default:
            if (rng_u32() % 4u == 0u)
                *out_len = p > 64 ? p : 64;
            break;
        }
    }
}

static void expect_reject(const MiniCfg *c, const char *what) {
    MiniFb f;
    size_t n = mini_build(&f, c);
    CHECK(load_and_run(f.b, n) != 0, "accepted malformed model: %s", what);
}

static void test_tflite_edges(void) {
    static uint8_t zero[256];
    CHECK(mww_model_load_buffer(g_model, NULL, 0) != 0, "NULL buffer");
    CHECK(mww_model_load_buffer(g_model, zero, 0) != 0, "0-byte buffer");
    CHECK(mww_model_load_buffer(g_model, zero, 1) != 0, "1-byte buffer");
    CHECK(mww_model_load_buffer(g_model, zero, 63) != 0, "63-byte buffer");
    CHECK(mww_model_load_buffer(g_model, zero, sizeof(zero)) != 0, "all-zero buffer");

    MiniCfg c = mini_default();
    MiniFb f;
    size_t n = mini_build(&f, &c);
    CHECK(load_and_run(f.b, n) == 0, "minimal valid model rejected");
    CHECK(mww_model_load_buffer(g_model, f.b, n) == 0 && g_model->input_stride == 3 &&
              g_model->subgraphs[0].n_ops == 1,
          "minimal model metadata");
    mww_model_free(g_model);

    /* Truncations of the valid model, including a header-only prefix. */
    for (size_t len = 0; len < n; len += (len < 128 ? 1 : 7))
        CHECK(load_and_run(f.b, len) != 0, "accepted truncated model (%zu of %zu bytes)", len, n);

    /* Root offset and root-table soffset (vtable) attacks. */
    static const uint32_t bad_u32[] = {0xFFFFFFF0u, 0x7FFFFFFFu, 0x80000000u, 0xFFFFFFFFu, 2u, 6u};
    uint32_t root;
    memcpy(&root, f.b, 4);
    for (size_t i = 0; i < sizeof(bad_u32) / sizeof(bad_u32[0]); i++) {
        MiniFb g = f;
        mf_set32(&g, 0, bad_u32[i]);
        CHECK(load_and_run(g.b, n) != 0, "accepted bad root offset 0x%x", bad_u32[i]);
        g = f;
        mf_set32(&g, root, bad_u32[i]);
        CHECK(load_and_run(g.b, n) != 0, "accepted bad vtable soffset 0x%x", bad_u32[i]);
        g = f;
        mf_set32(&g, root, (uint32_t)-(int32_t)(n - root + 64));
        CHECK(load_and_run(g.b, n) != 0, "accepted negative vtable soffset past the end");
    }

    c = mini_default();
    c.op_in[0] = 4;
    expect_reject(&c, "input tensor index == n_tensors");
    c = mini_default();
    c.op_in[1] = -2;
    expect_reject(&c, "input tensor index -2");
    c = mini_default();
    c.op_out = 1000;
    expect_reject(&c, "output tensor index 1000");
    c = mini_default();
    c.op_in[1] = -1;
    expect_reject(&c, "missing required weights");
    c = mini_default();
    c.op_builtin = TFL_OP_VAR_HANDLE;
    c.op_out = 200;
    expect_reject(&c, "VAR_HANDLE output 200 (res_to_var overflow)");
    c = mini_default();
    c.op_builtin = TFL_OP_VAR_HANDLE;
    c.op_out = -1;
    expect_reject(&c, "VAR_HANDLE output -1");
    c = mini_default();
    c.op_builtin = 77;
    expect_reject(&c, "unsupported opcode");
    c = mini_default();
    c.w_scales = 300;
    expect_reject(&c, "300 quant scales");
    c = mini_default();
    c.w_scales = 7;
    expect_reject(&c, "per-channel scales != out channels");
    c = mini_default();
    c.bias_bytes = 2;
    expect_reject(&c, "short bias buffer");
    c = mini_default();
    c.bias_val = INT32_MAX;
    expect_reject(&c, "bias overflowing the int32 accumulator");
    c = mini_default();
    c.in_zp = 1LL << 40;
    expect_reject(&c, "zero point out of range");
    c = mini_default();
    c.in_rank = 5;
    c.in_dims[3] = 1;
    c.in_dims[4] = 1;
    expect_reject(&c, "rank-5 tensor");
    c = mini_default();
    c.in_dims[2] = -40;
    expect_reject(&c, "negative dim");
    c = mini_default();
    c.in_dims[0] = 0x7FFFFFFF;
    expect_reject(&c, "huge dim");
    c = mini_default();
    c.op_builtin = TFL_OP_LOGISTIC;
    c.op_in[0] = 2; /* INT32 bias tensor: invalid type for LOGISTIC */
    expect_reject(&c, "LOGISTIC on non-q8 tensor");
    c = mini_default();
    c.op_builtin = TFL_OP_QUANTIZE;
    c.op_in[0] = 2;
    expect_reject(&c, "QUANTIZE on non-q8 tensor");
}

static void fuzz_buffer(const uint8_t *seed, size_t seed_len, int iters, const char *name) {
    uint8_t *buf = malloc(seed_len);
    long before = g_accepted;
    for (int it = 0; it < iters; it++) {
        size_t len = seed_len;
        memcpy(buf, seed, seed_len);
        mutate(buf, seed_len, &len);
        (void)load_and_run(buf, len);
    }
    free(buf);
    printf("fuzz %s: %d mutants, %ld accepted and run\n", name, iters, g_accepted - before);
}

static void fuzz_random(int iters) {
    static uint8_t buf[2048];
    long before = g_accepted;
    for (int it = 0; it < iters; it++) {
        size_t len = rng_u32() % sizeof(buf);
        for (size_t i = 0; i < len; i++)
            buf[i] = (uint8_t)rng_u32();
        if (len >= 8 && (it & 1)) {
            memcpy(buf + 4, "TFL3", 4);
            uint32_t r = rng_u32() % (uint32_t)len;
            memcpy(buf, &r, 4);
        }
        (void)load_and_run(buf, len);
    }
    printf("fuzz random: %d buffers, %ld accepted\n", iters, g_accepted - before);
}

static int read_file(const char *path, uint8_t **out, size_t *out_len) {
    FILE *fp = fopen(path, "rb");
    if (!fp)
        return -1;
    uint8_t *b = NULL;
    size_t n = 0, cap = 0;
    for (;;) {
        if (n == cap) {
            cap = cap ? cap * 2 : 65536;
            uint8_t *nb = realloc(b, cap);
            if (!nb) {
                free(b);
                fclose(fp);
                return -1;
            }
            b = nb;
        }
        size_t r = fread(b + n, 1, cap - n, fp);
        if (r == 0)
            break;
        n += r;
    }
    fclose(fp);
    *out = b;
    *out_len = n;
    return 0;
}

/* ==================== Test 3: model hot-swap ==================== */

#define HOT_SWAPS 200

static uint8_t *dup_buf(const uint8_t *b, size_t n) {
    uint8_t *c = malloc(n);
    if (c)
        memcpy(c, b, n);
    return c;
}

/* Parse -> infer -> free cycles on a fresh heap model each time; a leaked or stale q_pool
 * trips ASan, and the model itself must stay small. */
static void test_hot_swap_parse(const uint8_t *buf, size_t len, const char *name) {
    uint16_t feats[8 * MWW_CHANNELS];
    for (int i = 0; i < 8 * MWW_CHANNELS; i++)
        feats[i] = (uint16_t)((i * 37) & 0x3FFu);
    float first = -1.0f;
    for (int it = 0; it < HOT_SWAPS; it++) {
        MWWModel *m = calloc(1, sizeof(*m));
        CHECK(m != NULL, "calloc MWWModel");
        if (!m)
            return;
        if (mww_model_load_owned_buffer(m, dup_buf(buf, len), len) != 0) {
            CHECK(0, "%s: hot-swap parse %d rejected", name, it);
            free(m);
            return;
        }
        MWWInstance *inst = calloc(1, sizeof(*inst));
        CHECK(inst && mww_instance_init(inst, m) == 0, "%s: instance init %d", name, it);
        if (inst && inst->model) {
            float p = 0.0f;
            for (int k = 0; k < 4; k++)
                p = mww_instance_invoke_raw_u16(inst, feats);
            if (first < 0.0f)
                first = p;
            CHECK(p == first, "%s: swap %d output %g != %g", name, it, (double)p, (double)first);
            mww_instance_free(inst);
        }
        free(inst);
        mww_model_free(m);
        CHECK(m->q_pool == NULL && m->owned_buf == NULL && !m->valid, "%s: model not released",
              name);
        free(m);
    }
    printf("hot-swap parse %s: %d cycles, p=%.6f\n", name, HOT_SWAPS, (double)first);
}

/* The daemon path: echo_mic_fl_load_model() on every block, swapped in and the previous
 * model freed by the wake thread. */
static void test_hot_swap_pipeline(const uint8_t *buf, size_t len, const char *name) {
    CHECK(echo_mic_fl_init(ECHO_MIC_BOARD_CANNOLI) == 0, "echo_mic_fl_init");
    static double mics[ECHO_MIC_CLEAN_BLOCK * MAX_MICS];
    static double ref[ECHO_MIC_CLEAN_BLOCK];
    int16_t out[ECHO_MIC_CLEAN_BLOCK];
    echo_mic_fl_out_t meta;
    echo_mic_fl_ctrl_t ctrl;
    memset(&ctrl, 0, sizeof(ctrl));
    ctrl.enable_wake = 1;
    ctrl.aec_adapt = 1;
    ctrl.leveling = 1;
    uint64_t t = 0;
    for (int it = 0; it < HOT_SWAPS; it++) {
        echo_mic_fl_load_model((uint32_t)it + 1u, dup_buf(buf, len), (uint32_t)len, 8);
        CHECK(!g_fl.ww.last_p_mean[0] && !g_fl.ref_ww.last_p_mean[0],
              "wake scores survived model swap");
        g_fl.ww.last_p_mean[0] = g_fl.ref_ww.last_p_mean[0] = 1;
        fill_block(mics, ref, &t);
        echo_mic_fl_process(mics, ref, 1, &ctrl, out, &meta);
        CHECK(!(meta.clean_flags & ECHO_MIC_CLN_MODEL_ERR), "%s: model error after swap %d", name,
              it);
    }
    CHECK(g_fl.model && g_fl.model->valid && g_fl.loaded_gen == (uint32_t)HOT_SWAPS,
          "%s: last swap not applied", name);
    ctrl.enable_wake = 0;
    echo_mic_fl_process(mics, ref, 1, &ctrl, out, &meta);
    CHECK(!g_fl.ww.last_p_mean[0] && !g_fl.ww.prob_cnt[0], "stale wake after disable");
    g_fl.ww.last_p_mean[0] = g_fl.ref_ww.last_p_mean[0] = 1;
    echo_mic_fl_reset_queues();
    CHECK(!g_fl.ww.last_p_mean[0] && !g_fl.ref_ww.last_p_mean[0], "stale wake after reset");
    echo_mic_fl_unload_model();
    CHECK(!g_fl.ww.inst[0].model && !g_fl.ref_ww.inst[0].model, "model survived unload");
    echo_mic_fl_deinit();
    printf("hot-swap pipeline %s: %d swaps\n", name, HOT_SWAPS);
}

static void test_tflite(void) {
    g_model = calloc(1, sizeof(*g_model));
    CHECK(g_model != NULL, "calloc MWWModel");
    if (!g_model)
        return;
    test_tflite_edges();

    MiniCfg c = mini_default();
    MiniFb f;
    size_t n = mini_build(&f, &c);
    fuzz_random(4000);
    fuzz_buffer(f.b, n, 8000, "minimal model");
    test_hot_swap_parse(f.b, n, "minimal model");

    const char *path = getenv("ECHO_MIC_MODEL");
    if (path && path[0]) {
        uint8_t *mb = NULL;
        size_t ml = 0;
        CHECK(read_file(path, &mb, &ml) == 0, "read %s", path);
        if (mb) {
            CHECK(mww_model_load_buffer(g_model, mb, ml) == 0, "real model %s rejected", path);
            mww_model_free(g_model);
            CHECK(load_and_run(mb, ml) == 0, "real model %s failed to run", path);
            fuzz_buffer(mb, ml, 2000, path);
            test_hot_swap_parse(mb, ml, path);
            test_hot_swap_pipeline(mb, ml, path);
            free(mb);
        }
    } else {
        printf("ECHO_MIC_MODEL unset: skipping real-model mutation\n");
        test_hot_swap_pipeline(f.b, n, "minimal model");
    }
    free(g_model);
    g_model = NULL;
}

/* ==================== Test 4: low-volume playback & smooth focus decay ==================== */

static void test_playback_and_focus_decay(void) {
    CHECK(echo_mic_fl_init(ECHO_MIC_BOARD_CHURRO) == 0, "init churro");
    static double mics[ECHO_MIC_CLEAN_BLOCK * MAX_MICS];
    static double ref[ECHO_MIC_CLEAN_BLOCK];
    int16_t out[ECHO_MIC_CLEAN_BLOCK];
    echo_mic_fl_out_t meta;
    echo_mic_fl_ctrl_t ctrl;
    memset(&ctrl, 0, sizeof(ctrl));
    ctrl.aec_adapt = 1;
    ctrl.leveling = 1;
    ctrl.mic_gain_db = 20;

    /* 1. Low-volume playback (-50 dBFS ref): canceling stays off (no premature playingSlack)
     *    while idle output AGC stays capped (<= +16.5 dB net at 20 dB HW PGA). */
    uint64_t t = 0;
    for (int b = 0; b < 60; b++) {
        for (uint32_t i = 0; i < ECHO_MIC_CLEAN_BLOCK; i++, t++) {
            double ph = (double)t / 16000.0;
            double r = 0.0045 * sin(2.0 * M_PI * 440.0 * ph); /* ~-50 dBFS rms */
            ref[i] = r;
            for (int m = 0; m < MAX_MICS; m++)
                mics[i * MAX_MICS + (uint32_t)m] = 0.25 * r + 0.0004 * rng_unit();
        }
        echo_mic_fl_process(mics, ref, 1, &ctrl, out, &meta);
    }
    CHECK((meta.clean_flags & ECHO_MIC_CLN_CANCELING) == 0,
          "low-vol (-50 dBFS) unexpectedly set CANCELING (ref_rms_ema=%.5f)", g_fl.ref_rms_ema);
    CHECK(meta.gain_db <= 16.5f, "low-vol idle AGC gain %.2f dB exceeded cap",
          (double)meta.gain_db);

    /* 2. Louder playback (-26 dBFS ref) sets CANCELING cleanly. */
    for (int b = 0; b < 25; b++) {
        for (uint32_t i = 0; i < ECHO_MIC_CLEAN_BLOCK; i++, t++) {
            double ph = (double)t / 16000.0;
            double r = 0.07 * sin(2.0 * M_PI * 440.0 * ph); /* ~-26 dBFS rms */
            ref[i] = r;
            for (int m = 0; m < MAX_MICS; m++)
                mics[i * MAX_MICS + (uint32_t)m] = 0.25 * r + 0.0004 * rng_unit();
        }
        echo_mic_fl_process(mics, ref, 1, &ctrl, out, &meta);
    }
    CHECK((meta.clean_flags & ECHO_MIC_CLN_CANCELING) != 0,
          "loud playback (-26 dBFS) did not set CANCELING");

    /* 3. Continuous directional focus decays smoothly below lock threshold within 50 s
     *    without a wake even in non-silent ambient sound. */
    echo_mic_fl_reset_queues();
    g_fl.ref_rms_ema = 1e-8;
    g_fl.focus_x = 1.0;
    g_fl.focus_y = 0.0;
    g_fl.wake_hold = 1.0;
    for (int b = 0; b < 2500; b++) { /* 50 s @ 20 ms/block */
        for (uint32_t i = 0; i < ECHO_MIC_CLEAN_BLOCK; i++) {
            ref[i] = 0.0;
            for (int m = 0; m < MAX_MICS; m++)
                mics[i * MAX_MICS + (uint32_t)m] = 0.015 * rng_unit();
        }
        echo_mic_fl_process(mics, ref, 1, &ctrl, out, &meta);
    }
    CHECK((meta.clean_flags & ECHO_MIC_CLN_LOCKED) == 0,
          "spatial focus did not decay after 50 s (wake_hold=%.4f fmag=%.4f)", g_fl.wake_hold,
          hypot(g_fl.focus_x, g_fl.focus_y));

    printf("playback & focus decay guards: OK\n");
    echo_mic_fl_deinit();
}

static double mean_rbg1_trace(const FLEngine *e) {
    double tr = 0.0;
    for (int f = e->doa_f0; f < e->doa_f1; f++) {
        int df = f - FL_DOA_LO;
        tr += e->R_bg1[df][0].r + e->R_bg1[df][4].r + e->R_bg1[df][8].r;
    }
    return tr / (double)((e->doa_f1 - e->doa_f0) * MAX_MICS);
}

static void test_echo_bg_huber_clamp(void) {
    CHECK(echo_mic_fl_init(ECHO_MIC_BOARD_CANNOLI) == 0, "fl_init for echo bg clamp test failed");
    static double mics[ECHO_MIC_CLEAN_BLOCK * MAX_MICS];
    static double ref[ECHO_MIC_CLEAN_BLOCK];
    int16_t out[ECHO_MIC_CLEAN_BLOCK];
    echo_mic_fl_out_t meta;
    echo_mic_fl_ctrl_t ctrl;
    memset(&ctrl, 0, sizeof(ctrl));
    ctrl.aec_adapt = 1;
    ctrl.leveling = 1;
    ctrl.mic_gain_db = 20;

    /* 1. Converge quiet-room background floor (~2 s). */
    for (int b = 0; b < 100; b++) {
        for (uint32_t i = 0; i < ECHO_MIC_CLEAN_BLOCK; i++) {
            ref[i] = 0.0;
            for (int m = 0; m < MAX_MICS; m++)
                mics[i * MAX_MICS + (uint32_t)m] = 0.0003 * rng_unit();
        }
        echo_mic_fl_process(mics, ref, 1, &ctrl, out, &meta);
    }
    double quiet_bg = mean_rbg1_trace(&g_fl);

    /* 2. Loud 3 s playback burst with strong unmodeled nonlinear residual:
     *    bg_elev_hops must not trip and R_bg1 must stay bounded (not +25..35 dB). */
    uint64_t t = 0;
    for (int b = 0; b < 150; b++) {
        for (uint32_t i = 0; i < ECHO_MIC_CLEAN_BLOCK; i++, t++) {
            double ph = (double)t / 16000.0;
            double r = 0.35 * sin(2.0 * M_PI * 880.0 * ph) + 0.15 * sin(2.0 * M_PI * 1320.0 * ph);
            ref[i] = r;
            double nl = 0.05 * r * r * r;
            for (int m = 0; m < MAX_MICS; m++)
                mics[i * MAX_MICS + (uint32_t)m] = 0.40 * r + nl + 0.0003 * rng_unit();
        }
        echo_mic_fl_process(mics, ref, 1, &ctrl, out, &meta);
    }
    double echo_bg = mean_rbg1_trace(&g_fl);
    double rise_db = 10.0 * log10((echo_bg + 1e-18) / (quiet_bg + 1e-18));
    CHECK(g_fl.bg_elev_hops < 10, "ec_active ramped bg_elev_hops to %lld",
          (long long)g_fl.bg_elev_hops);
    CHECK(rise_db < 12.0, "loud echo inflated R_bg1 by %.1f dB (expected < 12 dB)", rise_db);

    /* 3. Playback stops and wake sets freeze_hops = 520: downward recovery (ratio < 0.25)
     *    must still decay R_bg1 during the post-echo tail instead of freezing it. */
    g_fl.freeze_hops = 520;
    for (int f = g_fl.doa_f0; f < g_fl.doa_f1; f++) {
        int df = f - FL_DOA_LO;
        for (int i = 0; i < 9; i++)
            g_fl.R_bg1[df][i] = c64_scale(g_fl.R_bg1[df][i], 100.0);
    }
    double before_decay = mean_rbg1_trace(&g_fl);
    for (int b = 0; b < 75; b++) { /* 1.5 s (inside freeze_hops > 360 window after 0.8 s delay) */
        for (uint32_t i = 0; i < ECHO_MIC_CLEAN_BLOCK; i++) {
            ref[i] = 0.0;
            for (int m = 0; m < MAX_MICS; m++)
                mics[i * MAX_MICS + (uint32_t)m] = 0.0003 * rng_unit();
        }
        echo_mic_fl_process(mics, ref, 1, &ctrl, out, &meta);
    }
    double after_decay = mean_rbg1_trace(&g_fl);
    CHECK(after_decay < 0.5 * before_decay,
          "post-echo R_bg1 stayed frozen during freeze_hops (before=%.3e after=%.3e)",
          before_decay, after_decay);

    printf("echo bg Huber clamp & post-echo decay: OK (rise=%.1f dB, decay=%.2fx)\n", rise_db,
           before_decay / (after_decay + 1e-18));
    echo_mic_fl_deinit();
}

static void test_beam_agreement(void) {
    double p[FL_WW_BEAMS] = {0};
    int beam;
    p[0] = 0.99;
    CHECK(fl_consensus(p, &beam) == 0, "isolated beam fired");
    p[4] = 0.98;
    CHECK(fl_consensus(p, &beam) == 0, "opposite beams agreed");
    p[7] = 0.80;
    CHECK(fl_consensus(p, &beam) == 0.80 && beam == 0, "wraparound pair");
    p[3] = 0.92;
    CHECK(fl_consensus(p, &beam) == 0.92 && beam == 4, "strongest pair");
    memset(p, 0, sizeof(p));
    p[FL_BEAMS] = 0.98;
    CHECK(fl_consensus(p, &beam) == 0, "isolated target fired");
    p[5] = 0.91;
    CHECK(fl_consensus(p, &beam) == 0.91 && beam == FL_BEAMS, "target and scan");
}

static void test_lk_beam_selector(void) {
    CHECK(echo_mic_fl_init(ECHO_MIC_BOARD_CANNOLI) == 0, "init cannoli for lk_sel");

    c64 Z[FL_BEAMS][FL_BINS];
    memset(Z, 0, sizeof(Z));
    double wake_raw[FL_HOP];

    /* 1. Quiet uniform noise floor past full floor-ring wrap (200 > 150 hops): rho_sm stays near 0 */
    for (int hop = 0; hop < 200; hop++) {
        for (int b = 0; b < FL_BEAMS; b++) {
            for (int f = g_fl.sb_f0; f < g_fl.sb_f1; f++)
                Z[b][f] = c64_make(1e-4, 0.0);
        }
        fl_lk_select_wake_hop(&g_fl, Z, 0, NULL, false, NULL, NULL, false, wake_raw);
    }
    CHECK(g_fl.lk_sel.rho_sm < 0.05, "quiet rho_sm=%.3f (expected < 0.05)", g_fl.lk_sel.rho_sm);
    CHECK(g_fl.lk_sel.ring_filled == FL_SEL_FLOOR_LEN, "ring_filled=%d", g_fl.lk_sel.ring_filled);

    /* 2. Directional burst (+20 dB) on beam 3: selector switches to beam 3 and rises toward rho_sm=1 */
    for (int hop = 0; hop < 15; hop++) {
        for (int b = 0; b < FL_BEAMS; b++) {
            double amp = (b == 3) ? 1e-3 : 1e-4;
            for (int f = g_fl.sb_f0; f < g_fl.sb_f1; f++)
                Z[b][f] = c64_make(amp, 0.0);
        }
        fl_lk_select_wake_hop(&g_fl, Z, 0, NULL, false, NULL, NULL, false, wake_raw);
    }
    CHECK(g_fl.lk_sel.cur_beam == 3, "cur_beam=%d (expected 3)", g_fl.lk_sel.cur_beam);
    CHECK(g_fl.lk_sel.hold_hops == 15, "hold_hops=%d (expected 15)", g_fl.lk_sel.hold_hops);
    CHECK(g_fl.lk_sel.rho_sm > 0.95, "active rho_sm=%.3f (expected > 0.95)", g_fl.lk_sel.rho_sm);

    /* 2b. Mild (< 1.30x power = < 1.14x amplitude) fluctuation on beam 4 does not flap from beam 3 */
    for (int hop = 0; hop < 5; hop++) {
        for (int b = 0; b < FL_BEAMS; b++) {
            double amp = (b == 4) ? 1.05e-3 : ((b == 3) ? 1e-3 : 1e-4);
            for (int f = g_fl.sb_f0; f < g_fl.sb_f1; f++)
                Z[b][f] = c64_make(amp, 0.0);
        }
        fl_lk_select_wake_hop(&g_fl, Z, 0, NULL, false, NULL, NULL, false, wake_raw);
    }
    CHECK(g_fl.lk_sel.cur_beam == 3, "flapped on mild fluctuation: cur_beam=%d",
          g_fl.lk_sel.cur_beam);

    /* 2c. Return to quiet after speech: rho_sm relaxes back to omni (< 0.05) */
    for (int hop = 0; hop < 120; hop++) {
        for (int b = 0; b < FL_BEAMS; b++) {
            for (int f = g_fl.sb_f0; f < g_fl.sb_f1; f++)
                Z[b][f] = c64_make(1e-4, 0.0);
        }
        fl_lk_select_wake_hop(&g_fl, Z, 0, NULL, false, NULL, NULL, false, wake_raw);
    }
    CHECK(g_fl.lk_sel.rho_sm < 0.05, "post-speech quiet rho_sm=%.3f (expected < 0.05)",
          g_fl.lk_sel.rho_sm);

    /* 3. Playback active (echo_res_on or ref_active) forces rho_sm=1 immediately */
    fl_lk_sel_reset(&g_fl);
    memset(Z, 0, sizeof(Z));
    fl_lk_select_wake_hop(&g_fl, Z, 0, NULL, false, NULL, NULL, true, wake_raw);
    CHECK(g_fl.lk_sel.rho_sm == 1.0, "ref_active rho_sm=%.3f (expected 1.0)", g_fl.lk_sel.rho_sm);

    /* 4. Non-finite spectrum injected into ACTIVE winning beam 0 stays finite through wake_raw & HPF */
    Z[0][g_fl.sb_f0] = c64_make(NAN, INFINITY);
    fl_lk_select_wake_hop(&g_fl, Z, 0, NULL, true, NULL, NULL, true, wake_raw);
    for (int n = 0; n < FL_HOP; n++)
        CHECK(isfinite(wake_raw[n]), "non-finite wake_raw[%d]=%g", n, wake_raw[n]);
    for (int b = 0; b < FL_BEAMS; b++) {
        CHECK(isfinite(g_fl.lk_sel.p_fast[b]) && isfinite(g_fl.lk_sel.p_slow[b]) &&
                  isfinite(g_fl.lk_sel.snr_sm[b]),
              "non-finite lk_sel state on beam %d", b);
    }
    /* Follow-up clean impulse still produces non-zero finite wake_raw (HPF not poisoned) */
    memset(Z, 0, sizeof(Z));
    for (int f = g_fl.sb_f0; f < g_fl.sb_f1; f++)
        Z[0][f] = c64_make(0.1, 0.0);
    double energy = 0.0;
    for (int hop = 0; hop < 4; hop++) {
        fl_lk_select_wake_hop(&g_fl, Z, 0, NULL, true, NULL, NULL, true, wake_raw);
        for (int n = 0; n < FL_HOP; n++) {
            CHECK(isfinite(wake_raw[n]), "post-NaN wake_raw[%d] non-finite", n);
            energy += wake_raw[n] * wake_raw[n];
        }
    }
    CHECK(energy > 1e-8, "HPF stayed silent after NaN recovery (energy=%.3e)", energy);

    /* 5. Reset clears OLA buffer and restores defaults */
    fl_lk_sel_reset(&g_fl);
    CHECK(g_fl.lk_sel.cur_beam == 0 && g_fl.lk_sel.hold_hops == 0 && g_fl.lk_sel.rho_sm == 0.0,
          "fl_lk_sel_reset did not clear state");

    /* 6. Lazy out-of-band evaluation (S1) is bit-exact vs full 8-beam evaluation (echo_res off & on) */
    for (int f = 0; f < FL_BINS; f++) {
        g_fl.echo_ema[f] = 1e-4 + 1e-5 * (double)(f & 7);
        for (int b = 0; b < FL_BEAMS; b++)
            g_fl.scan_res[f][b] = 0.05 + 0.02 * (double)b;
        for (int m = 0; m < MAX_MICS; m++) {
            g_fl.Y_ring[0][f][m] = c64_make(0.02 * rng_unit(), 0.02 * rng_unit());
            g_fl.Y_ring[4][f][m] = c64_make(0.02 * rng_unit(), 0.02 * rng_unit());
        }
    }
    const int tap_idx[FL_WPD_TAPS] = {4, 0};
    const int sb_lo = g_fl.sb_f0 - 1, sb_hi = g_fl.sb_f1 + 1;
    for (int res_on = 0; res_on <= 1; res_on++) {
        c64 Z_full[FL_BEAMS][FL_BINS], Z_lazy[FL_BEAMS][FL_BINS];
        double gr_lo[FL_BEAMS][2], gr_hi[FL_BEAMS][2];
        /* Poison out-of-band entries in Z_lazy with NaN so any missed bin trips CHECK. */
        for (int b = 0; b < FL_BEAMS; b++)
            for (int f = 0; f < FL_BINS; f++)
                Z_lazy[b][f] = c64_make(NAN, NAN);
        for (int b = 0; b < FL_BEAMS; b++) {
            for (int f = 0; f < FL_BINS; f++)
                Z_full[b][f] = fl_eval_scan_beam_bin(&g_fl, tap_idx, b, f);
            for (int f = (res_on ? sb_lo : g_fl.sb_f0); f < (res_on ? sb_hi : g_fl.sb_f1); f++)
                Z_lazy[b][f] = Z_full[b][f];
            if (res_on) {
                double gr[FL_BINS];
                for (int f = 0; f < FL_BINS; f++)
                    gr[f] = fl_scan_res_raw(&g_fl, f, b, Z_full[b][f]);
                gr_lo[b][0] = gr[sb_lo];
                gr_lo[b][1] = gr[g_fl.sb_f0];
                gr_hi[b][0] = gr[g_fl.sb_f1 - 1];
                gr_hi[b][1] = gr[sb_hi - 1];
                for (int f = 0; f < FL_BINS; f++) {
                    double gs = (f > 0 && f < FL_BINS - 1)
                                    ? (0.2 * gr[f - 1] + 0.6 * gr[f] + 0.2 * gr[f + 1])
                                    : gr[f];
                    Z_full[b][f] = c64_scale(Z_full[b][f], gs);
                    if (f >= g_fl.sb_f0 && f < g_fl.sb_f1)
                        Z_lazy[b][f] = c64_scale(Z_lazy[b][f], gs);
                }
            }
        }
        const double rho_cases[3] = {1.0, 0.5, 0.0};
        for (int rc = 0; rc < 3; rc++) {
            fl_lk_sel_reset(&g_fl);
            g_fl.lk_sel.cur_beam = 2;
            g_fl.lk_sel.w_sm[1] = 0.25;
            g_fl.lk_sel.w_sm[2] = 0.60;
            g_fl.lk_sel.w_sm[3] = 0.15;
            g_fl.lk_sel.hold_hops = (rc == 0) ? 10 : 0;
            g_fl.lk_sel.rho_sm = rho_cases[rc];
            /* Seed ring_filled > 0 with high slow floor so rho_sm stays at target for rc=1,2. */
            g_fl.lk_sel.ring_filled = 1;
            for (int b = 0; b < FL_BEAMS; b++) {
                g_fl.lk_sel.p_fast[b] = 1.0;
                g_fl.lk_sel.p_slow[b] = 1.0;
                g_fl.lk_sel.floor_ring[b][0] = 1.0;
                g_fl.lk_sel.snr_sm[b] = 1.0;
            }
            bool ref_act = (rc == 0);
            bool res_flag = (res_on != 0) && (rc == 0);
            if (rc > 0 && res_on != 0)
                continue; /* echo_res_on forces rho_sm = 1.0, already tested in rc=0 */
            __typeof__(g_fl.lk_sel) snap_sel = g_fl.lk_sel;

            double out_full[FL_HOP], out_lazy[FL_HOP];
            fl_lk_select_wake_hop(&g_fl, Z_full, 4, NULL, res_flag, NULL, NULL, ref_act, out_full);
            g_fl.lk_sel = snap_sel;
            fl_lk_select_wake_hop(&g_fl, Z_lazy, 4, tap_idx, res_flag, res_flag ? gr_lo : NULL,
                                  res_flag ? gr_hi : NULL, ref_act, out_lazy);
            for (int n = 0; n < FL_HOP; n++) {
                CHECK(isfinite(out_lazy[n]) && out_lazy[n] == out_full[n],
                      "S1 lazy mismatch (res=%d, rc=%d, n=%d): lazy=%.17g full=%.17g", res_on, rc,
                      n, out_lazy[n], out_full[n]);
            }
        }
    }

    printf("lk_sel beam selector invariants: OK\n");
    echo_mic_fl_deinit();
}

int main(void) {
    printf("sizeof: FLEngine=%zu MWWModel=%zu\n", sizeof(FLEngine), sizeof(MWWModel));
    CHECK(sizeof(MWWModel) < 256u * 1024u, "MWWModel is %zu bytes (>= 256 KB)", sizeof(MWWModel));
    test_beam_agreement();
    test_lk_beam_selector();
    test_dot4();
    test_counter_wrap();
    test_playback_and_focus_decay();
    test_echo_bg_huber_clamp();
    test_tflite();
    if (g_fail) {
        printf("test_w1_safety: FAILED\n");
        return 1;
    }
    printf("test_w1_safety: ALL PASSED\n");
    return 0;
}
