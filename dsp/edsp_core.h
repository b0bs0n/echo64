/*
 * edsp_core.h — Shared malloc-free building blocks for the echo64 playback DSP boards.
 *
 * Every stage runs on stereo double-precision frames of n samples (the board's
 * fixed frame size, at most EDSP_MAX_FRAME). Biquads use ARMv8 NEON float64x2_t
 * on aarch64 and a scalar fma() fallback with the same operation order elsewhere
 * (or with -DEDSP_NO_NEON), so both builds are bit-identical. Boards own their
 * frame buffers and compose these stages in their own chain order.
 */
#ifndef EDSP_CORE_H
#define EDSP_CORE_H

#include "echo_dsp_ctl.h"

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif
#ifndef M_SQRT1_2
#define M_SQRT1_2 0.70710678118654752440
#endif
#ifndef M_LN10
#define M_LN10 2.30258509299404568402
#endif

#define EDSP_CH           2
#define EDSP_BANDS        4
#define EDSP_MAX_FRAME    768 /* largest board frame (8 ms @ 96 kHz) */
#define EDSP_MAX_LA       192 /* largest limiter look-ahead in samples */
#define EDSP_MAX_HIST     16  /* >= largest limiter hold (frames) + 1 */
#define EDSP_USEREQ_SECS  5   /* bass + mid(2) + treble + speech cut */
#define EDSP_VOLEQ_STEPS  9   /* breakpoints of the VolEQ level staircase */

/* One stereo sample; frame buffers are arrays of these. */
typedef double edsp_lr_t[EDSP_CH];

/* ---------- Math helpers ---------- */

static inline double edsp_clamp(double v, double lo, double hi)
{
	if (v < lo) return lo;
	if (v > hi) return hi;
	return v;
}

static inline double edsp_db_to_lin(double db)
{
	return pow(10.0, db / 20.0);
}

/* Linear gain for a curve value in dB; non-finite (-inf at zero volume) maps to 0. */
static inline double edsp_gain_from_db(double db)
{
	return isfinite(db) ? edsp_db_to_lin(db) : 0.0;
}

static inline double edsp_softplus(double z)
{
	return (z > 0.0) ? (z + log1p(exp(-z))) : log1p(exp(z));
}

static inline double edsp_smoothstep(double t)
{
	if (t <= 0.0) return 0.0;
	if (t >= 1.0) return 1.0;
	return t * t * (3.0 - 2.0 * t);
}

/* ---------- Stereo TDF-II biquads and LR4 crossover ---------- */

enum {
	EDSP_RBJ_HP = 0,
	EDSP_RBJ_LP,
	EDSP_RBJ_LS,
	EDSP_RBJ_HS,
	EDSP_RBJ_PK
};

/* L and R share coefficients; state is laid out for one float64x2_t per tap. */
typedef struct {
	double b0, b1, b2, a1, a2;
	_Alignas(16) double z1[EDSP_CH];
	_Alignas(16) double z2[EDSP_CH];
} edsp_biquad2_t;

typedef struct {
	edsp_biquad2_t a, b;
} edsp_lr4_t;

/* 4-band LR4 split; ap[i][b] aligns band b < i with the phase of crossover i. */
typedef struct {
	edsp_lr4_t     low[EDSP_BANDS - 1];
	edsp_lr4_t     high[EDSP_BANDS - 1];
	edsp_biquad2_t ap[EDSP_BANDS - 1][EDSP_BANDS - 1];
} edsp_xover4_t;

void edsp_biquad_rbj(edsp_biquad2_t *f, int type, double fs, double fc, double gain_db, double q);
void edsp_biquad_allpass(edsp_biquad2_t *f, double fs, double fc);
void edsp_biquad_reset(edsp_biquad2_t *f);
void edsp_biquad_run(edsp_biquad2_t *f, edsp_lr_t *buf, size_t n);

void edsp_cascade_reset(edsp_biquad2_t *secs, size_t nsec);
void edsp_cascade_run(edsp_biquad2_t *secs, size_t nsec, edsp_lr_t *buf, size_t n);

void edsp_xover4_init(edsp_xover4_t *x, const double fc[EDSP_BANDS - 1], double fs);
void edsp_xover4_reset(edsp_xover4_t *x);
/* Split in into EDSP_BANDS consecutive n-sample bands starting at bands. */
void edsp_xover4_split(edsp_xover4_t *x, const edsp_lr_t *in, edsp_lr_t *bands, size_t n);
/* out = band 0 + band 1 + band 2 + band 3 (in that order). */
void edsp_bands_sum(edsp_lr_t *out, const edsp_lr_t *bands, size_t n);

/* UserEQ: 200 Hz bass shelf, mid as 200 Hz / 2 kHz shelf pair, 2 kHz treble, -9 dB 400 Hz speech cut. */
void edsp_usereq_design(edsp_biquad2_t secs[EDSP_USEREQ_SECS], double fs,
                        float bass_db, float mid_db, float treble_db, bool speech_cut);

/* ---------- Gains ---------- */

/* dst = src * g; g == 1 copies (or is a no-op in place). */
void edsp_gain_apply(edsp_lr_t *dst, const edsp_lr_t *src, size_t n, double g);
/* Linear ramp from g0 landing exactly on g1 at sample ramp - 1, then flat g1. */
void edsp_gain_ramp(edsp_lr_t *dst, const edsp_lr_t *src, size_t n, size_t ramp,
                    double g0, double g1);
/* out = clamp(0.5 * (L + R), -1, 1). */
void edsp_downmix(float *out, const edsp_lr_t *lr, size_t n);
/* out[i][ch] = clamp(lr[i][ch], -1, 1) for independent stereo output. */
void edsp_clamp_lr(float (*out)[EDSP_CH], const edsp_lr_t *lr, size_t n);

/* ---------- Stereo-linked frame look-ahead peak limiter ---------- */

typedef enum {
	/* cur = c * cur + (1 - c) * m toward the hold-window minimum, snapping to unity. */
	EDSP_REL_ONE_POLE,
	/* cur = t + r * (cur - t) only while below t, snapping onto t; target follows each frame. */
	EDSP_REL_APPROACH,
} edsp_release_t;

typedef struct {
	double         ceiling;     /* linear threshold */
	double         gain;        /* current running gain */
	double         target;      /* release target carried across the look-ahead boundary */
	double         rel_r;       /* per-sample release multiplier: 0.37^(1000 / (rel_ms * fs)) */
	edsp_release_t release;
	int            la_samples;  /* L: look-ahead delay in samples */
	int            hold_frames; /* H: hold length in frames */
	int            hold_cnt;    /* frames held since the last attack */
	int            hist_len;    /* H + 1 */
	int            hist_idx;
	double         hist[EDSP_MAX_HIST];
	_Alignas(16) edsp_lr_t delay[EDSP_MAX_LA];
} edsp_limiter_t;

void edsp_limiter_init(edsp_limiter_t *l, edsp_release_t release, double thresh_db,
                       int la_samples, int hold_frames, double rel_ms, double fs);
void edsp_limiter_reset(edsp_limiter_t *l);
/* Limits buf in place (delayed by la_samples); scratch holds n samples. */
void edsp_limiter_run(edsp_limiter_t *l, edsp_lr_t *buf, edsp_lr_t *scratch, size_t n);

/* 4-band limiter: split, limit each band, and sum back into frame. */
void edsp_mbl_run(edsp_xover4_t *x, edsp_limiter_t lim[EDSP_BANDS], edsp_lr_t *frame,
                  edsp_lr_t *bands, edsp_lr_t *scratch, size_t n);
void edsp_mbl_reset(edsp_xover4_t *x, edsp_limiter_t lim[EDSP_BANDS]);

/* Absolute thermal cap: min(base_db, caps[tier]) for tier 1..3, base_db at tier 0. */
double edsp_thermal_db(double base_db, const double caps[4], int tier);
void edsp_mbl_set_ceilings(edsp_limiter_t lim[EDSP_BANDS], const double base_db[EDSP_BANDS],
                           const double caps[4], int tier);

/* ---------- Controls, VolEQ glide, and click-free bypass ---------- */

/* Change bits returned by edsp_ctl_apply. */
enum {
	EDSP_CHG_VOL     = 1u << 0, /* volume value changed */
	EDSP_CHG_MUTE    = 1u << 1, /* mute flag changed */
	EDSP_CHG_TONE    = 1u << 2, /* bass/mid/treble or speech cut changed */
	EDSP_CHG_THERMAL = 1u << 3, /* resolved thermal tier changed */
	EDSP_CHG_VOLEQ   = 1u << 4, /* voleq_cur jumped; redesign the VolEQ */
};

typedef struct {
	/* Last applied, validated controls (meaningful once primed). */
	bool          primed;
	float         vol;
	float         bass;
	float         mid;
	float         treble;
	uint32_t      flags;
	int           thermal;

	/* VolEQ level glides toward its target with a 20 ms one-pole per frame. */
	const double *voleq_bp;
	double        voleq_cur;
	double        voleq_target;
	double        voleq_alpha;

	/* Bypass toggles fade the old path out, reset, then fade the new path in. */
	bool          bypass_active;
	bool          bypass_want;
	bool          bypass_fade_in;
	size_t        n;
	double        fade_cos[EDSP_MAX_FRAME]; /* cos(pi * (i + 1) / n) */
} edsp_ctl_t;

/* Smooth C1 staircase from the dial [0, 1] to a VolEQ level in [10, 100]. */
double edsp_voleq_level(float x, const double bp[EDSP_VOLEQ_STEPS]);

void edsp_ctl_init(edsp_ctl_t *c, double fs, size_t n, const double voleq_bp[EDSP_VOLEQ_STEPS]);
/* Validate and record st (non-finite values keep the last good one); returns EDSP_CHG_* bits. */
unsigned edsp_ctl_apply(edsp_ctl_t *c, const echo_dsp_state_t *st, int thermal_tier);
/* Stream restart: settle bypass and snap the VolEQ glide; true if the VolEQ needs a redesign. */
bool edsp_ctl_reset(edsp_ctl_t *c);
/* Advance the VolEQ glide one frame; true if voleq_cur moved. */
bool edsp_voleq_glide(edsp_ctl_t *c);
/* Raised-cosine fade-in on the input of a newly activated path. */
void edsp_bypass_fade_in(edsp_ctl_t *c, edsp_lr_t *lr);
/* On a pending toggle, fade out the old path's output and switch; true if filters need a reset. */
bool edsp_bypass_fade_out(edsp_ctl_t *c, float *out);
/* Stereo counterpart of edsp_bypass_fade_out. */
bool edsp_bypass_fade_out_lr(edsp_ctl_t *c, float (*out)[EDSP_CH]);

/* ---------- Framing FIFO and sample formats ---------- */

typedef enum {
	EDSP_F32, /* in: interleaved stereo float; out: mono float (stereo for edsp_io_lr) */
	EDSP_S16, /* interleaved stereo S16_LE; out duplicates mono into both slots */
	EDSP_S24, /* interleaved stereo S24_LE (24-bit signed right-aligned in int32_t) */
	EDSP_S32, /* interleaved stereo S32_LE; out duplicates mono into both slots */
} edsp_fmt_t;

/* Processes one full frame: in (n stereo samples) -> out (n mono samples). */
typedef void (*edsp_frame_fn)(void *ctx, const float (*in)[EDSP_CH], float *out);

/* Fixed-frame FIFO giving any transfer size a constant n - 1 sample latency. */
typedef struct {
	float  in[EDSP_MAX_FRAME][EDSP_CH];
	float  out[EDSP_MAX_FRAME];
	size_t n;
	size_t fill;
	size_t read;
	size_t avail;
} edsp_io_t;

void edsp_io_init(edsp_io_t *io, size_t n);
void edsp_io_reset(edsp_io_t *io);
void edsp_io_run(edsp_io_t *io, edsp_frame_fn fn, void *ctx,
                 const void *in, edsp_fmt_t in_fmt, void *out, edsp_fmt_t out_fmt, size_t frames);

/* Processes one full frame: in (n stereo samples) -> out (n stereo samples). */
typedef void (*edsp_frame_lr_fn)(void *ctx, const float (*in)[EDSP_CH], float (*out)[EDSP_CH]);

/* Fixed-frame stereo FIFO giving any transfer size a constant n - 1 sample latency. */
typedef struct {
	float  in[EDSP_MAX_FRAME][EDSP_CH];
	float  out[EDSP_MAX_FRAME][EDSP_CH];
	size_t n;
	size_t fill;
	size_t read;
	size_t avail;
} edsp_io_lr_t;

void edsp_io_lr_init(edsp_io_lr_t *io, size_t n);
void edsp_io_lr_reset(edsp_io_lr_t *io);
void edsp_io_lr_run(edsp_io_lr_t *io, edsp_frame_lr_fn fn, void *ctx,
                    const void *in, edsp_fmt_t in_fmt, void *out, edsp_fmt_t out_fmt, size_t frames);

#endif /* EDSP_CORE_H */
