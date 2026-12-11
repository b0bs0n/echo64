/* SPDX-License-Identifier: GPL-2.0-only */
/* Common types, constants, and complex arithmetic for the C11 FlushLock unity build. */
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

#ifndef MAX_MICS
#define MAX_MICS 3
#endif
_Static_assert(MAX_MICS == 3, "FlushLock is built for 3-mic arrays");

#if (defined(__ARM_NEON) || defined(__ARM_NEON__)) && !defined(ECHO_USE_DOUBLE) &&                 \
    !defined(FL_FORCE_SCALAR)
#define FL_NEON_F32 1
#else
#define FL_NEON_F32 0
#endif

#define STFT_N       1024 /* Maximum real-FFT size for RealFFTPlan */
#define MWW_CHANNELS 40
#define MWW_MAX_SW   32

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
    c64 z = {a.r * b.r + a.i * b.i, a.r * b.i - a.i * b.r};
    return z;
}
static inline c64 c64_mul_conj_b(c64 a, c64 b) {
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

static inline double clamp_d(double x, double lo, double hi) {
    return x < lo ? lo : (x > hi ? hi : x);
}

#endif /* ECHO_COMMON_H */
