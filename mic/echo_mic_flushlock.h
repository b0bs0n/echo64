/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * echo_mic_flushlock.h — In-process FlushLock v2 voice isolation & wake engine for echo-micd.
 *
 * Runs the 3-thread NEON-accelerated FlushLock v2 pipeline directly inside echo-micd
 * (Kalman PBFDAF + Hammerstein NL-AEC, causal RLS-WPE, 4-tap convolutional WPD beamformer,
 * quiet-room 1-MWW / noisy 8-9-MWW idle gate, speech-gated float64 leveler, and dynamic
 * microWakeWord v2 .tflite hot-swap) for both cannoli (Dot 5) and churro (Echo Pop).
 */
#ifndef ECHO_MIC_FLUSHLOCK_H
#define ECHO_MIC_FLUSHLOCK_H

#include "echo_mic_abi.h"

#include <stddef.h>
#include <stdint.h>

typedef struct {
	int      enable_wake;
	int      aec_adapt;
	int      muted;
	int      force_lock;      /* one-shot directional lock pulse */
	int      leveling;
	int      mic_gain_db;     /* hardware PGA gain 0..59 dB */
	float    wake_threshold;  /* 0 = model/engine default, else (0, 1] */
} echo_mic_fl_ctrl_t;

typedef struct {
	uint32_t clean_flags;     /* ECHO_MIC_CLN_* bitmask */
	float    score;
	float    doa_deg;
	float    gain_db;
	uint32_t model_err_gen;   /* non-zero when ECHO_MIC_CLN_MODEL_ERR is set */
} echo_mic_fl_out_t;

/* Initialize global in-process FlushLock v2 engine (MAX_MICS=3) for board_id (CANNOLI/CHURRO). */
int  echo_mic_fl_init(uint32_t board_id);
void echo_mic_fl_deinit(void);

/* Reset transient hop/OLA/HPF queues (e.g. after capture discontinuity) without wiping R_bg. */
void echo_mic_fl_reset_queues(void);

/*
 * Hot-load a heap-allocated .tflite model buffer, taking ownership of owned_buf
 * (freed immediately on parse error or automatically when replaced/unloaded/stopped).
 */
void echo_mic_fl_load_model(uint32_t model_gen, uint8_t *owned_buf, uint32_t len,
			    uint32_t sliding_window);
void echo_mic_fl_unload_model(void);

/* Process one 20 ms (320-sample @ 16 kHz) 3-mic + mono-ref block into clean mono S16_LE. */
void echo_mic_fl_process(const double mics_320[ECHO_MIC_CLEAN_BLOCK * ECHO_MIC_RAW_MICS],
			 const double ref_320[ECHO_MIC_CLEAN_BLOCK],
			 int ref_valid,
			 const echo_mic_fl_ctrl_t *ctrl,
			 int16_t out_s16[ECHO_MIC_CLEAN_BLOCK],
			 echo_mic_fl_out_t *out_meta);

#endif /* ECHO_MIC_FLUSHLOCK_H */
