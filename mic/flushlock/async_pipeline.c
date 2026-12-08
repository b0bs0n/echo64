/* async_pipeline.c - 3-Thread Strictly Causal Async Pipeline Engine for ASP1/ASP2 Daemon Mode.
 *
 * Partition across 3 Cortex-A55 cores (zero malloc, static BSS, zero RT stalls):
 *   Thread 0 (RT Audio):  HPF + AEC + STFT + WPE + Locked/Omni BF + Out HPF/AGC -> echod
 *   Thread 1 (BG Scan):   Delayed R_bg + scan_weights + 8 scan beams + 8 iFFTs + DOA/Lock
 *   Thread 2 (WakeWord):  8 scan beams + 1 locked beam microWakeWord (paced per 16 ms hop)
 *
 * Each thread owns strictly disjoint mutable DSP state. Communication uses bounded
 * non-blocking-push static ring buffers and lightweight mutex mailboxes. */
#ifndef ECHO_ASYNC_PIPELINE_C
#define ECHO_ASYNC_PIPELINE_C

#include "pipeline.c"
#include <pthread.h>
#include <stdatomic.h>

/* FL_LOCKSTEP: test-only single-threaded mode. No worker threads are spawned; each
 * async_pipeline_process_hop drains the BG and WW queues inline for bit-exact replay. */
#if defined(FL_LOCKSTEP) && defined(ECHO_MIC_USE_ALSA)
#error "FL_LOCKSTEP is test-only and forbidden in ALSA release builds"
#endif

#define ASYNC_RING_N 8

typedef struct {
    c64 Y[STFT_F][MAX_MICS];
    c64 Y_wpe[STFT_F][MAX_MICS];
    float echo_pwr[STFT_F];
    float target_raw[STFT_H];
    float ref_hp[STFT_H];
    bool freeze_bg;
    bool quiet_idle;
    bool is_locked;
    bool force_lock;
    int on_axis_hangover;
    int boot_req;
    int64_t sample_cursor;
    double ref_peak_rms;
} AsyncHopPacket;

typedef struct {
    float scan_hop[STFT_H * MAX_SCAN_BEAMS];
    float target_raw[STFT_H];
    float ref_hp[STFT_H];
    int64_t sample_cursor;
    double ref_peak_rms;
    int64_t bg_frame_count;
    bool quiet_idle;
    bool is_locked;
} AsyncWWPacket;

typedef struct {
    bool valid;
    bool has_ww;
    bool has_lww;
    WakeWordTrigger ww_trig;
    WakeWordTrigger l_ww_trig;
    double scores[MAX_SCAN_BEAMS];
    int64_t sample_cursor;
    double ref_peak_rms;
    int64_t bg_frame_count;
    int ww_sw;
    int ww_stride;
    double ww_th;
    int64_t last_ref_wake_sample;
} AsyncWWTrigMsg;

typedef struct {
    VoiceIsolationPipeline *pipe;
    bool running;
    pthread_t th_bg;
    pthread_t th_ww;

    /* Ring 0 -> 1 (RT -> BG Scan) */
    pthread_mutex_t q01_mu;
    pthread_cond_t q01_cond;
    AsyncHopPacket q01[ASYNC_RING_N];
    int q01_head, q01_tail, q01_count;
    bool q01_closed;
    uint32_t q01_drops;

    /* Ring 1 -> 2 (BG Scan -> WakeWord) */
    pthread_mutex_t q12_mu;
    pthread_cond_t q12_cond;
    AsyncWWPacket q12[ASYNC_RING_N];
    int q12_head, q12_tail, q12_count;
    bool q12_closed;
    uint32_t q12_drops;

    /* Mailbox 2 -> 1 (WakeWord trigger -> BG Scan) & 1 -> 2 (FA refractory reset) & 0 -> 2 (model swap) */
    pthread_mutex_t m21_mu;
    AsyncWWTrigMsg m21_trig;
    bool reset_ww_refractory;
    bool reset_lww_refractory;
    MWWModel *pending_model;
    int pending_model_sw;
    MWWModel *dyn_model; /* owned exclusively by Thread 2 (freed on next swap or stop) */

    /* Mailbox 1 -> 0 (BG snapshots + precomputed LockCommit + Trigger event) */
    pthread_mutex_t m10_mu;
    c64 w_omni_snap[STFT_F][MAX_MICS];
    uint32_t w_omni_gen;
    int64_t bg_updates_snap;
    int64_t echo_resid_updates_snap;
    double tr_bg_sb_snap;
    int64_t bg_freeze_until_sample;
    bool has_pending_lock;
    bool pending_lock_keep_pf;
    bool has_pending_unlock;
    SpatialLockPayload pending_lock;
    bool has_pending_boot_blend;
    c64 boot_bg_wpd[STFT_F * MAX_WPD_DIM * MAX_WPD_DIM];
    c64 boot_bg_1[STFT_F][MAX_MICS * MAX_MICS];
    bool has_pending_trig;
    LockedTrigger pending_trig;
    double passive_doa_deg_snap;
    bool passive_doa_valid_snap;

    /* Lock-free live peak microWakeWord score (float32 bits) & ASP v2 CTRL atomics */
    _Atomic uint32_t latest_ww_score_bits;
    _Atomic bool ctrl_enable_wake;
    _Atomic bool ctrl_model_error;
    _Atomic uint32_t ctrl_wake_th_bits;

    /* Thread 0 local cached snapshots & drop log counters */
    c64 rt_w_omni[STFT_F][MAX_MICS];
    uint32_t rt_w_omni_gen;
    double rt_passive_doa_deg;
    bool rt_passive_doa_valid;
    uint32_t last_logged_q01_drops;
    uint32_t last_logged_q12_drops;
    uint32_t drop_log_hops;
    double idle_floor_rms;
    int active_hangover_hops;
    int rt_warmup_hops;

    /* Thread 1 local lock-guard tracking & static scratch (keeps musl pthread stack tiny) */
    bool bg_is_locked;
    DOAEstimate bg_last_doa;
    int64_t bg_last_any_trigger_sample;
    int64_t bg_last_lock_activity_sample;
    int64_t bg_reject_window_sample;
    int bg_reject_count;
    AsyncHopPacket bg_pkt_scratch;
    AsyncWWPacket ww_pkt_scratch;
    SpatialLockPayload bg_lock_scratch;

    /* Thread 2 local stream state (persists across hops) */
    bool ww_was_quiet;
    bool lww_was_active;
    bool rww_was_active;
    int ww_handoff_hops;
    int playback_nm_streak;
    int64_t ww_last_ref_wake_sample;
    int64_t ww_last_ref_near_sample;
} AsyncPipelineContext;

static inline float async_pipeline_latest_ww_score(const AsyncPipelineContext *ctx) {
    uint32_t bits = atomic_load_explicit(&ctx->latest_ww_score_bits, memory_order_relaxed);
    float s = 0.0f;
    memcpy(&s, &bits, sizeof(s));
    return s;
}

static inline void async_pipeline_set_ctrl(AsyncPipelineContext *ctx, bool enable_wake, float wake_th) {
    atomic_store_explicit(&ctx->ctrl_enable_wake, enable_wake, memory_order_relaxed);
    uint32_t bits = 0;
    memcpy(&bits, &wake_th, sizeof(bits));
    atomic_store_explicit(&ctx->ctrl_wake_th_bits, bits, memory_order_relaxed);
    if (!enable_wake) {
        atomic_store_explicit(&ctx->latest_ww_score_bits, 0u, memory_order_relaxed);
    }
}

static void async_pipeline_swap_model(AsyncPipelineContext *ctx, MWWModel *new_model, int sliding_window) {
    pthread_mutex_lock(&ctx->m21_mu);
    if (ctx->pending_model) {
        mww_model_free(ctx->pending_model);
        free(ctx->pending_model);
    }
    ctx->pending_model = new_model;
    ctx->pending_model_sw = sliding_window;
    ctx->m21_trig.valid = false;
    ctx->reset_ww_refractory = false;
    ctx->reset_lww_refractory = false;
    atomic_store_explicit(&ctx->ctrl_model_error, false, memory_order_release);
    pthread_mutex_unlock(&ctx->m21_mu);

    pthread_mutex_lock(&ctx->m10_mu);
    ctx->has_pending_trig = false;
    pthread_mutex_unlock(&ctx->m10_mu);

    atomic_store_explicit(&ctx->latest_ww_score_bits, 0u, memory_order_relaxed);
}

static void async_pipeline_clear_triggers(AsyncPipelineContext *ctx) {
    pthread_mutex_lock(&ctx->m21_mu);
    ctx->m21_trig.valid = false;
    pthread_mutex_unlock(&ctx->m21_mu);
    pthread_mutex_lock(&ctx->m10_mu);
    ctx->has_pending_trig = false;
    pthread_mutex_unlock(&ctx->m10_mu);
    atomic_store_explicit(&ctx->latest_ww_score_bits, 0u, memory_order_relaxed);
}

static void async_pipeline_set_model_error(AsyncPipelineContext *ctx, bool err) {
    atomic_store_explicit(&ctx->ctrl_model_error, err, memory_order_relaxed);
    if (err) {
        async_pipeline_clear_triggers(ctx);
    }
}

/* Thread 2 per-packet body: microWakeWord on scan/locked/ref beams, trigger post to Thread 1. */
static void async_ww_handle(AsyncPipelineContext *ctx, const AsyncWWPacket *pkt) {
    VoiceIsolationPipeline *p = ctx->pipe;
    int B = p->cfg.beamformer.num_scan_beams;

    double scan_hop_d[STFT_H * MAX_SCAN_BEAMS];
    double target_raw_d[STFT_H];
    double ref_hp_d[STFT_H];

    if (!atomic_load_explicit(&ctx->ctrl_enable_wake, memory_order_relaxed) ||
        atomic_load_explicit(&ctx->ctrl_model_error, memory_order_relaxed)) {
        atomic_store_explicit(&ctx->latest_ww_score_bits, 0u, memory_order_relaxed);
        return;
    }

    /* Apply any pending hot-swapped MWWModel & FA refractory resets */
    MWWModel *swap_m = NULL;
    int swap_sw = 0;
    pthread_mutex_lock(&ctx->m21_mu);
    if (ctx->pending_model) {
        swap_m = ctx->pending_model;
        swap_sw = ctx->pending_model_sw;
        ctx->pending_model = NULL;
        ctx->pending_model_sw = 0;
    }
    if (ctx->reset_ww_refractory) {
        p->wakeword.last_trigger_sample = -(int64_t)10 * p->sr;
        ctx->reset_ww_refractory = false;
    }
    if (ctx->reset_lww_refractory) {
        p->locked_wakeword.last_trigger_sample = -(int64_t)10 * p->sr;
        ctx->reset_lww_refractory = false;
    }
    pthread_mutex_unlock(&ctx->m21_mu);

    if (swap_m) {
        int ok_swap = (wakeword_swap_model(&p->wakeword, swap_m, swap_sw) == 0);
        if (ok_swap && p->cfg.enable_locked_wakeword) {
            ok_swap = (wakeword_swap_model(&p->locked_wakeword, swap_m, swap_sw) == 0);
        }
        if (ok_swap) {
            ok_swap = (wakeword_swap_model(&p->ref_wakeword, swap_m, swap_sw) == 0);
        }
        if (!ok_swap) {
            /* Roll back detectors so none point at freed swap_m. */
            if (ctx->dyn_model) {
                (void)wakeword_swap_model(&p->wakeword, ctx->dyn_model, 0);
                if (p->cfg.enable_locked_wakeword)
                    (void)wakeword_swap_model(&p->locked_wakeword, ctx->dyn_model, 0);
                (void)wakeword_swap_model(&p->ref_wakeword, ctx->dyn_model, 0);
            } else {
                p->wakeword.model = NULL;
                p->locked_wakeword.model = NULL;
                p->ref_wakeword.model = NULL;
            }
        }
        if (ok_swap) {
            if (ctx->dyn_model) {
                mww_model_free(ctx->dyn_model);
                free(ctx->dyn_model);
            }
            ctx->dyn_model = swap_m;
        } else {
            mww_model_free(swap_m);
            free(swap_m);
            /* Only latch ctrl_model_error if no newer model is already queued. */
            pthread_mutex_lock(&ctx->m21_mu);
            if (!ctx->pending_model) {
                atomic_store_explicit(&ctx->ctrl_model_error, true, memory_order_release);
            }
            pthread_mutex_unlock(&ctx->m21_mu);
            atomic_store_explicit(&ctx->latest_ww_score_bits, 0u, memory_order_relaxed);
            return;
        }
    }
    if (!p->wakeword.model || !p->wakeword.model->valid) {
        atomic_store_explicit(&ctx->latest_ww_score_bits, 0u, memory_order_relaxed);
        return;
    }
    {
        uint32_t th_bits = atomic_load_explicit(&ctx->ctrl_wake_th_bits, memory_order_relaxed);
        float live_th = 0.0f;
        memcpy(&live_th, &th_bits, sizeof(live_th));
        pipeline_apply_wake_threshold(p, live_th);
    }

    for (int i = 0; i < STFT_H; i++) target_raw_d[i] = (double)pkt->target_raw[i];

    double scores[MAX_SCAN_BEAMS];
    memset(scores, 0, sizeof(scores));
    WakeWordTrigger ww_trig;
    memset(&ww_trig, 0, sizeof(ww_trig));
    int ww_rc = 0;

    int lww_rc = 0;
    double lscore = 0.0;
    WakeWordTrigger l_ww_trig;
    memset(&l_ww_trig, 0, sizeof(l_ww_trig));

    bool run_lww = false;
    int64_t hop_start_cursor = pkt->sample_cursor - STFT_H;
    if (hop_start_cursor < 0) hop_start_cursor = 0;

    if (pkt->quiet_idle) {
        if (!ctx->ww_was_quiet) {
            /* Wipe scan CNN/frontend/flush/AGC state completely so resumed scan beams
             * never splice pre-idle audio or leak cached flush scores. */
            wakeword_reset_stream(&p->wakeword, pkt->sample_cursor);
            ctx->ww_was_quiet = true;
            ctx->ww_handoff_hops = 0;
        }
        p->wakeword.sample_cursor = pkt->sample_cursor;
        if (p->cfg.enable_locked_wakeword) {
            if (!ctx->lww_was_active) {
                wakeword_reset_stream(&p->locked_wakeword, hop_start_cursor);
            }
            lww_rc = wakeword_feed_hop(&p->locked_wakeword, target_raw_d, STFT_H, &lscore, &l_ww_trig);
            run_lww = true;
        }
    } else {
        if (ctx->ww_was_quiet) {
            ctx->ww_was_quiet = false;
            p->wakeword.sample_cursor = hop_start_cursor;
            /* Keep warm 1-beam detector overlapping ~1.5 s while 8 scan beams initialize. */
            ctx->ww_handoff_hops = 96;
        }
        for (int i = 0; i < STFT_H * B; i++) scan_hop_d[i] = (double)pkt->scan_hop[i];
        ww_rc = wakeword_feed_hop(&p->wakeword, scan_hop_d, STFT_H, scores, &ww_trig);
        if (p->cfg.enable_locked_wakeword && (pkt->is_locked || ctx->ww_handoff_hops > 0)) {
            if (!ctx->lww_was_active) {
                wakeword_reset_stream(&p->locked_wakeword, hop_start_cursor);
            }
            lww_rc = wakeword_feed_hop(&p->locked_wakeword, target_raw_d, STFT_H, &lscore, &l_ww_trig);
            run_lww = true;
        }
        if (ctx->ww_handoff_hops > 0) ctx->ww_handoff_hops--;
    }
    ctx->lww_was_active = run_lww;

    /* Playback-only reference-channel MWW veto (~0% CPU in quiet, ~3% during playback):
     * flags device-played wake words (podcasts/TV/self-replies) so Guard 1 can retire its
     * blind -10.5 dBFS barge-in veto safely. */
    if (pkt->ref_peak_rms > 0.01 && p->ref_wakeword.model && p->ref_wakeword.model->valid) {
        if (!ctx->rww_was_active) {
            wakeword_reset_stream(&p->ref_wakeword, hop_start_cursor);
        }
        for (int i = 0; i < STFT_H; i++) ref_hp_d[i] = (double)pkt->ref_hp[i];
        double rscore = 0.0;
        WakeWordTrigger r_trig;
        memset(&r_trig, 0, sizeof(r_trig));
        int rww_rc = wakeword_feed_hop(&p->ref_wakeword, ref_hp_d, STFT_H, &rscore, &r_trig);
        if (rww_rc == 2 || rscore >= 0.65 || p->ref_wakeword.last_p_mean[0] >= 0.65) {
            ctx->ww_last_ref_wake_sample = pkt->sample_cursor;
        }
        if (rww_rc == 2 || rscore >= 0.45 || p->ref_wakeword.last_p_mean[0] >= 0.45) {
            ctx->ww_last_ref_near_sample = pkt->sample_cursor;
        }
        ctx->rww_was_active = true;
    } else {
        ctx->rww_was_active = false;
    }

    {
        /* Report genuine sliding-window p_mean (excluding speculative zero-tail flush probes).
         * During active playback (ref_peak_rms > 0.04, > -28 dBFS), require spatial
         * corroboration across two adjacent scan beams (or locked beam + scan support) and
         * two consecutive hops while suppressing reference-channel wake echoes, so single-beam
         * shelf/wall music reflections do not falsely trip near-miss volume ducking. */
        double peak_s = 0.0;
        bool loud_playback = (pkt->ref_peak_rms > 0.04);
        bool ref_near_veto = loud_playback &&
            ((pkt->sample_cursor - ctx->ww_last_ref_near_sample) <= (int64_t)(0.65 * (double)p->sr));
        if (pkt->quiet_idle) {
            ctx->playback_nm_streak = 0;
            if (run_lww) {
                peak_s = p->locked_wakeword.last_p_mean[0];
            }
        } else if (ref_near_veto) {
            ctx->playback_nm_streak = 0;
            peak_s = 0.0;
        } else if (loud_playback) {
            double best_scan = 0.0;
            for (int b = 0; b < B; b++) {
                double pb = p->wakeword.last_p_mean[b];
                if (pb > best_scan) best_scan = pb;
                double padj = p->wakeword.last_p_mean[(b + 1) % B];
                double pm = (pb < padj) ? pb : padj;
                if (pm > peak_s) peak_s = pm;
            }
            if (run_lww) {
                double lp = p->locked_wakeword.last_p_mean[0];
                if (best_scan >= 0.35 && lp > peak_s) {
                    peak_s = lp;
                }
            }
            if (peak_s >= 0.45) {
                ctx->playback_nm_streak++;
                if (ctx->playback_nm_streak < 2) {
                    peak_s = 0.0;
                }
            } else {
                ctx->playback_nm_streak = 0;
            }
        } else {
            ctx->playback_nm_streak = 0;
            for (int b = 0; b < B; b++) {
                if (p->wakeword.last_p_mean[b] > peak_s) peak_s = p->wakeword.last_p_mean[b];
            }
            if (run_lww && p->locked_wakeword.last_p_mean[0] > peak_s) {
                peak_s = p->locked_wakeword.last_p_mean[0];
            }
        }
        float pf = (float)peak_s;
        uint32_t bits = 0;
        memcpy(&bits, &pf, sizeof(bits));
        atomic_store_explicit(&ctx->latest_ww_score_bits, bits, memory_order_relaxed);
    }

    if (ww_rc == 2 || lww_rc == 2) {
        pthread_mutex_lock(&ctx->m21_mu);
        bool prev = ctx->m21_trig.valid;
        ctx->m21_trig.valid = true;
        if (!prev || ww_rc == 2) {
            ctx->m21_trig.has_ww = (prev ? ctx->m21_trig.has_ww : false) || (ww_rc == 2);
            if (ww_rc == 2) {
                ctx->m21_trig.ww_trig = ww_trig;
                for (int b = 0; b < B; b++) ctx->m21_trig.scores[b] = scores[b];
            }
        }
        if (!prev || lww_rc == 2) {
            ctx->m21_trig.has_lww = (prev ? ctx->m21_trig.has_lww : false) || (lww_rc == 2);
            if (lww_rc == 2) {
                ctx->m21_trig.l_ww_trig = l_ww_trig;
            }
        }
        ctx->m21_trig.sample_cursor = pkt->sample_cursor;
        ctx->m21_trig.ref_peak_rms = pkt->ref_peak_rms;
        ctx->m21_trig.bg_frame_count = pkt->bg_frame_count;
        ctx->m21_trig.ww_sw = p->wakeword.cfg.mww_sliding_window_size;
        ctx->m21_trig.ww_stride = (p->wakeword.model && p->wakeword.model->input_stride > 0)
            ? p->wakeword.model->input_stride : 3;
        ctx->m21_trig.ww_th = p->wakeword.cfg.threshold;
        ctx->m21_trig.last_ref_wake_sample = ctx->ww_last_ref_wake_sample;
        pthread_mutex_unlock(&ctx->m21_mu);
    }
}

#ifndef FL_LOCKSTEP
static void *async_ww_thread_main(void *arg) {
    AsyncPipelineContext *ctx = (AsyncPipelineContext *)arg;

    while (1) {
        pthread_mutex_lock(&ctx->q12_mu);
        while (ctx->q12_count == 0 && !ctx->q12_closed) {
            pthread_cond_wait(&ctx->q12_cond, &ctx->q12_mu);
        }
        if (ctx->q12_count == 0 && ctx->q12_closed) {
            pthread_mutex_unlock(&ctx->q12_mu);
            break;
        }
        ctx->ww_pkt_scratch = ctx->q12[ctx->q12_head];
        ctx->q12_head = (ctx->q12_head + 1) % ASYNC_RING_N;
        ctx->q12_count--;
        pthread_mutex_unlock(&ctx->q12_mu);

        async_ww_handle(ctx, &ctx->ww_pkt_scratch);
    }
    return NULL;
}
#endif

static void async_bg_handle_trigger(AsyncPipelineContext *ctx, const AsyncWWTrigMsg *msg) {
    VoiceIsolationPipeline *p = ctx->pipe;
    SpatialFrontEnd *s = &p->spatial;
    int B = p->cfg.beamformer.num_scan_beams;
    int64_t refr_samps = (int64_t)(p->cfg.wakeword.refractory_s * (double)p->sr);

    bool trig_fired = false;
    bool commit_lock = false;
    LockedTrigger ltrig;
    memset(&ltrig, 0, sizeof(ltrig));
    DOAEstimate doa;
    memset(&doa, 0, sizeof(doa));

    bool ref_wake_veto = (msg->sample_cursor - msg->last_ref_wake_sample) <= (int64_t)(0.65 * (double)p->sr);

    if (msg->has_ww) {
        int sw = (msg->ww_sw > 0) ? msg->ww_sw : p->cfg.wakeword.mww_sliding_window_size;
        int stride = (msg->ww_stride > 0) ? msg->ww_stride : 3;
        double mww_gd_s = msg->ww_trig.from_flush
            ? 0.0
            : (0.005 * (double)stride * (double)(sw > 1 ? (sw - 1) : 0));
        int extra_delay_frames = (int)llround(mww_gd_s * (double)p->sr / (double)STFT_H);
        int64_t lag64 = s->frame_count - msg->bg_frame_count;
        /* Lags past the STFT ring are equivalent; cap keeps the int sum below safe. */
        int lag_frames = lag64 < 0 ? 0 : (lag64 > 1000000 ? 1000000 : (int)lag64);
        int confirm_frames = p->cfg.wakeword.instant_trigger
            ? 0
            : (p->cfg.wakeword.peak_confirm_chunks * p->hops_per_ww_chunk);
        int pause_frames = confirm_frames + extra_delay_frames + lag_frames;

        doa = spatial_lock_from_wakeword(s, msg->ww_trig.beam_idx, pause_frames, false);
        const DOAEstimate *doa_rep = &doa;
        bool guard_ok = pipeline_eval_scan_guards(
            s, &p->cfg, &msg->ww_trig, &doa,
            ctx->bg_is_locked, &ctx->bg_last_doa, msg->ref_peak_rms,
            msg->ww_th, ref_wake_veto,
            &commit_lock, &doa_rep
        );

        if (!guard_ok) {
            /* Bound refractory resets to max 2 retries per 0.5 s episode (and 0 on ref-wake veto)
             * so a false-accept burst cannot repeatedly retry Capon on shifted windows. */
            if ((msg->sample_cursor - ctx->bg_reject_window_sample) > (int64_t)(0.5 * (double)p->sr)) {
                ctx->bg_reject_window_sample = msg->sample_cursor;
                ctx->bg_reject_count = 0;
            }
            ctx->bg_reject_count++;
            if (!ref_wake_veto && ctx->bg_reject_count <= 2) {
                pthread_mutex_lock(&ctx->m21_mu);
                ctx->reset_ww_refractory = true;
                pthread_mutex_unlock(&ctx->m21_mu);
            }
        } else if ((msg->sample_cursor - ctx->bg_last_any_trigger_sample) >= refr_samps) {
            if (commit_lock) {
                doa = *doa_rep;
                ctx->bg_is_locked = true;
                ctx->bg_last_doa = doa;
            }
            ctx->bg_last_any_trigger_sample = msg->sample_cursor;
            ctx->bg_last_lock_activity_sample = msg->sample_cursor;

            ltrig.valid = true;
            ltrig.from_flush = msg->ww_trig.from_flush;
            ltrig.time_s = msg->ww_trig.time_s;
            ltrig.sample_idx = msg->ww_trig.sample_idx;
            ltrig.wake_score = msg->ww_trig.score;
            ltrig.winning_beam_idx = msg->ww_trig.beam_idx;
            ltrig.beam_azimuth_deg = msg->ww_trig.beam_azimuth_deg;
            ltrig.est_azimuth_deg = doa_rep->azimuth_deg;
            ltrig.diffraction_scale = doa_rep->diffraction_scale;
            ltrig.doa_confidence = doa_rep->confidence;
            for (int b = 0; b < B; b++) ltrig.all_beam_scores[b] = msg->ww_trig.all_beam_scores[b];
            trig_fired = true;
        }
    }

    /* Fallback: Dedicated Locked-Target Beam (or quiet-idle omni beam) Wake-Word Trigger */
    if (!trig_fired
        && !ref_wake_veto
        && msg->has_lww
        && (msg->sample_cursor - ctx->bg_last_any_trigger_sample) >= refr_samps) {
        double ref_peak_db = 20.0 * log10(msg->ref_peak_rms + 1e-12);
        if (ctx->bg_is_locked
            && ref_peak_db <= -3.0
            && (ref_peak_db <= -28.0
                || (ref_peak_db <= -18.0 && msg->l_ww_trig.score >= 0.88)
                || msg->l_ww_trig.score >= 0.91)) {
            const DOAEstimate *prev = &ctx->bg_last_doa;
            if (ref_peak_db <= -28.0) {
                DOAEstimate rdoa = spatial_lock_from_external_trigger(s);
                if (rdoa.confidence >= 0.25 &&
                    fabs(angular_distance_deg(rdoa.azimuth_deg, prev->azimuth_deg)) > 25.0) {
                    doa = rdoa;
                    commit_lock = true;
                    ctx->bg_last_doa = doa;
                    prev = &ctx->bg_last_doa;
                }
            }
            ctx->bg_last_any_trigger_sample = msg->sample_cursor;
            ctx->bg_last_lock_activity_sample = msg->sample_cursor;

            ltrig.valid = true;
            ltrig.from_flush = msg->l_ww_trig.from_flush;
            ltrig.time_s = msg->l_ww_trig.time_s;
            ltrig.sample_idx = msg->l_ww_trig.sample_idx;
            ltrig.wake_score = msg->l_ww_trig.score;
            ltrig.winning_beam_idx = -1;
            ltrig.beam_azimuth_deg = prev->azimuth_deg;
            ltrig.est_azimuth_deg = prev->azimuth_deg;
            ltrig.diffraction_scale = prev->diffraction_scale;
            ltrig.doa_confidence = prev->confidence;
            for (int b = 0; b < B; b++) ltrig.all_beam_scores[b] = msg->scores[b];
            trig_fired = true;
        } else if (!ctx->bg_is_locked && ref_peak_db <= -28.0) {
            doa = spatial_lock_from_external_trigger(s);
            if (doa.confidence >= 0.16) {
                commit_lock = true;
                ctx->bg_is_locked = true;
                ctx->bg_last_doa = doa;
            }
            ctx->bg_last_any_trigger_sample = msg->sample_cursor;
            ctx->bg_last_lock_activity_sample = msg->sample_cursor;
            ltrig.valid = true;
            ltrig.from_flush = msg->l_ww_trig.from_flush;
            ltrig.time_s = msg->l_ww_trig.time_s;
            ltrig.sample_idx = msg->l_ww_trig.sample_idx;
            ltrig.wake_score = msg->l_ww_trig.score;
            ltrig.winning_beam_idx = -1;
            ltrig.beam_azimuth_deg = doa.azimuth_deg;
            ltrig.est_azimuth_deg = doa.azimuth_deg;
            ltrig.diffraction_scale = doa.diffraction_scale;
            ltrig.doa_confidence = doa.confidence;
            trig_fired = true;
        }
    }
    if (!trig_fired && msg->has_lww) {
        pthread_mutex_lock(&ctx->m21_mu);
        ctx->reset_lww_refractory = true;
        pthread_mutex_unlock(&ctx->m21_mu);
    }

    if (trig_fired) {
        int64_t freeze_until = msg->sample_cursor + (int64_t)(p->cfg.freeze_bg_after_wake_s * (double)p->sr);
        if (commit_lock) {
            /* Precompute full 513-bin Cholesky WPD weights right here on Thread 1! */
            spatial_prepare_lock_payload(s, &doa, &ctx->bg_lock_scratch);
            pthread_mutex_lock(&ctx->m10_mu);
            ctx->pending_lock = ctx->bg_lock_scratch;
            ctx->has_pending_lock = true;
            ctx->has_pending_unlock = false;
            ctx->pending_lock_keep_pf = false;
            ctx->pending_trig = ltrig;
            ctx->has_pending_trig = true;
            ctx->bg_freeze_until_sample = freeze_until;
            pthread_mutex_unlock(&ctx->m10_mu);
        } else {
            pthread_mutex_lock(&ctx->m10_mu);
            ctx->pending_trig = ltrig;
            ctx->has_pending_trig = true;
            ctx->bg_freeze_until_sample = freeze_until;
            pthread_mutex_unlock(&ctx->m10_mu);
        }
    }
}

/* Thread 1 per-packet body: R_bg/scan beams/DOA, lock commits, push to Thread 2, trigger intake. */
static void async_bg_handle(AsyncPipelineContext *ctx, const AsyncHopPacket *pkt) {
    VoiceIsolationPipeline *p = ctx->pipe;
    SpatialFrontEnd *s = &p->spatial;
    int B = p->cfg.beamformer.num_scan_beams;

    double echo_pwr_d[STFT_F];
    double scan_hop_d[STFT_H * MAX_SCAN_BEAMS];

    for (int f = 0; f < STFT_F; f++) echo_pwr_d[f] = (double)pkt->echo_pwr[f];

    bool w_omni_upd = false;
    double tr_bg_sb = 1e-18;
    double passive_doa_deg = 0.0;
    bool passive_doa_valid = false;

    spatial_bg_step(s, pkt->Y, pkt->Y_wpe, echo_pwr_d,
                    pkt->freeze_bg, pkt->quiet_idle,
                    pkt->is_locked, pkt->on_axis_hangover,
                    scan_hop_d, &w_omni_upd, &tr_bg_sb,
                    &passive_doa_deg, &passive_doa_valid);

    /* Handle Thread 0 regime-shift covariance bootstrap or external force-lock pulse off RT thread */
    int boot_req = pkt->boot_req;
    bool prep_boot_lock = false;
    bool prep_force_lock = false;
    bool expire_lock = false;
    if (ctx->bg_is_locked && pkt->on_axis_hangover > 0) {
        ctx->bg_last_lock_activity_sample = pkt->sample_cursor;
    }
    if (pkt->force_lock) {
        DOAEstimate fdoa = spatial_lock_from_external_trigger(s);
        if (fdoa.confidence >= 0.16) {
            ctx->bg_is_locked = true;
            ctx->bg_last_doa = fdoa;
            ctx->bg_last_lock_activity_sample = pkt->sample_cursor;
            spatial_prepare_lock_payload(s, &fdoa, &ctx->bg_lock_scratch);
            prep_force_lock = true;
            fprintf(stderr, "[LOCK-EXT] doa=%.1f conf=%.3f\n", fdoa.azimuth_deg, fdoa.confidence);
        }
    } else if (ctx->bg_is_locked && pkt->quiet_idle &&
               pkt->ref_peak_rms < 0.01 &&
               (pkt->sample_cursor - ctx->bg_last_lock_activity_sample) >= (int64_t)15 * p->sr) {
        /* Expire stale spatial lock after 15 s without wake/on-axis speech once the room
         * is quiet (never mid-playback or mid-interferer where dropping w_locked loses
         * the active spatial null and RES postfilter). */
        ctx->bg_is_locked = false;
        expire_lock = true;
    } else if (boot_req == 1 && ctx->bg_is_locked) {
        spatial_prepare_lock_payload(s, &ctx->bg_last_doa, &ctx->bg_lock_scratch);
        prep_boot_lock = true;
    }

    /* Publish BG scalars (& w_omni / boot / force-lock payloads) to Thread 0 */
    pthread_mutex_lock(&ctx->m10_mu);
    ctx->bg_updates_snap = s->bg_updates;
    ctx->echo_resid_updates_snap = s->echo_resid_updates;
    ctx->tr_bg_sb_snap = tr_bg_sb;
    ctx->passive_doa_deg_snap = passive_doa_deg;
    ctx->passive_doa_valid_snap = passive_doa_valid;
    if (w_omni_upd) {
        memcpy(ctx->w_omni_snap, s->w_omni, sizeof(ctx->w_omni_snap));
        ctx->w_omni_gen++;
    }
    if (prep_force_lock) {
        ctx->pending_lock = ctx->bg_lock_scratch;
        ctx->has_pending_lock = true;
        ctx->has_pending_unlock = false;
        ctx->pending_lock_keep_pf = false;
        ctx->has_pending_boot_blend = false;
        ctx->bg_freeze_until_sample = pkt->sample_cursor
            + (int64_t)(p->cfg.freeze_bg_after_wake_s * (double)p->sr);
    } else if (expire_lock && !ctx->has_pending_lock) {
        ctx->has_pending_unlock = true;
        ctx->has_pending_boot_blend = false;
    } else if (prep_boot_lock && !ctx->has_pending_lock) {
        ctx->pending_lock = ctx->bg_lock_scratch;
        ctx->has_pending_lock = true;
        ctx->pending_lock_keep_pf = true;
        ctx->has_pending_boot_blend = false;
    } else if (boot_req == 2 && ctx->bg_is_locked && !ctx->has_pending_lock) {
        int M = s->M, Kl = s->K_locked;
        size_t kl2 = (size_t)Kl * (size_t)Kl;
        memcpy(ctx->boot_bg_wpd, s->R_bg_wpd_locked, (size_t)STFT_F * kl2 * sizeof(c64));
        for (int f = 0; f < STFT_F; f++) {
            memcpy(ctx->boot_bg_1[f], s->R_bg_wpe_1[f], (size_t)(M * M) * sizeof(c64));
        }
        ctx->has_pending_boot_blend = true;
    }
    pthread_mutex_unlock(&ctx->m10_mu);

    /* Push 8 scan beams + target_raw to Thread 2 (microWakeWord) only when wake detection is enabled */
    if (atomic_load_explicit(&ctx->ctrl_enable_wake, memory_order_relaxed) &&
        !atomic_load_explicit(&ctx->ctrl_model_error, memory_order_relaxed)) {
        pthread_mutex_lock(&ctx->q12_mu);
        if (ctx->q12_count == ASYNC_RING_N) {
            ctx->q12_head = (ctx->q12_head + 1) % ASYNC_RING_N;
            ctx->q12_count--;
            ctx->q12_drops++;
        }
        AsyncWWPacket *wp = &ctx->q12[ctx->q12_tail];
        wp->quiet_idle = pkt->quiet_idle;
        wp->is_locked = ctx->bg_is_locked;
        if (!wp->quiet_idle) {
            for (int i = 0; i < STFT_H * B; i++) wp->scan_hop[i] = (float)scan_hop_d[i];
        }
        memcpy(wp->target_raw, pkt->target_raw, STFT_H * sizeof(float));
        memcpy(wp->ref_hp, pkt->ref_hp, STFT_H * sizeof(float));
        wp->sample_cursor = pkt->sample_cursor;
        wp->ref_peak_rms = pkt->ref_peak_rms;
        wp->bg_frame_count = s->frame_count;
        ctx->q12_tail = (ctx->q12_tail + 1) % ASYNC_RING_N;
        ctx->q12_count++;
        pthread_cond_signal(&ctx->q12_cond);
        pthread_mutex_unlock(&ctx->q12_mu);
    } else {
        atomic_store_explicit(&ctx->latest_ww_score_bits, 0u, memory_order_relaxed);
    }

    /* Check if Thread 2 posted a wake-word trigger */
    AsyncWWTrigMsg tmsg;
    tmsg.valid = false;
    pthread_mutex_lock(&ctx->m21_mu);
    if (ctx->m21_trig.valid) {
        tmsg = ctx->m21_trig;
        ctx->m21_trig.valid = false;
    }
    pthread_mutex_unlock(&ctx->m21_mu);

    if (tmsg.valid &&
        atomic_load_explicit(&ctx->ctrl_enable_wake, memory_order_relaxed) &&
        !atomic_load_explicit(&ctx->ctrl_model_error, memory_order_relaxed)) {
        async_bg_handle_trigger(ctx, &tmsg);
    }
}

#ifndef FL_LOCKSTEP
static void *async_bg_thread_main(void *arg) {
    AsyncPipelineContext *ctx = (AsyncPipelineContext *)arg;

    while (1) {
        pthread_mutex_lock(&ctx->q01_mu);
        while (ctx->q01_count == 0 && !ctx->q01_closed) {
            pthread_cond_wait(&ctx->q01_cond, &ctx->q01_mu);
        }
        if (ctx->q01_count == 0 && ctx->q01_closed) {
            pthread_mutex_unlock(&ctx->q01_mu);
            break;
        }
        ctx->bg_pkt_scratch = ctx->q01[ctx->q01_head];
        ctx->q01_head = (ctx->q01_head + 1) % ASYNC_RING_N;
        ctx->q01_count--;
        pthread_mutex_unlock(&ctx->q01_mu);

        async_bg_handle(ctx, &ctx->bg_pkt_scratch);
    }

    /* Signal Thread 2 to drain and exit */
    pthread_mutex_lock(&ctx->q12_mu);
    ctx->q12_closed = true;
    pthread_cond_broadcast(&ctx->q12_cond);
    pthread_mutex_unlock(&ctx->q12_mu);
    return NULL;
}
#endif /* !FL_LOCKSTEP */

static int async_pipeline_start(AsyncPipelineContext *ctx, VoiceIsolationPipeline *pipe) {
    memset(ctx, 0, sizeof(*ctx));
    ctx->pipe = pipe;
    ctx->bg_last_any_trigger_sample = -(int64_t)10 * pipe->sr;
    ctx->bg_freeze_until_sample = -1;
    ctx->ww_last_ref_wake_sample = -(int64_t)10 * pipe->sr;
    ctx->ww_last_ref_near_sample = -(int64_t)10 * pipe->sr;
    atomic_store_explicit(&ctx->ctrl_enable_wake, true, memory_order_relaxed);
    atomic_store_explicit(&ctx->ctrl_model_error, false, memory_order_relaxed);
    atomic_store_explicit(&ctx->ctrl_wake_th_bits, 0u, memory_order_relaxed);

    memcpy(ctx->w_omni_snap, pipe->spatial.w_omni, sizeof(ctx->w_omni_snap));
    memcpy(ctx->rt_w_omni, pipe->spatial.w_omni, sizeof(ctx->rt_w_omni));
    ctx->w_omni_gen = 1;
    ctx->rt_w_omni_gen = 1;
    ctx->tr_bg_sb_snap = 1e-8;
    ctx->idle_floor_rms = 1e-4;
    ctx->active_hangover_hops = 188;
    ctx->rt_warmup_hops = 125;

    pthread_mutex_init(&ctx->q01_mu, NULL);
    pthread_cond_init(&ctx->q01_cond, NULL);
    pthread_mutex_init(&ctx->q12_mu, NULL);
    pthread_cond_init(&ctx->q12_cond, NULL);
    pthread_mutex_init(&ctx->m21_mu, NULL);
    pthread_mutex_init(&ctx->m10_mu, NULL);

#ifdef FL_LOCKSTEP
    ctx->running = true;
    return 0;
#else
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 512u * 1024u);

    if (pthread_create(&ctx->th_ww, &attr, async_ww_thread_main, ctx) != 0) {
        pthread_attr_destroy(&attr);
        return -1;
    }
    if (pthread_create(&ctx->th_bg, &attr, async_bg_thread_main, ctx) != 0) {
        pthread_attr_destroy(&attr);
        pthread_mutex_lock(&ctx->q12_mu);
        ctx->q12_closed = true;
        pthread_cond_broadcast(&ctx->q12_cond);
        pthread_mutex_unlock(&ctx->q12_mu);
        pthread_join(ctx->th_ww, NULL);
        return -1;
    }
    pthread_attr_destroy(&attr);
    ctx->running = true;
    return 0;
#endif
}

#ifdef FL_LOCKSTEP
/* Run queued BG then WW packets inline until both queues are empty (fixed q01 -> q12 order). */
static void async_lockstep_drain(AsyncPipelineContext *ctx) {
    for (;;) {
        bool did = false;
        while (ctx->q01_count > 0) {
            ctx->bg_pkt_scratch = ctx->q01[ctx->q01_head];
            ctx->q01_head = (ctx->q01_head + 1) % ASYNC_RING_N;
            ctx->q01_count--;
            async_bg_handle(ctx, &ctx->bg_pkt_scratch);
            did = true;
        }
        while (ctx->q12_count > 0) {
            ctx->ww_pkt_scratch = ctx->q12[ctx->q12_head];
            ctx->q12_head = (ctx->q12_head + 1) % ASYNC_RING_N;
            ctx->q12_count--;
            async_ww_handle(ctx, &ctx->ww_pkt_scratch);
            did = true;
        }
        if (!did) break;
    }
}
#endif

static void async_pipeline_stop(AsyncPipelineContext *ctx) {
    if (!ctx->running) return;
    pthread_mutex_lock(&ctx->q01_mu);
    ctx->q01_closed = true;
    pthread_cond_broadcast(&ctx->q01_cond);
    pthread_mutex_unlock(&ctx->q01_mu);

#ifdef FL_LOCKSTEP
    async_lockstep_drain(ctx);
#else
    pthread_join(ctx->th_bg, NULL);
    pthread_join(ctx->th_ww, NULL);
#endif
    ctx->running = false;

    if (ctx->pending_model) {
        mww_model_free(ctx->pending_model);
        free(ctx->pending_model);
        ctx->pending_model = NULL;
    }
    if (ctx->dyn_model) {
        mww_model_free(ctx->dyn_model);
        free(ctx->dyn_model);
        ctx->dyn_model = NULL;
    }

    if (ctx->q01_drops > 0 || ctx->q12_drops > 0) {
        fprintf(stderr, "asp-async: bg_drops=%u ww_drops=%u\n", ctx->q01_drops, ctx->q12_drops);
    }

    pthread_mutex_destroy(&ctx->q01_mu);
    pthread_cond_destroy(&ctx->q01_cond);
    pthread_mutex_destroy(&ctx->q12_mu);
    pthread_cond_destroy(&ctx->q12_cond);
    pthread_mutex_destroy(&ctx->m21_mu);
    pthread_mutex_destroy(&ctx->m10_mu);
}

/* Thread 0 (Real-Time Audio Hop): NEVER waits on Thread 1 or Thread 2! */
static bool async_pipeline_process_hop(
    AsyncPipelineContext *ctx,
    const double *mics_hop,
    const double *ref_hop,
    bool force_lock,
    float *iso_agc_out,
    LockedTrigger *trig_out
) {
    VoiceIsolationPipeline *p = ctx->pipe;
    SpatialFrontEnd *s = &p->spatial;
    int M = p->M;

    /* 1. Pull latest lightweight BG snapshot & any ready LockCommit / Trigger from Thread 1 */
    bool trig_fired = false;
    int64_t bg_updates_snap = 0;
    int64_t echo_resid_updates_snap = 0;
    double tr_bg_sb_snap = 1e-8;
    int64_t bg_freeze_until = -1;

    bool apply_boot_blend = false;
    pthread_mutex_lock(&ctx->m10_mu);
    bg_updates_snap = ctx->bg_updates_snap;
    echo_resid_updates_snap = ctx->echo_resid_updates_snap;
    tr_bg_sb_snap = ctx->tr_bg_sb_snap;
    bg_freeze_until = ctx->bg_freeze_until_sample;
    ctx->rt_passive_doa_deg = ctx->passive_doa_deg_snap;
    ctx->rt_passive_doa_valid = ctx->passive_doa_valid_snap;
    if (ctx->w_omni_gen != ctx->rt_w_omni_gen) {
        memcpy(ctx->rt_w_omni, ctx->w_omni_snap, sizeof(ctx->rt_w_omni));
        ctx->rt_w_omni_gen = ctx->w_omni_gen;
    }
    if (ctx->has_pending_lock) {
        spatial_apply_lock_payload(s, &ctx->pending_lock, ctx->pending_lock_keep_pf);
        ctx->has_pending_lock = false;
        ctx->has_pending_unlock = false;
        ctx->has_pending_boot_blend = false;
    } else if (ctx->has_pending_unlock) {
        s->is_locked = false;
        s->on_axis_hangover = 0;
        ctx->has_pending_unlock = false;
        ctx->has_pending_boot_blend = false;
    } else if (ctx->has_pending_boot_blend && s->is_locked) {
        int Kl = s->K_locked;
        size_t tot_kl = (size_t)STFT_F * (size_t)Kl * (size_t)Kl;
        for (size_t i = 0; i < tot_kl; i++) {
            s->R_nn_locked[i].r = (real_t)(0.75 * s->R_nn_locked[i].r + 0.25 * ctx->boot_bg_wpd[i].r);
            s->R_nn_locked[i].i = (real_t)(0.75 * s->R_nn_locked[i].i + 0.25 * ctx->boot_bg_wpd[i].i);
        }
        for (int f = 0; f < STFT_F; f++) {
            for (int i = 0; i < M * M; i++) {
                s->R_nn_locked_1[f][i] = c64_add(c64_scale(s->R_nn_locked_1[f][i], 0.75),
                                                 c64_scale(ctx->boot_bg_1[f][i], 0.25));
            }
        }
        ctx->has_pending_boot_blend = false;
        apply_boot_blend = true;
    }
    if (ctx->has_pending_trig) {
        if (trig_out) *trig_out = ctx->pending_trig;
        ctx->has_pending_trig = false;
        trig_fired = true;
    }
    pthread_mutex_unlock(&ctx->m10_mu);
    if (apply_boot_blend) {
        spatial_update_locked_weights(s);
    }

    p->bg_freeze_until_sample = bg_freeze_until;

    /* 2. Stage 0: Phase-matched causal 80 Hz Butterworth HPF */
    double ref_in[STFT_H];
    if (ref_hop) memcpy(ref_in, ref_hop, STFT_H * sizeof(double));
    else memset(ref_in, 0, sizeof(ref_in));

    double mics_hp[STFT_H * MAX_MICS];
    double ref_hp[STFT_H];
    hpf2_process_interleaved(&p->hp_mics, mics_hop, mics_hp, STFT_H);
    hpf2_process_interleaved(&p->hp_ref, ref_in, ref_hp, STFT_H);

    double ref_sum2 = 0.0;
    for (int i = 0; i < STFT_H; i++) ref_sum2 += ref_hp[i] * ref_hp[i];
    double ref_blk_rms = sqrt(ref_sum2 / (double)STFT_H + 1e-18);
    double rel_dec = pow(0.977, (double)STFT_H / 128.0);
    if (ref_blk_rms > p->ref_peak_rms) {
        p->ref_peak_rms = 0.5 * p->ref_peak_rms + 0.5 * ref_blk_rms;
    } else {
        p->ref_peak_rms = rel_dec * p->ref_peak_rms + (1.0 - rel_dec) * ref_blk_rms;
    }

    /* 3. Stage 1: Multi-channel Kalman + NL AEC */
    double mics_aec[STFT_H * MAX_MICS];
    double echo_hat[STFT_H * MAX_MICS];
    if (p->cfg.enable_aec) {
        for (int sb = 0; sb < p->aec_subblocks; sb++) {
            int off_s = sb * AEC_B;
            aec_process_block(&p->aec, mics_hp + off_s * M, ref_hp + off_s,
                              mics_aec + off_s * M, echo_hat + off_s * M);
        }
    } else {
        memcpy(mics_aec, mics_hp, (size_t)(STFT_H * M) * sizeof(double));
        memset(echo_hat, 0, (size_t)(STFT_H * M) * sizeof(double));
    }

    /* 4. Real-Time Spatial Fast Path (STFT + WPE + Locked/Omni BF + iFFT -> target_raw) */
    bool freeze_bg = p->sample_cursor < p->bg_freeze_until_sample;

    /* Quiet-room idle gate: track slow mic floor; stay active for 3 s after any sound +4 dB above
     * floor, playback, ForceLock, or wake trigger. In quiet silence skip RLS-WPE, 8-beam scan/iFFT,
     * and 8 scan CNNs while keeping 1 omni microWakeWord CNN continuously warm. */
    double mic_sum2 = 0.0;
    for (int i = 0; i < STFT_H * M; i++) mic_sum2 += mics_hp[i] * mics_hp[i];
    double mic_rms = sqrt(mic_sum2 / (double)(STFT_H * M) + 1e-18);
    bool ref_active = (p->aec.silent_blocks <= AEC_P_LIN + 2) || (ref_blk_rms > 1e-6);
    if (mic_rms < ctx->idle_floor_rms) {
        ctx->idle_floor_rms = 0.95 * ctx->idle_floor_rms + 0.05 * mic_rms;
    } else if (!ref_active && mic_rms < 1.5 * ctx->idle_floor_rms) {
        ctx->idle_floor_rms = 0.999 * ctx->idle_floor_rms + 0.001 * mic_rms;
    }
    if (ctx->idle_floor_rms < 1e-5) ctx->idle_floor_rms = 1e-5;

    bool active_now = (ctx->rt_warmup_hops > 0) || ref_active || force_lock || freeze_bg
        || (mic_rms > ctx->idle_floor_rms * 1.58) || (mic_rms > 0.008);
    if (ctx->rt_warmup_hops > 0) ctx->rt_warmup_hops--;
    if (active_now) {
        ctx->active_hangover_hops = 188;
    } else if (ctx->active_hangover_hops > 0) {
        ctx->active_hangover_hops--;
    }
    bool quiet_idle = (ctx->active_hangover_hops == 0);

    c64 Y_cur[STFT_F][MAX_MICS];
    c64 Y_wpe_cur[STFT_F][MAX_MICS];
    double echo_pwr_cur[STFT_F];
    double target_raw[STFT_H];
    int boot_req = 0;

    spatial_rt_step(s, mics_aec, echo_hat, freeze_bg, quiet_idle,
                    bg_updates_snap, echo_resid_updates_snap,
                    ctx->rt_w_omni, tr_bg_sb_snap, &boot_req,
                    Y_cur, Y_wpe_cur, echo_pwr_cur, target_raw);

    p->sample_cursor += STFT_H;

    /* 5. Push (Y, Y_wpe, echo_pwr, target_raw, boot_req) to Thread 1 (non-blocking!) */
    pthread_mutex_lock(&ctx->q01_mu);
    bool carry_force_lock = force_lock;
    if (ctx->q01_count == ASYNC_RING_N) {
        if (ctx->q01[ctx->q01_head].force_lock) carry_force_lock = true;
        ctx->q01_head = (ctx->q01_head + 1) % ASYNC_RING_N;
        ctx->q01_count--;
        ctx->q01_drops++;
    }
    uint32_t cur_q01_drops = ctx->q01_drops;
    AsyncHopPacket *hp = &ctx->q01[ctx->q01_tail];
    memcpy(hp->Y, Y_cur, sizeof(hp->Y));
    memcpy(hp->Y_wpe, Y_wpe_cur, sizeof(hp->Y_wpe));
    for (int f = 0; f < STFT_F; f++) hp->echo_pwr[f] = (float)echo_pwr_cur[f];
    for (int i = 0; i < STFT_H; i++) {
        hp->target_raw[i] = (float)target_raw[i];
        hp->ref_hp[i] = (float)ref_hp[i];
    }
    hp->freeze_bg = freeze_bg;
    hp->quiet_idle = quiet_idle;
    hp->is_locked = s->is_locked;
    hp->force_lock = carry_force_lock;
    hp->on_axis_hangover = s->on_axis_hangover;
    hp->boot_req = boot_req;
    hp->sample_cursor = p->sample_cursor;
    hp->ref_peak_rms = p->ref_peak_rms;
    ctx->q01_tail = (ctx->q01_tail + 1) % ASYNC_RING_N;
    ctx->q01_count++;
    pthread_cond_signal(&ctx->q01_cond);
    pthread_mutex_unlock(&ctx->q01_mu);

    if (++ctx->drop_log_hops >= 312u) {
        ctx->drop_log_hops = 0;
        uint32_t cur_q12_drops = 0;
        pthread_mutex_lock(&ctx->q12_mu);
        cur_q12_drops = ctx->q12_drops;
        pthread_mutex_unlock(&ctx->q12_mu);
        if (cur_q01_drops != ctx->last_logged_q01_drops || cur_q12_drops != ctx->last_logged_q12_drops) {
            ctx->last_logged_q01_drops = cur_q01_drops;
            ctx->last_logged_q12_drops = cur_q12_drops;
            fprintf(stderr, "asp-async: drops bg=%u ww=%u\n", cur_q01_drops, cur_q12_drops);
        }
    }

    /* 6. Stage 6: Causal output 115 Hz sub-bass HPF + AGC.
     * During idle playback without active wake/on-axis speech, widen floor_headroom so
     * nonlinear cabinet/shelf residual echo stays ~-40 dBFS instead of being boosted to
     * -24 dBFS (which trips downstream stop/VAD detectors), while full gain engages
     * immediately on wake or on-axis speech. */
    double target_clean[STFT_H];
    hpf2_process_interleaved(&p->out_hp, target_raw, target_clean, STFT_H);
    if (p->cfg.enable_output_agc) {
        bool echo_idle_agc = (p->ref_peak_rms > 0.025) && !freeze_bg && (s->on_axis_hangover == 0);
        agc_process_block_ex(&p->out_agc, target_clean, iso_agc_out, STFT_H, (double)STFT_H,
                             echo_idle_agc ? 10.0 : 0.0);
    } else {
        for (int i = 0; i < STFT_H; i++) iso_agc_out[i] = (float)target_clean[i];
    }
#ifdef FL_LOCKSTEP
    async_lockstep_drain(ctx);
#endif
    return trig_fired;
}

#endif /* ECHO_ASYNC_PIPELINE_C */
