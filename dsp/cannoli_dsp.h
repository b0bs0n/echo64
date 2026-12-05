/*
 * cannoli_dsp.h — Self-contained, malloc-free 96 kHz playback DSP for Echo Dot 5th Gen (cannoli).
 *
 * Signal order (stereo 2-ch double-precision NEON processing, N = 768-sample / 8.0 ms frames,
 * summed to mono 0.5*(L+R) after limiters, with optional post-FBL ultrasound presence tone):
 *   1. Smooth Master Volume (C1 Fritsch-Butland monotone Hermite curve, 8 ms linear ramp)
 *   2. UserEQ (4 RBJ shelves, +/-6 dB) + SpeechCut (-9 dB @ 400 Hz low shelf)
 *   3. Continuous Click-Free VolEQ (2 RBJ shelves fitted at 96 kHz, smooth C1 staircase L_eff(x))
 *   4. Clean-Room 10-Section RBJ DriverEQ (96 kHz native)
 *   5. 4-Band MBLimiter (LR4 200/900/5000 Hz, 2 ms = 192-sample LA, 0 hold, 500/300/200/200 ms rel)
 *      + Thermal throttling (absolute dB caps: cool / -2 / -3 / -5 dB)
 *   6. Fullband Limiter (-0.1 dBFS, 1 ms = 96-sample LA, 24 ms = 3-frame hold, 8 ms rel)
 *      + Thermal throttling + USPD FBL throttling (-2.23 / -1.5 / -1.0 dB when ultrasound active)
 *   7. Mono Downmix: 0.5*(L+R)
 *   8. Optional Post-FBL Ultrasound Presence Tone (24..44 kHz, 20 ms fade, headroom-matched)
 *      -> Clamped [-1, +1] S16_LE written identically to both L and R ETDM2 slots.
 *
 * All filter histories, 768-frame buffers, and look-ahead delays live statically
 * inside cannoli_dsp_t with zero runtime heap allocations.
 */
#ifndef CANNOLI_DSP_H
#define CANNOLI_DSP_H

#include "echo_dsp_ctl.h"

#include <stddef.h>
#include <stdint.h>

#define CANNOLI_DSP_RATE        96000
#define CANNOLI_DSP_CH          2
#define CANNOLI_DSP_FRAME       768   /* 8.0 ms processing frame @ 96 kHz */
#define CANNOLI_DSP_MBL_LA      192   /* 2.0 ms MBL look-ahead @ 96 kHz */
#define CANNOLI_DSP_FBL_LA      96    /* 1.0 ms FBL look-ahead @ 96 kHz */
#define CANNOLI_DSP_MAX_LA      192
#define CANNOLI_DSP_MAX_HIST    8     /* >= max(H)+1 (FBL H = 3 -> 4) */
#define CANNOLI_DSP_DRIVER_SECS 10
#define CANNOLI_DSP_VOLEQ_SECS  2
#define CANNOLI_DSP_USEREQ_SECS 5     /* bass + mid(2) + treble + speech_cut */
#define CANNOLI_DSP_BANDS       4
#define CANNOLI_VOL_STEPS       30

/* Stereo TDF-II biquad sharing identical coefficients for L and R (NEON float64x2_t ready). */
typedef struct {
	double b0, b1, b2, a1, a2;
	_Alignas(16) double z1[CANNOLI_DSP_CH];
	_Alignas(16) double z2[CANNOLI_DSP_CH];
} cannoli_biquad2_t;

typedef struct {
	cannoli_biquad2_t a, b;
} cannoli_lr4_t;

typedef struct {
	cannoli_lr4_t     low[CANNOLI_DSP_BANDS - 1];
	cannoli_lr4_t     high[CANNOLI_DSP_BANDS - 1];
	cannoli_biquad2_t ap[CANNOLI_DSP_BANDS - 1][CANNOLI_DSP_BANDS - 1];
} cannoli_xover4_t;

typedef struct {
	double ceiling;      /* linear threshold */
	double gain;         /* current running gain */
	double m_target;     /* tracked attack/release target across look-ahead boundary */
	double rel_r;        /* per-sample release multiplier: 0.37^(1000/(rel_ms*fs)) */
	int    la_samples;   /* L: look-ahead delay in samples */
	int    hold_frames;  /* H: hold length in frames */
	int    hold_cnt;     /* frames held since last attack */
	int    hist_len;     /* H + 1 */
	int    hist_idx;
	double hist[CANNOLI_DSP_MAX_HIST];
	_Alignas(16) double delay[CANNOLI_DSP_MAX_LA][CANNOLI_DSP_CH];
} cannoli_limiter_t;

typedef struct {
	double sample_rate;

	/* Precomputed C1 Fritsch-Butland monotone Hermite volume curve (no mutable globals). */
	double vol_y[CANNOLI_VOL_STEPS + 1];
	double vol_d[CANNOLI_VOL_STEPS + 1];
	double vol_nexp;

	/* Smoothed master volume gain (linear) + target (8 ms linear ramp per frame). */
	double vol_gain;
	double vol_target;

	/* Cached control state for cheap change detection. */
	uint32_t last_seq;
	float    last_vol;
	float    last_bass;
	float    last_mid;
	float    last_treble;
	uint32_t last_flags;
	int      last_thermal;

	/* 20 ms 1-pole smoothed VolEQ level (prevents zipper noise on abrupt dial jumps). */
	double   voleq_L_cur;
	double   voleq_L_target;
	double   voleq_smooth_alpha;

	/* Click-free bypass transition state (fade-out old path -> reset -> fade-in new path). */
	int      bypass_active;
	int      bypass_want;
	int      bypass_fade_in;

	/* Post-FBL ultrasound presence tone oscillator & 20 ms fade state. */
	uint32_t us_want_hz;
	uint32_t us_cur_hz;
	int      us_fbl_active; /* non-zero while USPD FBL headroom throttle is engaged */
	double   us_target_amp;
	double   us_gain;
	double   us_fade_alpha;
	double   us_phase;
	double   us_phase_inc;

	/* Stereo IIR stages (double precision, ARMv8 NEON float64x2_t when available). */
	cannoli_biquad2_t usereq[CANNOLI_DSP_USEREQ_SECS];
	cannoli_biquad2_t voleq[CANNOLI_DSP_VOLEQ_SECS];
	cannoli_biquad2_t driver[CANNOLI_DSP_DRIVER_SECS];

	/* Stereo-linked 4-band limiter + fullband limiter. */
	cannoli_xover4_t  lim_xover;
	cannoli_limiter_t band_lim[CANNOLI_DSP_BANDS];
	cannoli_limiter_t full_lim;

	/* Fixed 768-sample framing FIFOs (arbitrary ALSA period sizes, constant 767-sample framing latency). */
	float  in_fifo[CANNOLI_DSP_FRAME][CANNOLI_DSP_CH];
	size_t in_fill;
	float  out_fifo[CANNOLI_DSP_FRAME]; /* mono output ready to drain */
	size_t out_read;
	size_t out_avail;

	/* Fixed 768-sample double-precision processing scratch buffers (off RT stack). */
	_Alignas(16) double frame_lr[CANNOLI_DSP_FRAME][CANNOLI_DSP_CH];
	_Alignas(16) double band_lr[CANNOLI_DSP_BANDS][CANNOLI_DSP_FRAME][CANNOLI_DSP_CH];
	_Alignas(16) double lim_delayed[CANNOLI_DSP_FRAME][CANNOLI_DSP_CH];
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
