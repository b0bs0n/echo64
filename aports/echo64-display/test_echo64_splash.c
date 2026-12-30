// SPDX-License-Identifier: GPL-2.0-only
#define ECHO64_SPLASH_UNIT_TEST 1
#include "echo64-splash.c"

#include <assert.h>

static void test_rotation_and_render(void)
{
	/* Portrait 800x1280 physical buffer rotated 90 deg -> 1280x800 landscape. */
	const uint32_t pw = 800u, ph = 1280u;
	uint32_t *buf = calloc((size_t)pw * ph, sizeof(uint32_t));
	assert(buf != NULL);

	splash_fb_t fb = {
		.px = buf,
		.phys_w = pw,
		.phys_h = ph,
		.stride_px = pw,
		.rotate_deg = 90,
	};
	assert(splash_logical_w(&fb) == 1280u);
	assert(splash_logical_h(&fb) == 800u);

	splash_info_t info = {
		.board = "crown",
		.slot = "_a",
		.kernel = "6.18.56",
		.ip = "192.0.2.10 (wlan0)",
		.status = "Ready (waiting for display client)",
	};
	splash_render(&fb, &info);

	/* Verify non-uniform output: background, card, accent bar, and rendered text pixels. */
	size_t fg_hits = 0, accent_hits = 0, card_hits = 0;
	for (size_t i = 0; i < (size_t)pw * ph; i++) {
		if (buf[i] == 0x00F1F5F9u)
			fg_hits++;
		else if (buf[i] == 0x0038BDF8u)
			accent_hits++;
		else if (buf[i] == 0x0018202Au)
			card_hits++;
	}
	assert(fg_hits > 5000u);
	assert(accent_hits > 4000u);
	assert(card_hits > 100000u);

	/* Out-of-bounds draws must clip safely without memory errors under ASan. */
	splash_put_px(&fb, 9999u, 9999u, 0x00FFFFFFu);
	splash_draw_text(&fb, 1260u, 790u, "CLIP_TEST_OVERFLOW", 4u, 0x00FFFFFFu);

	free(buf);
}

static void test_als_curve(void)
{
	assert(splash_als_to_backlight(0, 0) == 0u);
	/* Missing ALS falls back to safe mid-brightness and stays >= 1 even for max=1. */
	uint32_t def = splash_als_to_backlight(-1, 1023u);
	assert(def >= 500u && def <= 600u);
	assert(splash_als_to_backlight(-1, 1u) == 1u);
	assert(splash_als_to_backlight(-1, 100000000u) == 55000000u);

	assert(splash_parse_rotate("0") == 0);
	assert(splash_parse_rotate("90") == 90);
	assert(splash_parse_rotate("180") == 180);
	assert(splash_parse_rotate("270") == 270);
	assert(splash_parse_rotate("45") == 90);
	assert(splash_parse_rotate("bogus") == 90);

	/* Dark room stays readable (>= 4% floor), monotonically rises to 100%, gentle 1-LSB steps. */
	uint32_t prev = 0u;
	const int samples[] = {0, 1, 2, 10, 50, 200, 1000, 4096, 20000};
	for (size_t i = 0; i < sizeof(samples) / sizeof(samples[0]); i++) {
		uint32_t v = splash_als_to_backlight(samples[i], 1023u);
		assert(v >= 40u && v <= 1023u);
		assert(v >= prev);
		prev = v;
	}
	assert(prev == 1023u);
	/* Auto-ranged fine scale (0.03125 lux/LSB) keeps dim-room 1-LSB steps gentle. */
	uint32_t b0 = splash_perceptual_to_pwm(splash_lux_to_perceptual(0.0), 1023u);
	uint32_t b1 = splash_perceptual_to_pwm(splash_lux_to_perceptual(0.03125), 1023u);
	uint32_t b2 = splash_perceptual_to_pwm(splash_lux_to_perceptual(0.0625), 1023u);
	assert(b1 >= b0 && b1 - b0 <= 12u);
	assert(b2 >= b1 && b2 - b1 <= 12u);

	/* Two-stage EMA + hysteresis suppresses dim-room chatter completely. */
	splash_als_filter_t f;
	memset(&f, 0, sizeof(f));
	uint32_t out = 0;
	splash_als_feed_lux(&f, 0.78, 1023u);
	assert(splash_als_glide_tick(&f, 1023u, 0.033, &out));
	uint32_t init_b = out;
	for (int i = 0; i < 40; i++) {
		double lux = 0.75 + 0.03125 * (double)(i % 3);
		splash_als_feed_lux(&f, lux, 1023u);
		assert(!splash_als_glide_tick(&f, 1023u, 0.033, &out));
	}
	assert(f.last_written == init_b);

	/* Genuine lighting change glides smoothly in fine steps and stops writing once settled. */
	uint32_t bright_target = splash_als_to_backlight(1000, 1023u);
	int writes = 0;
	uint32_t last = init_b;
	uint32_t max_jump = 0;
	for (int i = 0; i < 150; i++) {
		if (i % 8 == 0)
			splash_als_feed_lux(&f, 120.0, 1023u);
		if (splash_als_glide_tick(&f, 1023u, 0.033, &out)) {
			uint32_t jump = (out > last) ? (out - last) : (last - out);
			if (jump > max_jump)
				max_jump = jump;
			last = out;
			writes++;
		}
	}
	assert(writes >= 20 && max_jump <= 25u && out >= bright_target - 30u);
	for (int i = 0; i < 15; i++)
		assert(!splash_als_glide_tick(&f, 1023u, 0.033, &out));
}

int main(void)
{
	test_rotation_and_render();
	test_als_curve();
	printf("test_echo64_splash: ALL PASSED\n");
	return 0;
}
