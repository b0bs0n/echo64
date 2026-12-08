/*
 * cannoli_dsp.h — Malloc-free 96 kHz playback DSP for Echo Dot 5th Gen (cannoli).
 *
 * Signal order (stereo double precision, N = 768-sample / 8.0 ms frames, summed
 * to mono 0.5*(L+R) after the limiters, with an optional post-FBL ultrasound tone):
 *   1. Master Volume (C1 Fritsch-Butland monotone Hermite curve, 8 ms linear ramp)
 *   2. UserEQ (4 RBJ shelves, +/-6 dB) + SpeechCut (-9 dB @ 400 Hz low shelf)
 *   3. Continuous VolEQ (2 RBJ shelves fitted at 96 kHz, smooth C1 staircase level)
 *   4. 10-Section RBJ DriverEQ (96 kHz native)
 *   5. 4-Band MBLimiter (LR4 200/900/5000 Hz, 192-sample LA, 0 hold, 500/300/200/200 ms rel)
 *      + Thermal throttling (absolute dB caps: cool / -2 / -3 / -5 dB)
 *   6. Fullband Limiter (-0.1 dBFS, 96-sample LA, 3-frame hold, 8 ms rel)
 *      + Thermal throttling + USPD headroom (-2.23 / -1.5 / -1.0 dB while ultrasound plays)
 *   7. Mono Downmix 0.5*(L+R)
 *   8. Optional Post-FBL Ultrasound Presence Tone (24..44 kHz, 20 ms fade, headroom-matched)
 *      -> Clamped [-1, +1] S16_LE written identically to both L and R ETDM2 slots.
 */
#ifndef CANNOLI_DSP_H
#define CANNOLI_DSP_H

#include "edsp_core.h"

#define CANNOLI_DSP_RATE        96000
#define CANNOLI_DSP_FRAME       768   /* 8.0 ms processing frame @ 96 kHz */
#define CANNOLI_DSP_MBL_LA      192   /* 2.0 ms MBL look-ahead */
#define CANNOLI_DSP_FBL_LA      96    /* 1.0 ms FBL look-ahead */
#define CANNOLI_DSP_DRIVER_SECS 10
#define CANNOLI_DSP_VOLEQ_SECS  2
#define CANNOLI_VOL_STEPS       30

_Static_assert(CANNOLI_DSP_FRAME <= EDSP_MAX_FRAME, "frame exceeds EDSP_MAX_FRAME");
_Static_assert(CANNOLI_DSP_MBL_LA <= EDSP_MAX_LA, "look-ahead exceeds EDSP_MAX_LA");

typedef struct {
	double sample_rate;

	/* Precomputed Fritsch-Butland volume curve. */
	double vol_y[CANNOLI_VOL_STEPS + 1];
	double vol_d[CANNOLI_VOL_STEPS + 1];
	double vol_nexp;

	/* Master volume gain (linear) and its per-frame ramp target. */
	double vol_gain;
	double vol_target;

	edsp_ctl_t ctl;

	/* Post-FBL ultrasound oscillator and 20 ms fade. */
	uint32_t us_want_hz;
	uint32_t us_cur_hz;
	bool     us_fbl_active; /* FBL headroom throttle engaged */
	double   us_target_amp;
	double   us_gain;
	double   us_fade_alpha;
	double   us_phase;
	double   us_phase_inc;

	edsp_biquad2_t usereq[EDSP_USEREQ_SECS];
	edsp_biquad2_t voleq[CANNOLI_DSP_VOLEQ_SECS];
	edsp_biquad2_t driver[CANNOLI_DSP_DRIVER_SECS];

	edsp_xover4_t  lim_xover;
	edsp_limiter_t band_lim[EDSP_BANDS];
	edsp_limiter_t full_lim;

	edsp_io_t io;

	/* Frame scratch kept off the RT stack. */
	_Alignas(16) edsp_lr_t frame_lr[CANNOLI_DSP_FRAME];
	_Alignas(16) edsp_lr_t band_lr[EDSP_BANDS * CANNOLI_DSP_FRAME];
	_Alignas(16) edsp_lr_t lim_scratch[CANNOLI_DSP_FRAME];
} cannoli_dsp_t;

/* Continuous C1 Fritsch-Butland volume curve: x in [0, 1] -> gain in dB (-INFINITY at 0, 0 at 1). */
double cannoli_volume_db(float x);

/* Continuous C1 volume percent: x in [0, 1] -> level in [0, 100]. */
double cannoli_volume_pct(float x);

/* Smooth C1 staircase level for VolEQ gliding continuously across dial positions [10, 100]. */
double cannoli_voleq_eff_level(float x);

/* Initialize DSP state at sample_rate (96000 Hz) with default parameters. */
void cannoli_dsp_init(cannoli_dsp_t *d, double sample_rate);

/* Clear all filter histories, dynamics envelopes, ultrasound fade, and framing FIFOs. */
void cannoli_dsp_reset(cannoli_dsp_t *d);

/* Update DSP parameters from shared control snapshot and resolved thermal tier (0..3). */
void cannoli_dsp_apply_state(cannoli_dsp_t *d, const echo_dsp_state_t *st, int thermal_tier);

/* Process interleaved stereo S16_LE -> interleaved stereo S16_LE (mono duplicated to both slots). */
void cannoli_dsp_process_s16_to_s16(cannoli_dsp_t *d, const int16_t *in_lr, int16_t *out_lr, size_t frames);

/* Process interleaved stereo S32_LE -> interleaved stereo S16_LE (mono duplicated to both slots). */
void cannoli_dsp_process_s32_to_s16(cannoli_dsp_t *d, const int32_t *in_lr, int16_t *out_lr, size_t frames);

/* Process interleaved stereo float [-1, 1] -> mono float [-1, 1] (for tests & tools). */
void cannoli_dsp_process_f32(cannoli_dsp_t *d, const float *in_lr, float *out_mono, size_t frames);

#endif /* CANNOLI_DSP_H */
