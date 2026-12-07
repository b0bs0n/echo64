/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * echo_mic_hw.h — MT8519 UL9 hardware capture, SKU mixer control, evdev mute, and host mock.
 */
#ifndef ECHO_MIC_HW_H
#define ECHO_MIC_HW_H

#include "echo_mic_abi.h"

#include <stdint.h>

enum {
	ECHO_MIC_SKU_NONE          = 0,
	ECHO_MIC_SKU_AK5704        = 1,
	ECHO_MIC_SKU_TLV320ADC5140 = 2,
	ECHO_MIC_SKU_ES7243L       = 3,
	ECHO_MIC_SKU_TLV320ADC5120 = 4,
	ECHO_MIC_SKU_MOCK          = 5,
};

typedef struct {
	uint32_t    board_id;    /* 0 = auto-detect */
	const char *alsa_card;   /* default "hw:0" */
	const char *alsa_pcm;    /* default "hw:0,9" */
	int         mock_mode;   /* 1 = synthetic/file capture instead of ALSA */
	uint32_t    mock_rate;   /* 96000, 48000, or 16000 */
	const char *mock_file;   /* optional raw 5-ch S32_LE file (loops at EOF) */
	int         mock_fast;   /* 1 = minimal pacing for unit tests */
	int         init_gain_db;/* initial mic gain 0..59 (default 20) */
	int         start_cut;   /* 1 = keep TI ASI_EN disabled until unmuted */
} echo_mic_hw_cfg_t;

typedef struct echo_mic_hw echo_mic_hw_t;

/* Auto-detect board from device-tree compatible (returns CANNOLI or CHURRO). */
uint32_t echo_mic_detect_board(void);

/* Open capture backend (ALSA UL9 + mixer setup on Linux, or mock/file backend). */
echo_mic_hw_t *echo_mic_hw_open(const echo_mic_hw_cfg_t *cfg, char *err, size_t err_sz);

void echo_mic_hw_close(echo_mic_hw_t *hw);

uint32_t echo_mic_hw_board(const echo_mic_hw_t *hw);
uint32_t echo_mic_hw_rate(const echo_mic_hw_t *hw);
uint32_t echo_mic_hw_block_frames(const echo_mic_hw_t *hw);
int      echo_mic_hw_ref_valid(const echo_mic_hw_t *hw);

/* Set hardware PGA/digital mic gain (0..59 dB). Thread-safe via internal mutex. */
int echo_mic_hw_set_gain(echo_mic_hw_t *hw, int gain_db);

/* Toggle hardware codec ASI cut on TI TLV320ADC5140/5120 (no-op on AK5704/ES7243L/mock). */
void echo_mic_hw_set_codec_cut(echo_mic_hw_t *hw, int cut);

/* Optional evdev fd for SW_MUTE_DEVICE (-1 if unavailable). */
int echo_mic_hw_evdev_fd(const echo_mic_hw_t *hw);

/* Query current hardware mute latch state (0 or 1); also handles SYN_DROPPED re-sync. */
int echo_mic_hw_read_mute(echo_mic_hw_t *hw, int *muted_out);

/*
 * Read one 20 ms canonical 5-ch S32_LE block [m0, m1, m2, refL, refR].
 * Sets *discont_out = 1 if an ALSA capture overrun/recovery occurred.
 * Returns 0 on success, -1 on fatal/stop error.
 */
int echo_mic_hw_read_block(echo_mic_hw_t *hw, int32_t *out_5ch, int *discont_out,
			   volatile int *stop_flag);

#endif /* ECHO_MIC_HW_H */
