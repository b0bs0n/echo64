// SPDX-License-Identifier: GPL-2.0-only
/*
 * echo64-splash.c — Minimal DRM/KMS fallback status screen & ALS backlight helper.
 *
 * Keeps the panel cleanly initialized (90-degree landscape rotation on portrait
 * DSI glass, crisp built-in 8x8 bitmap font, live IP/slot/kernel readout,
 * smooth ALS-driven backlight) when no primary UI client owns /dev/dri/card0.
 *
 * Clean DRM master handoff:
 *   Watches /run/echo64 via inotify + poll(). When /run/echo64/display-hold
 *   appears (or on SIGTERM/SIGINT/SIGUSR1), echo64-splash immediately releases
 *   its DRM dumb buffer & closes /dev/dri/card0 so the primary GPU client can
 *   acquire KMS master without EBUSY.
 */
#define _GNU_SOURCE

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

#ifdef __linux__
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#ifndef ECHO64_SPLASH_UNIT_TEST
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#endif
#endif

#define SPLASH_HOLD_DIR  "/run/echo64"
#define SPLASH_HOLD_PATH "/run/echo64/display-hold"
#define SPLASH_BL_DIR    "/sys/class/backlight/display-backlight"

/* Compact 8x8 ASCII bitmap font (0x20..0x7E), LSB (bit 0) = leftmost pixel. */
static const uint8_t FONT8X8[95][8] = {
	{0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00}, /* ' ' */
	{0x18,0x3C,0x3C,0x18,0x18,0x00,0x18,0x00}, /* '!' */
	{0x36,0x36,0x00,0x00,0x00,0x00,0x00,0x00}, /* '"' */
	{0x36,0x36,0x7F,0x36,0x7F,0x36,0x36,0x00}, /* '#' */
	{0x0C,0x3E,0x03,0x1E,0x30,0x1F,0x0C,0x00}, /* '$' */
	{0x00,0x63,0x33,0x18,0x0C,0x66,0x63,0x00}, /* '%' */
	{0x1C,0x36,0x1C,0x6E,0x3B,0x33,0x6E,0x00}, /* '&' */
	{0x06,0x06,0x03,0x00,0x00,0x00,0x00,0x00}, /* ''' */
	{0x18,0x0C,0x06,0x06,0x06,0x0C,0x18,0x00}, /* '(' */
	{0x06,0x0C,0x18,0x18,0x18,0x0C,0x06,0x00}, /* ')' */
	{0x00,0x66,0x3C,0xFF,0x3C,0x66,0x00,0x00}, /* '*' */
	{0x00,0x0C,0x0C,0x3F,0x0C,0x0C,0x00,0x00}, /* '+' */
	{0x00,0x00,0x00,0x00,0x00,0x0C,0x0C,0x06}, /* ',' */
	{0x00,0x00,0x00,0x3F,0x00,0x00,0x00,0x00}, /* '-' */
	{0x00,0x00,0x00,0x00,0x00,0x0C,0x0C,0x00}, /* '.' */
	{0x60,0x30,0x18,0x0C,0x06,0x03,0x01,0x00}, /* '/' */
	{0x3E,0x63,0x73,0x7B,0x6F,0x67,0x3E,0x00}, /* '0' */
	{0x0C,0x0E,0x0C,0x0C,0x0C,0x0C,0x3F,0x00}, /* '1' */
	{0x1E,0x33,0x30,0x1C,0x06,0x33,0x3F,0x00}, /* '2' */
	{0x1E,0x33,0x30,0x1C,0x30,0x33,0x1E,0x00}, /* '3' */
	{0x38,0x3C,0x36,0x33,0x7F,0x30,0x78,0x00}, /* '4' */
	{0x3F,0x03,0x1F,0x30,0x30,0x33,0x1E,0x00}, /* '5' */
	{0x1C,0x06,0x03,0x1F,0x33,0x33,0x1E,0x00}, /* '6' */
	{0x3F,0x33,0x30,0x18,0x0C,0x0C,0x0C,0x00}, /* '7' */
	{0x1E,0x33,0x33,0x1E,0x33,0x33,0x1E,0x00}, /* '8' */
	{0x1E,0x33,0x33,0x3E,0x30,0x18,0x0E,0x00}, /* '9' */
	{0x00,0x0C,0x0C,0x00,0x00,0x0C,0x0C,0x00}, /* ':' */
	{0x00,0x0C,0x0C,0x00,0x00,0x0C,0x0C,0x06}, /* ';' */
	{0x18,0x0C,0x06,0x03,0x06,0x0C,0x18,0x00}, /* '<' */
	{0x00,0x00,0x3F,0x00,0x00,0x3F,0x00,0x00}, /* '=' */
	{0x06,0x0C,0x18,0x30,0x18,0x0C,0x06,0x00}, /* '>' */
	{0x1E,0x33,0x30,0x18,0x0C,0x00,0x0C,0x00}, /* '?' */
	{0x3E,0x63,0x7B,0x7B,0x7B,0x03,0x1E,0x00}, /* '@' */
	{0x0C,0x1E,0x33,0x33,0x3F,0x33,0x33,0x00}, /* 'A' */
	{0x3F,0x66,0x66,0x3E,0x66,0x66,0x3F,0x00}, /* 'B' */
	{0x3C,0x66,0x03,0x03,0x03,0x66,0x3C,0x00}, /* 'C' */
	{0x1F,0x36,0x66,0x66,0x66,0x36,0x1F,0x00}, /* 'D' */
	{0x7F,0x46,0x16,0x1E,0x16,0x46,0x7F,0x00}, /* 'E' */
	{0x7F,0x46,0x16,0x1E,0x16,0x06,0x0F,0x00}, /* 'F' */
	{0x3C,0x66,0x03,0x03,0x73,0x66,0x7C,0x00}, /* 'G' */
	{0x33,0x33,0x33,0x3F,0x33,0x33,0x33,0x00}, /* 'H' */
	{0x1E,0x0C,0x0C,0x0C,0x0C,0x0C,0x1E,0x00}, /* 'I' */
	{0x78,0x30,0x30,0x30,0x33,0x33,0x1E,0x00}, /* 'J' */
	{0x67,0x66,0x36,0x1E,0x36,0x66,0x67,0x00}, /* 'K' */
	{0x0F,0x06,0x06,0x06,0x46,0x66,0x7F,0x00}, /* 'L' */
	{0x63,0x77,0x7F,0x7F,0x6B,0x63,0x63,0x00}, /* 'M' */
	{0x63,0x67,0x6F,0x7B,0x73,0x63,0x63,0x00}, /* 'N' */
	{0x1C,0x36,0x63,0x63,0x63,0x36,0x1C,0x00}, /* 'O' */
	{0x3F,0x66,0x66,0x3E,0x06,0x06,0x0F,0x00}, /* 'P' */
	{0x1E,0x33,0x33,0x33,0x3B,0x1E,0x38,0x00}, /* 'Q' */
	{0x3F,0x66,0x66,0x3E,0x36,0x66,0x67,0x00}, /* 'R' */
	{0x1E,0x33,0x07,0x0E,0x38,0x33,0x1E,0x00}, /* 'S' */
	{0x3F,0x2D,0x0C,0x0C,0x0C,0x0C,0x1E,0x00}, /* 'T' */
	{0x33,0x33,0x33,0x33,0x33,0x33,0x3F,0x00}, /* 'U' */
	{0x33,0x33,0x33,0x33,0x33,0x1E,0x0C,0x00}, /* 'V' */
	{0x63,0x63,0x63,0x6B,0x7F,0x77,0x63,0x00}, /* 'W' */
	{0x63,0x63,0x36,0x1C,0x1C,0x36,0x63,0x00}, /* 'X' */
	{0x33,0x33,0x33,0x1E,0x0C,0x0C,0x1E,0x00}, /* 'Y' */
	{0x7F,0x63,0x31,0x18,0x4C,0x66,0x7F,0x00}, /* 'Z' */
	{0x1E,0x06,0x06,0x06,0x06,0x06,0x1E,0x00}, /* '[' */
	{0x03,0x06,0x0C,0x18,0x30,0x60,0x40,0x00}, /* '\' */
	{0x1E,0x18,0x18,0x18,0x18,0x18,0x1E,0x00}, /* ']' */
	{0x08,0x1C,0x36,0x63,0x00,0x00,0x00,0x00}, /* '^' */
	{0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xFF}, /* '_' */
	{0x0C,0x0C,0x18,0x00,0x00,0x00,0x00,0x00}, /* '`' */
	{0x00,0x00,0x1E,0x30,0x3E,0x33,0x6E,0x00}, /* 'a' */
	{0x07,0x06,0x06,0x3E,0x66,0x66,0x3B,0x00}, /* 'b' */
	{0x00,0x00,0x1E,0x33,0x03,0x33,0x1E,0x00}, /* 'c' */
	{0x38,0x30,0x30,0x3E,0x33,0x33,0x6E,0x00}, /* 'd' */
	{0x00,0x00,0x1E,0x33,0x3F,0x03,0x1E,0x00}, /* 'e' */
	{0x1C,0x36,0x06,0x0F,0x06,0x06,0x0F,0x00}, /* 'f' */
	{0x00,0x00,0x6E,0x33,0x33,0x3E,0x30,0x1F}, /* 'g' */
	{0x07,0x06,0x36,0x6E,0x66,0x66,0x67,0x00}, /* 'h' */
	{0x0C,0x00,0x0E,0x0C,0x0C,0x0C,0x1E,0x00}, /* 'i' */
	{0x30,0x00,0x30,0x30,0x30,0x33,0x33,0x1E}, /* 'j' */
	{0x07,0x06,0x66,0x36,0x1E,0x36,0x67,0x00}, /* 'k' */
	{0x0E,0x0C,0x0C,0x0C,0x0C,0x0C,0x1E,0x00}, /* 'l' */
	{0x00,0x00,0x33,0x7F,0x7F,0x6B,0x63,0x00}, /* 'm' */
	{0x00,0x00,0x1F,0x33,0x33,0x33,0x33,0x00}, /* 'n' */
	{0x00,0x00,0x1E,0x33,0x33,0x33,0x1E,0x00}, /* 'o' */
	{0x00,0x00,0x3B,0x66,0x66,0x3E,0x06,0x0F}, /* 'p' */
	{0x00,0x00,0x6E,0x33,0x33,0x3E,0x30,0x78}, /* 'q' */
	{0x00,0x00,0x3B,0x66,0x66,0x06,0x0F,0x00}, /* 'r' */
	{0x00,0x00,0x3E,0x03,0x1E,0x30,0x1F,0x00}, /* 's' */
	{0x08,0x0C,0x3E,0x0C,0x0C,0x2C,0x18,0x00}, /* 't' */
	{0x00,0x00,0x33,0x33,0x33,0x33,0x6E,0x00}, /* 'u' */
	{0x00,0x00,0x33,0x33,0x33,0x1E,0x0C,0x00}, /* 'v' */
	{0x00,0x00,0x63,0x6B,0x7F,0x7F,0x36,0x00}, /* 'w' */
	{0x00,0x00,0x63,0x36,0x1C,0x36,0x63,0x00}, /* 'x' */
	{0x00,0x00,0x33,0x33,0x33,0x3E,0x30,0x1F}, /* 'y' */
	{0x00,0x00,0x3F,0x19,0x0C,0x26,0x3F,0x00}, /* 'z' */
	{0x38,0x0C,0x0C,0x07,0x0C,0x0C,0x38,0x00}, /* '{' */
	{0x18,0x18,0x18,0x00,0x18,0x18,0x18,0x00}, /* '|' */
	{0x07,0x0C,0x0C,0x38,0x0C,0x0C,0x07,0x00}, /* '}' */
	{0x6E,0x3B,0x00,0x00,0x00,0x00,0x00,0x00}, /* '~' */
};

typedef struct {
	uint32_t *px;
	uint32_t phys_w;
	uint32_t phys_h;
	uint32_t stride_px;
	int rotate_deg; /* 0, 90, 180, or 270 */
} splash_fb_t;

static int splash_parse_rotate(const char *s)
{
	if (!s || !*s)
		return 90;
	char *end = NULL;
	long v = strtol(s, &end, 10);
	if (!end || *end != '\0')
		return 90;
	if (v == 0 || v == 90 || v == 180 || v == 270)
		return (int)v;
	return 90;
}

static uint32_t splash_logical_w(const splash_fb_t *fb)
{
	return (fb->rotate_deg == 90 || fb->rotate_deg == 270) ? fb->phys_h : fb->phys_w;
}

static uint32_t splash_logical_h(const splash_fb_t *fb)
{
	return (fb->rotate_deg == 90 || fb->rotate_deg == 270) ? fb->phys_w : fb->phys_h;
}

static void splash_put_px(const splash_fb_t *fb, uint32_t lx, uint32_t ly, uint32_t xrgb)
{
	uint32_t lw = splash_logical_w(fb);
	uint32_t lh = splash_logical_h(fb);
	uint32_t px = lx, py = ly;
	if (lx >= lw || ly >= lh)
		return;
	if (fb->rotate_deg == 90) {
		px = ly;
		py = fb->phys_h - 1u - lx;
	} else if (fb->rotate_deg == 270) {
		px = fb->phys_w - 1u - ly;
		py = lx;
	} else if (fb->rotate_deg == 180) {
		px = fb->phys_w - 1u - lx;
		py = fb->phys_h - 1u - ly;
	}
	if (px < fb->phys_w && py < fb->phys_h)
		fb->px[(size_t)py * fb->stride_px + px] = xrgb;
}

static void splash_fill_rect(const splash_fb_t *fb, uint32_t x, uint32_t y,
			     uint32_t w, uint32_t h, uint32_t xrgb)
{
	for (uint32_t dy = 0; dy < h; dy++)
		for (uint32_t dx = 0; dx < w; dx++)
			splash_put_px(fb, x + dx, y + dy, xrgb);
}

static void splash_draw_char(const splash_fb_t *fb, uint32_t x, uint32_t y,
			     char ch, uint32_t scale, uint32_t fg)
{
	unsigned char uc = (unsigned char)ch;
	if (uc < 0x20 || uc > 0x7E)
		uc = '?';
	const uint8_t *glyph = FONT8X8[uc - 0x20];
	for (uint32_t row = 0; row < 8u; row++) {
		uint8_t bits = glyph[row];
		for (uint32_t col = 0; col < 8u; col++) {
			if (bits & (1u << col))
				splash_fill_rect(fb, x + col * scale, y + row * scale,
						 scale, scale, fg);
		}
	}
}

static void splash_draw_text(const splash_fb_t *fb, uint32_t x, uint32_t y,
			     const char *s, uint32_t scale, uint32_t fg)
{
	if (!s || scale == 0)
		return;
	uint32_t cx = x;
	for (const char *p = s; *p; p++) {
		splash_draw_char(fb, cx, y, *p, scale, fg);
		cx += 8u * scale;
	}
}

/*
 * Map behind-bezel ambient lux to perceptual brightness [0.32..1.0],
 * then apply gamma 2.0 to produce linear PWM duty (3% floor .. 100%).
 */
static double splash_lux_to_perceptual(double lux)
{
	if (lux <= 0.0)
		return 0.32;
	double norm = log1p(lux / 0.22) / log1p(80.0 / 0.22);
	if (norm < 0.0)
		norm = 0.0;
	if (norm > 1.0)
		norm = 1.0;
	return 0.32 + 0.68 * norm;
}

static uint32_t splash_perceptual_to_pwm(double p, uint32_t max_brightness)
{
	if (max_brightness == 0)
		return 0;
	if (p < 0.0)
		p = 0.0;
	if (p > 1.0)
		p = 1.0;
	double frac = 0.03 + 0.97 * p * p;
	uint64_t v = (uint64_t)(frac * (double)max_brightness + 0.5);
	uint64_t floor_v = ((uint64_t)max_brightness * 3u + 50u) / 100u;
	if (floor_v < 1u)
		floor_v = 1u;
	if (v < floor_v)
		v = floor_v;
	if (v > max_brightness)
		v = max_brightness;
	return (uint32_t)v;
}

#ifdef ECHO64_SPLASH_UNIT_TEST
/* Map raw ALS intensity (0..65535) to perceptually-scaled backlight (min 4% .. 100%). */
static uint32_t splash_als_to_backlight(int als_raw, uint32_t max_brightness)
{
	if (max_brightness == 0)
		return 0;
	if (als_raw < 0) {
		uint64_t def = ((uint64_t)max_brightness * 55u + 50u) / 100u;
		if (def < 1u)
			def = 1u;
		if (def > max_brightness)
			def = max_brightness;
		return (uint32_t)def;
	}
	return splash_perceptual_to_pwm(splash_lux_to_perceptual((double)als_raw * 0.5),
					max_brightness);
}
#endif

typedef struct {
	bool initialized;
	bool gliding;
	double lux_ema;
	double p_goal;
	double p_cur;
	uint32_t last_written;
} splash_als_filter_t;

/*
 * Two-stage ALS filter:
 *   1. Sample ambient lux (~4 Hz) with slow EMA + Schmitt hysteresis on perceptual goal.
 *   2. Glide perceptual brightness smoothly at ~30 Hz (1 PWM count at a time in dim light).
 */
static void splash_als_feed_lux(splash_als_filter_t *f, double lux, uint32_t max_brightness)
{
	if (!f || max_brightness == 0)
		return;
	if (lux < 0.0)
		lux = 0.0;
	if (!f->initialized) {
		f->initialized = true;
		f->lux_ema = lux;
		f->p_goal = splash_lux_to_perceptual(lux);
		f->p_cur = f->p_goal;
		f->gliding = true;
		f->last_written = UINT32_MAX;
		return;
	}
	f->lux_ema = 0.20 * lux + 0.80 * f->lux_ema;
	double p_tgt = splash_lux_to_perceptual(f->lux_ema);
	double err = fabs(p_tgt - f->p_goal);
	if (!f->gliding) {
		if (err >= 0.045) {
			f->p_goal = p_tgt;
			f->gliding = true;
		}
	} else {
		f->p_goal = p_tgt;
	}
}

static bool splash_als_glide_tick(splash_als_filter_t *f, uint32_t max_brightness,
				  double dt_s, uint32_t *out_val)
{
	if (!f || !f->initialized || max_brightness == 0)
		return false;
	if (f->last_written == UINT32_MAX) {
		uint32_t v = splash_perceptual_to_pwm(f->p_cur, max_brightness);
		f->last_written = v;
		f->gliding = false;
		if (out_val)
			*out_val = v;
		return true;
	}
	if (!f->gliding)
		return false;

	double diff = f->p_goal - f->p_cur;
	if (fabs(diff) < 0.0012) {
		f->p_cur = f->p_goal;
		f->gliding = false;
	} else {
		/* Exponential ease with gentle speed cap (~0.45 perceptual units/sec) */
		double alpha = 1.0 - exp(-dt_s * 3.0);
		double step = diff * alpha;
		double max_step = 0.45 * dt_s;
		double min_step = 0.025 * dt_s;
		if (step > max_step)
			step = max_step;
		else if (step < -max_step)
			step = -max_step;
		else if (fabs(step) < min_step)
			step = (diff > 0.0) ? min_step : -min_step;
		if (fabs(step) >= fabs(diff)) {
			f->p_cur = f->p_goal;
			f->gliding = false;
		} else {
			f->p_cur += step;
		}
	}
	uint32_t cand = splash_perceptual_to_pwm(f->p_cur, max_brightness);
	if (cand == f->last_written)
		return false;
	f->last_written = cand;
	if (out_val)
		*out_val = cand;
	return true;
}

typedef struct {
	char board[48];
	char slot[16];
	char kernel[96];
	char ip[64];
	char status[96];
} splash_info_t;

static void splash_render(const splash_fb_t *fb, const splash_info_t *info)
{
	uint32_t lw = splash_logical_w(fb);
	uint32_t lh = splash_logical_h(fb);
	const uint32_t bg = 0x0010141Au;
	const uint32_t card = 0x0018202Au;
	const uint32_t accent = 0x0038BDF8u;
	const uint32_t fg = 0x00F1F5F9u;
	const uint32_t dim = 0x0094A3B8u;

	splash_fill_rect(fb, 0, 0, lw, lh, bg);
	if (lw < 320u || lh < 200u)
		return;

	uint32_t pad = lw / 16u;
	splash_fill_rect(fb, pad, pad, lw - 2u * pad, 4u, accent);
	splash_draw_text(fb, pad, pad + 24u, "echo64", 6u, fg);

	char sub[128];
	snprintf(sub, sizeof(sub), "board: %s   slot: %s", info->board, info->slot);
	splash_draw_text(fb, pad, pad + 88u, sub, 3u, accent);

	uint32_t cy = pad + 148u;
	uint32_t ch = (lh > cy + pad + 40u) ? (lh - cy - pad) : 160u;
	splash_fill_rect(fb, pad, cy, lw - 2u * pad, ch, card);

	char line[160];
	snprintf(line, sizeof(line), "Kernel : %s", info->kernel);
	splash_draw_text(fb, pad + 28u, cy + 28u, line, 2u, fg);

	snprintf(line, sizeof(line), "IPv4   : %s", info->ip);
	splash_draw_text(fb, pad + 28u, cy + 68u, line, 3u, fg);

	snprintf(line, sizeof(line), "Status : %s", info->status);
	splash_draw_text(fb, pad + 28u, cy + 124u, line, 2u, dim);

	splash_draw_text(fb, pad + 28u, cy + ch - 44u,
			 "Release DRM via /run/echo64/display-hold", 2u, dim);
}

#ifndef ECHO64_SPLASH_UNIT_TEST

static volatile sig_atomic_t g_stop = 0;

static void on_sig(int sig)
{
	(void)sig;
	g_stop = 1;
}

static bool read_line_trim(const char *path, char *out, size_t cap)
{
	FILE *f = fopen(path, "r");
	if (!f)
		return false;
	bool ok = fgets(out, (int)cap, f) != NULL;
	fclose(f);
	if (!ok)
		return false;
	size_t n = strlen(out);
	while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r' || out[n - 1] == ' '))
		out[--n] = '\0';
	return n > 0;
}

static int read_int_file(const char *path, int fallback)
{
	char buf[64];
	if (!read_line_trim(path, buf, sizeof(buf)))
		return fallback;
	char *end = NULL;
	long v = strtol(buf, &end, 10);
	if (!end || *end != '\0')
		return fallback;
	return (int)v;
}

static void write_uint_file(const char *path, uint32_t v)
{
	int fd = open(path, O_WRONLY);
	if (fd < 0)
		return;
	char buf[32];
	int n = snprintf(buf, sizeof(buf), "%u\n", v);
	if (n > 0) {
		ssize_t wr = write(fd, buf, (size_t)n);
		(void)wr;
	}
	close(fd);
}

static double read_double_file(const char *path, double fallback)
{
	FILE *f = fopen(path, "r");
	if (!f)
		return fallback;
	double v = fallback;
	if (fscanf(f, "%lf", &v) != 1)
		v = fallback;
	fclose(f);
	return v;
}

static void write_str_file(const char *path, const char *s)
{
	int fd = open(path, O_WRONLY);
	if (fd < 0)
		return;
	ssize_t wr = write(fd, s, strlen(s));
	(void)wr;
	close(fd);
}

/* Auto-ranging ALS reader: selects finer jsa1212 scales in dim rooms for 16x smoother lux. */
static bool read_als_lux(double *out_lux)
{
	static const double k_scales[5] = { 0.03125, 0.0625, 0.125, 0.25, 0.5 };
	static const char *k_scale_str[5] = { "0.031250", "0.062500", "0.125000", "0.250000", "0.500000" };
	static bool skip_next = false;

	DIR *d = opendir("/sys/bus/iio/devices");
	if (!d)
		return false;
	bool found = false;
	struct dirent *ent;
	while ((ent = readdir(d)) != NULL) {
		if (strncmp(ent->d_name, "iio:device", 10) != 0)
			continue;
		char raw_p[256], scale_p[256];
		snprintf(raw_p, sizeof(raw_p), "/sys/bus/iio/devices/%s/in_illuminance_raw", ent->d_name);
		int raw = read_int_file(raw_p, -1);
		if (raw < 0) {
			snprintf(raw_p, sizeof(raw_p), "/sys/bus/iio/devices/%s/in_intensity0_raw", ent->d_name);
			raw = read_int_file(raw_p, -1);
			if (raw < 0)
				continue;
			*out_lux = (double)raw * 0.5;
			found = true;
			break;
		}
		snprintf(scale_p, sizeof(scale_p), "/sys/bus/iio/devices/%s/in_illuminance_scale", ent->d_name);
		double scale = read_double_file(scale_p, 0.5);
		int si = 4;
		for (int i = 0; i < 5; i++) {
			if (fabs(scale - k_scales[i]) < 0.005) {
				si = i;
				break;
			}
		}
		if (skip_next) {
			skip_next = false;
			closedir(d);
			return false;
		}
		int next_si = si;
		if (raw < 400 && si > 0)
			next_si = si - 1;
		else if (raw > 3400 && si < 4)
			next_si = si + 1;
		if (next_si != si) {
			write_str_file(scale_p, k_scale_str[next_si]);
			skip_next = true;
		}
		*out_lux = (double)raw * scale;
		found = true;
		break;
	}
	closedir(d);
	return found;
}

#ifdef __linux__
typedef struct {
	pthread_mutex_t mu;
	pthread_cond_t cv;
	bool stop;
	bool active;
	bool fast;
	bool have_sample;
	double latest_lux;
	uint32_t seq;
} splash_als_thread_t;

static void *splash_als_worker(void *arg)
{
	splash_als_thread_t *t = (splash_als_thread_t *)arg;
	for (;;) {
		pthread_mutex_lock(&t->mu);
		while (!t->stop && !t->active)
			pthread_cond_wait(&t->cv, &t->mu);
		bool stop = t->stop;
		bool fast = t->fast;
		pthread_mutex_unlock(&t->mu);
		if (stop)
			break;

		double lux = 0.0;
		bool ok = read_als_lux(&lux);

		pthread_mutex_lock(&t->mu);
		if (ok) {
			t->latest_lux = lux;
			t->have_sample = true;
			t->seq++;
		}
		if (!t->stop && t->active) {
			struct timespec ts;
			clock_gettime(CLOCK_MONOTONIC, &ts);
			long wait_ms = fast ? 300L : 1000L;
			ts.tv_sec += wait_ms / 1000L;
			ts.tv_nsec += (wait_ms % 1000L) * 1000000L;
			if (ts.tv_nsec >= 1000000000L) {
				ts.tv_sec++;
				ts.tv_nsec -= 1000000000L;
			}
			pthread_cond_timedwait(&t->cv, &t->mu, &ts);
		}
		pthread_mutex_unlock(&t->mu);
	}
	return NULL;
}
#endif

static void update_backlight_from_als(splash_als_filter_t *filter, bool have_new_lux,
				      double lux, double dt_s)
{
	char max_p[128], cur_p[128];
	snprintf(max_p, sizeof(max_p), "%s/max_brightness", SPLASH_BL_DIR);
	snprintf(cur_p, sizeof(cur_p), "%s/brightness", SPLASH_BL_DIR);
	int max_b = read_int_file(max_p, 0);
	if (max_b <= 0)
		return;
	if (have_new_lux)
		splash_als_feed_lux(filter, lux, (uint32_t)max_b);
	uint32_t next_b = 0;
	if (splash_als_glide_tick(filter, (uint32_t)max_b, dt_s, &next_b))
		write_uint_file(cur_p, next_b);
}

static void detect_ipv4(char *out, size_t cap)
{
	snprintf(out, cap, "connecting...");
#ifdef __linux__
	struct ifaddrs *ifa = NULL;
	if (getifaddrs(&ifa) != 0)
		return;
	for (struct ifaddrs *p = ifa; p; p = p->ifa_next) {
		if (!p->ifa_addr || p->ifa_addr->sa_family != AF_INET)
			continue;
		if (p->ifa_flags & IFF_LOOPBACK)
			continue;
		struct sockaddr_in *sin = (struct sockaddr_in *)p->ifa_addr;
		char ip[INET_ADDRSTRLEN];
		if (inet_ntop(AF_INET, &sin->sin_addr, ip, sizeof(ip))) {
			snprintf(out, cap, "%s (%s)", ip, p->ifa_name);
			break;
		}
	}
	freeifaddrs(ifa);
#endif
}

static void collect_info(splash_info_t *info)
{
	memset(info, 0, sizeof(*info));
	if (!read_line_trim("/etc/echo64-board", info->board, sizeof(info->board)))
		snprintf(info->board, sizeof(info->board), "unknown");
	if (!read_line_trim("/etc/echo64-slot", info->slot, sizeof(info->slot)))
		snprintf(info->slot, sizeof(info->slot), "_a");
	struct utsname u;
	if (uname(&u) == 0)
		snprintf(info->kernel, sizeof(info->kernel), "%s", u.release);
	else
		snprintf(info->kernel, sizeof(info->kernel), "linux");
	detect_ipv4(info->ip, sizeof(info->ip));
	snprintf(info->status, sizeof(info->status), "Ready (waiting for display client)");
}

#ifdef __linux__
typedef struct {
	int fd;
	uint32_t conn_id;
	uint32_t crtc_id;
	uint32_t fb_id;
	uint32_t handle;
	uint32_t pitch;
	uint64_t map_size;
	uint32_t width;
	uint32_t height;
	uint32_t *map;
	uint32_t *shadow;
	bool crtc_active;
	drmModeModeInfo mode;
} splash_drm_t;

static void drm_close_ctx(splash_drm_t *c)
{
	free(c->shadow);
	c->shadow = NULL;
	if (c->map && c->map != MAP_FAILED)
		munmap(c->map, (size_t)c->map_size);
	if (c->fd >= 0) {
		if (c->fb_id)
			drmModeRmFB(c->fd, c->fb_id);
		if (c->handle) {
			struct drm_mode_destroy_dumb dreq = {.handle = c->handle};
			drmIoctl(c->fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dreq);
		}
		drmDropMaster(c->fd);
		close(c->fd);
	}
	memset(c, 0, sizeof(*c));
	c->fd = -1;
}

static uint32_t pick_crtc_for_connector(int fd, drmModeRes *res, drmModeConnector *conn)
{
	if (conn->encoder_id) {
		drmModeEncoder *enc = drmModeGetEncoder(fd, conn->encoder_id);
		if (enc) {
			uint32_t cid = enc->crtc_id;
			drmModeFreeEncoder(enc);
			if (cid)
				return cid;
		}
	}
	for (int i = 0; i < conn->count_encoders; i++) {
		drmModeEncoder *enc = drmModeGetEncoder(fd, conn->encoders[i]);
		if (!enc)
			continue;
		for (int j = 0; j < res->count_crtcs; j++) {
			if (enc->possible_crtcs & (1u << j)) {
				uint32_t cid = res->crtcs[j];
				drmModeFreeEncoder(enc);
				return cid;
			}
		}
		drmModeFreeEncoder(enc);
	}
	return 0;
}

static bool drm_open_ctx(splash_drm_t *c, const char *dev_path)
{
	memset(c, 0, sizeof(*c));
	c->fd = open(dev_path, O_RDWR | O_CLOEXEC);
	if (c->fd < 0)
		return false;

	drmModeRes *res = drmModeGetResources(c->fd);
	if (!res)
		goto fail;

	drmModeConnector *conn = NULL;
	for (int i = 0; i < res->count_connectors; i++) {
		drmModeConnector *cand = drmModeGetConnector(c->fd, res->connectors[i]);
		if (!cand)
			continue;
		if (cand->connection == DRM_MODE_CONNECTED && cand->count_modes > 0) {
			conn = cand;
			break;
		}
		drmModeFreeConnector(cand);
	}
	if (!conn) {
		drmModeFreeResources(res);
		goto fail;
	}
	c->conn_id = conn->connector_id;
	c->mode = conn->modes[0];
	c->width = c->mode.hdisplay;
	c->height = c->mode.vdisplay;
	c->crtc_id = pick_crtc_for_connector(c->fd, res, conn);
	drmModeFreeConnector(conn);
	drmModeFreeResources(res);
	if (!c->crtc_id)
		goto fail;

	struct drm_mode_create_dumb creq = {
		.width = c->width,
		.height = c->height,
		.bpp = 32,
	};
	if (drmIoctl(c->fd, DRM_IOCTL_MODE_CREATE_DUMB, &creq) < 0)
		goto fail;
	c->handle = creq.handle;
	c->pitch = creq.pitch;
	c->map_size = creq.size;

	if (drmModeAddFB(c->fd, c->width, c->height, 24, 32, c->pitch, c->handle, &c->fb_id) != 0)
		goto fail;

	struct drm_mode_map_dumb mreq = {.handle = c->handle};
	if (drmIoctl(c->fd, DRM_IOCTL_MODE_MAP_DUMB, &mreq) < 0)
		goto fail;
	c->map = mmap(NULL, (size_t)c->map_size, PROT_READ | PROT_WRITE, MAP_SHARED, c->fd,
		      (off_t)mreq.offset);
	if (c->map == MAP_FAILED) {
		c->map = NULL;
		goto fail;
	}
	c->shadow = calloc(1u, (size_t)c->map_size);
	if (!c->shadow)
		goto fail;
	return true;

fail:
	drm_close_ctx(c);
	return false;
}

static bool drm_open_any(splash_drm_t *c, const char *explicit_card)
{
	if (explicit_card && explicit_card[0])
		return drm_open_ctx(c, explicit_card);
	char path[32];
	for (int i = 0; i < 8; i++) {
		snprintf(path, sizeof(path), "/dev/dri/card%d", i);
		if (drm_open_ctx(c, path))
			return true;
	}
	return false;
}

static bool drm_present(splash_drm_t *c, const splash_info_t *info, int rotate)
{
	splash_fb_t fb = {
		.px = c->shadow,
		.phys_w = c->width,
		.phys_h = c->height,
		.stride_px = c->pitch / 4u,
		.rotate_deg = rotate,
	};
	splash_render(&fb, info);
	memcpy(c->map, c->shadow, (size_t)c->map_size);
	if (!c->crtc_active) {
		if (drmModeSetCrtc(c->fd, c->crtc_id, c->fb_id, 0, 0, &c->conn_id, 1, &c->mode) != 0)
			return false;
		c->crtc_active = true;
	} else {
		drmModeDirtyFB(c->fd, c->fb_id, NULL, 0);
	}
	return true;
}

static void drain_inotify(int ifd)
{
	char buf[512];
	while (read(ifd, buf, sizeof(buf)) > 0) {
	}
}
#endif

int main(int argc, char **argv)
{
	int rotate = 90;
	const char *card = NULL;
	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--rotate") == 0 && i + 1 < argc)
			rotate = splash_parse_rotate(argv[++i]);
		else if (strcmp(argv[i], "--card") == 0 && i + 1 < argc)
			card = argv[++i];
	}

	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_sig;
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGUSR1, &sa, NULL);

#ifdef __linux__
	mkdir(SPLASH_HOLD_DIR, 0755);
	int ifd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
	if (ifd >= 0)
		inotify_add_watch(ifd, SPLASH_HOLD_DIR, IN_CREATE | IN_DELETE | IN_MOVED_TO | IN_MOVED_FROM);

	splash_drm_t drm = { .fd = -1 };
	splash_als_filter_t als_filter;
	memset(&als_filter, 0, sizeof(als_filter));
	splash_info_t prev_info;
	memset(&prev_info, 0, sizeof(prev_info));
	bool have_drawn = false;
	struct timespec last_tick = {0}, last_info = {0};
	clock_gettime(CLOCK_MONOTONIC, &last_tick);

	splash_als_thread_t als_thr;
	memset(&als_thr, 0, sizeof(als_thr));
	pthread_mutex_init(&als_thr.mu, NULL);
	pthread_condattr_t cattr;
	pthread_condattr_init(&cattr);
	pthread_condattr_setclock(&cattr, CLOCK_MONOTONIC);
	pthread_cond_init(&als_thr.cv, &cattr);
	pthread_condattr_destroy(&cattr);
	pthread_t als_tid;
	bool als_tid_ok = (pthread_create(&als_tid, NULL, splash_als_worker, &als_thr) == 0);
	uint32_t seen_als_seq = 0;

	while (!g_stop) {
		struct timespec now;
		clock_gettime(CLOCK_MONOTONIC, &now);
		double dt_s = (double)(now.tv_sec - last_tick.tv_sec) +
			      (double)(now.tv_nsec - last_tick.tv_nsec) / 1e9;
		if (dt_s <= 0.0 || dt_s > 0.1)
			dt_s = 0.033;
		last_tick = now;

		double since_info = (double)(now.tv_sec - last_info.tv_sec) +
				    (double)(now.tv_nsec - last_info.tv_nsec) / 1e9;

		bool held = (access(SPLASH_HOLD_PATH, F_OK) == 0);
		if (held) {
			if (drm.fd >= 0) {
				drm_close_ctx(&drm);
				have_drawn = false;
				memset(&als_filter, 0, sizeof(als_filter));
			}
			pthread_mutex_lock(&als_thr.mu);
			als_thr.active = false;
			pthread_mutex_unlock(&als_thr.mu);
		} else {
			if (drm.fd < 0)
				drm_open_any(&drm, card);
			if (drm.fd >= 0) {
				if (!have_drawn || since_info >= 2.0) {
					last_info = now;
					splash_info_t info;
					collect_info(&info);
					if (!have_drawn || memcmp(&info, &prev_info, sizeof(info)) != 0) {
						int eff_rot = (drm.height > drm.width || rotate == 180) ? rotate : 0;
						if (drm_present(&drm, &info, eff_rot)) {
							prev_info = info;
							have_drawn = true;
						} else {
							drm_close_ctx(&drm);
							have_drawn = false;
						}
					}
				}
				if (have_drawn) {
					bool new_lux = false;
					double lux = 0.0;
					pthread_mutex_lock(&als_thr.mu);
					bool wake_als = !als_thr.active;
					als_thr.active = true;
					als_thr.fast = als_filter.gliding || !als_filter.initialized;
					if (als_thr.have_sample && als_thr.seq != seen_als_seq) {
						seen_als_seq = als_thr.seq;
						lux = als_thr.latest_lux;
						new_lux = true;
					}
					if (wake_als)
						pthread_cond_signal(&als_thr.cv);
					pthread_mutex_unlock(&als_thr.mu);
					update_backlight_from_als(&als_filter, new_lux, lux, dt_s);
				}
			}
		}

		/* When display-hold is present, block indefinitely in poll() -> zero idle wakeups. */
		int wait_ms = held ? -1 : ((have_drawn && als_filter.gliding) ? 33 : 250);
		if (ifd >= 0) {
			struct pollfd pfd = { .fd = ifd, .events = POLLIN };
			if (poll(&pfd, 1, wait_ms) > 0)
				drain_inotify(ifd);
		} else {
			int sl = wait_ms < 0 ? 500 : wait_ms;
			struct timespec ts = { .tv_sec = 0, .tv_nsec = (long)sl * 1000000L };
			nanosleep(&ts, NULL);
		}
	}
	pthread_mutex_lock(&als_thr.mu);
	als_thr.stop = true;
	pthread_cond_broadcast(&als_thr.cv);
	pthread_mutex_unlock(&als_thr.mu);
	if (als_tid_ok)
		pthread_join(als_tid, NULL);
	pthread_cond_destroy(&als_thr.cv);
	pthread_mutex_destroy(&als_thr.mu);
	drm_close_ctx(&drm);
	if (ifd >= 0)
		close(ifd);
#else
	(void)rotate;
	(void)card;
	splash_info_t info;
	collect_info(&info);
	fprintf(stderr, "echo64-splash: non-Linux host stub (board=%s ip=%s)\n",
		info.board, info.ip);
#endif
	return 0;
}
#endif /* !ECHO64_SPLASH_UNIT_TEST */
