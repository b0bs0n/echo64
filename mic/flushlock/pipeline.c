/* pipeline.c - Unified strictly causal, array-agnostic voice isolation + wake-word pipeline.
 * Exact C11 translation of src/pipeline.py (converged microWakeWord champion configuration). */
#ifndef ECHO_PIPELINE_C
#define ECHO_PIPELINE_C

#include "common.h"
#include "aec.c"
#include "beamformer.c"
#include "filters.c"
#include "wakeword.c"

typedef struct {
    double hp_cutoff_hz;            /* 80.0 Hz input HPF */
    double out_hp_cutoff_hz;        /* 115.0 Hz output sub-bass HPF */
    bool enable_aec;
    bool enable_output_agc;
    bool enable_locked_wakeword;
    double locked_wake_threshold;   /* 0.78 for microWakeWord */
    double freeze_bg_after_wake_s;  /* 4.5 s */

    AECConfig aec;
    BeamformerConfig beamformer;
    WakeWordConfig wakeword;
    AGCConfig ww_agc;
    AGCConfig output_agc;
} PipelineConfig;

typedef struct {
    bool valid;
    bool from_flush;
    double time_s;
    int64_t sample_idx;
    double wake_score;
    int winning_beam_idx;           /* 0..B-1 for scan beam, -1 for locked beam */
    double beam_azimuth_deg;
    double est_azimuth_deg;
    double diffraction_scale;
    double doa_confidence;
    double all_beam_scores[MAX_SCAN_BEAMS];
} LockedTrigger;

typedef struct {
    ArrayGeometry geom;
    PipelineConfig cfg;
    int M;
    int sr;
    int aec_subblocks;              /* STFT_H / AEC_B = 2 */
    int hops_per_ww_chunk;          /* WW_CHUNK_SAMPLES / STFT_H = 5 */

    ButterworthHPF2 hp_mics;
    ButterworthHPF2 hp_ref;
    ButterworthHPF2 out_hp;

    MultiChannelKalmanAEC aec;
    SpatialFrontEnd spatial;
    MultiBeamWakeWordDetector wakeword;
    MultiBeamWakeWordDetector locked_wakeword;
    MultiBeamWakeWordDetector ref_wakeword;
    CausalAGC out_agc;

    double scan_acc[WW_CHUNK_SAMPLES * MAX_SCAN_BEAMS];
    double locked_acc[WW_CHUNK_SAMPLES];
    int acc_hops;
    int64_t sample_cursor;
    int64_t last_any_trigger_sample;
    int64_t bg_freeze_until_sample;
    double ref_peak_rms;
    double last_ww_peak_score;
    bool enable_wake_ctrl;
    double base_ww_th;
    double base_ww_flush_th;
    double base_lww_th;
    double base_lww_flush_th;
} VoiceIsolationPipeline;

static inline void pipeline_apply_wake_threshold(VoiceIsolationPipeline *p, float th) {
    if (th >= 0.01f && th <= 1.0f) {
        double d = (double)th;
        double fth = d + 0.045;
        if (fth > 0.999) fth = 0.999;
        p->wakeword.cfg.threshold = d;
        p->wakeword.cfg.flush_threshold = fth;
        if (p->cfg.enable_locked_wakeword) {
            p->locked_wakeword.cfg.threshold = d;
            p->locked_wakeword.cfg.flush_threshold = fth;
        }
    } else {
        p->wakeword.cfg.threshold = p->base_ww_th;
        p->wakeword.cfg.flush_threshold = p->base_ww_flush_th;
        if (p->cfg.enable_locked_wakeword) {
            p->locked_wakeword.cfg.threshold = p->base_lww_th;
            p->locked_wakeword.cfg.flush_threshold = p->base_lww_flush_th;
        }
    }
}

static PipelineConfig pipeline_default_config(void) {
    PipelineConfig c;
    c.hp_cutoff_hz = 80.0;
    c.out_hp_cutoff_hz = 115.0;
    c.enable_aec = true;
    c.enable_output_agc = true;
    c.enable_locked_wakeword = true;
    c.locked_wake_threshold = 0.82;
    c.freeze_bg_after_wake_s = 4.5;
    c.aec = aec_default_config();
    c.beamformer = beamformer_default_config();
    c.wakeword = wakeword_default_config();
    c.ww_agc = agc_slow_ww_config();
    c.output_agc = agc_default_output_config();
    return c;
}

static void pipeline_reset(VoiceIsolationPipeline *p) {
    hpf2_reset(&p->hp_mics);
    hpf2_reset(&p->hp_ref);
    hpf2_reset(&p->out_hp);
    aec_reset(&p->aec);
    spatial_reset(&p->spatial);
    wakeword_reset(&p->wakeword);
    if (p->cfg.enable_locked_wakeword) {
        wakeword_reset(&p->locked_wakeword);
    }
    wakeword_reset(&p->ref_wakeword);
    agc_reset(&p->out_agc);
    memset(p->scan_acc, 0, sizeof(p->scan_acc));
    memset(p->locked_acc, 0, sizeof(p->locked_acc));
    p->acc_hops = 0;
    p->sample_cursor = 0;
    p->last_any_trigger_sample = -(int64_t)10 * p->sr;
    p->bg_freeze_until_sample = -1;
    p->ref_peak_rms = 1e-8;
    p->last_ww_peak_score = 0.0;
}

/* Initialize pipeline in-place (zero malloc when MAX_MICS <= 4 and using static BSS storage!). */
static int pipeline_init_inplace(
    VoiceIsolationPipeline *p,
    const ArrayGeometry *geom,
    const MWWModel *model,
    PipelineConfig cfg
) {
    memset(p, 0, sizeof(*p));
    p->geom = *geom;
    p->cfg = cfg;
    p->M = geom->num_mics;
    p->sr = geom->sample_rate;
    p->aec_subblocks = STFT_H / AEC_B;
    p->hops_per_ww_chunk = cfg.wakeword.chunk_samples / STFT_H;

    hpf2_init(&p->hp_mics, cfg.hp_cutoff_hz, p->sr, p->M);
    hpf2_init(&p->hp_ref, cfg.hp_cutoff_hz, p->sr, 1);
    hpf2_init(&p->out_hp, cfg.out_hp_cutoff_hz, p->sr, 1);

    aec_init(&p->aec, p->M, cfg.aec);
    spatial_init(&p->spatial, geom, cfg.beamformer);

    if (wakeword_init(&p->wakeword, cfg.beamformer.num_scan_beams,
                      p->spatial.scan_azimuths_deg, model, cfg.wakeword, cfg.ww_agc) != 0) {
        spatial_free(&p->spatial);
        return -1;
    }

    if (cfg.enable_locked_wakeword) {
        WakeWordConfig lcfg = cfg.wakeword;
        lcfg.threshold = cfg.locked_wake_threshold;
        double delta = cfg.wakeword.flush_threshold - cfg.wakeword.threshold;
        if (delta < 0.0) delta = 0.0;
        lcfg.flush_threshold = cfg.locked_wake_threshold + delta;
        double zero_az = 0.0;
        if (wakeword_init(&p->locked_wakeword, 1, &zero_az, model, lcfg, cfg.ww_agc) != 0) {
            wakeword_free(&p->wakeword);
            spatial_free(&p->spatial);
            return -1;
        }
    }

    {
        WakeWordConfig rcfg = cfg.wakeword;
        rcfg.threshold = 0.70;
        rcfg.flush_threshold = 0.76;
        rcfg.refractory_s = 0.30;
        double zero_az = 0.0;
        if (wakeword_init(&p->ref_wakeword, 1, &zero_az, model, rcfg, cfg.ww_agc) != 0) {
            if (cfg.enable_locked_wakeword) wakeword_free(&p->locked_wakeword);
            wakeword_free(&p->wakeword);
            spatial_free(&p->spatial);
            return -1;
        }
    }

    p->enable_wake_ctrl = true;
    p->base_ww_th = p->wakeword.cfg.threshold;
    p->base_ww_flush_th = p->wakeword.cfg.flush_threshold;
    if (cfg.enable_locked_wakeword) {
        p->base_lww_th = p->locked_wakeword.cfg.threshold;
        p->base_lww_flush_th = p->locked_wakeword.cfg.flush_threshold;
    }

    agc_init(&p->out_agc, cfg.output_agc);
    pipeline_reset(p);
    return 0;
}

static void pipeline_deinit(VoiceIsolationPipeline *p) {
    if (!p) return;
    spatial_free(&p->spatial);
    wakeword_free(&p->wakeword);
    if (p->cfg.enable_locked_wakeword) wakeword_free(&p->locked_wakeword);
    wakeword_free(&p->ref_wakeword);
}

#ifndef ASP_DAEMON_ONLY
/* Heap-allocate and initialize the complete pipeline. */
static VoiceIsolationPipeline *pipeline_create(
    const ArrayGeometry *geom,
    const MWWModel *model,
    PipelineConfig cfg
) {
    VoiceIsolationPipeline *p = (VoiceIsolationPipeline *)calloc(1, sizeof(VoiceIsolationPipeline));
    if (!p) return NULL;
    if (pipeline_init_inplace(p, geom, model, cfg) != 0) {
        free(p);
        return NULL;
    }
    return p;
}

static void pipeline_destroy(VoiceIsolationPipeline *p) {
    if (!p) return;
    pipeline_deinit(p);
    free(p);
}
#endif

/* Shared 3-layer false-lock guard + playback-safe lock preservation for sync and async paths. */
static bool pipeline_eval_scan_guards(
    const SpatialFrontEnd *s,
    const PipelineConfig *cfg,
    const WakeWordTrigger *ww_trig,
    const DOAEstimate *doa,
    bool prev_is_locked,
    const DOAEstimate *prev_doa,
    double ref_peak_rms,
    double live_ww_threshold,
    bool ref_wake_veto,
    bool *commit_lock_out,
    const DOAEstimate **doa_to_report
) {
    int M = s->M;
    int B = cfg->beamformer.num_scan_beams;

    /* Guard 1: Device Self-Reply / Reference Wake Veto / Echo-Space Cosine Guard */
    double ref_peak_db = 20.0 * log10(ref_peak_rms + 1e-12);
    bool is_self_echo = ref_wake_veto;
    if (!is_self_echo && (ref_peak_db > -3.0 || (ref_peak_db > -18.0 && s->echo_resid_updates <= 10))) {
        is_self_echo = true;
    } else if (!is_self_echo && ref_peak_db > -28.0 && s->echo_resid_updates > 10) {
        double cos_sum = 0.0;
        int cos_cnt = 0;
        for (int f = 0; f < STFT_F; f++) {
            if (s->freqs[f] < 500.0 || s->freqs[f] > 3500.0) continue;
            if ((cos_cnt & 3) == 0) {
                double evals[MAX_MICS];
                c64 evecs[MAX_MICS * MAX_MICS];
                eigh_herm(M, s->R_echo_1[f], M, evals, evecs, M);
                c64 dot = c64_make(0.0, 0.0);
                double an2 = 0.0;
                for (int m = 0; m < M; m++) {
                    c64 u_ec = evecs[m * M + (M - 1)];
                    c64 a_t = doa->rtf[f][m];
                    dot = c64_add(dot, c64_mul_conj_a(u_ec, a_t));
                    an2 += c64_abs2(a_t);
                }
                cos_sum += c64_abs(dot) / (sqrt(an2) + 1e-12);
            }
            cos_cnt++;
        }
        int n_eval = (cos_cnt + 3) / 4;
        double cos_lim = (ref_peak_db > -18.0) ? 0.85 : 0.88;
        if (n_eval > 0 && (cos_sum / (double)n_eval) > cos_lim) {
            is_self_echo = true;
        }
    }

    /* Guard 2: Rear-Lobe Consistency Gate */
    int on_axis_beam = 0;
    double best_ang = 1e9;
    for (int b = 0; b < B; b++) {
        double ad = fabs(angular_distance_deg(doa->azimuth_deg, s->scan_azimuths_deg[b]));
        if (ad < best_ang) { best_ang = ad; on_axis_beam = b; }
    }
    double on_axis_score = ww_trig->all_beam_scores[on_axis_beam];
    double beam_err = fabs(angular_distance_deg(doa->azimuth_deg, ww_trig->beam_azimuth_deg));
    bool matches_locked_talker = (
        prev_is_locked
        && doa->confidence >= 0.30
        && fabs(angular_distance_deg(doa->azimuth_deg, prev_doa->azimuth_deg)) <= 25.0
    );
    double eff_th = (live_ww_threshold > 0.05) ? live_ww_threshold : cfg->wakeword.threshold;
    bool is_rear_lobe_fa = (
        doa->confidence > 0.14
        && beam_err > 95.0
        && on_axis_score < (0.48 * eff_th)
        && on_axis_score < (0.35 * ww_trig->score)
    );

    /* Guard 3: DOA Confidence, Contradiction & Background-Speaker Hijack Gate */
    bool echo_now_active = (s->echo_resid_updates > 10 && ref_peak_db > -38.0);
    const double weak_score_lim = 0.96;
    bool is_low_conf_lock = doa->confidence < 0.16;
    bool bad_doa_update = false;
    if (prev_is_locked) {
        double prev_conf = prev_doa->confidence;
        double ang_jump = fabs(angular_distance_deg(doa->azimuth_deg, prev_doa->azimuth_deg));
        bad_doa_update = echo_now_active && (beam_err > 95.0) && (prev_conf > 0.35);
        if (doa->confidence < 0.18 && prev_conf > 0.25) {
            is_low_conf_lock = true;
        } else if (ang_jump > 60.0 && doa->confidence < 0.26) {
            is_low_conf_lock = true;
        } else if (ang_jump > 45.0 && doa->confidence < 0.20) {
            is_low_conf_lock = true;
        } else if (ang_jump > 35.0 && doa->confidence < 0.24 && ww_trig->score < weak_score_lim) {
            is_low_conf_lock = true;
        }
    }

    if (!is_self_echo && !is_rear_lobe_fa && !is_low_conf_lock && !bad_doa_update) {
        *commit_lock_out = true;
        *doa_to_report = doa;
        return true;
    }

    /* Lock-preserving rescue for already-locked talker:
     * (a) Interferer-nulling scan beam fired while high-confidence Capon DOA matches prev_doa.
     * (b) Internal music/playback perturbed Capon DOA while an echo-safe scan beam confirms wake. */
    if (!is_self_echo && prev_is_locked) {
        bool preserve_on_locked_doa = (
            is_rear_lobe_fa && !is_low_conf_lock && !bad_doa_update
            && matches_locked_talker
        );
        int wb = ww_trig->beam_idx;
        double best_adj = 0.0;
        if (wb >= 0 && wb < B && B > 1) {
            double al = ww_trig->all_beam_scores[(wb + B - 1) % B];
            double ar = ww_trig->all_beam_scores[(wb + 1) % B];
            best_adj = (al > ar) ? al : ar;
        }
        bool near_prev = fabs(angular_distance_deg(ww_trig->beam_azimuth_deg, prev_doa->azimuth_deg)) <= 55.0;
        bool preserve_during_echo = (
            echo_now_active
            && ((near_prev && ww_trig->score >= 0.86 && best_adj >= 0.50)
                || (near_prev && ww_trig->score >= 0.94)
                || (ww_trig->score >= 0.92 && best_adj >= 0.50))
        );
        if (preserve_on_locked_doa || preserve_during_echo) {
            *commit_lock_out = false;
            *doa_to_report = prev_doa;
            return true;
        }
    }

    return false;
}

#ifndef ASP_DAEMON_ONLY
/* Process one strictly causal 256-sample hop.
 * mics_hop: [STFT_H * M] interleaved doubles
 * ref_hop:  [STFT_H] doubles (may be NULL -> treated as silence)
 * iso_agc_out: [STFT_H] float32 AGC-leveled mono speech
 * iso_raw_out: [STFT_H] float32 pre-AGC distortionless mono speech (may be NULL)
 * trig_out: optional LockedTrigger filled if a wake word triggered on this hop.
 * Returns true if a wake word triggered on this hop. */
static bool pipeline_process_hop(
    VoiceIsolationPipeline *p,
    const double *mics_hop,
    const double *ref_hop,
    float *iso_agc_out,
    float *iso_raw_out,
    LockedTrigger *trig_out
) {
    int M = p->M;
    int B = p->cfg.beamformer.num_scan_beams;

    double ref_in[STFT_H];
    if (ref_hop) {
        memcpy(ref_in, ref_hop, STFT_H * sizeof(double));
    } else {
        memset(ref_in, 0, sizeof(ref_in));
    }

    /* Stage 0: Phase-matched causal 80 Hz Butterworth HPF */
    double mics_hp[STFT_H * MAX_MICS];
    double ref_hp[STFT_H];
    hpf2_process_interleaved(&p->hp_mics, mics_hop, mics_hp, STFT_H);
    hpf2_process_interleaved(&p->hp_ref, ref_in, ref_hp, STFT_H);

    /* Track causal ~0.35 s peak reference envelope for device self-reply guard */
    double ref_sum2 = 0.0;
    for (int i = 0; i < STFT_H; i++) ref_sum2 += ref_hp[i] * ref_hp[i];
    double ref_blk_rms = sqrt(ref_sum2 / (double)STFT_H + 1e-18);
    double rel_dec = pow(0.977, (double)STFT_H / 128.0);
    if (ref_blk_rms > p->ref_peak_rms) {
        p->ref_peak_rms = 0.5 * p->ref_peak_rms + 0.5 * ref_blk_rms;
    } else {
        p->ref_peak_rms = rel_dec * p->ref_peak_rms + (1.0 - rel_dec) * ref_blk_rms;
    }

    /* Stage 1: Multi-channel Kalman + NL AEC (2 x 128-sample sub-blocks) */
    double mics_aec[STFT_H * MAX_MICS];
    double echo_hat[STFT_H * MAX_MICS];
    if (p->cfg.enable_aec) {
        for (int s = 0; s < p->aec_subblocks; s++) {
            int off_s = s * AEC_B;
            aec_process_block(
                &p->aec,
                mics_hp + off_s * M,
                ref_hp + off_s,
                mics_aec + off_s * M,
                echo_hat + off_s * M
            );
        }
    } else {
        memcpy(mics_aec, mics_hp, (size_t)(STFT_H * M) * sizeof(double));
        memset(echo_hat, 0, (size_t)(STFT_H * M) * sizeof(double));
    }

    /* Stage 2 & 4-5: Dual-Ring Spatial Scanner + RLS-WPE + Locked WPD + Gentle Locked RES */
    bool freeze_bg = p->sample_cursor < p->bg_freeze_until_sample;
    double scan_hop[STFT_H * MAX_SCAN_BEAMS];
    double target_raw[STFT_H];
    spatial_process_hop(&p->spatial, mics_aec, echo_hat, freeze_bg, scan_hop, target_raw);

    /* Feed scan beams & locked beam per 256-sample hop (bit-identical to 80 ms chunking,
     * eliminates 80 ms CPU sawtooth spike!) */
    p->sample_cursor += STFT_H;

    bool trig_fired = false;
    LockedTrigger ltrig;
    memset(&ltrig, 0, sizeof(ltrig));

    double scores[MAX_SCAN_BEAMS];
    memset(scores, 0, sizeof(scores));
    WakeWordTrigger ww_trig;
    memset(&ww_trig, 0, sizeof(ww_trig));
    int ww_rc = 0;

    int lww_rc = 0;
    double lscore = 0.0;
    WakeWordTrigger l_ww_trig;
    memset(&l_ww_trig, 0, sizeof(l_ww_trig));
    if (p->enable_wake_ctrl) {
        ww_rc = wakeword_feed_hop(&p->wakeword, scan_hop, STFT_H, scores, &ww_trig);
        if (p->cfg.enable_locked_wakeword) {
            lww_rc = wakeword_feed_hop(&p->locked_wakeword, target_raw, STFT_H, &lscore, &l_ww_trig);
        }
        double peak_s = lscore;
        for (int b = 0; b < B; b++) {
            if (scores[b] > peak_s) peak_s = scores[b];
        }
        p->last_ww_peak_score = peak_s;
    } else {
        p->last_ww_peak_score = 0.0;
    }

    if (ww_rc >= 1 || lww_rc == 2) {
        bool has_ww = (ww_rc == 2);
        bool has_lww = (lww_rc == 2);

        int64_t refr_samps = (int64_t)(p->cfg.wakeword.refractory_s * (double)p->sr);

        if (has_ww) {
            /* Exact moving-average group delay for microWakeWord: (W - 1) / 2 * 30 ms.
             * Flush-probe triggers fire immediately at the end of the wake word (no trailing lag). */
            int sw = p->cfg.wakeword.mww_sliding_window_size;
            double mww_gd_s = ww_trig.from_flush ? 0.0 : (0.015 * (double)(sw > 1 ? (sw - 1) : 0));
            int extra_delay_frames = (int)llround(mww_gd_s * (double)p->sr / (double)STFT_H);
            int confirm_frames = p->cfg.wakeword.instant_trigger
                ? 0
                : (p->cfg.wakeword.peak_confirm_chunks * p->hops_per_ww_chunk);
            int pause_frames = confirm_frames + extra_delay_frames;

            DOAEstimate doa = spatial_lock_from_wakeword(&p->spatial, ww_trig.beam_idx, pause_frames, false);
            bool commit_lock = false;
            const DOAEstimate *doa_rep = &doa;
            bool guard_ok = pipeline_eval_scan_guards(
                &p->spatial, &p->cfg, &ww_trig, &doa,
                p->spatial.is_locked, &p->spatial.last_doa, p->ref_peak_rms,
                p->wakeword.cfg.threshold, false,
                &commit_lock, &doa_rep
            );

            if (!guard_ok) {
                /* Reject false alarm WITHOUT overwriting existing lock */
                p->wakeword.last_trigger_sample = -(int64_t)10 * p->sr;
            } else if ((p->sample_cursor - p->last_any_trigger_sample) >= refr_samps) {
                if (commit_lock) {
                    spatial_commit_lock(&p->spatial, &doa);
                }
                p->last_any_trigger_sample = p->sample_cursor;
                p->bg_freeze_until_sample = p->sample_cursor + (int64_t)(p->cfg.freeze_bg_after_wake_s * (double)p->sr);

                ltrig.valid = true;
                ltrig.from_flush = ww_trig.from_flush;
                ltrig.time_s = ww_trig.time_s;
                ltrig.sample_idx = ww_trig.sample_idx;
                ltrig.wake_score = ww_trig.score;
                ltrig.winning_beam_idx = ww_trig.beam_idx;
                ltrig.beam_azimuth_deg = ww_trig.beam_azimuth_deg;
                ltrig.est_azimuth_deg = doa_rep->azimuth_deg;
                ltrig.diffraction_scale = doa_rep->diffraction_scale;
                ltrig.doa_confidence = doa_rep->confidence;
                for (int b = 0; b < B; b++) ltrig.all_beam_scores[b] = ww_trig.all_beam_scores[b];
                trig_fired = true;
            }
        }

        /* Fallback: Dedicated Locked-Target Beam Wake-Word Trigger */
        if (!trig_fired
            && has_lww
            && p->spatial.is_locked
            && (p->sample_cursor - p->last_any_trigger_sample) >= refr_samps) {
            double ref_peak_db = 20.0 * log10(p->ref_peak_rms + 1e-12);
            if (ref_peak_db <= -10.5
                && (ref_peak_db <= -28.0
                    || (ref_peak_db <= -18.0 && l_ww_trig.score >= 0.88)
                    || l_ww_trig.score >= 0.91)) {
                const DOAEstimate *prev = &p->spatial.last_doa;
                p->last_any_trigger_sample = p->sample_cursor;
                p->bg_freeze_until_sample = p->sample_cursor + (int64_t)(p->cfg.freeze_bg_after_wake_s * (double)p->sr);

                ltrig.valid = true;
                ltrig.from_flush = l_ww_trig.from_flush;
                ltrig.time_s = l_ww_trig.time_s;
                ltrig.sample_idx = l_ww_trig.sample_idx;
                ltrig.wake_score = l_ww_trig.score;
                ltrig.winning_beam_idx = -1;
                ltrig.beam_azimuth_deg = prev->azimuth_deg;
                ltrig.est_azimuth_deg = prev->azimuth_deg;
                ltrig.diffraction_scale = prev->diffraction_scale;
                ltrig.doa_confidence = prev->confidence;
                for (int b = 0; b < B; b++) ltrig.all_beam_scores[b] = scores[b];
                trig_fired = true;
            }
        }
        if (!trig_fired && has_lww) {
            p->locked_wakeword.last_trigger_sample = -(int64_t)10 * p->sr;
        }
    }

    /* Stage 6: Causal output 115 Hz sub-bass HPF + AGC */
    double target_clean[STFT_H];
    hpf2_process_interleaved(&p->out_hp, target_raw, target_clean, STFT_H);
    if (p->cfg.enable_output_agc) {
        agc_process_block(&p->out_agc, target_clean, iso_agc_out, STFT_H);
    } else {
        for (int i = 0; i < STFT_H; i++) iso_agc_out[i] = (float)target_clean[i];
    }
    if (iso_raw_out) {
        for (int i = 0; i < STFT_H; i++) iso_raw_out[i] = (float)target_raw[i];
    }
    if (trig_fired && trig_out) {
        *trig_out = ltrig;
    }
    return trig_fired;
}
#endif

#endif /* ECHO_PIPELINE_C */
