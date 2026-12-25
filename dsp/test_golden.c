/*
 * test_golden.c — Deterministic full-chain golden oracle for the playback DSP.
 *
 * Built once per board (-DEDSP_BOARD_CANNOLI, -DEDSP_BOARD_CHURRO, or
 * -DEDSP_BOARD_CROWN, see board.h), with and without -DEDSP_NO_NEON. Each case drives three DSP instances
 * (f32, S16 and S32 entry points) with identical synthetic input and control
 * schedules, then hashes the exact output bytes (little-endian IEEE-754 float
 * bits followed by the integer outputs) with SHA-256:
 *
 *   GOLDEN <board> <variant> <case> <sha256_hex>
 *   GOLDEN <board> <variant> ALL <sha256 over the case digests>
 *
 * Input signals use only +, -, *, / and exact library calls (floor, ldexp) so
 * they do not depend on the platform libm. Optional extra inputs: one or more
 * `--raw-f32 <path>` arguments, or every `*.raw` file in $ECHO_DSP_AUDIO_DIR
 * (interleaved stereo float32 LE). These print `raw:<name>` lines that are not
 * folded into ALL. Exit status is non-zero on any failed check.
 */
#define _POSIX_C_SOURCE 200809L

#include <dirent.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "board.h"

#define BOARD          EDSP_BOARD_NAME
#define RATE           EDSP_BOARD_RATE
#define FRAME          EDSP_BOARD_FRAME
typedef board_dsp_t    dsp_t;
typedef board_out_t    out_int_t;

#if defined(EDSP_NO_NEON)
#define VARIANT "scalar"
#elif defined(__aarch64__)
#define VARIANT "neon"
#else
#define VARIANT "native"
#endif

#define MAX_N    ((size_t)RATE * 2) /* 2 s per case */
#define RAW_BLK  4096

static const double k_pi     = 3.14159265358979323846;
static const double k_two_pi = 6.28318530717958647692;

/* ---------- SHA-256 (FIPS 180-4) ---------- */

typedef struct {
	uint32_t h[8];
	uint64_t len;
	uint8_t  buf[64];
	size_t   fill;
} sha256_t;

static const uint32_t k_sha[64] = {
	0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
	0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
	0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
	0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
	0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
	0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
	0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
	0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void sha256_block(sha256_t *s, const uint8_t *p)
{
	uint32_t w[64];
	for (int i = 0; i < 16; i++)
		w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 |
		       (uint32_t)p[4 * i + 2] << 8 | (uint32_t)p[4 * i + 3];
	for (int i = 16; i < 64; i++) {
		uint32_t s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3);
		uint32_t s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);
		w[i] = w[i - 16] + s0 + w[i - 7] + s1;
	}
	uint32_t a = s->h[0], b = s->h[1], c = s->h[2], d = s->h[3];
	uint32_t e = s->h[4], f = s->h[5], g = s->h[6], h = s->h[7];
	for (int i = 0; i < 64; i++) {
		uint32_t t1 = h + (ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25)) + ((e & f) ^ (~e & g)) + k_sha[i] + w[i];
		uint32_t t2 = (ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
		h = g; g = f; f = e; e = d + t1;
		d = c; c = b; b = a; a = t1 + t2;
	}
	s->h[0] += a; s->h[1] += b; s->h[2] += c; s->h[3] += d;
	s->h[4] += e; s->h[5] += f; s->h[6] += g; s->h[7] += h;
}

static void sha256_init(sha256_t *s)
{
	static const uint32_t iv[8] = {
		0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
		0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19,
	};
	memcpy(s->h, iv, sizeof(iv));
	s->len  = 0;
	s->fill = 0;
}

static void sha256_update(sha256_t *s, const void *data, size_t n)
{
	const uint8_t *p = data;
	s->len += n;
	while (n > 0) {
		size_t take = 64 - s->fill;
		if (take > n)
			take = n;
		memcpy(s->buf + s->fill, p, take);
		s->fill += take;
		p += take;
		n -= take;
		if (s->fill == 64) {
			sha256_block(s, s->buf);
			s->fill = 0;
		}
	}
}

static void sha256_final(sha256_t *s, uint8_t out[32])
{
	uint64_t bits = s->len * 8;
	uint8_t pad = 0x80;
	sha256_update(s, &pad, 1);
	pad = 0;
	while (s->fill != 56)
		sha256_update(s, &pad, 1);
	uint8_t lenbe[8];
	for (int i = 0; i < 8; i++)
		lenbe[i] = (uint8_t)(bits >> (56 - 8 * i));
	sha256_update(s, lenbe, 8);
	for (int i = 0; i < 8; i++) {
		out[4 * i]     = (uint8_t)(s->h[i] >> 24);
		out[4 * i + 1] = (uint8_t)(s->h[i] >> 16);
		out[4 * i + 2] = (uint8_t)(s->h[i] >> 8);
		out[4 * i + 3] = (uint8_t)s->h[i];
	}
}

/* Hash values as explicit little-endian bytes so digests are host-independent. */
static void sha256_u32le(sha256_t *s, uint32_t v)
{
	uint8_t b[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) };
	sha256_update(s, b, 4);
}

static void sha256_f32(sha256_t *s, float v)
{
	uint32_t bits;
	memcpy(&bits, &v, sizeof(bits));
	sha256_u32le(s, bits);
}

static void sha256_int(sha256_t *s, out_int_t v)
{
	if (sizeof(out_int_t) == 2) {
		uint16_t u = (uint16_t)v;
		uint8_t b[2] = { (uint8_t)u, (uint8_t)(u >> 8) };
		sha256_update(s, b, 2);
	} else {
		sha256_u32le(s, (uint32_t)v);
	}
}

static void print_digest(const char *name, const uint8_t dg[32])
{
	printf("GOLDEN %s %s %s ", BOARD, VARIANT, name);
	for (int i = 0; i < 32; i++)
		printf("%02x", dg[i]);
	printf("\n");
}

/* ---------- Deterministic signal primitives (basic IEEE ops only) ---------- */

/* sin(x) for any finite x: range-reduce to [-pi/2, pi/2], then Taylor to x^17. */
static double dsin(double x)
{
	x -= k_two_pi * floor(x / k_two_pi + 0.5); /* [-pi, pi] */
	if (x > 0.5 * k_pi)
		x = k_pi - x;
	else if (x < -0.5 * k_pi)
		x = -k_pi - x;
	double x2 = x * x, term = x, sum = x;
	for (int k = 1; k <= 8; k++) {
		term = -term * x2 / (double)((2 * k) * (2 * k + 1));
		sum += term;
	}
	return sum;
}

/* exp(x) for moderate |x|: power-of-two reduction, Taylor to r^16, exact ldexp. */
static double dexp(double x)
{
	const double ln2 = 0.69314718055994530942;
	double k = floor(x / ln2 + 0.5);
	double r = x - k * ln2, term = 1.0, sum = 1.0;
	for (int i = 1; i <= 16; i++) {
		term = term * r / (double)i;
		sum += term;
	}
	return ldexp(sum, (int)k);
}

typedef struct {
	uint64_t s;
	double b0, b1, b2;
} noise_t;

static void noise_init(noise_t *n, uint64_t seed)
{
	n->s  = seed ? seed : 0x9E3779B97F4A7C15ull;
	n->b0 = n->b1 = n->b2 = 0.0;
}

static double white(noise_t *n)
{
	uint64_t x = n->s;
	x ^= x << 13;
	x ^= x >> 7;
	x ^= x << 17;
	n->s = x;
	return (double)(x >> 11) * (1.0 / 9007199254740992.0) * 2.0 - 1.0;
}

/* Kellett economy pink filter, scaled to roughly +/-1 peak. */
static double pink(noise_t *n)
{
	double w = white(n);
	n->b0 = 0.99765 * n->b0 + w * 0.0990460;
	n->b1 = 0.96300 * n->b1 + w * 0.2965164;
	n->b2 = 0.57000 * n->b2 + w * 1.0526913;
	return (n->b0 + n->b1 + n->b2 + w * 0.1848) * 0.25;
}

static size_t seg_of(size_t pos, size_t n, size_t nseg)
{
	size_t s = pos * nseg / n;
	return s < nseg ? s : nseg - 1;
}

/* ---------- Case definitions ---------- */

typedef struct {
	echo_dsp_state_t st;
	int              tier;
} ctl_t;

typedef struct {
	const char *name;
	double      secs;
	size_t      ctl_frames; /* control callback period in FRAME units */
	void      (*gen)(float *lr, size_t n);
	void      (*ctl)(size_t pos, size_t n, ctl_t *c);
} golden_case_t;

/* 1. Log chirp 20 Hz..20 kHz with a smooth 0 -> 1 -> 0.25 volume ramp. */
static void gen_sweep(float *lr, size_t n)
{
	const double ln_ratio = 6.90775527898213705205; /* ln(20000 / 20) */
	double f = 20.0, ph = 0.0, mul = dexp(ln_ratio / (double)n);
	for (size_t i = 0; i < n; i++) {
		double s = dsin(ph);
		lr[2 * i]     = (float)(0.5 * s);
		lr[2 * i + 1] = (float)(0.45 * dsin(ph + 0.25));
		ph += k_two_pi * f / (double)RATE;
		if (ph >= k_two_pi)
			ph -= k_two_pi;
		f *= mul;
	}
}

static void ctl_sweep(size_t pos, size_t n, ctl_t *c)
{
	double x = (double)pos / (double)n;
	c->st.volume = (float)(x < 0.5 ? 2.0 * x : 1.0 - (x - 0.5) * 1.5);
}

/* 2. Pink noise across bass/mid/treble +/-6 dB with speech_cut toggling. */
static void gen_pink(float *lr, size_t n)
{
	noise_t a, b;
	noise_init(&a, 0x1234567887654321ull);
	noise_init(&b, 0x0F1E2D3C4B5A6978ull);
	for (size_t i = 0; i < n; i++) {
		double pa = pink(&a), pb = pink(&b);
		lr[2 * i]     = (float)(0.35 * (0.8 * pa + 0.2 * pb));
		lr[2 * i + 1] = (float)(0.35 * (0.2 * pa + 0.8 * pb));
	}
}

static void ctl_pink(size_t pos, size_t n, ctl_t *c)
{
	static const float eq[8][3] = {
		{ 0, 0, 0 }, { 6, 0, 0 }, { -6, 0, 0 }, { 0, 6, 0 },
		{ 0, -6, 0 }, { 0, 0, 6 }, { 0, 0, -6 }, { 6, -6, 6 },
	};
	size_t s = seg_of(pos, n, 8);
	c->st.volume    = 0.7f;
	c->st.bass_db   = eq[s][0];
	c->st.mid_db    = eq[s][1];
	c->st.treble_db = eq[s][2];
	c->st.flags     = (s & 1) ? ECHO_DSP_FLAG_SPEECH_CUT : 0;
}

/* 3. +6 dBFS multi-tone bursts: MBL/MBC attack, hold and release, FBL catch. */
static void gen_clip(float *lr, size_t n)
{
	static const double hz[4]  = { 60.0, 250.0, 1500.0, 8000.0 };
	static const double amp[4] = { 0.7, 0.5, 0.45, 0.35 };
	double ph[4] = { 0 };
	const size_t on = RATE * 15 / 100, period = RATE / 4;
	for (size_t i = 0; i < n; i++) {
		double s = 0.0;
		for (int k = 0; k < 4; k++) {
			s += amp[k] * dsin(ph[k]);
			ph[k] += k_two_pi * hz[k] / (double)RATE;
			if (ph[k] >= k_two_pi)
				ph[k] -= k_two_pi;
		}
		double g = (i % period) < on ? 1.0 : 0.02;
		lr[2 * i]     = (float)(g * s);
		lr[2 * i + 1] = (float)(g * s * 0.9);
	}
}

static void ctl_clip(size_t pos, size_t n, ctl_t *c)
{
	(void)pos;
	(void)n;
	c->st.volume = 1.0f;
}

/* 4. Loud pink noise through forced thermal tiers 0, 1, 2, 3, 0, then auto tier 2. */
static void gen_loud(float *lr, size_t n)
{
	noise_t a;
	noise_init(&a, 0xC0FFEE0DDF00Dull);
	for (size_t i = 0; i < n; i++) {
		double p = 0.9 * pink(&a);
		lr[2 * i]     = (float)p;
		lr[2 * i + 1] = (float)(-0.95 * p);
	}
}

static void ctl_thermal(size_t pos, size_t n, ctl_t *c)
{
	static const int32_t mode[6] = { 0, 1, 2, 3, 0, -1 };
	size_t s = seg_of(pos, n, 6);
	c->st.volume       = 1.0f;
	c->st.thermal_mode = mode[s];
	c->tier            = (s == 5) ? 2 : 0;
}

/* 5. Two-tone program with bypass 0 -> 1 -> 0 mid-signal. */
static void gen_tones(float *lr, size_t n)
{
	double p1 = 0.0, p2 = 0.0;
	for (size_t i = 0; i < n; i++) {
		double s = 0.4 * dsin(p1) + 0.1 * dsin(p2);
		lr[2 * i]     = (float)s;
		lr[2 * i + 1] = (float)s;
		p1 += k_two_pi * 220.0 / (double)RATE;
		p2 += k_two_pi * 1100.0 / (double)RATE;
		if (p1 >= k_two_pi) p1 -= k_two_pi;
		if (p2 >= k_two_pi) p2 -= k_two_pi;
	}
}

static void ctl_bypass(size_t pos, size_t n, ctl_t *c)
{
	size_t s = seg_of(pos, n, 3);
	c->st.volume = 0.8f;
	c->st.flags  = (s == 1) ? ECHO_DSP_FLAG_BYPASS : 0;
}

/* 6. Noise burst, exact silence, then normal-tiny and subnormal tails. */
static void gen_silence(float *lr, size_t n)
{
	noise_t a;
	noise_init(&a, 0xDEADBEEFCAFEull);
	for (size_t i = 0; i < n; i++) {
		size_t s = seg_of(i, n, 8);
		float l = 0.0f, r = 0.0f;
		if (s < 2) {
			l = (float)(0.7 * white(&a));
			r = (float)(0.7 * white(&a));
		} else if (s == 4 || s == 5) {
			l = (i & 1) ? 1e-30f : -1e-30f;
			r = -l;
		} else if (s == 6) {
			l = (i & 1) ? 0x1p-133f : -0x1p-140f; /* float subnormals */
			r = l;
		}
		lr[2 * i]     = l;
		lr[2 * i + 1] = r;
	}
}

static void ctl_silence(size_t pos, size_t n, ctl_t *c)
{
	(void)pos;
	(void)n;
	c->st.volume = 0.9f;
}

/* 7. Mixed program with controls every 8 frames (shared by mixed_chunks). */
static void gen_mixed(float *lr, size_t n)
{
	noise_t a;
	noise_init(&a, 0xA5A5A5A55A5A5A5Aull);
	double ph = 0.0;
	for (size_t i = 0; i < n; i++) {
		double s = 0.25 * pink(&a) + 0.3 * dsin(ph);
		lr[2 * i]     = (float)s;
		lr[2 * i + 1] = (float)(0.7 * s);
		ph += k_two_pi * 330.0 / (double)RATE;
		if (ph >= k_two_pi)
			ph -= k_two_pi;
	}
}

static void ctl_mixed(size_t pos, size_t n, ctl_t *c)
{
	(void)n;
	size_t k = pos / ((size_t)FRAME * 8);
	c->st.volume        = (float)(0.3 + 0.07 * (double)((k * 37) % 10));
	c->st.bass_db       = (k & 1) ? 4.0f : -2.0f;
	c->st.treble_db     = (k % 3 == 0) ? 3.0f : 0.0f;
	c->st.flags         = ((k % 3) == 1 ? ECHO_DSP_FLAG_SPEECH_CUT : 0) |
	                      (k == 5 ? ECHO_DSP_FLAG_BYPASS : 0);
	c->st.ultrasound_hz = (k >= 2 && k <= 3) ? 30000u : 0u;
}

#if defined(EDSP_BOARD_CANNOLI)
/* 8a. Ultrasound presence tone: 32 -> 36 kHz -> off, vol 0, mute, thermal tier 1, invalid Hz. */
static void ctl_uspd(size_t pos, size_t n, ctl_t *c)
{
	static const uint32_t hz[10] = { 0, 32000, 36000, 0, 36000, 36000, 36000, 36000, 50000, 24000 };
	size_t s = seg_of(pos, n, 10);
	c->st.ultrasound_hz = hz[s];
	c->st.volume        = (s == 4) ? 0.0f : 0.6f;
	c->st.flags         = (s == 5) ? ECHO_DSP_FLAG_MUTE : 0;
	c->st.thermal_mode  = (s == 7 || s == 8) ? 1 : 0;
}
#elif defined(EDSP_BOARD_CROWN)
/* 8c. Stereo-panned independent tones & asymmetric limiter drive over sliding VolEQ HPF. */
static void gen_stereo(float *lr, size_t n)
{
	double p_l = 0.0, p_r = 0.0;
	for (size_t i = 0; i < n; i++) {
		size_t s = seg_of(i, n, 4);
		double al = (s == 0 || s == 2) ? 0.85 : 0.15;
		double ar = (s == 1 || s == 2) ? 0.85 : 0.00;
		lr[2 * i]     = (float)(al * dsin(p_l));
		lr[2 * i + 1] = (float)(ar * dsin(p_r));
		p_l += k_two_pi * 440.0 / (double)RATE;
		p_r += k_two_pi * 1320.0 / (double)RATE;
		if (p_l >= k_two_pi) p_l -= k_two_pi;
		if (p_r >= k_two_pi) p_r -= k_two_pi;
	}
}

static void ctl_stereo(size_t pos, size_t n, ctl_t *c)
{
	double x = (double)pos / (double)n;
	c->st.volume = (float)(0.25 + 0.75 * x);
}
#else
/* 8b. Band-selective loud/quiet tones for MBC attack/recovery over a sliding VolEQ HPF. */
static void gen_mbc(float *lr, size_t n)
{
	static const double hz[4] = { 50.0, 150.0, 1000.0, 9000.0 };
	double ph = 0.0;
	for (size_t i = 0; i < n; i++) {
		size_t s = seg_of(i, n, 8);
		double a = (s & 1) ? 0.03 : 0.9;
		double v = a * dsin(ph);
		lr[2 * i]     = (float)v;
		lr[2 * i + 1] = (float)v;
		ph += k_two_pi * hz[s / 2] / (double)RATE;
		if (ph >= k_two_pi)
			ph -= k_two_pi;
	}
}

static void ctl_mbc(size_t pos, size_t n, ctl_t *c)
{
	double x = (double)pos / (double)n;
	c->st.volume = (float)(x < 0.85 ? 0.1 + 0.9 * x / 0.85 : 0.15);
}
#endif

/* ---------- Runner ---------- */

static float     g_in_f32[MAX_N * 2];
static int16_t   g_in_s16[MAX_N * 2];
static int32_t   g_in_s32[MAX_N * 2];
static float     g_out_f32[MAX_N * EDSP_BOARD_OUT_CH];
static out_int_t g_out_a[MAX_N * 2];
static out_int_t g_out_b[MAX_N * 2];
static dsp_t     g_dsp[3];
static int       g_fail;

static int16_t to_s16(float x)
{
	double v = floor((double)x * 32768.0 + 0.5);
	return v > 32767.0 ? INT16_MAX : v < -32768.0 ? INT16_MIN : (int16_t)v;
}

static int32_t to_s32(float x)
{
	double v = floor((double)x * 2147483648.0 + 0.5);
	return v > 2147483647.0 ? INT32_MAX : v < -2147483648.0 ? INT32_MIN : (int32_t)v;
}

static void quantize_inputs(size_t n)
{
	for (size_t i = 0; i < 2 * n; i++) {
		g_in_s16[i] = to_s16(g_in_f32[i]);
		g_in_s32[i] = to_s32(g_in_f32[i]);
	}
}

static void process_block(size_t pos, size_t len)
{
	board_dsp_f32(&g_dsp[0], g_in_f32 + 2 * pos, g_out_f32 + EDSP_BOARD_OUT_CH * pos, len);
	board_dsp_from_s16(&g_dsp[1], g_in_s16 + 2 * pos, g_out_a + 2 * pos, len);
	board_dsp_from_s32(&g_dsp[2], g_in_s32 + 2 * pos, g_out_b + 2 * pos, len);
}

/*
 * Run one case over n samples. chunks == NULL feeds whole FRAME blocks; otherwise
 * block sizes cycle through chunks[]. Blocks are split at control points so state
 * changes land on the same sample position regardless of chunking.
 */
static void run_case(const golden_case_t *gc, size_t n, const size_t *chunks, size_t nchunks)
{
	ctl_t c;
	echo_dsp_state_defaults(&c.st);
	c.tier = 0;
	for (int k = 0; k < 3; k++)
		board_dsp_init(&g_dsp[k], (double)RATE);

	const size_t period = (size_t)FRAME * gc->ctl_frames;
	size_t pos = 0, ci = 0;
	while (pos < n) {
		if (pos % period == 0) {
			gc->ctl(pos, n, &c);
			c.st.seq += 2;
			for (int k = 0; k < 3; k++)
				board_dsp_apply(&g_dsp[k], &c.st, c.tier);
		}
		size_t len  = chunks ? chunks[ci++ % nchunks] : (size_t)FRAME;
		size_t next = (pos / period + 1) * period;
		if (len > next - pos) len = next - pos;
		if (len > n - pos)    len = n - pos;
		process_block(pos, len);
		pos += len;
	}
}

static void hash_outputs(size_t n, uint8_t dg[32])
{
	sha256_t s;
	sha256_init(&s);
	for (size_t i = 0; i < n * EDSP_BOARD_OUT_CH; i++)
		sha256_f32(&s, g_out_f32[i]);
	for (size_t i = 0; i < 2 * n; i++)
		sha256_int(&s, g_out_a[i]);
	for (size_t i = 0; i < 2 * n; i++)
		sha256_int(&s, g_out_b[i]);
	sha256_final(&s, dg);
}

static void check(int ok, const char *name, const char *what)
{
	if (!ok) {
		fprintf(stderr, "FAIL %s %s %s: %s\n", BOARD, VARIANT, name, what);
		g_fail = 1;
	}
}

static void check_range(const char *name, size_t n)
{
	int ok = 1;
	for (size_t i = 0; i < n * EDSP_BOARD_OUT_CH; i++)
		if (!isfinite(g_out_f32[i]) || fabsf(g_out_f32[i]) > 1.0f)
			ok = 0;
	check(ok, name, "f32 output non-finite or outside [-1, 1]");
#if EDSP_BOARD_OUT_CH == 1
	ok = 1;
	for (size_t i = 0; i < n; i++)
		if (g_out_a[2 * i] != g_out_a[2 * i + 1] || g_out_b[2 * i] != g_out_b[2 * i + 1])
			ok = 0;
	check(ok, name, "integer output slots differ");
#elif defined(EDSP_BOARD_CROWN)
	ok = 1;
	for (size_t i = 0; i < 2 * n; i++)
		if (g_out_a[i] < -8388608 || g_out_a[i] > 8388607 ||
		    g_out_b[i] < -8388608 || g_out_b[i] > 8388607)
			ok = 0;
	check(ok, name, "S24_LE output outside [-8388608, 8388607]");
#endif
}

static double max_step(size_t from, size_t to)
{
	double m = 0.0;
	for (size_t i = from + 1; i < to; i++) {
		for (size_t ch = 0; ch < EDSP_BOARD_OUT_CH; ch++) {
			double d = fabs((double)g_out_f32[i * EDSP_BOARD_OUT_CH + ch] -
			                (double)g_out_f32[(i - 1) * EDSP_BOARD_OUT_CH + ch]);
			if (d > m)
				m = d;
		}
	}
	return m;
}

/* Case-specific behavioral checks on top of the hash. */
static void check_case(const golden_case_t *gc, size_t n)
{
	if (strcmp(gc->name, "bypass_toggle") == 0) {
		/* Window covers framing + look-ahead delay after each toggle. */
		size_t third = n / 3, w = (size_t)FRAME * 4;
		double steady = max_step(third / 2, third);
		double bsteady = max_step(third + w, 2 * third);
		if (bsteady > steady)
			steady = bsteady;
		double trans = max_step(third, third + w);
		double trans2 = max_step(2 * third, 2 * third + w);
		if (trans2 > trans)
			trans = trans2;
		/* Fades add some slope; a hard cut of this ~0.4 peak program would be 10x+ steady state. */
		check(trans <= steady * 2.0, gc->name, "bypass transition clicks");
	} else if (strcmp(gc->name, "silence_denormal") == 0) {
		int ok = 1;
		for (size_t i = (n * 7 / 8) * EDSP_BOARD_OUT_CH; i < n * EDSP_BOARD_OUT_CH; i++)
			if (fabsf(g_out_f32[i]) > 1e-6f)
				ok = 0;
		check(ok, gc->name, "tail does not decay to silence");
	}
}

static const golden_case_t k_cases[] = {
	{ "sweep_vol_ramp",   1.5, 1, gen_sweep,   ctl_sweep   },
	{ "pink_eq_speech",   1.6, 1, gen_pink,    ctl_pink    },
	{ "clip_mbl_fbl",     1.0, 1, gen_clip,    ctl_clip    },
	{ "thermal_tiers",    1.2, 1, gen_loud,    ctl_thermal },
	{ "bypass_toggle",    0.9, 1, gen_tones,   ctl_bypass  },
	{ "silence_denormal", 1.0, 1, gen_silence, ctl_silence },
	{ "mixed_chunks",     1.0, 8, gen_mixed,   ctl_mixed   },
#if defined(EDSP_BOARD_CANNOLI)
	{ "ultrasound_uspd",  1.5, 1, gen_mixed,   ctl_uspd    },
#elif defined(EDSP_BOARD_CROWN)
	{ "stereo_sep",       1.6, 1, gen_stereo,  ctl_stereo  },
#else
	{ "mbc_recovery",     1.6, 1, gen_mbc,     ctl_mbc     },
#endif
};

static void run_golden(const golden_case_t *gc, sha256_t *all)
{
	size_t n = (size_t)(gc->secs * RATE);
	uint8_t dg[32];

	memset(g_in_f32, 0, sizeof(g_in_f32));
	gc->gen(g_in_f32, n);
	quantize_inputs(n);

	run_case(gc, n, NULL, 0);
	hash_outputs(n, dg);
	check_range(gc->name, n);
	check_case(gc, n);

	if (strcmp(gc->name, "mixed_chunks") == 0) {
		static const size_t mix[] = { 1, 17, 137, 256, 768, 1000 };
		const size_t whole[] = { n };
		uint8_t dg2[32];
		run_case(gc, n, mix, sizeof(mix) / sizeof(mix[0]));
		hash_outputs(n, dg2);
		check(memcmp(dg, dg2, 32) == 0, gc->name, "irregular chunks differ from fixed frames");
		run_case(gc, n, whole, 1);
		hash_outputs(n, dg2);
		check(memcmp(dg, dg2, 32) == 0, gc->name, "control-period chunks differ from fixed frames");
	}

	print_digest(gc->name, dg);
	sha256_update(all, dg, 32);
}

/* ---------- Optional raw stereo f32 inputs ---------- */

static void run_raw(const char *path)
{
	FILE *f = fopen(path, "rb");
	if (!f) {
		fprintf(stderr, "FAIL %s %s raw: cannot open %s\n", BOARD, VARIANT, path);
		g_fail = 1;
		return;
	}
	static uint8_t bytes[RAW_BLK * 8];
	ctl_t c;
	echo_dsp_state_defaults(&c.st);
	c.st.volume = 1.0f;
	c.st.seq    = 2;
	for (int k = 0; k < 3; k++) {
		board_dsp_init(&g_dsp[k], (double)RATE);
		board_dsp_apply(&g_dsp[k], &c.st, 0);
	}

	sha256_t sf, sa, sb;
	sha256_init(&sf);
	sha256_init(&sa);
	sha256_init(&sb);
	size_t got;
	while ((got = fread(bytes, 8, RAW_BLK, f)) > 0) {
		for (size_t i = 0; i < 2 * got; i++) {
			const uint8_t *p = bytes + 4 * i;
			uint32_t u = (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
			float v;
			memcpy(&v, &u, sizeof(v));
			g_in_f32[i] = isfinite(v) ? v : 0.0f;
		}
		quantize_inputs(got);
		process_block(0, got);
		for (size_t i = 0; i < got * EDSP_BOARD_OUT_CH; i++)
			sha256_f32(&sf, g_out_f32[i]);
		for (size_t i = 0; i < 2 * got; i++) {
			sha256_int(&sa, g_out_a[i]);
			sha256_int(&sb, g_out_b[i]);
		}
	}
	fclose(f);

	uint8_t parts[96], dg[32];
	sha256_final(&sf, parts);
	sha256_final(&sa, parts + 32);
	sha256_final(&sb, parts + 64);
	sha256_t s;
	sha256_init(&s);
	sha256_update(&s, parts, sizeof(parts));
	sha256_final(&s, dg);

	const char *base = strrchr(path, '/');
	char label[256];
	snprintf(label, sizeof(label), "raw:%s", base ? base + 1 : path);
	print_digest(label, dg);
}

static int cmp_str(const void *a, const void *b)
{
	return strcmp(*(char *const *)a, *(char *const *)b);
}

static void run_raw_dir(const char *dir)
{
	DIR *d = opendir(dir);
	if (!d) {
		fprintf(stderr, "note: cannot open ECHO_DSP_AUDIO_DIR %s, skipping\n", dir);
		return;
	}
	char *names[256];
	size_t cnt = 0;
	struct dirent *e;
	while ((e = readdir(d)) != NULL && cnt < 256) {
		size_t len = strlen(e->d_name);
		if (len > 4 && strcmp(e->d_name + len - 4, ".raw") == 0) {
			size_t need = strlen(dir) + len + 2;
			names[cnt] = malloc(need);
			if (!names[cnt])
				break;
			snprintf(names[cnt], need, "%s/%s", dir, e->d_name);
			cnt++;
		}
	}
	closedir(d);
	qsort(names, cnt, sizeof(names[0]), cmp_str);
	for (size_t i = 0; i < cnt; i++) {
		run_raw(names[i]);
		free(names[i]);
	}
}

int main(int argc, char **argv)
{
	sha256_t all;
	sha256_init(&all);
	for (size_t i = 0; i < sizeof(k_cases) / sizeof(k_cases[0]); i++)
		run_golden(&k_cases[i], &all);
	uint8_t dg[32];
	sha256_final(&all, dg);
	print_digest("ALL", dg);

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--raw-f32") == 0 && i + 1 < argc) {
			run_raw(argv[++i]);
		} else {
			fprintf(stderr, "usage: %s [--raw-f32 <stereo_f32le.raw>]...\n", argv[0]);
			return 2;
		}
	}
	const char *dir = getenv("ECHO_DSP_AUDIO_DIR");
	if (dir && *dir)
		run_raw_dir(dir);

	return g_fail ? 1 : 0;
}
