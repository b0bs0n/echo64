/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * echo_mic_hw.h — MT8519 UL9 hardware capture, SKU mixer control, evdev mute, and host mock.
 */
#ifndef ECHO_MIC_HW_H
#define ECHO_MIC_HW_H

#include "echo_mic_abi.h"

#include <stdint.h>

enum {
	ECHO_MIC_SKU_AK5704        = 1,
	ECHO_MIC_SKU_TLV320ADC5140 = 2,
	ECHO_MIC_SKU_ES7243L       = 3,
	ECHO_MIC_SKU_TLV320ADC5120 = 4,
	ECHO_MIC_SKU_MOCK          = 5,
	ECHO_MIC_SKU_CROWN_FPGA    = 6,
};

typedef struct {
	uint32_t    board_id;    /* 0 = auto-detect */
	const char *alsa_card;   /* default from SKU ("hw:0") */
	const char *alsa_pcm;    /* default from SKU ("hw:0,9" or "plughw:0,1") */
	int         mock_mode;   /* 1 = synthetic/file capture instead of ALSA */
	uint32_t    mock_rate;   /* 96000, 48000, or 16000 */
	const char *mock_file;   /* optional raw N-ch S32_LE file (loops at EOF) */
	int         mock_fast;   /* 1 = minimal pacing for unit tests */
	int         init_gain_db;/* initial mic gain 0..59 (default 20) */
	int         start_cut;   /* 1 = keep TI ASI_EN disabled until unmuted */
	const char *mute_sysfs_path; /* optional override for sysfs mute fallback */
} echo_mic_hw_cfg_t;

/* Default platform privacy-gating sysfs state attribute (0 = unmuted, non-zero = muted). */
#define ECHO_MIC_MUTE_SYSFS_PATH "/sys/devices/platform/amazon-gating/state"

typedef struct echo_mic_hw echo_mic_hw_t;

/* Auto-detect board from device-tree compatible (returns CANNOLI, CHURRO, or CROWN). */
uint32_t echo_mic_detect_board(void);

/* Open capture backend (ALSA capture + mixer setup on Linux, or mock/file backend). */
echo_mic_hw_t *echo_mic_hw_open(const echo_mic_hw_cfg_t *cfg, char *err, size_t err_sz);

void echo_mic_hw_close(echo_mic_hw_t *hw);

uint32_t echo_mic_hw_board(const echo_mic_hw_t *hw);
uint32_t echo_mic_hw_rate(const echo_mic_hw_t *hw);
uint32_t echo_mic_hw_block_frames(const echo_mic_hw_t *hw);
uint32_t echo_mic_hw_mics(const echo_mic_hw_t *hw);
uint32_t echo_mic_hw_channels(const echo_mic_hw_t *hw);
int      echo_mic_hw_ref_valid(const echo_mic_hw_t *hw);

/* Set hardware PGA/digital mic gain (0..59 dB). Thread-safe via internal mutex. */
int echo_mic_hw_set_gain(echo_mic_hw_t *hw, int gain_db);

/* Toggle the codec ASI_EN cut on SKUs that have it (TI TLV320ADC5140/5120); no-op otherwise. */
void echo_mic_hw_set_codec_cut(echo_mic_hw_t *hw, int cut);

/* Optional evdev fd for SW_MUTE_DEVICE (-1 if unavailable). */
int echo_mic_hw_evdev_fd(const echo_mic_hw_t *hw);

/* Optional sysfs fd for hardware mute polling when evdev is unavailable (-1 if none). */
int echo_mic_hw_mute_sysfs_fd(const echo_mic_hw_t *hw);

/* Open platform privacy-gating sysfs state attribute (NULL uses ECHO_MIC_MUTE_SYSFS_PATH). */
int echo_mic_mute_sysfs_open(const char *path, int *initial_muted);

/* Read current mute state (0 = unmuted, 1 = muted) from an open sysfs state fd. */
int echo_mic_mute_sysfs_read(int fd, int *muted_out);

/* Query current hardware mute latch state (0 or 1); handles evdev and sysfs fallback. */
int echo_mic_hw_read_mute(echo_mic_hw_t *hw, int *muted_out);

/*
 * Read one 20 ms canonical (n_mics + 2)-ch S32_LE block [m0..mN-1, refL, refR].
 * Sets *discont_out = 1 if an ALSA capture overrun/recovery occurred.
 * Returns 0 on success, -1 on fatal/stop error.
 */
int echo_mic_hw_read_block(echo_mic_hw_t *hw, int32_t *out_raw, int *discont_out,
			   volatile int *stop_flag);

#endif /* ECHO_MIC_HW_H */
