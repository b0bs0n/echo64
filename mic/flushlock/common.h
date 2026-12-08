/* Common types, constants, complex math, and configuration structs for the C11 unity build. */
#ifndef ECHO_COMMON_H
#define ECHO_COMMON_H

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* Compile-time capacity bounds; all covariance storage is static BSS sized by MAX_MICS.
 * Both boards have 3 mics, and the NEON kernels are written for 3-mic stacks only. */
#ifndef MAX_MICS
#define MAX_MICS         3
#endif
_Static_assert(MAX_MICS == 3, "FlushLock is built for exactly 3 mics");

/* Float NEON kernels; -DFL_FORCE_SCALAR (or ECHO_USE_DOUBLE) selects the scalar reference paths. */
#if (defined(__ARM_NEON) || defined(__ARM_NEON__)) && !defined(ECHO_USE_DOUBLE) && !defined(FL_FORCE_SCALAR)
#define FL_NEON_F32 1
#else
#define FL_NEON_F32 0
#endif
#define MAX_SCAN_BEAMS   8
#ifndef MAX_WPD_TAPS
#define MAX_WPD_TAPS     4
#endif
#define MAX_WPD_DIM      (MAX_MICS * MAX_WPD_TAPS)  /* 12 at M=3 */
#ifndef MAX_WPE_TAPS
#define MAX_WPE_TAPS     5
#endif
#define MAX_WPE_DIM      (MAX_MICS * MAX_WPE_TAPS)  /* 15 at M=3 */
#define MAX_WPE_DELAY    3
#define MAX_WPE_HIST     (MAX_WPE_DELAY + MAX_WPE_TAPS + 2)

#define STFT_N           1024
#define STFT_H           256
#define STFT_F           (STFT_N / 2 + 1)           /* 513 */
#define STFT_RING_LEN    120                         /* ~1.92 s at 16 ms hop */
#define DOA_GRID_N       72                          /* 5 deg step across 360 deg */

#define AEC_B            128
#define AEC_N            256
#define AEC_K            (AEC_N / 2 + 1)             /* 129 */
#define AEC_P_LIN        32
#define AEC_P_NL         4
#define AEC_P_TOT        (AEC_P_LIN + 2 * AEC_P_NL)  /* 40 */

#define WW_CHUNK_SAMPLES 1280                        /* 80 ms at 16 kHz (5 x 256) */
#define WW_MAX_BEAMS     (MAX_SCAN_BEAMS + 1)
#define MWW_CHANNELS     40
#define MWW_MAX_SW       32

/* Precision for DSP complex arrays & FFTs: float32 by default for 4-lane ARMv7 NEON SIMD
 * and 2x smaller L2 cache footprint (~8.5 MB BSS on Dot 5). Define ECHO_USE_DOUBLE for float64. */
#ifdef ECHO_USE_DOUBLE
typedef double real_t;
#define REAL_SQRT(x) sqrt(x)
#define REAL_FABS(x) fabs(x)
#else
typedef float real_t;
#define REAL_SQRT(x) sqrtf(x)
#define REAL_FABS(x) fabsf(x)
#endif

typedef struct {
    real_t r;
    real_t i;
} c64;

static inline c64 c64_make(double r, double i) {
    c64 z = {(real_t)r, (real_t)i};
    return z;
}
static inline c64 c64_add(c64 a, c64 b) {
    c64 z = {a.r + b.r, a.i + b.i};
    return z;
}
static inline c64 c64_sub(c64 a, c64 b) {
    c64 z = {a.r - b.r, a.i - b.i};
    return z;
}
static inline c64 c64_mul(c64 a, c64 b) {
    c64 z = {a.r * b.r - a.i * b.i, a.r * b.i + a.i * b.r};
    return z;
}
static inline c64 c64_mul_conj_a(c64 a, c64 b) {
    /* conj(a) * b */
    c64 z = {a.r * b.r + a.i * b.i, a.r * b.i - a.i * b.r};
    return z;
}
static inline c64 c64_mul_conj_b(c64 a, c64 b) {
    /* a * conj(b) */
    c64 z = {a.r * b.r + a.i * b.i, a.i * b.r - a.r * b.i};
    return z;
}
static inline c64 c64_scale(c64 a, double s) {
    real_t rs = (real_t)s;
    c64 z = {a.r * rs, a.i * rs};
    return z;
}
static inline c64 c64_conj(c64 a) {
    c64 z = {a.r, -a.i};
    return z;
}
static inline real_t c64_abs2(c64 a) {
    return a.r * a.r + a.i * a.i;
}
static inline real_t c64_abs(c64 a) {
    return REAL_SQRT(a.r * a.r + a.i * a.i);
}
static inline c64 c64_div_real(c64 a, double d) {
    real_t inv = (real_t)(1.0 / d);
    c64 z = {a.r * inv, a.i * inv};
    return z;
}

static inline double clamp_d(double x, double lo, double hi) {
    return x < lo ? lo : (x > hi ? hi : x);
}

#endif /* ECHO_COMMON_H */
