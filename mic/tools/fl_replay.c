/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * fl_replay.c — Deterministic golden oracle for the 96/48 kHz decimator and the
 *               in-process FlushLock engine.
 *
 * Build with -DMAX_MICS=4 against echo_mic_dsp.c and the shipped single-threaded
 * echo_mic_flushlock.c unity TU. Each case's SHA-256 is identical across runs.
 *
 * Usage:
 *   fl_replay [--model PATH.lkww]
 *   fl_replay --raw-s32 PATH --board cannoli|churro [--channels 5|6] [--model PATH.lkww]
 *             [--gain DB] [--leveling 0|1]
 *
 * Prints "GOLDEN <case> <sha256>" lines on stdout; informational lines start with '#'.
 * --model (or ECHO_MIC_MODEL) adds fl_model_<board> cases. --raw-s32 replays a native
 * S32_LE recording instead of the synthetic cases: 5 canonical channels (m0, m1, m2,
 * refL, refR) or, with --channels 6, raw UL9 slots canonicalized like the daemon does.
 */
#include "../echo_mic_dsp.h"
#include "../echo_mic_flushlock.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* ---- SHA-256 (FIPS 180-4) ---- */

typedef struct {
    uint32_t h[8];
    uint64_t len;
    uint8_t buf[64];
    uint32_t fill;
} sha256_t;

static const uint32_t sha_k[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

#define ROR32(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void sha256_block(sha256_t *s, const uint8_t *p) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++)
        w[i] = ((uint32_t)p[4 * i] << 24) | ((uint32_t)p[4 * i + 1] << 16) |
               ((uint32_t)p[4 * i + 2] << 8) | (uint32_t)p[4 * i + 3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ROR32(w[i - 15], 7) ^ ROR32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = ROR32(w[i - 2], 17) ^ ROR32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = s->h[0], b = s->h[1], c = s->h[2], d = s->h[3];
    uint32_t e = s->h[4], f = s->h[5], g = s->h[6], h = s->h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t t1 = h + (ROR32(e, 6) ^ ROR32(e, 11) ^ ROR32(e, 25)) + ((e & f) ^ (~e & g)) +
                      sha_k[i] + w[i];
        uint32_t t2 = (ROR32(a, 2) ^ ROR32(a, 13) ^ ROR32(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }
    s->h[0] += a;
    s->h[1] += b;
    s->h[2] += c;
    s->h[3] += d;
    s->h[4] += e;
    s->h[5] += f;
    s->h[6] += g;
    s->h[7] += h;
}

static void sha256_init(sha256_t *s) {
    static const uint32_t iv[8] = {
        0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
        0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19,
    };
    memcpy(s->h, iv, sizeof(iv));
    s->len = 0;
    s->fill = 0;
}

static void sha256_update(sha256_t *s, const void *data, size_t n) {
    const uint8_t *p = (const uint8_t *)data;
    s->len += (uint64_t)n;
    while (n > 0) {
        uint32_t take = 64u - s->fill;
        if ((size_t)take > n)
            take = (uint32_t)n;
        memcpy(s->buf + s->fill, p, take);
        s->fill += take;
        p += take;
        n -= take;
        if (s->fill == 64u) {
            sha256_block(s, s->buf);
            s->fill = 0;
        }
    }
}

static void sha256_hex(sha256_t *s, char out[65]) {
    uint64_t bits = s->len * 8u;
    uint8_t pad = 0x80;
    sha256_update(s, &pad, 1);
    pad = 0;
    while (s->fill != 56u)
        sha256_update(s, &pad, 1);
    uint8_t lenb[8];
    for (int i = 0; i < 8; i++)
        lenb[i] = (uint8_t)(bits >> (56 - 8 * i));
    sha256_update(s, lenb, 8);
    for (int i = 0; i < 8; i++)
        snprintf(out + 8 * i, 9, "%08x", s->h[i]);
}

/* Fixed little-endian serialization so hashes do not depend on struct layout. */
static void put_u32(sha256_t *s, uint32_t v) {
    uint8_t b[4] = {(uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24)};
    sha256_update(s, b, 4);
}

static void put_f32(sha256_t *s, float f) {
    uint32_t v;
    memcpy(&v, &f, sizeof(v));
    put_u32(s, v);
}

static void put_f64(sha256_t *s, double d) {
    uint64_t v;
    memcpy(&v, &d, sizeof(v));
    put_u32(s, (uint32_t)v);
    put_u32(s, (uint32_t)(v >> 32));
}

/* ---- Deterministic synthesis ---- */

static uint64_t rng_next(uint64_t *st) {
    uint64_t x = *st;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    *st = x;
    return x * 0x2545F4914F6CDD1DULL;
}

/* Uniform in [-1, 1). */
static double rng_uni(uint64_t *st) {
    return (double)(int64_t)rng_next(st) * (1.0 / 9223372036854775808.0);
}

static int32_t q_s32(double x) {
    if (x > 0.999999)
        x = 0.999999;
    if (x < -0.999999)
        x = -0.999999;
    return (int32_t)llround(x * 2147483647.0);
}

#define MAX_RAW_FRAMES 1920u /* 20 ms @ 96 kHz */
#define BLOCKS_PER_S   50

static void decim_case_ch(const char *name, uint32_t rate, uint32_t n_mics) {
    echo_mic_decim_t dec;
    echo_mic_decim_init_ch(&dec, rate, n_mics);

    static const double tones[] = {500.0,  1500.0,  3100.0,  6400.0,
                                   8800.0, 12000.0, 21000.0, 30000.0};
    const uint32_t raw_ch = n_mics + ECHO_MIC_RAW_REFS;
    const uint32_t bf = rate / BLOCKS_PER_S;
    static int32_t raw[MAX_RAW_FRAMES * ECHO_MIC_RAW_MAX_CHANNELS];
    double mics[ECHO_MIC_CLEAN_BLOCK * ECHO_MIC_RAW_MAX_MICS];
    double ref[ECHO_MIC_CLEAN_BLOCK];
    uint64_t rng = 0x9E3779B97F4A7C15ULL ^ rate;
    uint64_t n = 0;

    sha256_t sh;
    sha256_init(&sh);
    for (int blk = 0; blk < 100; blk++) {
        for (uint32_t i = 0; i < bf; i++, n++) {
            double t = (double)n / (double)rate;
            for (uint32_t c = 0; c < raw_ch; c++) {
                double v = 0.0;
                for (size_t k = 0; k < sizeof(tones) / sizeof(tones[0]); k++) {
                    if (tones[k] >= 0.5 * (double)rate)
                        continue;
                    v += 0.08 * sin(2.0 * M_PI * tones[k] * t + 0.7 * (double)(c * (k + 1)));
                }
                v += 0.02 * rng_uni(&rng);
                raw[i * raw_ch + c] = q_s32(v);
            }
        }
        /* Exercise the mid-stream reset path the daemon uses on discontinuities. */
        if (blk == 60)
            echo_mic_decim_reset(&dec);
        echo_mic_decim_process(&dec, raw, bf, mics, ref);
        for (uint32_t i = 0; i < ECHO_MIC_CLEAN_BLOCK * n_mics; i++)
            put_f64(&sh, mics[i]);
        for (uint32_t i = 0; i < ECHO_MIC_CLEAN_BLOCK; i++)
            put_f64(&sh, ref[i]);
    }
    char hex[65];
    sha256_hex(&sh, hex);
    printf("GOLDEN %s %s\n", name, hex);
}

static void decim_case(const char *name, uint32_t rate) {
    decim_case_ch(name, rate, ECHO_MIC_RAW_MICS);
}

/*
 * Synthetic room scene at the native raw rate: a harmonic talker in syllable bursts
 * reaching the mics with small inter-mic delays, a music-like playback signal on
 * both reference channels, its echo through a short per-mic multipath response with a
 * mild speaker nonlinearity, and an independent per-mic noise floor. echo_db sets the
 * nominal echo level relative to the talker.
 */
#define TALK_HIST 64u
#define REF_HIST  2048u
#define ECHO_TAPS 5

typedef struct {
    uint32_t rate;
    uint32_t n_mics;
    uint64_t n;
    uint64_t rng;
    double talk_ph;
    double talk_amp;
    double echo_gain;
    double talk_hist[TALK_HIST];
    double ref_hist[REF_HIST];
    uint32_t mic_delay[ECHO_MIC_RAW_MAX_MICS];
    uint32_t echo_delay[ECHO_MIC_RAW_MAX_MICS][ECHO_TAPS];
} scene_t;

static void scene_init(scene_t *sc, uint32_t rate, uint32_t n_mics, double echo_db, uint64_t seed) {
    memset(sc, 0, sizeof(*sc));
    sc->rate = rate;
    sc->n_mics = n_mics;
    sc->rng = seed;
    sc->talk_amp = 0.02;
    /* Music peak ~0.6; scale so echo at the mics sits echo_db above the talker. */
    sc->echo_gain = (sc->talk_amp / 0.6) * pow(10.0, echo_db / 20.0) * 2.0;
    static const double mic_us[ECHO_MIC_RAW_MAX_MICS] = {0.0, 42.0, 83.0, 125.0};
    static const double tap_ms[ECHO_TAPS] = {0.8, 1.9, 3.7, 6.1, 9.4};
    for (uint32_t m = 0; m < n_mics; m++) {
        sc->mic_delay[m] = (uint32_t)llround(mic_us[m] * 1e-6 * (double)rate);
        for (int j = 0; j < ECHO_TAPS; j++)
            sc->echo_delay[m][j] = (uint32_t)llround(
                (tap_ms[j] + 0.05 * (double)m * (double)(j + 1)) * 1e-3 * (double)rate);
    }
}

/* Fill one 20 ms raw block; talk/echo/cut gate the components like the daemon would see them. */
static void scene_block(scene_t *sc, int32_t *raw, uint32_t frames, int talk_on, int echo_on,
                        int cut) {
    static const double tap_g[ECHO_TAPS] = {1.0, -0.5, 0.3, -0.18, 0.1};
    const double fs = (double)sc->rate;
    for (uint32_t i = 0; i < frames; i++, sc->n++) {
        double t = (double)sc->n / fs;

        /* Talker: 1.3 s on / 0.7 s off phrases with ~3.3 Hz syllables and vibrato pitch. */
        double f0 = 125.0 + 12.0 * sin(2.0 * M_PI * 0.7 * t);
        sc->talk_ph += 2.0 * M_PI * f0 / fs;
        if (sc->talk_ph > 2.0 * M_PI)
            sc->talk_ph -= 2.0 * M_PI;
        double env = 0.0;
        if (talk_on && fmod(t, 2.0) < 1.3) {
            double sy = sin(2.0 * M_PI * 3.3 * t);
            env = sy * sy;
        }
        double v = 0.0;
        {
            /* sin(k*ph) by Chebyshev recurrence, harmonics below 4.5 kHz with 1/k rolloff. */
            double c2 = 2.0 * cos(sc->talk_ph);
            double s_km2 = 0.0, s_km1 = sin(sc->talk_ph);
            for (int k = 1; k <= 36 && (double)k * f0 < 4500.0; k++) {
                v += s_km1 / (double)k;
                double s_k = c2 * s_km1 - s_km2;
                s_km2 = s_km1;
                s_km1 = s_k;
            }
        }
        double talk = sc->talk_amp * env * (v + 0.15 * rng_uni(&sc->rng));
        memmove(sc->talk_hist + 1, sc->talk_hist, (TALK_HIST - 1u) * sizeof(double));
        sc->talk_hist[0] = talk;

        /* Playback: minor chord with slow tremolo plus a little broadband noise. */
        double music = 0.0;
        if (echo_on) {
            double trem = 0.75 + 0.25 * sin(2.0 * M_PI * 1.1 * t);
            music =
                trem * (0.25 * sin(2.0 * M_PI * 220.0 * t) + 0.18 * sin(2.0 * M_PI * 261.6 * t) +
                        0.12 * sin(2.0 * M_PI * 329.6 * t) + 0.05 * sin(2.0 * M_PI * 1760.0 * t)) +
                0.04 * rng_uni(&sc->rng);
        }
        memmove(sc->ref_hist + 1, sc->ref_hist, (REF_HIST - 1u) * sizeof(double));
        sc->ref_hist[0] = music;

        const uint32_t raw_ch = sc->n_mics + ECHO_MIC_RAW_REFS;
        int32_t *f = raw + (size_t)i * raw_ch;
        for (uint32_t m = 0; m < sc->n_mics; m++) {
            double echo = 0.0;
            for (int j = 0; j < ECHO_TAPS; j++) {
                double x = sc->ref_hist[sc->echo_delay[m][j] + sc->mic_delay[m]];
                echo += tap_g[j] * (x - 0.15 * x * x * x);
            }
            double s =
                sc->talk_hist[sc->mic_delay[m]] + sc->echo_gain * echo + 3e-4 * rng_uni(&sc->rng);
            f[m] = cut ? 0 : q_s32(s);
        }
        f[sc->n_mics] = cut ? 0 : q_s32(music);
        f[sc->n_mics + 1u] = cut ? 0 : q_s32(0.98 * music);
    }
}

/* ---- FlushLock runner ---- */

typedef struct {
    uint32_t blocks;
    uint32_t fired;
    uint32_t locked_blocks;
    uint32_t doa_blocks;
    uint32_t model_err_blocks;
    float max_score;
    double mic_sq;
    double out_sq;
} fl_stats_t;

static void hash_block(sha256_t *sh, const int16_t out[ECHO_MIC_CLEAN_BLOCK],
                       const echo_mic_fl_out_t *meta, uint32_t wake_seq, fl_stats_t *st) {
    for (uint32_t i = 0; i < ECHO_MIC_CLEAN_BLOCK; i++) {
        uint16_t u = (uint16_t)out[i];
        uint8_t b[2] = {(uint8_t)u, (uint8_t)(u >> 8)};
        sha256_update(sh, b, 2);
    }
    put_u32(sh, meta->clean_flags);
    put_u32(sh, wake_seq);
    put_f32(sh, meta->score);
    put_f32(sh, meta->doa_deg);
    put_u32(sh, (meta->clean_flags & ECHO_MIC_CLN_LOCKED) ? 1u : 0u);
    put_f32(sh, meta->gain_db);
    put_u32(sh, meta->slot_mask);
    for (uint32_t s = 0u; s < ECHO_MIC_WAKE_SLOTS; s++)
        put_u32(sh, meta->slot_err_gen[s]);

    st->blocks++;
    if (meta->clean_flags & ECHO_MIC_CLN_LOCKED)
        st->locked_blocks++;
    if (meta->clean_flags & ECHO_MIC_CLN_HAS_DOA)
        st->doa_blocks++;
    if ((meta->slot_mask & (0xFu << 16)) != 0u)
        st->model_err_blocks++;
    if (meta->score > st->max_score)
        st->max_score = meta->score;
}

typedef struct {
    const uint8_t *model;
    size_t model_len;
} model_src_t;

static uint8_t *model_dup(const model_src_t *ms) {
    uint8_t *b = malloc(ms->model_len);
    if (!b) {
        fprintf(stderr, "fl_replay: out of memory\n");
        exit(1);
    }
    memcpy(b, ms->model, ms->model_len);
    return b;
}

/*
 * Scripted control timeline (20 ms blocks, 640 blocks = 12.8 s):
 *   0..99 normal, 100..149 AEC frozen, 200..249 leveler off, 300..329 mute
 *   (scrub on onset), 380..409 hush, playback stops at 440, force_lock at 470,
 *   mic gain 20 -> 35 dB at 540. With a model: hot-swap reload at 320, unload at 600.
 */
#define SCENE_BLOCKS 640

static uint32_t board_default_rate(uint32_t board) {
    if (board == ECHO_MIC_BOARD_CROWN)
        return 16000u;
    if (board == ECHO_MIC_BOARD_CHURRO)
        return 48000u;
    return 96000u;
}

static void fl_case(const char *name, uint32_t board, double echo_db, const model_src_t *ms) {
    const uint32_t rate = board_default_rate(board);
    const uint32_t n_mics = echo_mic_board_mics(board);
    const uint32_t bf = rate / BLOCKS_PER_S;

    if (echo_mic_fl_init(board) != 0) {
        fprintf(stderr, "fl_replay: echo_mic_fl_init failed\n");
        exit(1);
    }
    echo_mic_decim_t dec;
    echo_mic_decim_init_ch(&dec, rate, n_mics);
    static scene_t sc;
    scene_init(&sc, rate, n_mics, echo_db,
               0xC0FFEE1234567ULL + (uint64_t)board * 7919u + (uint64_t)(echo_db * 10.0));

    if (ms)
        echo_mic_fl_load_model(0u, 1u, model_dup(ms), (uint32_t)ms->model_len);

    static int32_t raw[MAX_RAW_FRAMES * ECHO_MIC_RAW_MAX_CHANNELS];
    double mics[ECHO_MIC_CLEAN_BLOCK * ECHO_MIC_RAW_MAX_MICS];
    double ref[ECHO_MIC_CLEAN_BLOCK];
    int16_t out[ECHO_MIC_CLEAN_BLOCK];
    echo_mic_fl_out_t meta;
    fl_stats_t st;
    memset(&st, 0, sizeof(st));
    uint32_t wake_seq = 0;
    int prev_mute = 0;

    sha256_t sh;
    sha256_init(&sh);
    for (int b = 0; b < SCENE_BLOCKS; b++) {
        int mute = (b >= 300 && b < 330);
        int hush = (b >= 380 && b < 410);
        int cut = mute || hush;
        int echo_on = (b < 440);

        if (ms && b == 320)
            echo_mic_fl_load_model(0u, 2u, model_dup(ms), (uint32_t)ms->model_len);
        if (ms && b == 600)
            echo_mic_fl_unload_model(0u);

        /* Persistent mute scrubs decimator/OLA history on onset; hush does not. */
        if (mute && !prev_mute) {
            echo_mic_decim_reset(&dec);
            echo_mic_fl_reset_queues();
        }
        prev_mute = mute;

        scene_block(&sc, raw, bf, 1, echo_on, cut);
        echo_mic_decim_process(&dec, raw, bf, mics, ref);

        echo_mic_fl_ctrl_t ctrl;
        memset(&ctrl, 0, sizeof(ctrl));
        ctrl.enable_wake = 1;
        ctrl.aec_adapt = !(b >= 100 && b < 150);
        ctrl.leveling = !(b >= 200 && b < 250);
        ctrl.muted = cut;
        ctrl.force_lock = (b == 470);
        ctrl.mic_gain_db = (b >= 540) ? 35 : 20;

        echo_mic_fl_process(mics, ref, 1, &ctrl, out, &meta);
        if (meta.clean_flags & ECHO_MIC_CLN_FIRED) {
            wake_seq++;
            st.fired++;
        }
        hash_block(&sh, out, &meta, wake_seq, &st);
    }
    echo_mic_fl_deinit();

    char hex[65];
    sha256_hex(&sh, hex);
    printf("GOLDEN %s %s\n", name, hex);
    printf("# %s: blocks=%u fired=%u locked=%u doa=%u model_err=%u max_score=%.3f\n", name,
           st.blocks, st.fired, st.locked_blocks, st.doa_blocks, st.model_err_blocks,
           (double)st.max_score);
}

/* channels: 5 = canonical 3-mic (m0..2, refL, refR); 6 = UL9 slots (3-mic boards) or
 * canonical 4-mic (m0..3, refL, refR) on crown. */
static int raw_replay(const char *path, uint32_t board, uint32_t channels, const model_src_t *ms,
                      int gain_db, int leveling) {
    const uint32_t rate = board_default_rate(board);
    const uint32_t n_mics = echo_mic_board_mics(board);
    const uint32_t bf = rate / BLOCKS_PER_S;
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        perror(path);
        return 1;
    }
    if (echo_mic_fl_init(board) != 0) {
        fprintf(stderr, "fl_replay: echo_mic_fl_init failed\n");
        fclose(fp);
        return 1;
    }
    echo_mic_decim_t dec;
    echo_mic_decim_init_ch(&dec, rate, n_mics);
    if (ms)
        echo_mic_fl_load_model(0u, 1u, model_dup(ms), (uint32_t)ms->model_len);

    static int32_t raw[MAX_RAW_FRAMES * ECHO_MIC_RAW_MAX_CHANNELS];
    double mics[ECHO_MIC_CLEAN_BLOCK * ECHO_MIC_RAW_MAX_MICS];
    double ref[ECHO_MIC_CLEAN_BLOCK];
    int16_t out[ECHO_MIC_CLEAN_BLOCK];
    echo_mic_fl_out_t meta;
    fl_stats_t st;
    memset(&st, 0, sizeof(st));
    uint32_t wake_seq = 0;

    sha256_t sh;
    sha256_init(&sh);
    static int32_t in6[MAX_RAW_FRAMES * 6u];
    const int remap_ul9 = (board != ECHO_MIC_BOARD_CROWN && channels == 6u);
    for (;;) {
        size_t got = fread(remap_ul9 ? in6 : raw, sizeof(int32_t) * channels, bf, fp);
        if (got < bf)
            break;
        if (remap_ul9) {
            for (uint32_t i = 0; i < bf; i++) {
                const int32_t *s = in6 + (size_t)i * 6u;
                int32_t *d = raw + (size_t)i * ECHO_MIC_RAW_CHANNELS;
                d[0] = s[0];
                d[1] = s[1];
                d[2] = s[2];
                d[3] = s[4];
                d[4] = s[5];
            }
        }
        echo_mic_decim_process(&dec, raw, bf, mics, ref);

        echo_mic_fl_ctrl_t ctrl;
        memset(&ctrl, 0, sizeof(ctrl));
        ctrl.enable_wake = 1;
        ctrl.aec_adapt = 1;
        ctrl.leveling = leveling;
        ctrl.mic_gain_db = gain_db;
        echo_mic_fl_process(mics, ref, 1, &ctrl, out, &meta);
        if (meta.clean_flags & ECHO_MIC_CLN_FIRED) {
            wake_seq++;
            st.fired++;
            printf("# wake t=%.2fs slot=%u score=%.3f doa=%.1f%s\n",
                   (double)st.blocks / (double)BLOCKS_PER_S, meta.wake_slot, (double)meta.score,
                   (double)meta.doa_deg,
                   (meta.clean_flags & ECHO_MIC_CLN_LOCKED_BEAM) ? " locked-beam" : "");
        }
        if (meta.clean_flags & ECHO_MIC_CLN_CANCELING) {
            for (uint32_t i = 0; i < ECHO_MIC_CLEAN_BLOCK; i++) {
                double m = mics[i * n_mics];
                double o = (double)out[i] / 32767.0;
                st.mic_sq += m * m;
                st.out_sq += o * o;
            }
        }
        hash_block(&sh, out, &meta, wake_seq, &st);
    }
    fclose(fp);
    echo_mic_fl_deinit();

    char hex[65];
    sha256_hex(&sh, hex);
    printf("GOLDEN raw %s\n", hex);
    printf("# raw: blocks=%u (%.2fs) fired=%u locked=%u max_score=%.3f\n", st.blocks,
           (double)st.blocks / (double)BLOCKS_PER_S, st.fired, st.locked_blocks,
           (double)st.max_score);
    if (st.mic_sq > 0.0 && leveling == 0)
        printf("# raw: ERLE over canceling blocks (incl. near-end) = %.2f dB\n",
               10.0 * log10((st.mic_sq + 1e-18) / (st.out_sq + 1e-18)));
    return 0;
}

static uint8_t *read_file(const char *path, size_t *len_out) {
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        perror(path);
        return NULL;
    }
    size_t cap = 1u << 16, len = 0;
    uint8_t *buf = malloc(cap);
    while (buf) {
        size_t r = fread(buf + len, 1, cap - len, fp);
        len += r;
        if (len < cap)
            break;
        uint8_t *nb = realloc(buf, cap * 2u);
        if (!nb) {
            free(buf);
            buf = NULL;
            break;
        }
        buf = nb;
        cap *= 2u;
    }
    fclose(fp);
    if (!buf || len == 0) {
        fprintf(stderr, "fl_replay: cannot read %s\n", path);
        free(buf);
        return NULL;
    }
    *len_out = len;
    return buf;
}

static void usage(void) {
    fprintf(stderr, "usage: fl_replay [--model PATH.lkww]\n"
                    "       fl_replay --raw-s32 PATH --board cannoli|churro|crown [--channels 5|6]\n"
                    "                 [--model PATH.lkww] [--gain DB] [--leveling 0|1]\n");
}

int main(int argc, char **argv) {
    const char *model_path = getenv("ECHO_MIC_MODEL");
    const char *raw_path = NULL;
    const char *board_name = NULL;
    int gain_db = 20;
    int leveling = 0;
    int channels = 5;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        const char *v = (i + 1 < argc) ? argv[i + 1] : NULL;
        if (!strcmp(a, "--model") && v) {
            model_path = v;
            i++;
        } else if (!strcmp(a, "--raw-s32") && v) {
            raw_path = v;
            i++;
        } else if (!strcmp(a, "--board") && v) {
            board_name = v;
            i++;
        } else if (!strcmp(a, "--gain") && v) {
            gain_db = atoi(v);
            i++;
        } else if (!strcmp(a, "--leveling") && v) {
            leveling = atoi(v) != 0;
            i++;
        } else if (!strcmp(a, "--channels") && v) {
            channels = atoi(v);
            i++;
            if (channels != 5 && channels != 6) {
                usage();
                return 2;
            }
        } else {
            usage();
            return 2;
        }
    }
    if (model_path && !model_path[0])
        model_path = NULL;

    model_src_t msrc;
    memset(&msrc, 0, sizeof(msrc));
    uint8_t *model_buf = NULL;
    if (model_path) {
        model_buf = read_file(model_path, &msrc.model_len);
        if (!model_buf)
            return 1;
        msrc.model = model_buf;
    }
    const model_src_t *ms = model_buf ? &msrc : NULL;

    int rc = 0;
    if (raw_path) {
        uint32_t board;
        if (board_name && !strcmp(board_name, "cannoli")) {
            board = ECHO_MIC_BOARD_CANNOLI;
        } else if (board_name && !strcmp(board_name, "churro")) {
            board = ECHO_MIC_BOARD_CHURRO;
        } else if (board_name && !strcmp(board_name, "crown")) {
            board = ECHO_MIC_BOARD_CROWN;
            channels = 6;
        } else {
            usage();
            free(model_buf);
            return 2;
        }
        rc = raw_replay(raw_path, board, (uint32_t)channels, ms, gain_db, leveling);
    } else {
        decim_case("decim_96k", 96000u);
        decim_case("decim_48k", 48000u);
        decim_case_ch("decim_16k_4m", 16000u, 4u);
        fl_case("fl_cannoli_0db", ECHO_MIC_BOARD_CANNOLI, 0.0, NULL);
        fl_case("fl_cannoli_20db", ECHO_MIC_BOARD_CANNOLI, 20.0, NULL);
        fl_case("fl_churro_0db", ECHO_MIC_BOARD_CHURRO, 0.0, NULL);
        fl_case("fl_churro_20db", ECHO_MIC_BOARD_CHURRO, 20.0, NULL);
        fl_case("fl_crown_0db", ECHO_MIC_BOARD_CROWN, 0.0, NULL);
        fl_case("fl_crown_20db", ECHO_MIC_BOARD_CROWN, 20.0, NULL);
        if (ms) {
            fl_case("fl_model_cannoli", ECHO_MIC_BOARD_CANNOLI, 0.0, ms);
            fl_case("fl_model_churro", ECHO_MIC_BOARD_CHURRO, 0.0, ms);
            fl_case("fl_model_crown", ECHO_MIC_BOARD_CROWN, 0.0, ms);
        }
    }
    free(model_buf);
    fflush(stdout);
    return rc;
}
