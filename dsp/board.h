/*
 * board.h — Compile-time board selection for code shared by all playback DSP boards.
 *
 * Build with exactly one of -DEDSP_BOARD_CANNOLI, -DEDSP_BOARD_CHURRO, or -DEDSP_BOARD_CROWN.
 */
#ifndef EDSP_BOARD_H
#define EDSP_BOARD_H

#if defined(EDSP_BOARD_CANNOLI)
/* Echo Dot 5th Gen: 96 kHz S16_LE to MT8519 DL2 -> ETDM2 -> MAX98396 / TAS2764. */
#include "cannoli_dsp.h"
#define EDSP_BOARD         cannoli
#define EDSP_BOARD_DESC    "Echo Dot 5th Gen (cannoli) DSP"
#define EDSP_BOARD_RATE    CANNOLI_DSP_RATE
#define EDSP_BOARD_FRAME   CANNOLI_DSP_FRAME
#define EDSP_BOARD_OUT_CH  1
#define EDSP_BOARD_OUT_FMT SND_PCM_FORMAT_S16_LE
typedef cannoli_dsp_t      board_dsp_t;
typedef int16_t            board_out_t;
#define board_dsp_init     cannoli_dsp_init
#define board_dsp_reset    cannoli_dsp_reset
#define board_dsp_apply    cannoli_dsp_apply_state
#define board_dsp_f32      cannoli_dsp_process_f32
#define board_dsp_from_s16 cannoli_dsp_process_s16_to_s16
#define board_dsp_from_s32 cannoli_dsp_process_s32_to_s16
#elif defined(EDSP_BOARD_CHURRO)
/* Echo Pop: 48 kHz S32_LE to MT8519 DL2 -> ETDM2 -> TAS5805M PBTL. */
#include "churro_dsp.h"
#define EDSP_BOARD         churro
#define EDSP_BOARD_DESC    "Echo Pop (churro) DSP"
#define EDSP_BOARD_RATE    CHURRO_DSP_RATE
#define EDSP_BOARD_FRAME   CHURRO_DSP_FRAME
#define EDSP_BOARD_OUT_CH  1
#define EDSP_BOARD_OUT_FMT SND_PCM_FORMAT_S32_LE
typedef churro_dsp_t       board_dsp_t;
typedef int32_t            board_out_t;
#define board_dsp_init     churro_dsp_init
#define board_dsp_reset    churro_dsp_reset
#define board_dsp_apply    churro_dsp_apply_state
#define board_dsp_f32      churro_dsp_process_f32
#define board_dsp_from_s16 churro_dsp_process_s16_to_s32
#define board_dsp_from_s32 churro_dsp_process_s32_to_s32
#elif defined(EDSP_BOARD_CROWN)
/* Echo Show 8 1st Gen: 48 kHz stereo S24_LE to MT8163 AFE -> RT5616. */
#include "crown_dsp.h"
#define EDSP_BOARD         crown
#define EDSP_BOARD_DESC    "Echo Show 8 1st Gen (crown) DSP"
#define EDSP_BOARD_RATE    CROWN_DSP_RATE
#define EDSP_BOARD_FRAME   CROWN_DSP_FRAME
#define EDSP_BOARD_OUT_CH  2
#define EDSP_BOARD_OUT_FMT SND_PCM_FORMAT_S24_LE
typedef crown_dsp_t        board_dsp_t;
typedef int32_t            board_out_t;
#define board_dsp_init     crown_dsp_init
#define board_dsp_reset    crown_dsp_reset
#define board_dsp_apply    crown_dsp_apply_state
#define board_dsp_f32      crown_dsp_process_f32
#define board_dsp_from_s16 crown_dsp_process_s16_to_s24
#define board_dsp_from_s32 crown_dsp_process_s32_to_s24
#else
#error "define EDSP_BOARD_CANNOLI, EDSP_BOARD_CHURRO, or EDSP_BOARD_CROWN"
#endif

/* Two-step helpers so EDSP_BOARD expands before pasting or stringizing. */
#define EDSP_CAT_(a, b)  a##b
#define EDSP_CAT(a, b)   EDSP_CAT_(a, b)
#define EDSP_STR_(x)     #x
#define EDSP_STR(x)      EDSP_STR_(x)

#define EDSP_BOARD_NAME  EDSP_STR(EDSP_BOARD)               /* "cannoli" */
#define EDSP_PLUGIN      EDSP_CAT(EDSP_BOARD, _dsp)          /* cannoli_dsp */
#define EDSP_PLUGIN_NAME EDSP_STR(EDSP_PLUGIN)              /* "cannoli_dsp" */

#endif /* EDSP_BOARD_H */
