/* Phase-matched 2nd-order Butterworth HPF (exact scipy.signal.butter/sosfilt match) & CausalAGC. */
#ifndef ECHO_FILTERS_C
#define ECHO_FILTERS_C

#include "common.h"

typedef struct {
    double b0, b1, b2;
    double a1, a2;
    double z1[MAX_MICS];
    double z2[MAX_MICS];
    int channels;
} ButterworthHPF2;

static void hpf2_init(ButterworthHPF2 *h, double cutoff_hz, int sample_rate, int channels) {
    memset(h, 0, sizeof(*h));
    h->channels = channels;
    /* Exact 2nd-order Butterworth HPF bilinear transform (matches scipy.signal.butter(2, fc, 'highpass', output='sos')) */
    double K = tan(M_PI * cutoff_hz / (double)sample_rate);
    double K2 = K * K;
    double sqrt2 = sqrt(2.0);
    double norm = 1.0 / (1.0 + sqrt2 * K + K2);
    h->b0 = norm;
    h->b1 = -2.0 * norm;
    h->b2 = norm;
    h->a1 = 2.0 * (K2 - 1.0) * norm;
    h->a2 = (1.0 - sqrt2 * K + K2) * norm;
}

static void hpf2_reset(ButterworthHPF2 *h) {
    memset(h->z1, 0, sizeof(h->z1));
    memset(h->z2, 0, sizeof(h->z2));
}

/* Process single channel or interleaved multi-channel block (n_frames x channels). */
static void hpf2_process_interleaved(ButterworthHPF2 *h, const double *in, double *out, int n_frames) {
    int C = h->channels;
    double b0 = h->b0, b1 = h->b1, b2 = h->b2, a1 = h->a1, a2 = h->a2;
    for (int c = 0; c < C; c++) {
        double z1 = h->z1[c];
        double z2 = h->z2[c];
        for (int n = 0; n < n_frames; n++) {
            double x = in[n * C + c];
            double y = b0 * x + z1;
            z1 = b1 * x - a1 * y + z2;
            z2 = b2 * x - a2 * y;
            out[n * C + c] = y;
        }
        h->z1[c] = z1;
        h->z2[c] = z2;
    }
}

typedef struct {
    double target_rms;
    double max_gain_db;
    double min_gain_db;
    double attack_s;
    double release_s;
    double noise_floor_rms;
    int sample_rate;
    /* Optional noise-floor-gated non-pumping speech AGC (used for ASR output) */
    bool noise_gated;
    double floor_headroom;
    double gate_ratio;
    double bg_release_s;
    double nf_down_s;
    double nf_up_s;
    double g_smooth;
    /* Optional fast recovery when input energy drops sharply (e.g. post-reply wake recovery) */
    double fast_drop_ratio;
    double fast_drop_release_s;
} AGCConfig;

typedef struct {
    AGCConfig cfg;
    double max_gain;
    double min_gain;
    double env_rms;
    double gain;
    double nf_rms;
    bool nf_init;
} CausalAGC;

#ifndef ASP_DAEMON_ONLY
static AGCConfig agc_default_ww_config(void) {
    AGCConfig c;
    memset(&c, 0, sizeof(c));
    c.target_rms = 0.07;
    c.max_gain_db = 46.0;
    c.min_gain_db = -12.0;
    c.attack_s = 0.02;
    c.release_s = 0.60;
    c.noise_floor_rms = 1.5e-4;
    c.sample_rate = 16000;
    return c;
}
#endif

/* Slow, non-pumping wake leveler for microWakeWord (lets MicroFrontend's built-in PCAN
 * handle fast dynamics while gently lifting -72 dBFS speech without clipping -49 dBFS speech). */
static AGCConfig agc_slow_ww_config(void) {
    AGCConfig c;
    memset(&c, 0, sizeof(c));
    c.target_rms = 0.04;
    c.max_gain_db = 32.0;
    c.min_gain_db = -12.0;
    c.attack_s = 0.25;
    c.release_s = 2.00;
    c.noise_floor_rms = 1.5e-4;
    c.sample_rate = 16000;
    c.fast_drop_ratio = 0.06;
    c.fast_drop_release_s = 0.25;
    return c;
}

/* Noise-floor-gated non-pumping speech leveler for ASR output:
 * preserves full beamformer SNR contrast across pauses and quiet speech without pumping. */
static AGCConfig agc_default_output_config(void) {
    AGCConfig c;
    memset(&c, 0, sizeof(c));
    c.target_rms = 0.11;
    c.max_gain_db = 56.0;
    c.min_gain_db = -12.0;
    c.attack_s = 0.06;
    c.release_s = 2.00;
    c.noise_floor_rms = 8.0e-5;
    c.sample_rate = 16000;
    c.noise_gated = true;
    c.floor_headroom = 1.90;
    c.gate_ratio = 1.75;
    c.bg_release_s = 18.0;
    c.nf_down_s = 0.35;
    c.nf_up_s = 15.0;
    c.g_smooth = 0.85;
    return c;
}

static void agc_reset(CausalAGC *a) {
    a->env_rms = 1e-4;
    a->gain = 1.0;
    a->nf_rms = a->cfg.noise_floor_rms > 0.0 ? a->cfg.noise_floor_rms : 1e-4;
    a->nf_init = false;
}

static void agc_init(CausalAGC *a, AGCConfig cfg) {
    a->cfg = cfg;
    a->max_gain = pow(10.0, cfg.max_gain_db / 20.0);
    a->min_gain = pow(10.0, cfg.min_gain_db / 20.0);
    agc_reset(a);
}

static void agc_process_block_ex(CausalAGC *a, const double *x, float *out, int n, double ref_n, double floor_hr_override) {
    if (n <= 0) return;
    double sum2 = 0.0;
    for (int i = 0; i < n; i++) sum2 += x[i] * x[i];
    double blk_rms = sqrt(sum2 / (double)n + 1e-18);
    double dt = (double)n / (double)a->cfg.sample_rate;
    double a_att = exp(-dt / a->cfg.attack_s);
    double denom;
    double g_alpha;

    if (a->cfg.noise_gated) {
        double eff_hr = (floor_hr_override > 0.0) ? floor_hr_override : a->cfg.floor_headroom;
        if (!a->nf_init && blk_rms > 1e-7) {
            a->nf_rms = blk_rms;
            a->nf_init = true;
        } else if (blk_rms < a->nf_rms) {
            double an = exp(-dt / a->cfg.nf_down_s);
            a->nf_rms = an * a->nf_rms + (1.0 - an) * blk_rms;
        } else {
            double nf_up = a->nf_rms * exp(dt / a->cfg.nf_up_s);
            a->nf_rms = (blk_rms < nf_up) ? blk_rms : nf_up;
        }
        if (a->nf_rms < a->cfg.noise_floor_rms) a->nf_rms = a->cfg.noise_floor_rms;

        if (blk_rms > a->env_rms) {
            double att_s = (blk_rms > 2.5 * a->env_rms) ? 0.05 : a->cfg.attack_s;
            double a_at = exp(-dt / att_s);
            a->env_rms = a_at * a->env_rms + (1.0 - a_at) * blk_rms;
        } else if (blk_rms > a->cfg.gate_ratio * a->nf_rms) {
            double a_rel = exp(-dt / a->cfg.release_s);
            a->env_rms = a_rel * a->env_rms + (1.0 - a_rel) * blk_rms;
        } else {
            double bg_tau = (a->env_rms > 8.0 * a->nf_rms) ? 2.0 : a->cfg.bg_release_s;
            double a_bg = exp(-dt / bg_tau);
            a->env_rms = a_bg * a->env_rms + (1.0 - a_bg) * (eff_hr * a->nf_rms);
        }
        denom = a->env_rms;
        double nf_cap = eff_hr * a->nf_rms;
        if (nf_cap > denom) denom = nf_cap;
        if (a->cfg.noise_floor_rms > denom) denom = a->cfg.noise_floor_rms;
        double gs = (a->cfg.g_smooth > 0.0 && a->cfg.g_smooth < 1.0) ? a->cfg.g_smooth : 0.84;
        g_alpha = (ref_n > 0.0 && ref_n != (double)n) ? pow(gs, (double)n / ref_n) : gs;
    } else {
        double rel_s = a->cfg.release_s;
        if (blk_rms < a->env_rms && a->cfg.fast_drop_ratio > 0.0
            && blk_rms < a->cfg.fast_drop_ratio * a->env_rms && a->cfg.fast_drop_release_s > 0.0) {
            rel_s = a->cfg.fast_drop_release_s;
        }
        double a_rel = exp(-dt / rel_s);
        if (blk_rms > a->env_rms) {
            a->env_rms = a_att * a->env_rms + (1.0 - a_att) * blk_rms;
        } else {
            a->env_rms = a_rel * a->env_rms + (1.0 - a_rel) * blk_rms;
        }
        denom = a->env_rms > a->cfg.noise_floor_rms ? a->env_rms : a->cfg.noise_floor_rms;
        g_alpha = (ref_n > 0.0 && ref_n != (double)n) ? pow(0.7, (double)n / ref_n) : 0.7;
    }

    double desired = clamp_d(a->cfg.target_rms / denom, a->min_gain, a->max_gain);
    double g0 = a->gain;
    double g1 = g_alpha * g0 + (1.0 - g_alpha) * desired;
    a->gain = g1;

    double step = (n > 1) ? ((g1 - g0) / (double)(n - 1)) : 0.0;
    for (int i = 0; i < n; i++) {
        double g = g0 + step * (double)i;
        double y = x[i] * g;
        double ay = fabs(y);
        if (ay > 0.92) {
            double sgn = (y >= 0.0) ? 1.0 : -1.0;
            y = sgn * (0.92 + 0.08 * tanh((ay - 0.92) / 0.08));
        }
        out[i] = (float)y;
    }
}

static void agc_process_block_scaled(CausalAGC *a, const double *x, float *out, int n, double ref_n) {
    agc_process_block_ex(a, x, out, n, ref_n, 0.0);
}

static void agc_process_block(CausalAGC *a, const double *x, float *out, int n) {
    agc_process_block_ex(a, x, out, n, (double)n, 0.0);
}

#endif /* ECHO_FILTERS_C */
