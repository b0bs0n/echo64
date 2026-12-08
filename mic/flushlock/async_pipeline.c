/* async_pipeline.c - 3-Thread Strictly Causal Async Pipeline Engine for ASP1/ASP2 Daemon Mode.
 *
 * Partition across 3 Cortex-A55 cores (zero malloc, static BSS, zero RT stalls):
 *   Thread 0 (RT Audio):  HPF + AEC + STFT + WPE + Locked/Omni BF + Out HPF/AGC -> echod
 *   Thread 1 (BG Scan):   Delayed R_bg + scan_weights + 8 scan beams + 8 iFFTs + DOA/Lock
 *   Thread 2 (WakeWord):  8 scan beams + 1 locked beam microWakeWord (paced per 16 ms hop)
 *
 * Each thread owns strictly disjoint mutable DSP state. Communication uses bounded
 * non-blocking-push static ring buffers, lightweight mutex mailboxes for small snapshots,
 * and a lock-free double buffer for the ~750 KB lock-state payloads (see below). */
#ifndef ECHO_ASYNC_PIPELINE_C
#define ECHO_ASYNC_PIPELINE_C

#include "pipeline.c"
#include <pthread.h>
#include <sched.h>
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
    int64_t sample_cursor;
    double ref_peak_rms;
    int64_t bg_frame_count;
    int ww_sw;
    int ww_stride;
    double ww_th;
    int64_t last_ref_wake_sample;
    bool scan_active;
    double recent_scan_peak;
} AsyncWWTrigMsg;

/* Bounded ring indices; every access holds the ring's mutex. */
typedef struct {
    int head, tail, count;
    uint32_t drops;
} AsyncRing;

/* Lock-state change published by Thread 1 for Thread 0. */
enum {
    ASYNC_LOCK_NONE = 0,
    ASYNC_LOCK_COMMIT,   /* new lock target + weights (wake or force-lock) */
    ASYNC_LOCK_REBOOT,   /* regime-shift re-solve, keeps target and pf_stat_psd */
    ASYNC_LOCK_BLEND,    /* 25% background covariance blend (R_nn_locked / _1 only) */
    ASYNC_LOCK_UNLOCK    /* stale lock expired */
};

typedef struct {
    int kind;
    SpatialLockPayload pl;
} AsyncLockSlot;

/* Lock channel (Thread 1 -> Thread 0), two slots, no mutex:
 *   - Publication n lives in lock_slot[n & 1]; lock_pub_seq holds the newest n (0 = none).
 *   - Thread 1 fills slot (n + 1) & 1 off-lock, then stores lock_pub_seq = n + 1 (seq_cst,
 *     a release for the payload). Thread 0 loads it (seq_cst, an acquire), and applies only
 *     the newest publication, so a superseded one is skipped.
 *   - Thread 0 marks the slot it reads in lock_busy_slot (slot + 1, 0 = idle) and re-reads
 *     lock_pub_seq before touching it; Thread 1 checks lock_busy_slot after its last publish
 *     and before writing a slot. With all four accesses seq_cst, Thread 1 never writes the
 *     slot Thread 0 is copying, and only Thread 1 ever waits (for one in-flight copy).
 *   - lock_ack_seq is the newest n Thread 0 has applied; Thread 1 uses it so a REBOOT,
 *     BLEND, or UNLOCK never supersedes an unapplied COMMIT/REBOOT.
 * FL_LOCKSTEP runs Thread 0 and the drains in sequence, so every publication is applied at
 * the next hop start, exactly like the former mutex mailbox. */
typedef struct {
    VoiceIsolationPipeline *pipe;
    bool running;
    pthread_t th_bg;
    pthread_t th_ww;

    /* Ring 0 -> 1 (RT -> BG Scan) */
    pthread_mutex_t q01_mu;
    pthread_cond_t q01_cond;
    AsyncHopPacket q01[ASYNC_RING_N];
    AsyncRing q01_ix;
    bool q01_closed;

    /* Ring 1 -> 2 (BG Scan -> WakeWord) */
    pthread_mutex_t q12_mu;
    pthread_cond_t q12_cond;
    AsyncWWPacket q12[ASYNC_RING_N];
    AsyncRing q12_ix;
    bool q12_closed;

    /* Mailbox 2 -> 1 (WakeWord trigger -> BG Scan) & 1 -> 2 (FA refractory reset) & 0 -> 2 (model swap) */
    pthread_mutex_t m21_mu;
    AsyncWWTrigMsg m21_trig;
    bool reset_ww_refractory;
    bool reset_lww_refractory;
    MWWModel *pending_model;
    int pending_model_sw;
    MWWModel *dyn_model; /* owned exclusively by Thread 2 (freed on next swap or stop) */

    /* Mailbox 1 -> 0 (BG scalar snapshots, w_omni, trigger event) */
    pthread_mutex_t m10_mu;
    c64 w_omni_snap[STFT_F][MAX_MICS];
    uint32_t w_omni_gen;
    int64_t bg_updates_snap;
    int64_t echo_resid_updates_snap;
    double tr_bg_sb_snap;
    int64_t bg_freeze_until_sample;
    bool has_pending_trig;
    LockedTrigger pending_trig;
    double passive_doa_deg_snap;
    bool passive_doa_valid_snap;

    /* Lock channel 1 -> 0 (see above) */
    AsyncLockSlot lock_slot[2];
    _Atomic uint32_t lock_pub_seq;
    _Atomic uint32_t lock_ack_seq;
    _Atomic uint32_t lock_busy_slot;
    uint32_t bg_lock_seq;   /* Thread 1: newest published n */
    int bg_lock_kind;       /* Thread 1: kind of publication bg_lock_seq */
    uint32_t rt_lock_seq;   /* Thread 0: newest applied n */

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
    int64_t bg_last_wake_sample;
    int64_t bg_reject_window_sample;
    int bg_reject_count;
    AsyncHopPacket bg_pkt_scratch;
    AsyncWWPacket ww_pkt_scratch;

    /* Thread 2 local stream state (persists across hops) */
    bool ww_was_quiet;
    bool lww_was_active;
    bool rww_was_active;
    int ww_handoff_hops;
    int playback_nm_streak;
    double ww_recent_scan_peak;
    int64_t ww_last_ref_wake_sample;
    int64_t ww_last_ref_near_sample;
} AsyncPipelineContext;

/* Thread 0 view of engine state for the daemon's per-block metadata. */
typedef struct {
    bool locked;
    bool on_axis;           /* locked talker active (on-axis hangover running) */
    double lock_doa_deg;
    bool passive_doa_valid;
    double passive_doa_deg;
    double out_agc_gain;
    bool model_error;
    float ww_score;         /* live peak microWakeWord score */
} AsyncPipelineMeta;

/* Claim the tail slot, dropping the oldest packet when full (*dropped then names the same
 * slot, so the caller can inspect it before overwriting). */
static int async_ring_push(AsyncRing *r, bool *dropped) {
    *dropped = (r->count == ASYNC_RING_N);
    if (*dropped) {
        r->head = (r->head + 1) % ASYNC_RING_N;
        r->count--;
        r->drops++;
    }
    int slot = r->tail;
    r->tail = (r->tail + 1) % ASYNC_RING_N;
    r->count++;
    return slot;
}

static int async_ring_pop(AsyncRing *r) {
    int slot = r->head;
    r->head = (r->head + 1) % ASYNC_RING_N;
    r->count--;
    return slot;
}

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

/* Thread 0: snapshot the state the daemon reports after a block of hops. */
static void async_pipeline_meta(const AsyncPipelineContext *ctx, AsyncPipelineMeta *out) {
    const VoiceIsolationPipeline *p = ctx->pipe;
    out->locked = p->spatial.is_locked;
    out->on_axis = p->spatial.on_axis_hangover > 0;
    out->lock_doa_deg = p->spatial.last_doa.azimuth_deg;
    out->passive_doa_valid = ctx->rt_passive_doa_valid;
    out->passive_doa_deg = ctx->rt_passive_doa_deg;
    out->out_agc_gain = p->out_agc.gain;
    out->model_error = atomic_load_explicit(&ctx->ctrl_model_error, memory_order_relaxed);
    out->ww_score = async_pipeline_latest_ww_score(ctx);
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
            ctx->ww_recent_scan_peak = 0.0;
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
    bool scan_active = false;
    int64_t hop_start_cursor = pkt->sample_cursor - STFT_H;
    if (hop_start_cursor < 0) hop_start_cursor = 0;

    if (pkt->quiet_idle) {
        if (!ctx->ww_was_quiet) {
            /* Wipe scan CNN/frontend/flush/AGC state completely so resumed scan beams
             * never splice pre-idle audio or leak cached flush scores. */
            wakeword_reset_stream(&p->wakeword, pkt->sample_cursor);
            ctx->ww_was_quiet = true;
            ctx->ww_handoff_hops = 0;
            ctx->ww_recent_scan_peak = 0.0;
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
            ctx->ww_recent_scan_peak = 0.0;
        }
        scan_active = (ctx->ww_handoff_hops == 0);
        for (int i = 0; i < STFT_H * B; i++) scan_hop_d[i] = (double)pkt->scan_hop[i];
        ww_rc = wakeword_feed_hop(&p->wakeword, scan_hop_d, STFT_H, scores, &ww_trig);
        double hop_scan_max = 0.0;
        for (int b = 0; b < B; b++) {
            if (scores[b] > hop_scan_max) hop_scan_max = scores[b];
            if (p->wakeword.last_p_mean[b] > hop_scan_max) hop_scan_max = p->wakeword.last_p_mean[b];
        }
        double decayed = ctx->ww_recent_scan_peak * 0.90;
        ctx->ww_recent_scan_peak = (hop_scan_max > decayed) ? hop_scan_max : decayed;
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
     * flags device-played wake words (podcasts/TV/self-replies) down to low listening volumes
     * (-56.5 dBFS ref) so Guard 1 can retire its blind -10.5 dBFS barge-in veto safely. */
    if (pkt->ref_peak_rms > 0.0015 && p->ref_wakeword.model && p->ref_wakeword.model->valid) {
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
         * During active playback (ref_peak_rms > 0.002, > -54 dBFS), require spatial
         * corroboration across two adjacent scan beams (or locked beam + scan support) and
         * two consecutive hops while suppressing reference-channel wake echoes, so single-beam
         * shelf/wall music reflections do not falsely trip near-miss volume ducking. */
        double peak_s = 0.0;
        bool loud_playback = (pkt->ref_peak_rms > 0.002);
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
            if (ww_rc == 2) ctx->m21_trig.ww_trig = ww_trig;
        }
        if (!prev || lww_rc == 2) {
            ctx->m21_trig.has_lww = (prev ? ctx->m21_trig.has_lww : false) || (lww_rc == 2);
            if (lww_rc == 2) ctx->m21_trig.l_ww_trig = l_ww_trig;
        }
        ctx->m21_trig.sample_cursor = pkt->sample_cursor;
        ctx->m21_trig.ref_peak_rms = pkt->ref_peak_rms;
        ctx->m21_trig.bg_frame_count = pkt->bg_frame_count;
        ctx->m21_trig.ww_sw = p->wakeword.cfg.mww_sliding_window_size;
        ctx->m21_trig.ww_stride = (p->wakeword.model && p->wakeword.model->input_stride > 0)
            ? p->wakeword.model->input_stride : 3;
        ctx->m21_trig.ww_th = p->wakeword.cfg.threshold;
        ctx->m21_trig.last_ref_wake_sample = ctx->ww_last_ref_wake_sample;
        ctx->m21_trig.scan_active = scan_active;
        ctx->m21_trig.recent_scan_peak = ctx->ww_recent_scan_peak;
        pthread_mutex_unlock(&ctx->m21_mu);
    }
}

#ifndef FL_LOCKSTEP
static void *async_ww_thread_main(void *arg) {
    AsyncPipelineContext *ctx = (AsyncPipelineContext *)arg;

    while (1) {
        pthread_mutex_lock(&ctx->q12_mu);
        while (ctx->q12_ix.count == 0 && !ctx->q12_closed) {
            pthread_cond_wait(&ctx->q12_cond, &ctx->q12_mu);
        }
        if (ctx->q12_ix.count == 0 && ctx->q12_closed) {
            pthread_mutex_unlock(&ctx->q12_mu);
            break;
        }
        ctx->ww_pkt_scratch = ctx->q12[async_ring_pop(&ctx->q12_ix)];
        pthread_mutex_unlock(&ctx->q12_mu);

        async_ww_handle(ctx, &ctx->ww_pkt_scratch);
    }
    return NULL;
}
#endif

/* Thread 1: kind of the newest publication if Thread 0 has not applied it yet. */
static int async_bg_lock_pending(AsyncPipelineContext *ctx) {
    uint32_t ack = atomic_load_explicit(&ctx->lock_ack_seq, memory_order_acquire);
    return (ack != ctx->bg_lock_seq) ? ctx->bg_lock_kind : ASYNC_LOCK_NONE;
}

/* Thread 1: slot for the next publication, waiting only while Thread 0 copies out of it. */
static AsyncLockSlot *async_bg_lock_slot(AsyncPipelineContext *ctx) {
    uint32_t idx = (ctx->bg_lock_seq + 1u) & 1u;
    while (atomic_load_explicit(&ctx->lock_busy_slot, memory_order_seq_cst) == idx + 1u) {
        sched_yield();
    }
    return &ctx->lock_slot[idx];
}

/* Thread 1: publish the (already filled) next slot. */
static void async_bg_publish_lock(AsyncPipelineContext *ctx, int kind) {
    async_bg_lock_slot(ctx)->kind = kind;
    ctx->bg_lock_seq++;
    ctx->bg_lock_kind = kind;
    atomic_store_explicit(&ctx->lock_pub_seq, ctx->bg_lock_seq, memory_order_seq_cst);
}

/* Thread 1: precompute lock weights for doa straight into the next slot and publish them. */
static void async_bg_publish_lock_payload(AsyncPipelineContext *ctx, const DOAEstimate *doa, int kind) {
    spatial_prepare_lock_payload(&ctx->pipe->spatial, doa, &async_bg_lock_slot(ctx)->pl);
    async_bg_publish_lock(ctx, kind);
}

/* Thread 0: apply the newest lock-state publication (never blocks). Returns true when the
 * locked weights must be re-solved after a covariance blend. */
static bool async_rt_apply_lock(AsyncPipelineContext *ctx, SpatialFrontEnd *s) {
    uint32_t seq = atomic_load_explicit(&ctx->lock_pub_seq, memory_order_seq_cst);
    if (seq == ctx->rt_lock_seq) return false;
    for (;;) {
        atomic_store_explicit(&ctx->lock_busy_slot, (seq & 1u) + 1u, memory_order_seq_cst);
        uint32_t again = atomic_load_explicit(&ctx->lock_pub_seq, memory_order_seq_cst);
        if (again == seq) break;
        seq = again;
    }
    const AsyncLockSlot *sl = &ctx->lock_slot[seq & 1u];
    bool resolve = false;
    switch (sl->kind) {
        case ASYNC_LOCK_COMMIT:
            spatial_apply_lock_payload(s, &sl->pl, false);
            break;
        case ASYNC_LOCK_REBOOT:
            spatial_apply_lock_payload(s, &sl->pl, true);
            break;
        case ASYNC_LOCK_BLEND:
            if (s->is_locked) {
                spatial_blend_locked_cov(s, &sl->pl);
                resolve = true;
            }
            break;
        case ASYNC_LOCK_UNLOCK:
            s->is_locked = false;
            s->on_axis_hangover = 0;
            break;
        default:
            break;
    }
    atomic_store_explicit(&ctx->lock_busy_slot, 0u, memory_order_release);
    ctx->rt_lock_seq = seq;
    atomic_store_explicit(&ctx->lock_ack_seq, seq, memory_order_release);
    return resolve;
}

static LockedTrigger async_locked_trigger(const WakeWordTrigger *wt, int beam_idx, double est_azimuth_deg) {
    LockedTrigger t;
    memset(&t, 0, sizeof(t));
    t.from_flush = wt->from_flush;
    t.wake_score = wt->score;
    t.winning_beam_idx = beam_idx;
    t.est_azimuth_deg = est_azimuth_deg;
    return t;
}

static void async_bg_handle_trigger(AsyncPipelineContext *ctx, const AsyncWWTrigMsg *msg) {
    VoiceIsolationPipeline *p = ctx->pipe;
    SpatialFrontEnd *s = &p->spatial;
    int64_t refr_samps = (int64_t)(p->cfg.wakeword.refractory_s * (double)p->sr);

    bool trig_fired = false;
    bool commit_lock = false;
    LockedTrigger ltrig;
    memset(&ltrig, 0, sizeof(ltrig));
    DOAEstimate doa;
    memset(&doa, 0, sizeof(doa));

    bool ref_wake_veto = (msg->sample_cursor - msg->last_ref_wake_sample) <= (int64_t)(0.65 * (double)p->sr);
    bool scan_veto_lww = false;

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

        doa = spatial_lock_from_wakeword(s, msg->ww_trig.beam_idx, pause_frames);
        const DOAEstimate *doa_rep = &doa;
        bool guard_ok = pipeline_eval_scan_guards(
            s, &p->cfg, &msg->ww_trig, &doa,
            ctx->bg_is_locked, &ctx->bg_last_doa, msg->ref_peak_rms,
            msg->ww_th, ref_wake_veto,
            &commit_lock, &doa_rep, &scan_veto_lww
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
            ctx->bg_last_wake_sample = msg->sample_cursor;
            ltrig = async_locked_trigger(&msg->ww_trig, msg->ww_trig.beam_idx, doa_rep->azimuth_deg);
            trig_fired = true;
        }
    }

    /* Fallback: Dedicated Locked-Target Beam (or quiet-idle omni beam) Wake-Word Trigger.
     * Never bypass a Guard 1/2 scan veto; while all 8 scan beams are warm & active, require
     * scan-beam corroboration so RES-gated residual echo or a stale locked beam cannot fire alone. */
    if (!trig_fired
        && !ref_wake_veto
        && !scan_veto_lww
        && msg->has_lww
        && (msg->sample_cursor - ctx->bg_last_any_trigger_sample) >= refr_samps) {
        double ref_peak_db = 20.0 * log10(msg->ref_peak_rms + 1e-12);
        double min_scan_corr = (ref_peak_db > -56.0) ? 0.45 : 0.35;
        bool scan_corroborated = !msg->scan_active || (msg->recent_scan_peak >= min_scan_corr);
        if (ctx->bg_is_locked
            && scan_corroborated
            && ref_peak_db <= -3.0
            && (ref_peak_db <= -40.0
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
            ctx->bg_last_wake_sample = msg->sample_cursor;
            ltrig = async_locked_trigger(&msg->l_ww_trig, -1, prev->azimuth_deg);
            trig_fired = true;
        } else if (!ctx->bg_is_locked && !msg->scan_active && ref_peak_db <= -28.0) {
            doa = spatial_lock_from_external_trigger(s);
            if (doa.confidence >= 0.16) {
                commit_lock = true;
                ctx->bg_is_locked = true;
                ctx->bg_last_doa = doa;
            }
            ctx->bg_last_any_trigger_sample = msg->sample_cursor;
            ctx->bg_last_lock_activity_sample = msg->sample_cursor;
            ctx->bg_last_wake_sample = msg->sample_cursor;
            ltrig = async_locked_trigger(&msg->l_ww_trig, -1, doa.azimuth_deg);
            trig_fired = true;
        }
    }
    if (!trig_fired && msg->has_lww) {
        pthread_mutex_lock(&ctx->m21_mu);
        ctx->reset_lww_refractory = true;
        pthread_mutex_unlock(&ctx->m21_mu);
    }

    if (trig_fired) {
        /* Publish the lock before the trigger so Thread 0 never reports a wake whose lock it
         * cannot see yet. */
        if (commit_lock) async_bg_publish_lock_payload(ctx, &doa, ASYNC_LOCK_COMMIT);
        pthread_mutex_lock(&ctx->m10_mu);
        ctx->pending_trig = ltrig;
        ctx->has_pending_trig = true;
        ctx->bg_freeze_until_sample = msg->sample_cursor + (int64_t)(p->cfg.freeze_bg_after_wake_s * (double)p->sr);
        pthread_mutex_unlock(&ctx->m10_mu);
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

    /* Thread 0 regime-shift bootstrap, external force-lock pulse, and stale-lock expiry,
     * solved here off the RT thread. A pending (unapplied) COMMIT/REBOOT is never superseded
     * by a REBOOT, BLEND, or UNLOCK. */
    int boot_req = pkt->boot_req;
    int pend = async_bg_lock_pending(ctx);
    bool lock_pending = (pend == ASYNC_LOCK_COMMIT || pend == ASYNC_LOCK_REBOOT);
    bool published = false;
    bool force_freeze = false;
    if (ctx->bg_is_locked && pkt->on_axis_hangover > 0) {
        ctx->bg_last_lock_activity_sample = pkt->sample_cursor;
    }
    if (pkt->force_lock) {
        DOAEstimate fdoa = spatial_lock_from_external_trigger(s);
        if (fdoa.confidence >= 0.16) {
            ctx->bg_is_locked = true;
            ctx->bg_last_doa = fdoa;
            ctx->bg_last_lock_activity_sample = pkt->sample_cursor;
            ctx->bg_last_wake_sample = pkt->sample_cursor;
            async_bg_publish_lock_payload(ctx, &fdoa, ASYNC_LOCK_COMMIT);
            published = force_freeze = true;
            fprintf(stderr, "[LOCK-EXT] doa=%.1f conf=%.3f\n", fdoa.azimuth_deg, fdoa.confidence);
        }
    } else if (ctx->bg_is_locked && !pkt->freeze_bg &&
               ((pkt->quiet_idle && pkt->ref_peak_rms < 0.0015 &&
                 (pkt->sample_cursor - ctx->bg_last_lock_activity_sample) >= (int64_t)15 * p->sr) ||
                (pkt->ref_peak_rms < 0.0015 &&
                 ((pkt->on_axis_hangover == 0 &&
                   (pkt->sample_cursor - ctx->bg_last_wake_sample) >= (int64_t)30 * p->sr &&
                   (pkt->sample_cursor - ctx->bg_last_lock_activity_sample) >= (int64_t)15 * p->sr) ||
                  (pkt->sample_cursor - ctx->bg_last_wake_sample) >= (int64_t)45 * p->sr)) ||
                (pkt->ref_peak_rms >= 0.0015 &&
                 (pkt->sample_cursor - ctx->bg_last_wake_sample) >= (int64_t)60 * p->sr))) {
        /* Expire stale spatial locks: 15 s in quiet idle, 30-45 s in non-silent idle rooms
         * (so ambient chatter cannot pin a stale lock indefinitely), and 60 s during continuous
         * playback without a wake. */
        ctx->bg_is_locked = false;
        if (!lock_pending) {
            async_bg_publish_lock(ctx, ASYNC_LOCK_UNLOCK);
            published = true;
        }
    } else if (boot_req == 1 && ctx->bg_is_locked) {
        if (!lock_pending) {
            async_bg_publish_lock_payload(ctx, &ctx->bg_last_doa, ASYNC_LOCK_REBOOT);
            published = true;
        }
    }
    if (!published && boot_req == 2 && ctx->bg_is_locked && !lock_pending && pend != ASYNC_LOCK_UNLOCK) {
        spatial_copy_locked_cov(s, &async_bg_lock_slot(ctx)->pl);
        async_bg_publish_lock(ctx, ASYNC_LOCK_BLEND);
    }

    /* Publish BG scalars (& w_omni) to Thread 0 */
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
    if (force_freeze) {
        ctx->bg_freeze_until_sample = pkt->sample_cursor
            + (int64_t)(p->cfg.freeze_bg_after_wake_s * (double)p->sr);
    }
    pthread_mutex_unlock(&ctx->m10_mu);

    /* Push 8 scan beams + target_raw to Thread 2 (microWakeWord) only when wake detection is enabled */
    if (atomic_load_explicit(&ctx->ctrl_enable_wake, memory_order_relaxed) &&
        !atomic_load_explicit(&ctx->ctrl_model_error, memory_order_relaxed)) {
        pthread_mutex_lock(&ctx->q12_mu);
        bool dropped;
        AsyncWWPacket *wp = &ctx->q12[async_ring_push(&ctx->q12_ix, &dropped)];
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
        while (ctx->q01_ix.count == 0 && !ctx->q01_closed) {
            pthread_cond_wait(&ctx->q01_cond, &ctx->q01_mu);
        }
        if (ctx->q01_ix.count == 0 && ctx->q01_closed) {
            pthread_mutex_unlock(&ctx->q01_mu);
            break;
        }
        ctx->bg_pkt_scratch = ctx->q01[async_ring_pop(&ctx->q01_ix)];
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
    ctx->bg_last_wake_sample = -(int64_t)10 * pipe->sr;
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
        while (ctx->q01_ix.count > 0) {
            ctx->bg_pkt_scratch = ctx->q01[async_ring_pop(&ctx->q01_ix)];
            async_bg_handle(ctx, &ctx->bg_pkt_scratch);
            did = true;
        }
        while (ctx->q12_ix.count > 0) {
            ctx->ww_pkt_scratch = ctx->q12[async_ring_pop(&ctx->q12_ix)];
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

    if (ctx->q01_ix.drops > 0 || ctx->q12_ix.drops > 0) {
        fprintf(stderr, "asp-async: bg_drops=%u ww_drops=%u\n", ctx->q01_ix.drops, ctx->q12_ix.drops);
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

    /* 1. Pull the latest lightweight BG snapshot & any Trigger, then the newest lock-state
     * change (read after the mailbox: a visible trigger implies its lock is visible too). */
    bool trig_fired = false;
    pthread_mutex_lock(&ctx->m10_mu);
    int64_t bg_updates_snap = ctx->bg_updates_snap;
    int64_t echo_resid_updates_snap = ctx->echo_resid_updates_snap;
    double tr_bg_sb_snap = ctx->tr_bg_sb_snap;
    int64_t bg_freeze_until = ctx->bg_freeze_until_sample;
    ctx->rt_passive_doa_deg = ctx->passive_doa_deg_snap;
    ctx->rt_passive_doa_valid = ctx->passive_doa_valid_snap;
    if (ctx->w_omni_gen != ctx->rt_w_omni_gen) {
        memcpy(ctx->rt_w_omni, ctx->w_omni_snap, sizeof(ctx->rt_w_omni));
        ctx->rt_w_omni_gen = ctx->w_omni_gen;
    }
    if (ctx->has_pending_trig) {
        if (trig_out) *trig_out = ctx->pending_trig;
        ctx->has_pending_trig = false;
        trig_fired = true;
    }
    pthread_mutex_unlock(&ctx->m10_mu);
    if (async_rt_apply_lock(ctx, s)) {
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
    bool dropped;
    AsyncHopPacket *hp = &ctx->q01[async_ring_push(&ctx->q01_ix, &dropped)];
    /* A dropped force-lock pulse rides on the newest packet. */
    bool carry_force_lock = force_lock || (dropped && hp->force_lock);
    uint32_t cur_q01_drops = ctx->q01_ix.drops;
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
    pthread_cond_signal(&ctx->q01_cond);
    pthread_mutex_unlock(&ctx->q01_mu);

    if (++ctx->drop_log_hops >= 312u) {
        ctx->drop_log_hops = 0;
        uint32_t cur_q12_drops = 0;
        pthread_mutex_lock(&ctx->q12_mu);
        cur_q12_drops = ctx->q12_ix.drops;
        pthread_mutex_unlock(&ctx->q12_mu);
        if (cur_q01_drops != ctx->last_logged_q01_drops || cur_q12_drops != ctx->last_logged_q12_drops) {
            ctx->last_logged_q01_drops = cur_q01_drops;
            ctx->last_logged_q12_drops = cur_q12_drops;
            fprintf(stderr, "asp-async: drops bg=%u ww=%u\n", cur_q01_drops, cur_q12_drops);
        }
    }

    /* 6. Stage 6: Causal output 115 Hz sub-bass HPF + AGC.
     * During idle playback (down to low listening volumes > -56.5 dBFS ref) without active
     * wake/on-axis speech, widen floor_headroom and cap idle gain (+36 dB internal / +16 dB net)
     * so residual echo stays ~-40 dBFS instead of tripping downstream stop/VAD detectors,
     * while full gain engages immediately on wake or on-axis speech. */
    double target_clean[STFT_H];
    hpf2_process_interleaved(&p->out_hp, target_raw, target_clean, STFT_H);
    if (p->cfg.enable_output_agc) {
        bool echo_idle_agc = (p->ref_peak_rms > 0.0015) && !freeze_bg && (s->on_axis_hangover == 0);
        agc_process_block_ex(&p->out_agc, target_clean, iso_agc_out, STFT_H, (double)STFT_H,
                             echo_idle_agc ? 10.0 : 0.0,
                             echo_idle_agc ? 63.1 : 0.0);
    } else {
        for (int i = 0; i < STFT_H; i++) iso_agc_out[i] = (float)target_clean[i];
    }
#ifdef FL_LOCKSTEP
    async_lockstep_drain(ctx);
#endif
    return trig_fired;
}

#endif /* ECHO_ASYNC_PIPELINE_C */
