/*
 * echo_dsp_ctl.h — Shared atomic control state for echo64 userspace DSP plugins.
 *
 * Board-agnostic 64-byte mmap'd state at /run/echo-dsp/state shared between:
 *   - Per-device ALSA extplug plugins (churro, cannoli, ...)
 *   - echo-dsp-ctl CLI
 *   - echod (pure Go, no cgo)
 *
 * Writer contract (C or Go):
 *   1. Open /run/echo-dsp/state without O_TRUNC and NEVER unlink/replace or
 *      shrink the file (readers keep it mmap'd and truncation causes SIGBUS).
 *   2. Acquire flock(fd, LOCK_EX) to serialize concurrent writers.
 *   3. Write an odd seq with release semantics, write payload fields atomically
 *      (32-bit aligned stores), then write seq+1 (even) with release semantics.
 *
 * Real-time readers perform lock-free seqlock snapshots using relaxed atomic
 * field loads bracketed by acquire fences on seq.
 */
#ifndef ECHO_DSP_CTL_H
#define ECHO_DSP_CTL_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define ECHO_DSP_STATE_DIR  "/run/echo-dsp"
#define ECHO_DSP_STATE_PATH "/run/echo-dsp/state"
#define ECHO_DSP_MAGIC      0x4543484Fu /* "ECHO" */
#define ECHO_DSP_VERSION    1u

/* Flags bitmask in echo_dsp_state.flags. */
#define ECHO_DSP_FLAG_BYPASS     (1u << 0) /* bypass EQ/dynamics/ultrasound, volume+mono only */
#define ECHO_DSP_FLAG_MUTE       (1u << 1) /* hard mute output */
#define ECHO_DSP_FLAG_SPEECH_CUT (1u << 2) /* -9 dB low shelf @ 400 Hz while voice plays */
#define ECHO_DSP_FLAG_HEADPHONE  (1u << 3) /* 3.5 mm jack active: flat bypass + headphone curve */

/* Valid active ultrasound presence tone frequency range (Hz, 96 kHz boards). */
#define ECHO_DSP_US_MIN_HZ 24000u
#define ECHO_DSP_US_MAX_HZ 44000u

typedef struct {
	uint32_t magic;         /* offset  0: ECHO_DSP_MAGIC */
	uint32_t version;       /* offset  4: ECHO_DSP_VERSION */
	uint32_t seq;           /* offset  8: seqlock counter (even = stable) */
	uint32_t flags;         /* offset 12: ECHO_DSP_FLAG_* bitmask */
	float    volume;        /* offset 16: normalized dial [0.0, 1.0], arbitrary precision */
	float    bass_db;       /* offset 20: UserEQ bass [-6.0, +6.0] dB */
	float    mid_db;        /* offset 24: UserEQ midrange [-6.0, +6.0] dB */
	float    treble_db;     /* offset 28: UserEQ treble [-6.0, +6.0] dB */
	int32_t  thermal_mode;  /* offset 32: -1 = auto (sysfs), 0..3 = forced thermal tier */
	uint32_t ultrasound_hz; /* offset 36: 0 = off, or 24000..44000 Hz presence tone (96 kHz boards) */
	uint32_t reserved[6];   /* offset 40..63: zeroed, total size = 64 bytes */
} echo_dsp_state_t;

_Static_assert(sizeof(echo_dsp_state_t) == 64, "echo_dsp_state_t must be 64 bytes");
_Static_assert(offsetof(echo_dsp_state_t, ultrasound_hz) == 36, "ultrasound_hz must be at offset 36");

static inline float echo_dsp_load_f32(const float *p)
{
	uint32_t bits = __atomic_load_n((const uint32_t *)p, __ATOMIC_RELAXED);
	float v;
	memcpy(&v, &bits, sizeof(v));
	return v;
}

static inline void echo_dsp_store_f32(float *p, float v)
{
	uint32_t bits;
	memcpy(&bits, &v, sizeof(bits));
	__atomic_store_n((uint32_t *)p, bits, __ATOMIC_RELAXED);
}

static inline void echo_dsp_state_defaults(echo_dsp_state_t *s)
{
	s->magic         = ECHO_DSP_MAGIC;
	s->version       = ECHO_DSP_VERSION;
	s->seq           = 0;
	s->flags         = 0;
	s->volume        = 0.67f; /* ~20/30 comfortable default */
	s->bass_db       = 0.0f;
	s->mid_db        = 0.0f;
	s->treble_db     = 0.0f;
	s->thermal_mode  = -1;
	s->ultrasound_hz = 0;
	for (size_t i = 0; i < 6; i++)
		s->reserved[i] = 0;
}

static inline int echo_dsp_state_snapshot(const echo_dsp_state_t *shm, echo_dsp_state_t *out)
{
	if (!shm)
		return 0;
	for (int tries = 0; tries < 8; tries++) {
		uint32_t s1 = __atomic_load_n(&shm->seq, __ATOMIC_ACQUIRE);
		if (s1 & 1u)
			continue;
		echo_dsp_state_t tmp;
		tmp.magic         = __atomic_load_n(&shm->magic, __ATOMIC_RELAXED);
		tmp.version       = __atomic_load_n(&shm->version, __ATOMIC_RELAXED);
		tmp.seq           = s1;
		tmp.flags         = __atomic_load_n(&shm->flags, __ATOMIC_RELAXED);
		tmp.volume        = echo_dsp_load_f32(&shm->volume);
		tmp.bass_db       = echo_dsp_load_f32(&shm->bass_db);
		tmp.mid_db        = echo_dsp_load_f32(&shm->mid_db);
		tmp.treble_db     = echo_dsp_load_f32(&shm->treble_db);
		tmp.thermal_mode  = __atomic_load_n(&shm->thermal_mode, __ATOMIC_RELAXED);
		tmp.ultrasound_hz = __atomic_load_n(&shm->ultrasound_hz, __ATOMIC_RELAXED);
		for (size_t i = 0; i < 6; i++)
			tmp.reserved[i] = __atomic_load_n(&shm->reserved[i], __ATOMIC_RELAXED);
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		uint32_t s2 = __atomic_load_n(&shm->seq, __ATOMIC_RELAXED);
		if (s1 == s2) {
			if (tmp.magic != ECHO_DSP_MAGIC || tmp.version != ECHO_DSP_VERSION)
				return 0;
			*out = tmp;
			return 1;
		}
	}
	return 0;
}

#endif /* ECHO_DSP_CTL_H */
