/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * echo_mic_dsp.h — Zero-malloc direct-form Kaiser FIR decimator (96/48 kHz -> 16 kHz).
 *
 * Stopband at 9 kHz is ~97 dB (48 kHz input) / ~105 dB (96 kHz input), and >= ~127 dB
 * further out (including 24..44 kHz ultrasound presence tones) before FlushLock at 16 kHz.
 */
#ifndef ECHO_MIC_DSP_H
#define ECHO_MIC_DSP_H

#include "echo_mic_abi.h"

#include <stdint.h>

#define ECHO_MIC_DECIM_MAX_RATIO 6u
#define ECHO_MIC_DECIM_PHASE_LEN 40u
#define ECHO_MIC_DECIM_MAX_TAPS  (ECHO_MIC_DECIM_MAX_RATIO * ECHO_MIC_DECIM_PHASE_LEN) /* 240 */
#define ECHO_MIC_DECIM_CH        4u /* 3 canonical mics + 1 mono AEC reference */

/*
 * hist is a double-length circular buffer: every sample is stored at j and j + taps, so
 * the FIR window hist[c][pos .. pos + taps - 1] is always contiguous (no per-block memmove).
 */
typedef struct {
	uint32_t raw_rate;
	uint32_t ratio;
	uint32_t taps;
	uint32_t pos;
	float    coeff[ECHO_MIC_DECIM_MAX_TAPS];
	float    hist[ECHO_MIC_DECIM_CH][2u * ECHO_MIC_DECIM_MAX_TAPS];
} echo_mic_decim_t;

void echo_mic_decim_init(echo_mic_decim_t *dec, uint32_t raw_rate);
void echo_mic_decim_reset(echo_mic_decim_t *dec);

/*
 * Decimate one 20 ms raw block (5-ch interleaved S32_LE: ch0..2 mics, ch3..4 hw refs)
 * into 320 samples @ 16 kHz double-precision [mics_320 (interleaved 3-ch), ref_320 (mono)].
 */
void echo_mic_decim_process(echo_mic_decim_t *dec, const int32_t *raw_5ch, uint32_t raw_frames,
			    double mics_320[ECHO_MIC_CLEAN_BLOCK * ECHO_MIC_RAW_MICS],
			    double ref_320[ECHO_MIC_CLEAN_BLOCK]);

#endif /* ECHO_MIC_DSP_H */
