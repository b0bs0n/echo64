/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * echo_mic_flushlock.h — Single-threaded, state-free synchronous FlushLock voice isolation &
 *                        wake engine for echo-micd.
 *
 * Processes 20 ms (320-sample @ 16 kHz) 3-mic + mono-ref blocks in two exact 10 ms (160-sample)
 * steps with zero worker threads, mutexes, FIFO remainder queues, or discrete lock state machines:
 *   - Multi-channel Kalman PBFDAF + volume-invariant physical Hammerstein NL-AEC (N=512, B=160)
 *   - 4x COLA zero-padded STFT (W=640, N=1024, H=160; 30 ms algorithmic latency)
 *   - Shared WNG-bounded 6x6 2-tap (40 ms lag) WPD MVDR scan/target beamformers
 *   - Closed-form 3x3 Cholesky Whitened Capon DOA + continuous exponential directional focus
 *   - 1-Conformer STFT SNR-selected LiveKit wake engine (.lkww) with 9-beam microWakeWord v2
 *     (.tflite) fallback and hot-swap
 */
#ifndef ECHO_MIC_FLUSHLOCK_H
#define ECHO_MIC_FLUSHLOCK_H

#include "echo_mic_abi.h"

#include <stddef.h>
#include <stdint.h>

typedef struct {
    int enable_wake;
    int aec_adapt;
    int muted;
    int force_lock; /* one-shot directional lock pulse */
    int leveling;
    int mic_gain_db;      /* hardware PGA gain 0..59 dB */
    float wake_threshold; /* 0 = model/engine default, else (0, 1] */
} echo_mic_fl_ctrl_t;

typedef struct {
    uint32_t clean_flags; /* ECHO_MIC_CLN_* bitmask */
    float score;
    float doa_deg;
    float gain_db;
    uint32_t model_err_gen; /* non-zero when ECHO_MIC_CLN_MODEL_ERR is set */
} echo_mic_fl_out_t;

/* Initialize global in-process FlushLock engine (MAX_MICS=3) for board_id (CANNOLI/CHURRO). */
int echo_mic_fl_init(uint32_t board_id);
void echo_mic_fl_deinit(void);

/* Reset transient hop/OLA/HPF buffers (e.g. after capture discontinuity) without wiping R_cov. */
void echo_mic_fl_reset_queues(void);

/*
 * Hot-load a heap-allocated .tflite or .lkww model buffer, taking ownership of owned_buf
 * (freed immediately on parse error or automatically when replaced/unloaded/stopped).
 *
 * Callers with a separate control thread should call echo_mic_fl_prepare_model() off the
 * audio thread and hand the prepared handle to echo_mic_fl_install_prepared() on the audio
 * thread so heavy parsing and silence warmup never stall capture.
 */
typedef struct echo_mic_fl_prepared echo_mic_fl_prepared_t;

echo_mic_fl_prepared_t *echo_mic_fl_prepare_model(uint8_t *owned_buf, uint32_t len,
                                                  uint32_t sliding_window);
void echo_mic_fl_free_prepared(echo_mic_fl_prepared_t *prep);
void echo_mic_fl_install_prepared(uint32_t model_gen, echo_mic_fl_prepared_t *prep);

void echo_mic_fl_load_model(uint32_t model_gen, uint8_t *owned_buf, uint32_t len,
                            uint32_t sliding_window);
void echo_mic_fl_unload_model(void);

/* Process one 20 ms (320-sample @ 16 kHz) 3-mic + mono-ref block into clean mono S16_LE. */
void echo_mic_fl_process(const double mics_320[ECHO_MIC_CLEAN_BLOCK * ECHO_MIC_RAW_MICS],
                         const double ref_320[ECHO_MIC_CLEAN_BLOCK], int ref_valid,
                         const echo_mic_fl_ctrl_t *ctrl, int16_t out_s16[ECHO_MIC_CLEAN_BLOCK],
                         echo_mic_fl_out_t *out_meta);

#endif /* ECHO_MIC_FLUSHLOCK_H */
