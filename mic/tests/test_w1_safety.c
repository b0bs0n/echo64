/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_w1_safety.c — Long-uptime counter, untrusted .lkww safety, and multi-slot pipeline tests.
 *
 *   1. Counter wrap: FlushLock hop/frame counters are bumped to INT32_MAX - 10 and the
 *      pipeline runs past INT32_MAX (built with -fno-sanitize-recover, so any UB aborts).
 *   2. .lkww bounds: random/mutated buffers through echo_mic_fl_prepare_model (plus
 *      real-model mutations when ECHO_MIC_MODEL=<real.lkww> is set).
 *   3. Multi-slot hot-swap, per-slot enable/disable, error isolation, and wake_slot selection.
 *   4. Low-volume playback AGC cap, loud-playback CANCELING latch, smooth focus decay,
 *      echo BG Huber clamp, and STFT SNR selector S1 lazy out-of-band bit-exactness.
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

/* ==================== Test 1: counter wrap ==================== */

static void fill_block(double *mics, double *ref, uint64_t *t) {
    const uint32_t M = (uint32_t)g_fl.n_mics;
    for (uint32_t i = 0; i < ECHO_MIC_CLEAN_BLOCK; i++, (*t)++) {
        double ph = (double)*t / 16000.0;
        double r = 0.05 * sin(2.0 * M_PI * 440.0 * ph);
        ref[i] = r;
        for (uint32_t m = 0; m < M; m++)
            mics[i * M + m] =
                0.3 * r + 0.002 * rng_unit() + 0.01 * sin(2.0 * M_PI * 1000.0 * ph + 0.4 * m);
    }
}

static void test_counter_wrap_board(uint32_t board_id, const char *label) {
    CHECK(echo_mic_fl_init(board_id) == 0, "echo_mic_fl_init(%s)", label);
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
        ctrl.force_lock = (b == 140);
        echo_mic_fl_process(mics, ref, 1, &ctrl, out, &meta);
    }
    ctrl.force_lock = 0;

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
              "%s: non-finite meta at block %d", label, b);
        for (uint32_t i = 0; i < ECHO_MIC_CLEAN_BLOCK; i++) {
            int a = out[i] < 0 ? -out[i] : out[i];
            if (a > peak)
                peak = a;
        }
    }
    CHECK(isfinite(g_fl.out_agc.gain), "%s: non-finite AGC gain", label);
    CHECK(isfinite(g_fl.R_bg1[80][0].r) && isfinite(g_fl.R_bg1[80][0].i), "%s: non-finite R_bg",
          label);
    CHECK(peak > 0, "%s: silent output after counter bump", label);
    CHECK(g_fl.hop_count > INT32_MAX, "%s: hop_count did not pass INT32_MAX (%lld)", label,
          (long long)g_fl.hop_count);
    CHECK(g_fl.bg_updates > INT32_MAX, "%s: bg_updates did not pass INT32_MAX (%lld)", label,
          (long long)g_fl.bg_updates);
    CHECK(g_fl.aec.blk_cnt > INT32_MAX, "%s: aec.blk_cnt did not pass INT32_MAX (%lld)", label,
          (long long)g_fl.aec.blk_cnt);
    CHECK(echo0 > 0 && g_fl.echo_updates > INT32_MAX,
          "%s: echo_updates did not pass INT32_MAX (warmup %lld, now %lld)", label,
          (long long)echo0, (long long)g_fl.echo_updates);
    printf("counter wrap (%s, %d-mic): hop=%lld bg=%lld echo=%lld aec=%lld peak=%d\n", label,
           g_fl.n_mics, (long long)g_fl.hop_count, (long long)g_fl.bg_updates,
           (long long)g_fl.echo_updates, (long long)g_fl.aec.blk_cnt, peak);
    echo_mic_fl_deinit();
}

static void test_counter_wrap(void) {
    test_counter_wrap_board(ECHO_MIC_BOARD_CANNOLI, "cannoli");
    test_counter_wrap_board(ECHO_MIC_BOARD_CROWN, "crown");
}

/* ==================== Test 2 & 3: .lkww bounds & multi-slot pipeline ==================== */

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

/* Build a valid synthetic INT8 .lkww model whose constant output score is sigmoid(head_bias). */
static uint8_t *make_synth_lkww(float head_bias, float default_th, size_t *out_len) {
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
        n_fb + (size_t)LK_SUB_C * 5u + LK_D_MODEL +
        (size_t)LK_N_LAYERS *
            ((size_t)LK_D_MODEL * 10u + (size_t)LK_FF_DIM * 2u + (size_t)LK_D_MODEL * 2u +
             (size_t)3u * LK_D_MODEL + LK_D_MODEL + (size_t)2u * LK_D_MODEL +
             (size_t)LK_D_MODEL * LK_CONV_K + LK_D_MODEL + (size_t)LK_D_MODEL * 2u + LK_D_MODEL) +
        (size_t)LK_ENC_DIM * 3u +
        (size_t)LK_HEAD_CONVS * (LK_HEAD_DIM + (size_t)2u * LK_N_CTX * LK_HEAD_DIM) +
        (size_t)3u * LK_HEAD_DIM + LK_HEAD_DIM + (size_t)2u * LK_HEAD_DIM + LK_HEAD_DIM + 1u;

    const size_t payload_bytes = mat_counts + mat_rows * 4u + f32_counts * 4u;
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
    wr_f32(buf + total - 4u, head_bias);

    uint64_t digest = lk_fnv1a_64(buf + LKWW_HDR_BYTES, payload_bytes);
    wr_u32(buf + 0, LKWW_MAGIC);
    wr_u32(buf + 4, LKWW_VERSION);
    wr_u32(buf + 8, LKWW_FLAG_INT8);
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
    wr_f32(buf + 68, default_th);
    *out_len = total;
    return buf;
}

static uint8_t *dup_buf(const uint8_t *b, size_t n) {
    uint8_t *c = malloc(n);
    if (c)
        memcpy(c, b, n);
    return c;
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

static void test_lkww_fuzz_and_multislot(void) {
    /* 1. Random & header-mutated buffers through echo_mic_fl_prepare_model */
    for (int it = 0; it < 2000; it++) {
        size_t len = (size_t)(rng_u32() % 512u);
        uint8_t *b = malloc(len ? len : 1u);
        CHECK(b != NULL, "malloc fuzz");
        if (!b)
            return;
        for (size_t i = 0; i < len; i++)
            b[i] = (uint8_t)rng_u32();
        if (len >= 4u && (it & 1))
            memcpy(b, "LKWW", 4);
        echo_mic_fl_prepared_t *p = echo_mic_fl_prepare_model(b, (uint32_t)len);
        CHECK(p == NULL, "unexpectedly accepted random buffer (len=%zu)", len);
        echo_mic_fl_free_prepared(p);
    }

    /* 2. Synthetic valid .lkww models: slot 0 low-score (sigmoid(-2)=0.12), slot 1 high-score (sigmoid(+2)=0.88) */
    size_t len0 = 0, len1 = 0;
    uint8_t *m_low = make_synth_lkww(-2.0f, 0.50f, &len0);
    uint8_t *m_hi = make_synth_lkww(2.0f, 0.50f, &len1);
    CHECK(m_low != NULL && m_hi != NULL, "make_synth_lkww");
    if (!m_low || !m_hi) {
        free(m_low);
        free(m_hi);
        return;
    }

    /* Truncations and single-byte bitflips of a valid .lkww must all be rejected */
    for (size_t tlen = 0; tlen < LKWW_HDR_BYTES + 16u; tlen += 5u) {
        echo_mic_fl_prepared_t *p = echo_mic_fl_prepare_model(dup_buf(m_low, tlen ? tlen : 1u),
                                                              (uint32_t)tlen);
        CHECK(p == NULL, "accepted truncated .lkww (%zu bytes)", tlen);
    }
    for (int it = 0; it < 64; it++) {
        uint8_t *mut = dup_buf(m_low, len0);
        size_t pos = rng_u32() % len0;
        mut[pos] ^= (uint8_t)(1u << (rng_u32() % 8u));
        echo_mic_fl_prepared_t *p = echo_mic_fl_prepare_model(mut, (uint32_t)len0);
        CHECK(p == NULL, "accepted bitflipped .lkww at offset %zu", pos);
    }

    /* 3. Multi-slot pipeline: slot 0 quiet + slot 1 disabled -> no wake; enable slot 1 -> fires wake_slot=1 */
    CHECK(echo_mic_fl_init(ECHO_MIC_BOARD_CANNOLI) == 0, "echo_mic_fl_init");
    echo_mic_fl_load_model(0u, 1u, dup_buf(m_low, len0), (uint32_t)len0);
    echo_mic_fl_load_model(1u, 2u, dup_buf(m_hi, len1), (uint32_t)len1);

    static double mics[ECHO_MIC_CLEAN_BLOCK * MAX_MICS];
    static double ref[ECHO_MIC_CLEAN_BLOCK];
    int16_t out[ECHO_MIC_CLEAN_BLOCK];
    echo_mic_fl_out_t meta;
    echo_mic_fl_ctrl_t ctrl;
    memset(&ctrl, 0, sizeof(ctrl));
    ctrl.enable_wake = 1;
    ctrl.aec_adapt = 1;
    ctrl.leveling = 1;
    ctrl.mic_gain_db = 20;
    ctrl.slot_disable_mask = (1u << 1); /* slot 1 sleeping -> 0 CPU, must not fire */

    uint64_t t = 0;
    int fired_disabled = 0;
    for (int b = 0; b < 8; b++) {
        fill_block(mics, ref, &t);
        echo_mic_fl_process(mics, ref, 0, &ctrl, out, &meta);
        if (meta.clean_flags & ECHO_MIC_CLN_FIRED)
            fired_disabled++;
        CHECK((meta.slot_mask & (ECHO_MIC_SLOT_LOADED_BIT(0u) | ECHO_MIC_SLOT_LOADED_BIT(1u))) ==
                  (ECHO_MIC_SLOT_LOADED_BIT(0u) | ECHO_MIC_SLOT_LOADED_BIT(1u)),
              "expected slots 0 and 1 loaded in slot_mask=0x%x", meta.slot_mask);
        CHECK((meta.slot_mask & ECHO_MIC_SLOT_ENABLED_BIT(1u)) == 0u,
              "slot 1 should report disabled in slot_mask=0x%x", meta.slot_mask);
    }
    CHECK(fired_disabled == 0, "disabled slot 1 fired %d times", fired_disabled);

    /* Enable slot 1: must fire within 4 blocks (80 ms) with wake_slot == 1 */
    ctrl.slot_disable_mask = 0u;
    int fired_slot1 = 0;
    for (int b = 0; b < 8; b++) {
        fill_block(mics, ref, &t);
        echo_mic_fl_process(mics, ref, 0, &ctrl, out, &meta);
        if (meta.clean_flags & ECHO_MIC_CLN_FIRED) {
            CHECK(meta.wake_slot == 1u, "expected wake_slot=1, got %u", meta.wake_slot);
            CHECK(meta.score > 0.80f, "expected slot 1 score > 0.80, got %.3f", (double)meta.score);
            fired_slot1++;
        }
    }
    CHECK(fired_slot1 == 1, "enabled slot 1 fired %d times (expected 1)", fired_slot1);

    /* Error in slot 2 sets slot_err_gen[2] and error bit 2 without touching slot 0 */
    uint8_t *bad = dup_buf((const uint8_t *)"BAD_LKWW", 8);
    echo_mic_fl_load_model(2u, 3u, bad, 8u);
    echo_mic_fl_process(mics, ref, 0, &ctrl, out, &meta);
    CHECK(meta.slot_err_gen[0] == 0u && meta.slot_err_gen[2] == 3u,
          "slot 2 error tracking mismatch (err0=%u err2=%u)",
          meta.slot_err_gen[0], meta.slot_err_gen[2]);
    CHECK((meta.slot_mask & ECHO_MIC_SLOT_LOADED_BIT(0u)) != 0u &&
              (meta.slot_mask & ECHO_MIC_SLOT_ERR_BIT(2u)) != 0u,
          "slot 2 error broke slot 0 state (slot_mask=0x%x)", meta.slot_mask);

    /* Same-chunk tie-breaking: load two firing models in slot 2 (sigmoid(1.5)=0.82) and slot 3
     * (sigmoid(3.0)=0.95). Slot 3 wins chunk 1 without burning slot 2's rearmed/cooldown, so
     * slot 2 fires on the next 80 ms chunk! */
    size_t len2 = 0, len3 = 0;
    uint8_t *m_mid = make_synth_lkww(1.5f, 0.50f, &len2);
    uint8_t *m_top = make_synth_lkww(3.0f, 0.50f, &len3);
    CHECK(m_mid != NULL && m_top != NULL, "make_synth_lkww tie-break");
    if (m_mid && m_top) {
        echo_mic_fl_load_model(2u, 4u, m_mid, (uint32_t)len2);
        echo_mic_fl_load_model(3u, 5u, m_top, (uint32_t)len3);
        int saw_s3 = 0, saw_s2 = 0;
        for (int b = 0; b < 12; b++) {
            fill_block(mics, ref, &t);
            echo_mic_fl_process(mics, ref, 0, &ctrl, out, &meta);
            if (meta.clean_flags & ECHO_MIC_CLN_FIRED) {
                if (meta.wake_slot == 3u)
                    saw_s3++;
                else if (meta.wake_slot == 2u)
                    saw_s2++;
                else
                    CHECK(0, "unexpected wake_slot=%u during tie-break", meta.wake_slot);
            }
        }
        CHECK(saw_s3 == 1 && saw_s2 == 1,
              "same-chunk tie-break expected slot 3 then slot 2 (saw_s3=%d saw_s2=%d)",
              saw_s3, saw_s2);
    } else {
        free(m_mid);
        free(m_top);
    }

    /* Repeated hot-swaps on slot 0 (verify zero leaks under ASan) */
    for (int it = 0; it < 12; it++) {
        echo_mic_fl_load_model(0u, (uint32_t)(10 + it), dup_buf(m_low, len0), (uint32_t)len0);
        fill_block(mics, ref, &t);
        echo_mic_fl_process(mics, ref, 0, &ctrl, out, &meta);
    }
    echo_mic_fl_unload_model(ECHO_MIC_SLOT_ALL);
    CHECK(!fl_any_loaded(&g_fl), "models survived unload all");
    echo_mic_fl_deinit();

    /* A synthetic trigger over silence cannot have a new bearing (Dot 5 and Show 8). */
    const uint32_t stale_boards[] = {ECHO_MIC_BOARD_CANNOLI, ECHO_MIC_BOARD_CROWN};
    for (size_t bi = 0; bi < sizeof(stale_boards) / sizeof(stale_boards[0]); bi++) {
        CHECK(echo_mic_fl_init(stale_boards[bi]) == 0, "init stale DOA test");
        echo_mic_fl_load_model(0u, 1u, dup_buf(m_hi, len1), (uint32_t)len1);
        fl_apply_doa(&g_fl, 90.0);
        memset(mics, 0, sizeof(mics));
        memset(ref, 0, sizeof(ref));
        for (int b = 0; b < 4; b++)
            echo_mic_fl_process(mics, ref, 1, &ctrl, out, &meta);
        CHECK(meta.clean_flags & ECHO_MIC_CLN_FIRED, "missing silent trigger");
        CHECK(!(meta.clean_flags & ECHO_MIC_CLN_HAS_DOA) && meta.doa_deg == 0.0f,
              "previous bearing survived an unlocalized wake");
        CHECK(g_fl.focus_x == 0.0 && g_fl.focus_y == 0.0, "stale focus");
        CHECK(fl_common_target(&g_fl), "missing common target during silence");
        ref[0] = 0.1;
        echo_mic_fl_process(mics, ref, 1, &ctrl, out, &meta);
        CHECK(!fl_common_target(&g_fl), "unexpected common target during playback");
        ref[0] = 0.0;
        for (int b = 0; b < 13; b++)
            echo_mic_fl_process(mics, ref, 1, &ctrl, out, &meta);
        CHECK(!fl_common_target(&g_fl), "premature return during acoustic tail");
        echo_mic_fl_process(mics, ref, 1, &ctrl, out, &meta);
        CHECK(fl_common_target(&g_fl), "missing common target after tail");
        echo_mic_fl_deinit();
    }

    const char *path = getenv("ECHO_MIC_MODEL");
    if (path && path[0]) {
        uint8_t *mb = NULL;
        size_t ml = 0;
        CHECK(read_file(path, &mb, &ml) == 0, "read %s", path);
        if (mb) {
            echo_mic_fl_prepared_t *p = echo_mic_fl_prepare_model(dup_buf(mb, ml), (uint32_t)ml);
            CHECK(p != NULL, "real .lkww %s rejected", path);
            echo_mic_fl_free_prepared(p);
            free(mb);
        }
    }

    free(m_low);
    free(m_hi);
    printf("lkww fuzz & multi-slot pipeline: OK\n");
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
    const uint32_t M = (uint32_t)g_fl.n_mics;
    uint64_t t = 0;
    for (int b = 0; b < 60; b++) {
        for (uint32_t i = 0; i < ECHO_MIC_CLEAN_BLOCK; i++, t++) {
            double ph = (double)t / 16000.0;
            double r = 0.0045 * sin(2.0 * M_PI * 440.0 * ph); /* ~-50 dBFS rms */
            ref[i] = r;
            for (uint32_t m = 0; m < M; m++)
                mics[i * M + m] = 0.25 * r + 0.0004 * rng_unit();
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
            for (uint32_t m = 0; m < M; m++)
                mics[i * M + m] = 0.25 * r + 0.0004 * rng_unit();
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
            for (uint32_t m = 0; m < M; m++)
                mics[i * M + m] = 0.015 * rng_unit();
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
    const int M = e->n_mics;
    double tr = 0.0;
    for (int f = e->doa_f0; f < e->doa_f1; f++) {
        int df = f - FL_DOA_LO;
        for (int m = 0; m < M; m++)
            tr += e->R_bg1[df][m * M + m].r;
    }
    return tr / (double)((e->doa_f1 - e->doa_f0) * M);
}

static void test_echo_bg_huber_clamp(void) {
    CHECK(echo_mic_fl_init(ECHO_MIC_BOARD_CANNOLI) == 0, "fl_init for echo bg clamp test failed");
    const uint32_t M = (uint32_t)g_fl.n_mics;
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
            for (uint32_t m = 0; m < M; m++)
                mics[i * M + m] = 0.0003 * rng_unit();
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
            for (uint32_t m = 0; m < M; m++)
                mics[i * M + m] = 0.40 * r + nl + 0.0003 * rng_unit();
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
        for (int i = 0; i < g_fl.n_mics * g_fl.n_mics; i++)
            g_fl.R_bg1[df][i] = c64_scale(g_fl.R_bg1[df][i], 100.0);
    }
    double before_decay = mean_rbg1_trace(&g_fl);
    for (int b = 0; b < 75; b++) { /* 1.5 s (inside freeze_hops > 360 window after 0.8 s delay) */
        for (uint32_t i = 0; i < ECHO_MIC_CLEAN_BLOCK; i++) {
            ref[i] = 0.0;
            for (uint32_t m = 0; m < M; m++)
                mics[i * M + m] = 0.0003 * rng_unit();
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

static void test_lk_beam_selector(void) {
    CHECK(echo_mic_fl_init(ECHO_MIC_BOARD_CROWN) == 0, "init crown for per-board check");
    CHECK(g_fl.n_mics == 4 && g_fl.wpd_taps == 2 && g_fl.wpd_dim == 8 && !g_fl.aec.nl_tanh,
          "crown expected 4-mic 2-tap WPD (dim=8) + cubic NL-AEC");
    CHECK(g_fl.geom.is_linear, "crown expected 1D linear geometry");
    CHECK(g_fl.freqs[g_fl.doa_f1 - 1] >= 4400.0,
          "crown doa_fmax expected ~4500 Hz, got %.1f Hz", g_fl.freqs[g_fl.doa_f1 - 1]);
    for (int a = 0; a < FL_WAKE_BEAMS; a++) {
        for (int b = a + 1; b < FL_WAKE_BEAMS; b++) {
            double diff = 0.0;
            for (int m = 0; m < g_fl.n_mics; m++) {
                c64 da = g_fl.D_scan[128][g_fl.wake_beams[a]][m];
                c64 db = g_fl.D_scan[128][g_fl.wake_beams[b]][m];
                diff += hypot((double)(da.r - db.r), (double)(da.i - db.i));
            }
            CHECK(diff > 1e-2, "crown duplicate wake beams %d and %d (diff=%.3e)", a, b, diff);
        }
    }
    echo_mic_fl_deinit();

    CHECK(echo_mic_fl_init(ECHO_MIC_BOARD_CHURRO) == 0, "init churro for per-board check");
    CHECK(g_fl.n_mics == 3 && g_fl.wpd_taps == 3 && g_fl.wpd_dim == 9 && g_fl.aec.nl_tanh,
          "churro expected 3-mic 3-tap WPD + tanh NL-AEC");
    echo_mic_fl_deinit();

    CHECK(echo_mic_fl_init(ECHO_MIC_BOARD_CANNOLI) == 0, "init cannoli for lk_sel");
    CHECK(g_fl.n_mics == 3 && g_fl.wpd_taps == 2 && g_fl.wpd_dim == 6 && !g_fl.aec.nl_tanh,
          "cannoli expected 3-mic 2-tap WPD + cubic NL-AEC");

    c64 Z[FL_BEAMS][FL_BINS];
    memset(Z, 0, sizeof(Z));
    float lk_hops[FL_WAKE_BEAMS][FL_HOP];

    /* 1. Quiet uniform noise floor past full floor-ring wrap (200 > 150 hops): rho_sm == 0 & beams mirror */
    bool quiet_ret = false;
    for (int hop = 0; hop < 200; hop++) {
        for (int b = 0; b < FL_BEAMS; b++) {
            for (int f = g_fl.sb_f0; f < g_fl.sb_f1; f++)
                Z[b][f] = c64_make(1e-4, 0.0);
        }
        quiet_ret = fl_lk_wake_beams_hop(&g_fl, Z, 0, NULL, false, NULL, NULL, false, lk_hops);
    }
    CHECK(quiet_ret && g_fl.lk_sel.rho_sm == 0.0, "quiet rho_sm=%.3f (expected 0.0)",
          g_fl.lk_sel.rho_sm);
    CHECK(g_fl.lk_sel.ring_filled == FL_SEL_FLOOR_LEN, "ring_filled=%d", g_fl.lk_sel.ring_filled);
    for (int k = 1; k < FL_WAKE_BEAMS; k++) {
        for (int n = 0; n < FL_HOP; n++)
            CHECK(lk_hops[k][n] == lk_hops[0][n], "quiet beam %d mismatch at n=%d", k, n);
    }

    /* 2. Directional burst (+20 dB) on beam 3: selector switches to beam 3 and rises toward rho_sm=1 */
    for (int hop = 0; hop < 15; hop++) {
        for (int b = 0; b < FL_BEAMS; b++) {
            double amp = (b == 3) ? 1e-3 : 1e-4;
            for (int f = g_fl.sb_f0; f < g_fl.sb_f1; f++)
                Z[b][f] = c64_make(amp, 0.0);
        }
        quiet_ret = fl_lk_wake_beams_hop(&g_fl, Z, 0, NULL, false, NULL, NULL, false, lk_hops);
    }
    CHECK(!quiet_ret, "active burst should not report quiet");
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
        fl_lk_wake_beams_hop(&g_fl, Z, 0, NULL, false, NULL, NULL, false, lk_hops);
    }
    CHECK(g_fl.lk_sel.cur_beam == 3, "flapped on mild fluctuation: cur_beam=%d",
          g_fl.lk_sel.cur_beam);

    /* 2c. Return to quiet after speech: rho_sm relaxes back to omni (< 0.05) */
    for (int hop = 0; hop < 120; hop++) {
        for (int b = 0; b < FL_BEAMS; b++) {
            for (int f = g_fl.sb_f0; f < g_fl.sb_f1; f++)
                Z[b][f] = c64_make(1e-4, 0.0);
        }
        fl_lk_wake_beams_hop(&g_fl, Z, 0, NULL, false, NULL, NULL, false, lk_hops);
    }
    CHECK(g_fl.lk_sel.rho_sm < 0.05, "post-speech quiet rho_sm=%.3f (expected < 0.05)",
          g_fl.lk_sel.rho_sm);

    /* 3. Playback active (echo_res_on or ref_active) forces rho_sm=1 immediately */
    fl_lk_sel_reset(&g_fl);
    memset(Z, 0, sizeof(Z));
    quiet_ret = fl_lk_wake_beams_hop(&g_fl, Z, 0, NULL, false, NULL, NULL, true, lk_hops);
    CHECK(!quiet_ret && g_fl.lk_sel.rho_sm == 1.0, "ref_active rho_sm=%.3f (expected 1.0)",
          g_fl.lk_sel.rho_sm);

    /* 4. Non-finite spectrum injected into ACTIVE cardinal beam 0 stays finite through OLA, HPF & AGC */
    Z[0][g_fl.sb_f0] = c64_make(NAN, INFINITY);
    fl_lk_wake_beams_hop(&g_fl, Z, 0, NULL, true, NULL, NULL, true, lk_hops);
    for (int k = 0; k < FL_WAKE_BEAMS; k++) {
        for (int n = 0; n < FL_HOP; n++)
            CHECK(isfinite(lk_hops[k][n]), "non-finite lk_hops[%d][%d]=%g", k, n, lk_hops[k][n]);
    }
    for (int b = 0; b < FL_BEAMS; b++) {
        CHECK(isfinite(g_fl.lk_sel.p_fast[b]) && isfinite(g_fl.lk_sel.p_slow[b]) &&
                  isfinite(g_fl.lk_sel.snr_sm[b]),
              "non-finite lk_sel state on beam %d", b);
    }
    /* Follow-up clean impulse still produces non-zero finite output (HPF not poisoned) */
    memset(Z, 0, sizeof(Z));
    for (int f = g_fl.sb_f0; f < g_fl.sb_f1; f++)
        Z[0][f] = c64_make(0.1, 0.0);
    double energy = 0.0;
    for (int hop = 0; hop < 4; hop++) {
        fl_lk_wake_beams_hop(&g_fl, Z, 0, NULL, true, NULL, NULL, true, lk_hops);
        for (int n = 0; n < FL_HOP; n++) {
            CHECK(isfinite(lk_hops[0][n]), "post-NaN lk_hops[0][%d] non-finite", n);
            energy += (double)lk_hops[0][n] * (double)lk_hops[0][n];
        }
    }
    CHECK(energy > 1e-8, "HPF stayed silent after NaN recovery (energy=%.3e)", energy);

    /* 5. Reset clears OLA buffer and restores defaults */
    fl_lk_sel_reset(&g_fl);
    CHECK(g_fl.lk_sel.cur_beam == 0 && g_fl.lk_sel.hold_hops == 0 && g_fl.lk_sel.rho_sm == 0.0,
          "fl_lk_sel_reset did not clear state");

    /* 6. Lazy out-of-band evaluation (S1) is bit-exact across all 4 cardinal beams (echo_res off & on) */
    for (int f = 0; f < FL_BINS; f++) {
        g_fl.echo_ema[f] = 1e-4 + 1e-5 * (double)(f & 7);
        for (int b = 0; b < FL_BEAMS; b++)
            g_fl.scan_res[f][b] = 0.05 + 0.02 * (double)b;
        for (int m = 0; m < g_fl.n_mics; m++) {
            g_fl.Y_ring[0][f][m] = c64_make(0.02 * rng_unit(), 0.02 * rng_unit());
            g_fl.Y_ring[4][f][m] = c64_make(0.02 * rng_unit(), 0.02 * rng_unit());
        }
    }
    const int tap_idx[FL_WPD_MAX_TAPS] = {4, 0, 0};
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
            for (int k = 0; k < FL_WAKE_BEAMS; k++)
                fl_leveler_agc_init(&g_fl.lk_agc4[k]);
            g_fl.lk_sel.cur_beam = 2;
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
            FLAGC snap_agc[FL_WAKE_BEAMS];
            memcpy(snap_agc, g_fl.lk_agc4, sizeof(snap_agc));

            float out_full[FL_WAKE_BEAMS][FL_HOP], out_lazy[FL_WAKE_BEAMS][FL_HOP];
            fl_lk_wake_beams_hop(&g_fl, Z_full, 4, NULL, res_flag, NULL, NULL, ref_act, out_full);
            g_fl.lk_sel = snap_sel;
            memcpy(g_fl.lk_agc4, snap_agc, sizeof(snap_agc));
            fl_lk_wake_beams_hop(&g_fl, Z_lazy, 4, tap_idx, res_flag, res_flag ? gr_lo : NULL,
                                 res_flag ? gr_hi : NULL, ref_act, out_lazy);
            for (int k = 0; k < FL_WAKE_BEAMS; k++) {
                for (int n = 0; n < FL_HOP; n++) {
                    CHECK(isfinite(out_lazy[k][n]) && out_lazy[k][n] == out_full[k][n],
                          "S1 lazy mismatch (res=%d, rc=%d, k=%d, n=%d): lazy=%.9g full=%.9g",
                          res_on, rc, k, n, (double)out_lazy[k][n], (double)out_full[k][n]);
                }
            }
        }
    }

    printf("lk_sel 4-beam wake invariants: OK\n");
    echo_mic_fl_deinit();
}

#if FL_WAKE_HELPERS
/* The synthetic model has a fixed score. Compare the entire evolving
 * stream state too, using distinct PCM for every job in a full batch. */
static void test_wake_batch(void) {
    enum { JOBS = ECHO_MIC_WAKE_SLOTS * (FL_WAKE_BEAMS + 1) };
    CHECK(echo_mic_fl_init(ECHO_MIC_BOARD_CANNOLI) == 0, "init wake batch");
    CHECK(g_pool.threads == FL_WAKE_HELPERS, "expected %d helpers, got %d",
          FL_WAKE_HELPERS, g_pool.threads);
    size_t len = 0;
    uint8_t *buf = make_synth_lkww(1.0f, 0.5f, &len);
    echo_mic_fl_load_model(0u, 1u, buf, (uint32_t)len);
    const LKModel *model = g_fl.slots[0].model;
    LKCoreState *serial = calloc(JOBS, sizeof(*serial));
    LKCoreState *actual = calloc(JOBS, sizeof(*actual));
    CHECK(model && serial && actual, "wake batch setup");
    if (model && serial && actual) {
        static float pcm[JOBS][LK_CHUNK];
        float want[JOBS], got[JOBS];
        FLWakeJob jobs[JOBS];
        for (int i = 0; i < JOBS; i++) {
            lk_state_reset_warm(model, &serial[i]);
            actual[i] = serial[i];
            jobs[i] = (FLWakeJob){model, &actual[i], pcm[i], &got[i]};
        }
        const int counts[] = {JOBS, 1, 4, 0, 5, JOBS, JOBS};
        for (size_t r = 0; r < sizeof(counts) / sizeof(counts[0]); r++) {
            for (int i = 0; i < counts[r]; i++) {
                for (int n = 0; n < LK_CHUNK; n++)
                    pcm[i][n] = (float)rng_unit();
                got[i] = -1;
                want[i] = lk_conformer_step(model, &serial[i], &g_fl.lk_scratch, pcm[i]);
            }
            fl_wake_run(jobs, counts[r], &g_fl.lk_scratch);
            for (int i = 0; i < counts[r]; i++)
                CHECK(got[i] == want[i], "batch %zu score %d", r, i);
            CHECK(memcmp(actual, serial, JOBS * sizeof(*actual)) == 0, "batch %zu states", r);
        }
    }
    free(actual);
    free(serial);
    echo_mic_fl_deinit();
    CHECK(g_pool.threads == 0, "helpers survived deinit");
}
#endif

int main(void) {
    printf("sizeof: FLEngine=%zu LKModel=%zu LKCoreState=%zu LKScratch=%zu\n", sizeof(FLEngine),
           sizeof(LKModel), sizeof(LKCoreState), sizeof(LKScratch));
    CHECK(sizeof(LKModel) < 256u * 1024u, "LKModel is %zu bytes (>= 256 KB)", sizeof(LKModel));
    test_lk_beam_selector();
    test_counter_wrap();
    test_playback_and_focus_decay();
    test_echo_bg_huber_clamp();
    test_lkww_fuzz_and_multislot();
#if FL_WAKE_HELPERS
    test_wake_batch();
#endif
    if (g_fail) {
        printf("test_w1_safety: FAILED\n");
        return 1;
    }
    printf("test_w1_safety: ALL PASSED\n");
    return 0;
}
