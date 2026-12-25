/*
 * crown_dsp.h — Malloc-free 48 kHz stereo playback DSP for Echo Show 8 1st Gen (crown).
 *
 * Signal order (stereo double precision, N = 384-sample / 8.0 ms frames,
 * independent stereo L/R output to MT8163 AFE -> RT5616):
 *   1. Master Volume (continuous C1 perceptual curve, 5 ms exponential ramp)
 *   2. UserEQ (4 RBJ shelves, +/-6 dB) + SpeechCut (-9 dB @ 400 Hz low shelf)
 *   3. Continuous VolEQ (4-biquad RBJ: loudness shelves + sliding HPF, 20 ms level glide)
 *   4. 6-Section Parametric DriverEQ (conservative stereo 2" dual-driver baseline:
 *      55 Hz protective 4th-order HPF + gentle baffle-step/presence compensation;
 *      initial baseline ready for on-unit acoustic measurement)
 *   5. 4-Band Stereo-Linked MBLimiter (LR4 80/220/4000 Hz, 96-sample linear LA,
 *      hold 3/4/1/1 frames, approach release) + Thermal caps (0 / -2 / -4 / -8 dB)
 *   6. Stereo-Linked Fullband Limiter DriverFBL_LR (-0.5 dBFS, 96-sample linear LA,
 *      3-frame hold, 4 ms release) + Thermal caps (0 / -2 / -4 / -8 dB)
 *   7. Independent stereo L/R clamp written to S24_LE I2S slots
 *      (24-bit signed right-aligned in 32-bit int32_t, [-8388608, 8388607]).
 */
#ifndef CROWN_DSP_H
#define CROWN_DSP_H

#include "edsp_core.h"

#define CROWN_DSP_RATE        48000
#define CROWN_DSP_FRAME       384 /* 8.0 ms processing frame @ 48 kHz */
#define CROWN_DSP_LA          96  /* 2.0 ms look-ahead (MBL and FBL) */
#define CROWN_DSP_VOLEQ_SECS  4
#define CROWN_DSP_DRIVER_SECS 6

_Static_assert(CROWN_DSP_FRAME <= EDSP_MAX_FRAME, "frame exceeds EDSP_MAX_FRAME");
_Static_assert(CROWN_DSP_LA <= EDSP_MAX_LA, "look-ahead exceeds EDSP_MAX_LA");

typedef struct {
	double sample_rate;

	/* Master volume gain (linear), target, and per-sample ramp coefficient. */
	double vol_gain;
	double vol_target;
	double vol_ramp_co;

	edsp_ctl_t ctl;

	edsp_biquad2_t usereq[EDSP_USEREQ_SECS];
	edsp_biquad2_t voleq[CROWN_DSP_VOLEQ_SECS];
	edsp_biquad2_t driver[CROWN_DSP_DRIVER_SECS];

	edsp_xover4_t  lim_xover;
	edsp_limiter_t band_lim[EDSP_BANDS];
	edsp_limiter_t full_lim;

	edsp_io_lr_t io;

	/* Frame scratch kept off the RT stack. */
	_Alignas(16) edsp_lr_t frame_lr[CROWN_DSP_FRAME];
	_Alignas(16) edsp_lr_t band_lr[EDSP_BANDS * CROWN_DSP_FRAME];
	_Alignas(16) edsp_lr_t lim_scratch[CROWN_DSP_FRAME];
} crown_dsp_t;

/* Continuous perceptual volume curve: x in [0, 1] -> gain in dB (-INFINITY at 0, 0 at 1). */
double crown_volume_db(float x);

/* Continuous volume percent: x in [0, 1] -> level in [0, 100]. */
double crown_volume_pct(float x);

/* Smooth C1 staircase level for VolEQ gliding continuously across dial positions [10, 100]. */
double crown_voleq_eff_level(float x);

/* Initialize DSP state at sample_rate (48000 Hz) with default parameters. */
void crown_dsp_init(crown_dsp_t *d, double sample_rate);

/* Clear all filter histories, dynamics envelopes, and framing FIFOs (call on prepare/XRUN). */
void crown_dsp_reset(crown_dsp_t *d);

/* Update DSP parameters from shared control snapshot and resolved thermal tier (0..3). */
void crown_dsp_apply_state(crown_dsp_t *d, const echo_dsp_state_t *st, int thermal_tier);

/* Process interleaved stereo S16_LE -> interleaved stereo S24_LE (right-aligned in int32_t). */
void crown_dsp_process_s16_to_s24(crown_dsp_t *d, const int16_t *in_lr, int32_t *out_lr, size_t frames);

/* Process interleaved stereo S32_LE -> interleaved stereo S24_LE (right-aligned in int32_t). */
void crown_dsp_process_s32_to_s24(crown_dsp_t *d, const int32_t *in_lr, int32_t *out_lr, size_t frames);

/* Process interleaved stereo float [-1, 1] -> interleaved stereo float [-1, 1] (for tests & tools). */
void crown_dsp_process_f32(crown_dsp_t *d, const float *in_lr, float *out_lr, size_t frames);

#endif /* CROWN_DSP_H */
