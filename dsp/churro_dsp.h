/*
 * churro_dsp.h — Malloc-free 48 kHz playback DSP for Echo Pop (churro).
 *
 * Signal order (stereo double precision, N = 384-sample / 8.0 ms frames,
 * summed to mono PBTL 0.5*(L+R) at the output):
 *   1. Master Volume (fitted softplus-knee curve, 5 ms exponential ramp)
 *   2. UserEQ (4 RBJ shelves, +/-6 dB) + SpeechCut (-9 dB @ 400 Hz low shelf)
 *   3. 4-Band MBCompressor (LR4 70/200/5000 Hz, mean-square power, 2:1 @ -5 dB, 192-sample ramp)
 *   4. Continuous VolEQ (fixed 4-biquad RBJ incl. sliding HPF, 20 ms level glide)
 *   5. 12-Section Parametric DriverEQ (RBJ, double-precision TDF-II)
 *   6. 4-Band MBLimiter (LR4 70/165/4000 Hz, 96-sample linear LA, hold 3/8/1/1, history-min release)
 *      + Thermal throttling (absolute dB caps: cool / -3 / -8 / -15 dB)
 *   7. Fullband Limiter (-1.0 dBFS, 96-sample linear LA, 3-frame hold, 4 ms release)
 *      + Thermal throttling
 *   8. Mono Downmix: 0.5*(L+R) written identically to L and R S32_LE I2S slots.
 */
#ifndef CHURRO_DSP_H
#define CHURRO_DSP_H

#include "edsp_core.h"

#define CHURRO_DSP_RATE          48000
#define CHURRO_DSP_FRAME         384   /* 8.0 ms processing frame @ 48 kHz */
#define CHURRO_DSP_LA            96    /* 2.0 ms look-ahead (MBL and FBL) */
#define CHURRO_DSP_DRIVER_SECS   12
#define CHURRO_DSP_VOLEQ_SECS    4

_Static_assert(CHURRO_DSP_FRAME <= EDSP_MAX_FRAME, "frame exceeds EDSP_MAX_FRAME");
_Static_assert(CHURRO_DSP_LA <= EDSP_MAX_LA, "look-ahead exceeds EDSP_MAX_LA");

typedef struct {
	double thresh_pow;  /* 10^(thresh_db / 10) */
	double thresh_db;
	double slope;       /* 0.05 * (1 - 1/ratio) */
	double att_co;      /* per-frame: 1 - 0.37^(N / (att_ms * fs/1000)) */
	double rel_co;      /* per-frame: 1 - 0.37^(N / (rel_ms * fs/1000)) */
	double power;       /* smoothed mean-square power */
	double prev_gain;   /* previous frame's linear gain (for the 192-sample ramp) */
} churro_comp_band_t;

typedef struct {
	edsp_xover4_t      xover;
	churro_comp_band_t band[EDSP_BANDS];
} churro_mbcomp_t;

typedef struct {
	double sample_rate;

	/* Master volume gain (linear), target, and per-sample ramp coefficient. */
	double vol_gain;
	double vol_target;
	double vol_ramp_co;

	edsp_ctl_t ctl;

	edsp_biquad2_t  usereq[EDSP_USEREQ_SECS];
	churro_mbcomp_t mbcomp;
	edsp_biquad2_t  voleq[CHURRO_DSP_VOLEQ_SECS];
	edsp_biquad2_t  driver[CHURRO_DSP_DRIVER_SECS];

	edsp_xover4_t  lim_xover;
	edsp_limiter_t band_lim[EDSP_BANDS];
	edsp_limiter_t full_lim;

	edsp_io_t io;

	/* Frame scratch kept off the RT stack. */
	_Alignas(16) edsp_lr_t frame_lr[CHURRO_DSP_FRAME];
	_Alignas(16) edsp_lr_t band_lr[EDSP_BANDS * CHURRO_DSP_FRAME];
	_Alignas(16) edsp_lr_t lim_scratch[CHURRO_DSP_FRAME];
} churro_dsp_t;

/* Continuous fitted volume curve: x in [0, 1] -> gain in dB (-INFINITY at 0, 0 at 1). */
double churro_volume_db(float x);

/* Continuous fitted volume percent: x in [0, 1] -> level in [0, 100]. */
double churro_volume_pct(float x);

/* Smooth C1 staircase level for VolEQ gliding continuously across dial positions [10, 100]. */
double churro_voleq_eff_level(float x);

/* Initialize DSP state at sample_rate (48000 Hz) with default parameters. */
void churro_dsp_init(churro_dsp_t *d, double sample_rate);

/* Clear all filter histories, dynamics envelopes, and framing FIFOs (call on prepare/XRUN). */
void churro_dsp_reset(churro_dsp_t *d);

/* Update DSP parameters from shared control snapshot and resolved thermal tier (0..3). */
void churro_dsp_apply_state(churro_dsp_t *d, const echo_dsp_state_t *st, int thermal_tier);

/* Process interleaved stereo S16_LE -> interleaved stereo S32_LE (PBTL mono in both slots). */
void churro_dsp_process_s16_to_s32(churro_dsp_t *d, const int16_t *in_lr, int32_t *out_lr, size_t frames);

/* Process interleaved stereo S32_LE -> interleaved stereo S32_LE (PBTL mono in both slots). */
void churro_dsp_process_s32_to_s32(churro_dsp_t *d, const int32_t *in_lr, int32_t *out_lr, size_t frames);

/* Process interleaved stereo float [-1, 1] -> mono float [-1, 1] (for tests & tools). */
void churro_dsp_process_f32(churro_dsp_t *d, const float *in_lr, float *out_mono, size_t frames);

#endif /* CHURRO_DSP_H */
