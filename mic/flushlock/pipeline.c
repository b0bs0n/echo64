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

/* Wake event reported to the caller (only the fields the daemon reads). */
typedef struct {
    bool from_flush;
    double wake_score;
    int winning_beam_idx;           /* 0..B-1 for scan beam, -1 for locked beam */
    double est_azimuth_deg;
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

    int64_t sample_cursor;
    int64_t bg_freeze_until_sample;
    double ref_peak_rms;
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
    c.locked_wake_threshold = 0.90;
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
    p->sample_cursor = 0;
    p->bg_freeze_until_sample = -1;
    p->ref_peak_rms = 1e-8;
}

/* Clear filter and STFT stream state after a capture gap, keeping covariances and the lock. */
static void pipeline_reset_transient(VoiceIsolationPipeline *p) {
    hpf2_reset(&p->hp_mics);
    hpf2_reset(&p->hp_ref);
    hpf2_reset(&p->out_hp);
    spatial_reset_stream_io(&p->spatial);
}

/* Per-block runtime controls from the daemon (applied on the RT thread before the hops). */
static void pipeline_set_controls(VoiceIsolationPipeline *p, bool aec_adapt, bool output_agc) {
    p->aec.freeze_adapt = !aec_adapt;
    p->cfg.enable_output_agc = output_agc;
}

/* Initialize pipeline in place (no heap allocations; the daemon uses static BSS storage). */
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
    const DOAEstimate **doa_to_report,
    bool *veto_lww_out
) {
    int M = s->M;
    int B = cfg->beamformer.num_scan_beams;
    if (veto_lww_out) *veto_lww_out = false;

    /* Guard 1: Device Self-Reply / Reference Wake Veto / Echo-Space Cosine Guard */
    double ref_peak_db = 20.0 * log10(ref_peak_rms + 1e-12);
    bool is_self_echo = ref_wake_veto;
    if (!is_self_echo && (ref_peak_db > -3.0 || (ref_peak_db > -18.0 && s->echo_resid_updates <= 10))) {
        is_self_echo = true;
    } else if (!is_self_echo && ref_peak_db > -42.0 && s->echo_resid_updates > 10) {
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
        double cos_lim = (ref_peak_db > -18.0) ? 0.85 : ((ref_peak_db > -28.0) ? 0.88 : 0.90);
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

    if (veto_lww_out && (is_self_echo || is_rear_lobe_fa)) {
        *veto_lww_out = true;
    }
    return false;
}

#endif /* ECHO_PIPELINE_C */
