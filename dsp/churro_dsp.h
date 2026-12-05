/*
 * churro_dsp.h — Self-contained, malloc-free 48 kHz playback DSP for Echo Pop (churro).
 *
 * Signal order (stereo 2-ch double-precision NEON processing, N = 384-sample / 8.0 ms frames,
 * summed to mono PBTL 0.5*(L+R) at the output):
 *   1. Smooth Continuous Master Volume (fitted softplus-knee curve, 5 ms exponential ramp)
 *   2. UserEQ (4 RBJ shelves, +/-6 dB) + SpeechCut (-9 dB @ 400 Hz low shelf)
 *   3. 4-Band MBCompressor (LR4 70/200/5000 Hz, mean-square power, 2:1 @ -5 dB, 192-sample ramp)
 *   4. Continuous Click-Free VolEQ (fixed 4-biquad RBJ incl. sliding HPF, 20 ms L_eff smoothing)
 *   5. 12-Section Parametric DriverEQ (RBJ, double-precision TDF-II)
 *   6. 4-Band MBLimiter (LR4 70/165/4000 Hz, 96-sample linear LA, hold 3/8/1/1, history-min release)
 *      + Thermal throttling (absolute dB caps: cool / -3 / -8 / -15 dB)
 *   7. Fullband Limiter (-1.0 dBFS, 96-sample linear LA, 3-frame hold, 4 ms release)
 *      + Thermal throttling
 *   8. Mono Downmix: 0.5*(L+R) written identically to L and R S32_LE I2S slots.
 *
 * All filter histories, 384-frame buffers, and 96-sample look-ahead delays live
 * statically inside churro_dsp_t with zero runtime heap allocations.
 */
#ifndef CHURRO_DSP_H
#define CHURRO_DSP_H

#include "echo_dsp_ctl.h"

#include <stddef.h>
#include <stdint.h>

#define CHURRO_DSP_RATE          48000
#define CHURRO_DSP_CH            2
#define CHURRO_DSP_FRAME         384   /* 8.0 ms processing frame @ 48 kHz */
#define CHURRO_DSP_LA            96    /* 2.0 ms look-ahead @ 48 kHz */
#define CHURRO_DSP_MAX_HIST      16    /* >= max(H)+1 (max H = 8 frames -> 9) */
#define CHURRO_DSP_DRIVER_SECS   12
#define CHURRO_DSP_VOLEQ_SECS    4
#define CHURRO_DSP_USEREQ_SECS   5     /* bass + mid(2) + treble + speech_cut */
#define CHURRO_DSP_BANDS         4

/* Stereo TDF-II biquad sharing identical coefficients for L and R (NEON float64x2_t ready). */
typedef struct {
	double b0, b1, b2, a1, a2;
	_Alignas(16) double z1[CHURRO_DSP_CH];
	_Alignas(16) double z2[CHURRO_DSP_CH];
} churro_biquad2_t;

typedef struct {
	churro_biquad2_t a, b;
} churro_lr4_t;

typedef struct {
	churro_lr4_t     low[CHURRO_DSP_BANDS - 1];
	churro_lr4_t     high[CHURRO_DSP_BANDS - 1];
	churro_biquad2_t ap[CHURRO_DSP_BANDS - 1][CHURRO_DSP_BANDS - 1];
} churro_xover4_t;

typedef struct {
	double thresh_pow;  /* 10^(thresh_db / 10) */
	double thresh_db;
	double slope;       /* 0.05 * (1 - 1/ratio) */
	double att_co;      /* per-frame: 1 - 0.37^(N / (att_ms * fs/1000)) */
	double rel_co;      /* per-frame: 1 - 0.37^(N / (rel_ms * fs/1000)) */
	double power;       /* smoothed mean-square power */
	double prev_gain;   /* previous frame's linear gain (for 192-sample ramp) */
} churro_comp_band_t;

typedef struct {
	churro_xover4_t    xover;
	churro_comp_band_t band[CHURRO_DSP_BANDS];
} churro_mbcomp_t;

typedef struct {
	double ceiling;      /* linear threshold */
	double gain;         /* current running gain */
	double prev_target;  /* previous frame target gain */
	double rel_r;        /* per-sample release multiplier: 0.37^(1000/(rel_ms*fs)) */
	int    hold_frames;  /* H */
	int    hold_cnt;     /* frames held so far */
	int    hist_len;     /* H + 1 */
	int    hist_idx;
	double hist[CHURRO_DSP_MAX_HIST];
	_Alignas(16) double delay[CHURRO_DSP_LA][CHURRO_DSP_CH];
} churro_limiter_t;

typedef struct {
	double sample_rate;

	/* Smoothed master volume gain (linear) + target. */
	double vol_gain;
	double vol_target;
	double vol_ramp_co;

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

	/* Stereo IIR stages (double precision, ARMv8 NEON float64x2_t when available). */
	churro_biquad2_t usereq[CHURRO_DSP_USEREQ_SECS];
	churro_mbcomp_t  mbcomp;
	churro_biquad2_t voleq[CHURRO_DSP_VOLEQ_SECS];
	churro_biquad2_t driver[CHURRO_DSP_DRIVER_SECS];

	/* Stereo-linked 4-band limiter + fullband limiter. */
	churro_xover4_t  lim_xover;
	churro_limiter_t band_lim[CHURRO_DSP_BANDS];
	churro_limiter_t full_lim;

	/* Fixed 384-sample framing FIFOs (arbitrary ALSA period sizes, constant 383-sample latency). */
	float  in_fifo[CHURRO_DSP_FRAME][CHURRO_DSP_CH];
	size_t in_fill;
	float  out_fifo[CHURRO_DSP_FRAME]; /* mono PBTL output ready to drain */
	size_t out_read;
	size_t out_avail;

	/* Fixed 384-sample double-precision processing scratch buffers (off RT stack). */
	_Alignas(16) double frame_lr[CHURRO_DSP_FRAME][CHURRO_DSP_CH];
	_Alignas(16) double band_lr[CHURRO_DSP_BANDS][CHURRO_DSP_FRAME][CHURRO_DSP_CH];
	_Alignas(16) double lim_delayed[CHURRO_DSP_FRAME][CHURRO_DSP_CH];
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
