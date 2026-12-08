/* wakeword.c - Multi-beam causal microWakeWord detector (B <= 8 scan beams or 1 locked beam).
 * Exact C11 translation of src/wakeword.py (microwakeword backend). */
#ifndef ECHO_WAKEWORD_C
#define ECHO_WAKEWORD_C

#include "common.h"
#include "filters.c"
#include "mww_frontend.c"
#include "mww_tflite.c"

typedef struct {
    int chunk_samples;          /* 1280 (80 ms at 16 kHz = 8 x 10 ms frontend steps) */
    double threshold;           /* 0.82 scan / 0.78 locked */
    double refractory_s;        /* 2.0 s */
    int peak_confirm_chunks;    /* 1 for microWakeWord */
    int mww_sliding_window_size;/* 8 (240 ms) */
    int sample_rate;            /* 16000 */
    double fixed_gain;          /* >0: fixed linear gain + soft limiter instead of dynamic AGC */
    bool instant_trigger;       /* true in live ASP daemon: fire immediately on threshold crossing */
    bool enable_flush_probe;    /* true: silence-flush probe for continuous speech without pause */
    double flush_threshold;     /* 0.88 scan / 0.84 locked */
    int flush_steps;            /* 12 steps (360 ms) */
    int flush_sw;               /* 5 steps (150 ms) */
    int flush_cadence;          /* 2 (staggered every 60 ms per beam) */
} WakeWordConfig;

typedef struct {
    bool valid;
    bool from_flush;
    double time_s;
    int64_t sample_idx;
    double score;
    int beam_idx;
    double beam_azimuth_deg;
    double all_beam_scores[MAX_SCAN_BEAMS];
} WakeWordTrigger;

typedef struct {
    int num_beams;
    double beam_azimuths_deg[MAX_SCAN_BEAMS];
    WakeWordConfig cfg;
    AGCConfig agc_cfg;

    const MWWModel *model;
    CausalAGC agcs[MAX_SCAN_BEAMS];
    MWWFrontend frontends[MAX_SCAN_BEAMS];
    MWWInstance instances[MAX_SCAN_BEAMS];

    /* Stride feature buffer per beam: stride (3) x 40 uint16 features */
    uint16_t feat_buf[MAX_SCAN_BEAMS][8 * MWW_CHANNELS];
    int feat_count[MAX_SCAN_BEAMS];

    /* Sliding window probability ring per beam */
    double prob_ring[MAX_SCAN_BEAMS][MWW_MAX_SW];
    int prob_head[MAX_SCAN_BEAMS];
    int prob_count[MAX_SCAN_BEAMS];
    double last_p_mean[MAX_SCAN_BEAMS];

    /* Per-hop streaming buffers (bit-identical to 1280-sample chunking) */
    int16_t pcm_rem[MAX_SCAN_BEAMS][MWW_FE_STEP_SAMPLES];
    int pcm_rem_len[MAX_SCAN_BEAMS];
    double chunk_max_p[MAX_SCAN_BEAMS];
    bool chunk_from_flush[MAX_SCAN_BEAMS];
    int chunk_samples_acc;

    /* Silence-flush probe state (energy-gated so idle overhead is ~0) */
    double feat_floor[MAX_SCAN_BEAMS];
    double rms_floor[MAX_SCAN_BEAMS];
    int speech_hangover[MAX_SCAN_BEAMS];
    int64_t step_idx[MAX_SCAN_BEAMS];
    double last_flush_p[MAX_SCAN_BEAMS];
    int last_flush_age[MAX_SCAN_BEAMS];
    uint8_t flush_saved_vars[MWW_INLINE_VAR_BYTES];
    uint64_t flush_probes_run;
    uint64_t flush_steps_run;

    int64_t sample_cursor;
    int64_t last_trigger_sample;
    WakeWordTrigger pending_peak;
    int pending_countdown;
} MultiBeamWakeWordDetector;

static WakeWordConfig wakeword_default_config(void) {
    WakeWordConfig c;
    c.chunk_samples = WW_CHUNK_SAMPLES;
    c.threshold = 0.82;
    c.refractory_s = 2.0;
    c.peak_confirm_chunks = 1;
    c.mww_sliding_window_size = 8;
    c.sample_rate = 16000;
    c.fixed_gain = 0.0;
    c.instant_trigger = false;
    c.enable_flush_probe = true;
    c.flush_threshold = 0.865;
    c.flush_steps = 12;
    c.flush_sw = 5;
    c.flush_cadence = 2;
    return c;
}

static void wakeword_reset(MultiBeamWakeWordDetector *d) {
    for (int b = 0; b < d->num_beams; b++) {
        agc_reset(&d->agcs[b]);
        mww_frontend_reset(&d->frontends[b]);
        mww_instance_reset(&d->instances[b]);
        d->feat_count[b] = 0;
        d->prob_head[b] = 0;
        d->prob_count[b] = 0;
        d->last_p_mean[b] = 0.0;
        memset(d->prob_ring[b], 0, sizeof(d->prob_ring[b]));
        d->pcm_rem_len[b] = 0;
        memset(d->pcm_rem[b], 0, sizeof(d->pcm_rem[b]));
        d->chunk_max_p[b] = 0.0;
        d->chunk_from_flush[b] = false;
        d->feat_floor[b] = 0.0;
        d->rms_floor[b] = 0.0;
        d->speech_hangover[b] = 0;
        d->step_idx[b] = 0;
        d->last_flush_p[b] = 0.0;
        d->last_flush_age[b] = 100;
    }
    d->flush_probes_run = 0;
    d->flush_steps_run = 0;
    d->chunk_samples_acc = 0;
    d->sample_cursor = 0;
    d->last_trigger_sample = -(int64_t)10 * d->cfg.sample_rate;
    memset(&d->pending_peak, 0, sizeof(d->pending_peak));
    d->pending_countdown = 0;
}

/* Reset temporal/CNN/flush splicing state across a pause while preserving refractory clock,
 * warm slow-AGC gain, PCAN background noise estimate, and flush energy-gate floors. */
static void wakeword_reset_stream(MultiBeamWakeWordDetector *d, int64_t sync_cursor) {
    for (int b = 0; b < d->num_beams; b++) {
        memset(d->frontends[b].pcm_buf, 0, sizeof(d->frontends[b].pcm_buf));
        d->frontends[b].pcm_fill = 0;
        mww_instance_reset(&d->instances[b]);
        d->feat_count[b] = 0;
        d->prob_head[b] = 0;
        d->prob_count[b] = 0;
        d->last_p_mean[b] = 0.0;
        memset(d->prob_ring[b], 0, sizeof(d->prob_ring[b]));
        d->pcm_rem_len[b] = 0;
        memset(d->pcm_rem[b], 0, sizeof(d->pcm_rem[b]));
        d->chunk_max_p[b] = 0.0;
        d->chunk_from_flush[b] = false;
        d->speech_hangover[b] = 0;
        d->last_flush_p[b] = 0.0;
        d->last_flush_age[b] = 100;
    }
    d->chunk_samples_acc = 0;
    d->sample_cursor = sync_cursor;
    memset(&d->pending_peak, 0, sizeof(d->pending_peak));
    d->pending_countdown = 0;
}

static int wakeword_init(
    MultiBeamWakeWordDetector *d,
    int num_beams,
    const double *beam_azimuths_deg,
    const MWWModel *model,
    WakeWordConfig cfg,
    AGCConfig agc_cfg
) {
    memset(d, 0, sizeof(*d));
    if (num_beams <= 0 || num_beams > MAX_SCAN_BEAMS || (model && !model->valid)) return -1;
    d->num_beams = num_beams;
    for (int b = 0; b < num_beams; b++) d->beam_azimuths_deg[b] = beam_azimuths_deg[b];
    d->cfg = cfg;
    if (d->cfg.mww_sliding_window_size < 1) d->cfg.mww_sliding_window_size = 1;
    if (d->cfg.mww_sliding_window_size > MWW_MAX_SW) d->cfg.mww_sliding_window_size = MWW_MAX_SW;
    d->agc_cfg = agc_cfg;
    d->model = model;

    for (int b = 0; b < num_beams; b++) {
        agc_init(&d->agcs[b], agc_cfg);
        mww_frontend_init(&d->frontends[b]);
        if (model && mww_instance_init(&d->instances[b], model) != 0) return -1;
    }
    wakeword_reset(d);
    return 0;
}

static void wakeword_free(MultiBeamWakeWordDetector *d) {
    for (int b = 0; b < d->num_beams; b++) {
        mww_instance_free(&d->instances[b]);
    }
}

/* Hot-swap a running multi-beam detector to a newly parsed MWWModel and optional sliding window. */
static int wakeword_swap_model(MultiBeamWakeWordDetector *d, const MWWModel *model, int sliding_window) {
    if (!d || !model || !model->valid) return -1;
    for (int b = 0; b < d->num_beams; b++) {
        mww_instance_free(&d->instances[b]);
        if (mww_instance_init(&d->instances[b], model) != 0) {
            return -1;
        }
    }
    d->model = model;
    {
        /* Always apply explicit sliding_window or restore default (8) so prior overrides never leak. */
        int sw = (sliding_window >= 1) ? sliding_window : 8;
        if (sw > MWW_MAX_SW) sw = MWW_MAX_SW;
        d->cfg.mww_sliding_window_size = sw;
        d->cfg.flush_sw = (sw < 5) ? sw : 5;
    }
    wakeword_reset(d);
    return 0;
}

/* Non-destructive silence-flush probe for continuous speech (no pause after wake word).
 * Snapshots inst->var_mem (~6 KB), runs up to flush_steps of zero-feature steps with
 * mathematically exact early-abort when flush_threshold cannot be reached, and restores
 * inst->var_mem untouched. */
static double wakeword_run_flush_probe(MultiBeamWakeWordDetector *d, int b) {
    MWWInstance *inst = &d->instances[b];
    size_t vbytes = inst->model->total_var_bytes;
    if (vbytes == 0 || vbytes > MWW_INLINE_VAR_BYTES) return 0.0;

    int flush_k = d->cfg.flush_steps;
    int sw_f = d->cfg.flush_sw;
    if (sw_f < 1) sw_f = 1;
    if (sw_f > MWW_MAX_SW) sw_f = MWW_MAX_SW;
    int sw_norm = d->cfg.mww_sliding_window_size;

    memcpy(d->flush_saved_vars, inst->var_mem, vbytes);

    /* Seed flush probability ring from the most recent sw_f normal steps */
    double ring[MWW_MAX_SW];
    memset(ring, 0, sizeof(ring));
    int copy_n = d->prob_count[b] < sw_f ? d->prob_count[b] : sw_f;
    for (int i = 0; i < copy_n; i++) {
        int idx = (d->prob_head[b] - copy_n + i + sw_norm) % sw_norm;
        ring[i] = d->prob_ring[b][idx];
    }
    int head = copy_n % sw_f;
    int cnt = copy_n;

    double th_sum = d->cfg.flush_threshold * (double)sw_f;
    double best_mean = 0.0;
    double tail_sum = 0.0;
    int tail_start = flush_k - sw_f + 1; /* first step that MUST be in the final sw_f window */
    if (tail_start < 1) tail_start = 1;

    d->flush_probes_run++;
    for (int k = 1; k <= flush_k; k++) {
        float p_raw = mww_instance_invoke_flush_zero(inst, k);
        d->flush_steps_run++;

        ring[head] = (double)p_raw;
        head = (head + 1) % sw_f;
        if (cnt < sw_f) cnt++;
        if (cnt >= sw_f) {
            double s = 0.0;
            for (int j = 0; j < sw_f; j++) s += ring[j];
            double pm = s / (double)sw_f;
            if (pm > best_mean) best_mean = pm;
        }
        /* Fast zero-activity early abort at k=6 (180 ms of trailing silence): if raw prob
         * hasn't even risen above 0.01 after 180 ms of silence, it cannot peak to 0.85. */
        if (k == 6 && best_mean < 0.01 && p_raw < 0.01f) {
            break;
        }
        /* Exact mathematical early-abort: once k >= tail_start, every remaining step
         * (k..flush_k) participates in the final window; if even all future steps == 1.0
         * cannot reach flush_threshold and we haven't crossed it yet, abort cleanly. */
        if (k >= tail_start) {
            tail_sum += (double)p_raw;
            int rem = flush_k - k;
            if (best_mean < d->cfg.flush_threshold && (tail_sum + (double)rem) < th_sum) {
                break;
            }
        }
    }

    memcpy(inst->var_mem, d->flush_saved_vars, vbytes);
    return best_mean;
}

/* Feed an arbitrary hop (e.g. 256 samples = 16 ms) across all B beams.
 * Bit-identical to accumulating chunk_samples (1280) and running wakeword_process_chunk,
 * while eliminating the 80 ms CPU sawtooth spike.
 * Returns:
 *   0 = hop processed, 80 ms chunk not yet complete
 *   1 = 80 ms chunk completed (scores_out filled), no trigger
 *   2 = 80 ms chunk completed (scores_out & trig_out filled), trigger fired! */
static int wakeword_feed_hop(
    MultiBeamWakeWordDetector *d,
    const double *beam_hop,
    int n_samples,
    double *scores_out,
    WakeWordTrigger *trig_out
) {
    if (!d->model || !d->model->valid) return 0;
    int B = d->num_beams;
    int stride = d->model->input_stride;
    int sw = d->cfg.mww_sliding_window_size;
    int flush_cad = d->cfg.flush_cadence > 0 ? d->cfg.flush_cadence : 1;
    double flush_scale = (d->cfg.flush_threshold > 1e-6)
        ? (d->cfg.threshold / d->cfg.flush_threshold)
        : 1.0;

    double mono_in[WW_CHUNK_SAMPLES];
    float norm_f32[WW_CHUNK_SAMPLES];
    int16_t pcm_work[MWW_FE_STEP_SAMPLES + WW_CHUNK_SAMPLES];
    uint16_t feat40[MWW_CHANNELS];
    bool hop_from_flush[MAX_SCAN_BEAMS];
    memset(hop_from_flush, 0, sizeof(hop_from_flush));

    for (int b = 0; b < B; b++) {
        double hop_e = 0.0;
        for (int i = 0; i < n_samples; i++) {
            double v = beam_hop[i * B + b];
            mono_in[i] = v;
            hop_e += v * v;
        }
        if (d->cfg.enable_flush_probe && n_samples > 0) {
            double hop_rms = sqrt(hop_e / (double)n_samples);
            if (d->rms_floor[b] <= 0.0) {
                d->rms_floor[b] = hop_rms > 1e-5 ? hop_rms : 1e-5;
            } else if (hop_rms < d->rms_floor[b]) {
                d->rms_floor[b] = 0.98 * d->rms_floor[b] + 0.02 * hop_rms;
            } else {
                d->rms_floor[b] = 0.996 * d->rms_floor[b] + 0.004 * hop_rms;
            }
            if (hop_rms > 1.85 * d->rms_floor[b] && hop_rms > 1e-5) {
                d->speech_hangover[b] = 12; /* 360 ms hangover in 30 ms steps */
            }
        }
        if (d->cfg.fixed_gain > 0.0) {
            double fg = d->cfg.fixed_gain;
            for (int i = 0; i < n_samples; i++) {
                double y = mono_in[i] * fg;
                double ay = fabs(y);
                if (ay > 0.92) {
                    double sgn = (y >= 0.0) ? 1.0 : -1.0;
                    y = sgn * (0.92 + 0.08 * tanh((ay - 0.92) / 0.08));
                }
                norm_f32[i] = (float)y;
            }
        } else {
            agc_process_block_scaled(&d->agcs[b], mono_in, norm_f32, n_samples, (double)d->cfg.chunk_samples);
        }

        int rem = d->pcm_rem_len[b];
        if (rem > 0) memcpy(pcm_work, d->pcm_rem[b], (size_t)rem * sizeof(int16_t));
        for (int i = 0; i < n_samples; i++) {
            /* Match Python: np.clip(norm * 32767.0, -32768.0, 32767.0).astype(np.int16) */
            double v = (double)norm_f32[i] * 32767.0;
            if (v > 32767.0) v = 32767.0;
            if (v < -32768.0) v = -32768.0;
            pcm_work[rem + i] = (int16_t)v;
        }
        int total_pcm = rem + n_samples;

        double max_p = d->chunk_max_p[b];
        bool max_from_flush = d->chunk_from_flush[b];
        double hop_max_p = 0.0;
        bool hop_ff = false;
        int off = 0;
        for (; off + MWW_FE_STEP_SAMPLES <= total_pcm; off += MWW_FE_STEP_SAMPLES) {
            if (mww_frontend_feed_160(&d->frontends[b], pcm_work + off, feat40)) {
                /* Lightweight speech-activity gate on PCAN features (supplements pre-AGC RMS gate) */
                if (d->cfg.enable_flush_probe) {
                    uint32_t fsum = 0;
                    for (int c = 0; c < MWW_CHANNELS; c++) fsum += feat40[c];
                    double fmean = (double)fsum * (1.0 / (double)MWW_CHANNELS);
                    if (d->feat_floor[b] <= 0.0) {
                        d->feat_floor[b] = fmean;
                    } else if (fmean < d->feat_floor[b]) {
                        d->feat_floor[b] = 0.985 * d->feat_floor[b] + 0.015 * fmean;
                    } else {
                        d->feat_floor[b] = 0.995 * d->feat_floor[b] + 0.005 * fmean;
                    }
                    if (fmean > d->feat_floor[b] + 75.0) {
                        d->speech_hangover[b] = 12; /* 360 ms hangover in 30 ms steps */
                    }
                }

                int fc = d->feat_count[b];
                memcpy(d->feat_buf[b] + fc * MWW_CHANNELS, feat40, MWW_CHANNELS * sizeof(uint16_t));
                fc++;
                if (fc >= stride) {
                    float p_raw = mww_instance_invoke_raw_u16(&d->instances[b], d->feat_buf[b]);
                    d->feat_count[b] = 0;

                    d->prob_ring[b][d->prob_head[b]] = (double)p_raw;
                    d->prob_head[b] = (d->prob_head[b] + 1) % sw;
                    if (d->prob_count[b] < sw) d->prob_count[b]++;

                    double p_mean = 0.0;
                    if (d->prob_count[b] >= sw) {
                        double sum = 0.0;
                        for (int k = 0; k < sw; k++) sum += d->prob_ring[b][k];
                        p_mean = sum / (double)sw;
                    }
                    d->last_p_mean[b] = p_mean;

                    /* Energy-gated, staggered silence-flush probe */
                    double p_flush_eff = 0.0;
                    if (d->cfg.enable_flush_probe) {
                        int64_t sidx = d->step_idx[b]++;
                        bool active = (d->speech_hangover[b] > 0);
                        if (active) d->speech_hangover[b]--;
                        bool hot_beam = (p_raw >= 0.02f) || (d->last_flush_p[b] >= 0.05);
                        if ((active || hot_beam) && p_mean < d->cfg.threshold && (hot_beam || ((sidx + b) % flush_cad == 0))) {
                            double pf = wakeword_run_flush_probe(d, b);
                            d->last_flush_p[b] = pf;
                            d->last_flush_age[b] = 0;
                        } else if (d->last_flush_age[b] < 100) {
                            d->last_flush_age[b]++;
                        }
                        if (d->last_flush_age[b] < flush_cad) {
                            double pf = d->last_flush_p[b];
                            p_flush_eff = (pf >= d->cfg.flush_threshold) ? pf : (pf * flush_scale);
                        }
                    }

                    double p_step = p_mean;
                    bool step_ff = false;
                    if (p_flush_eff > p_step && p_mean < d->cfg.threshold) {
                        p_step = p_flush_eff;
                        step_ff = (p_flush_eff >= d->cfg.flush_threshold);
                    }

                    if (p_step > max_p) {
                        max_p = p_step;
                        max_from_flush = step_ff;
                    }
                    if (p_step > hop_max_p) {
                        hop_max_p = p_step;
                        hop_ff = step_ff;
                    }
                } else {
                    d->feat_count[b] = fc;
                }
            }
        }
        d->chunk_max_p[b] = max_p;
        d->chunk_from_flush[b] = max_from_flush;
        if (d->cfg.instant_trigger) {
            /* Keep cached flush score visible across staggered hops for Guard 2 */
            if (d->cfg.enable_flush_probe && d->last_flush_age[b] < flush_cad) {
                double pf = d->last_flush_p[b];
                double pfe = (pf >= d->cfg.flush_threshold) ? pf : (pf * flush_scale);
                if (pfe > hop_max_p) {
                    hop_max_p = pfe;
                    hop_ff = (pf >= d->cfg.flush_threshold);
                }
            }
            scores_out[b] = hop_max_p;
            hop_from_flush[b] = hop_ff;
        }

        int new_rem = total_pcm - off;
        d->pcm_rem_len[b] = new_rem;
        if (new_rem > 0) memcpy(d->pcm_rem[b], pcm_work + off, (size_t)new_rem * sizeof(int16_t));
    }

    if (d->cfg.instant_trigger) {
        d->sample_cursor += n_samples;
        int best_b = 0;
        double best_s = scores_out[0];
        for (int b = 1; b < B; b++) {
            if (scores_out[b] > best_s) {
                best_s = scores_out[b];
                best_b = b;
            }
        }
        int64_t refr_samps = (int64_t)(d->cfg.refractory_s * (double)d->cfg.sample_rate);
        bool in_refractory = (d->sample_cursor - d->last_trigger_sample) < refr_samps;
        if (!in_refractory && best_s >= d->cfg.threshold) {
            trig_out->valid = true;
            trig_out->from_flush = hop_from_flush[best_b];
            trig_out->time_s = (double)d->sample_cursor / (double)d->cfg.sample_rate;
            trig_out->sample_idx = d->sample_cursor;
            trig_out->score = best_s;
            trig_out->beam_idx = best_b;
            trig_out->beam_azimuth_deg = d->beam_azimuths_deg[best_b];
            for (int b = 0; b < B; b++) trig_out->all_beam_scores[b] = scores_out[b];
            d->last_trigger_sample = d->sample_cursor;
            return 2;
        }
        return 0;
    }

    d->chunk_samples_acc += n_samples;
    if (d->chunk_samples_acc < d->cfg.chunk_samples) {
        return 0;
    }

    d->chunk_samples_acc -= d->cfg.chunk_samples;
    d->sample_cursor += d->cfg.chunk_samples;

    bool chunk_ff[MAX_SCAN_BEAMS];
    for (int b = 0; b < B; b++) {
        scores_out[b] = d->chunk_max_p[b];
        chunk_ff[b] = d->chunk_from_flush[b];
        d->chunk_max_p[b] = 0.0;
        d->chunk_from_flush[b] = false;
    }

    int best_b = 0;
    double best_s = scores_out[0];
    for (int b = 1; b < B; b++) {
        if (scores_out[b] > best_s) {
            best_s = scores_out[b];
            best_b = b;
        }
    }

    int64_t refr_samps = (int64_t)(d->cfg.refractory_s * (double)d->cfg.sample_rate);
    bool in_refractory = (d->sample_cursor - d->last_trigger_sample) < refr_samps;
    bool fired = false;

    if (d->pending_peak.valid) {
        if (best_s > d->pending_peak.score) {
            d->pending_peak.from_flush = chunk_ff[best_b];
            d->pending_peak.time_s = (double)d->sample_cursor / (double)d->cfg.sample_rate;
            d->pending_peak.sample_idx = d->sample_cursor;
            d->pending_peak.score = best_s;
            d->pending_peak.beam_idx = best_b;
            d->pending_peak.beam_azimuth_deg = d->beam_azimuths_deg[best_b];
            for (int b = 0; b < B; b++) d->pending_peak.all_beam_scores[b] = scores_out[b];
            d->pending_countdown = d->cfg.peak_confirm_chunks;
        } else {
            d->pending_countdown--;
        }
        if (d->pending_countdown <= 0) {
            *trig_out = d->pending_peak;
            d->last_trigger_sample = d->pending_peak.sample_idx;
            d->pending_peak.valid = false;
            fired = true;
        }
    } else if (!in_refractory && best_s >= d->cfg.threshold) {
        d->pending_peak.valid = true;
        d->pending_peak.from_flush = chunk_ff[best_b];
        d->pending_peak.time_s = (double)d->sample_cursor / (double)d->cfg.sample_rate;
        d->pending_peak.sample_idx = d->sample_cursor;
        d->pending_peak.score = best_s;
        d->pending_peak.beam_idx = best_b;
        d->pending_peak.beam_azimuth_deg = d->beam_azimuths_deg[best_b];
        for (int b = 0; b < B; b++) d->pending_peak.all_beam_scores[b] = scores_out[b];
        d->pending_countdown = d->cfg.peak_confirm_chunks;
    }

    return fired ? 2 : 1;
}

#endif /* ECHO_WAKEWORD_C */
