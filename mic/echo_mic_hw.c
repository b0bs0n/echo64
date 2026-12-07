/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * echo_mic_hw.c — MT8519 UL9 ALSA capture, multi-SKU mixer/gain control,
 *                 hardware AEC loopback (O30/O31 <- I40/I41), evdev SW_MUTE_DEVICE,
 *                 and host mock/file capture backend.
 */
#define _POSIX_C_SOURCE 200809L

#include "echo_mic_hw.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#ifdef ECHO_MIC_USE_ALSA
#include <alloca.h>
#include <alsa/asoundlib.h>
#include <glob.h>
#include <linux/input.h>
#include <sys/ioctl.h>
#endif

#define UL9_HW_CHANNELS   6u
#define UL9_MAX_BLOCK     1920u /* 20 ms @ 96 kHz */

struct echo_mic_hw {
	pthread_mutex_t ctl_mu;
	uint32_t        board_id;
	uint32_t        sku;
	uint32_t        rate;
	uint32_t        block_frames;
	int             ref_valid;
	int             mock_mode;
	int             mock_fast;
	int             mock_fd;
	uint64_t        mock_sample_idx;
	struct timespec next_tick;
	int             evdev_fd;
	int             hw_muted;
#ifdef ECHO_MIC_USE_ALSA
	snd_ctl_t      *ctl;
	snd_pcm_t      *pcm;
	int32_t         raw6[UL9_MAX_BLOCK * UL9_HW_CHANNELS];
#endif
};

uint32_t echo_mic_detect_board(void)
{
	int fd = open("/proc/device-tree/compatible", O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return ECHO_MIC_BOARD_CANNOLI;
	char buf[256];
	ssize_t n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0)
		return ECHO_MIC_BOARD_CANNOLI;
	buf[n] = '\0';
	for (ssize_t i = 0; i < n; i++) {
		if (buf[i] == '\0')
			buf[i] = ' ';
	}
	if (strstr(buf, "churro") != NULL)
		return ECHO_MIC_BOARD_CHURRO;
	return ECHO_MIC_BOARD_CANNOLI;
}

#ifdef ECHO_MIC_USE_ALSA

static int glob_exists(const char *pattern)
{
	glob_t g;
	memset(&g, 0, sizeof(g));
	int rc = glob(pattern, GLOB_NOSORT, NULL, &g);
	int found = (rc == 0 && g.gl_pathc > 0);
	globfree(&g);
	return found;
}

static int ctl_set_int(snd_ctl_t *ctl, const char *name, long val)
{
	snd_ctl_elem_id_t *id;
	snd_ctl_elem_info_t *info;
	snd_ctl_elem_value_t *ev;
	snd_ctl_elem_id_alloca(&id);
	snd_ctl_elem_info_alloca(&info);
	snd_ctl_elem_value_alloca(&ev);

	snd_ctl_elem_id_set_interface(id, SND_CTL_ELEM_IFACE_MIXER);
	snd_ctl_elem_id_set_name(id, name);
	snd_ctl_elem_info_set_id(info, id);
	if (snd_ctl_elem_info(ctl, info) < 0)
		return -1;

	snd_ctl_elem_type_t tp = snd_ctl_elem_info_get_type(info);
	unsigned int count = snd_ctl_elem_info_get_count(info);
	if (count == 0)
		count = 1;

	if (tp == SND_CTL_ELEM_TYPE_INTEGER) {
		long lo = snd_ctl_elem_info_get_min(info);
		long hi = snd_ctl_elem_info_get_max(info);
		if (hi > lo) {
			if (val < lo) val = lo;
			if (val > hi) val = hi;
		}
	}

	snd_ctl_elem_value_set_id(ev, id);
	for (unsigned int i = 0; i < count; i++) {
		if (tp == SND_CTL_ELEM_TYPE_BOOLEAN)
			snd_ctl_elem_value_set_boolean(ev, i, val ? 1 : 0);
		else if (tp == SND_CTL_ELEM_TYPE_ENUMERATED)
			snd_ctl_elem_value_set_enumerated(ev, i, (unsigned int)val);
		else
			snd_ctl_elem_value_set_integer(ev, i, val);
	}
	return snd_ctl_elem_write(ctl, ev);
}

static int ctl_exists(snd_ctl_t *ctl, const char *name)
{
	snd_ctl_elem_id_t *id;
	snd_ctl_elem_info_t *info;
	snd_ctl_elem_id_alloca(&id);
	snd_ctl_elem_info_alloca(&info);
	snd_ctl_elem_id_set_interface(id, SND_CTL_ELEM_IFACE_MIXER);
	snd_ctl_elem_id_set_name(id, name);
	snd_ctl_elem_info_set_id(info, id);
	return snd_ctl_elem_info(ctl, info) == 0;
}

static void clear_ul9_mic_routes(snd_ctl_t *ctl)
{
	/* Clear all O26..O29 x I42..I45 switches first so stale init routes never cross-mix. */
	static const char *const outs[4] = { "O26", "O27", "O28", "O29" };
	static const char *const ins[4]  = { "I42", "I43", "I44", "I45" };
	char name[32];
	for (int o = 0; o < 4; o++) {
		for (int i = 0; i < 4; i++) {
			snprintf(name, sizeof(name), "%s %s Switch", outs[o], ins[i]);
			(void)ctl_set_int(ctl, name, 0);
		}
	}
}

static uint32_t detect_sku(snd_ctl_t *ctl, uint32_t board_id)
{
	if (board_id == ECHO_MIC_BOARD_CHURRO) {
		if (glob_exists("/sys/bus/i2c/drivers/tlv320adcx140-codec/*-004e") ||
		    ctl_exists(ctl, "ADC0 CH1_ASI_EN Switch"))
			return ECHO_MIC_SKU_TLV320ADC5120;
		return ECHO_MIC_SKU_ES7243L;
	}
	if (glob_exists("/sys/bus/i2c/drivers/ak5704/*-0010") ||
	    ctl_exists(ctl, "AK5704 Clock Mode Select"))
		return ECHO_MIC_SKU_AK5704;
	return ECHO_MIC_SKU_TLV320ADC5140;
}

static void apply_sku_init(echo_mic_hw_t *hw, int start_cut)
{
	snd_ctl_t *ctl = hw->ctl;
	clear_ul9_mic_routes(ctl);

	switch (hw->sku) {
	case ECHO_MIC_SKU_AK5704:
		(void)ctl_set_int(ctl, "AK5704 Pull-down Disable bits PSW0N", 1);
		(void)ctl_set_int(ctl, "AK5704 Pull-down Disable bits PSW1N", 1);
		(void)ctl_set_int(ctl, "AK5704 Pull-down Disable bits PSW2N", 1);
		(void)ctl_set_int(ctl, "AK5704 Clock Mode Select", 2);
		(void)ctl_set_int(ctl, "AK5704 SDTO Data Length", 2);
		(void)ctl_set_int(ctl, "AK5704 TDM Mode Select", 1);
		(void)ctl_set_int(ctl, "AK5704 ADC1A Enable", 1);
		(void)ctl_set_int(ctl, "AK5704 ADC1B Enable", 1);
		(void)ctl_set_int(ctl, "AK5704 ADC2A Enable", 1);
		(void)ctl_set_int(ctl, "AK5704 ADC2B Enable", 1);
		(void)ctl_set_int(ctl, "AK5704 SDTO1 MUX", 0);
		(void)ctl_set_int(ctl, "AK5704 SDTO2 MUX", 0);
		(void)ctl_set_int(ctl, "O26 I45 Switch", 1);
		(void)ctl_set_int(ctl, "O27 I44 Switch", 1);
		(void)ctl_set_int(ctl, "O28 I43 Switch", 1);
		(void)ctl_set_int(ctl, "O29 I42 Switch", 1);
		break;

	case ECHO_MIC_SKU_TLV320ADC5140: {
		long en = start_cut ? 0 : 1;
		(void)ctl_set_int(ctl, "CH1_ASI_EN Switch", en);
		(void)ctl_set_int(ctl, "CH2_ASI_EN Switch", en);
		(void)ctl_set_int(ctl, "CH3_ASI_EN Switch", en);
		(void)ctl_set_int(ctl, "CH4_ASI_EN Switch", en);
		(void)ctl_set_int(ctl, "Digital CH1 Out Volume", 201);
		(void)ctl_set_int(ctl, "Digital CH2 Out Volume", 201);
		(void)ctl_set_int(ctl, "Digital CH3 Out Volume", 201);
		(void)ctl_set_int(ctl, "Digital CH4 Out Volume", 201);
		(void)ctl_set_int(ctl, "O26 I42 Switch", 1);
		(void)ctl_set_int(ctl, "O27 I43 Switch", 1);
		(void)ctl_set_int(ctl, "O28 I44 Switch", 1);
		(void)ctl_set_int(ctl, "O29 I45 Switch", 1);
		break;
	}

	case ECHO_MIC_SKU_TLV320ADC5120: {
		/* Unverified on hardware; mirrors measured ES7243L slot order. */
		long en = start_cut ? 0 : 1;
		(void)ctl_set_int(ctl, "ADC0 CH1_ASI_EN Switch", en);
		(void)ctl_set_int(ctl, "ADC0 CH2_ASI_EN Switch", en);
		(void)ctl_set_int(ctl, "ADC1 CH1_ASI_EN Switch", en);
		(void)ctl_set_int(ctl, "ADC1 CH2_ASI_EN Switch", en);
		(void)ctl_set_int(ctl, "ADC0 Digital CH1 Out Volume", 201);
		(void)ctl_set_int(ctl, "ADC0 Digital CH2 Out Volume", 201);
		(void)ctl_set_int(ctl, "ADC1 Digital CH1 Out Volume", 201);
		(void)ctl_set_int(ctl, "ADC1 Digital CH2 Out Volume", 201);
		(void)ctl_set_int(ctl, "O26 I42 Switch", 1);
		(void)ctl_set_int(ctl, "O27 I43 Switch", 1);
		(void)ctl_set_int(ctl, "O28 I45 Switch", 1);
		(void)ctl_set_int(ctl, "O29 I44 Switch", 1);
		break;
	}

	case ECHO_MIC_SKU_ES7243L:
	default:
		/* Never write ES7243L ADC Mute Switch (managed by codec mute_stream). */
		(void)ctl_set_int(ctl, "O26 I42 Switch", 1);
		(void)ctl_set_int(ctl, "O27 I43 Switch", 1);
		(void)ctl_set_int(ctl, "O28 I45 Switch", 1);
		(void)ctl_set_int(ctl, "O29 I44 Switch", 1);
		break;
	}

	/* Hardware AEC reference loopback: DL2 (I40/I41) -> UL9 ch4..5 (O30/O31). */
	int r0 = ctl_set_int(ctl, "O30 I40 Switch", 1);
	int r1 = ctl_set_int(ctl, "O31 I41 Switch", 1);
	hw->ref_valid = (r0 == 0 && r1 == 0) ? 1 : 0;
}

static int apply_gain_locked(echo_mic_hw_t *hw, int db)
{
	if (!hw->ctl)
		return 0;
	if (db < 0) db = 0;
	if (db > 59) db = 59;

	switch (hw->sku) {
	case ECHO_MIC_SKU_AK5704: {
		long amp = (long)floor((double)db / 3.0);
		if (amp < 0) amp = 0;
		if (amp > 15) amp = 15;
		long dig = 145L + (long)llround(((double)db - 3.0 * (double)amp) / 0.375);
		if (dig < 0) dig = 0;
		if (dig > 255) dig = 255;
		static const char *const ins[4] = { "1A", "1B", "2A", "2B" };
		char name[48];
		for (int i = 0; i < 4; i++) {
			snprintf(name, sizeof(name), "AK5704 MIC Amp Gain %s", ins[i]);
			(void)ctl_set_int(hw->ctl, name, amp);
			snprintf(name, sizeof(name), "AK5704 Input Digital Volume %s", ins[i]);
			(void)ctl_set_int(hw->ctl, name, dig);
		}
		return 0;
	}
	case ECHO_MIC_SKU_TLV320ADC5140: {
		char name[48];
		for (int c = 1; c <= 4; c++) {
			snprintf(name, sizeof(name), "Analog CH%d Mic Gain Volume", c);
			(void)ctl_set_int(hw->ctl, name, db);
		}
		return 0;
	}
	case ECHO_MIC_SKU_ES7243L: {
		long pga = (long)floor((double)db / 3.0);
		if (pga < 0) pga = 0;
		if (pga > 14) pga = 14;
		long dig = 191L + (long)llround(((double)db - 3.0 * (double)pga) / 0.5);
		if (dig < 0) dig = 0;
		if (dig > 255) dig = 255;
		static const char *const pfx[2] = { "ADC0", "ADC1" };
		char name[48];
		for (int i = 0; i < 2; i++) {
			snprintf(name, sizeof(name), "%s PGA1 Gain", pfx[i]);
			(void)ctl_set_int(hw->ctl, name, pga);
			snprintf(name, sizeof(name), "%s PGA2 Gain", pfx[i]);
			(void)ctl_set_int(hw->ctl, name, pga);
			snprintf(name, sizeof(name), "%s ADC Capture Volume", pfx[i]);
			(void)ctl_set_int(hw->ctl, name, dig);
		}
		return 0;
	}
	case ECHO_MIC_SKU_TLV320ADC5120:
		(void)ctl_set_int(hw->ctl, "ADC0 Analog CH1 Mic Gain Volume", db);
		(void)ctl_set_int(hw->ctl, "ADC0 Analog CH2 Mic Gain Volume", db);
		(void)ctl_set_int(hw->ctl, "ADC1 Analog CH1 Mic Gain Volume", db);
		(void)ctl_set_int(hw->ctl, "ADC1 Analog CH2 Mic Gain Volume", db);
		return 0;
	default:
		return 0;
	}
}

static int evdev_query_mute(int fd, int *muted_out)
{
	unsigned long sw_bits[(SW_MAX + sizeof(long) * 8) / (sizeof(long) * 8)];
	memset(sw_bits, 0, sizeof(sw_bits));
	if (ioctl(fd, EVIOCGSW(sizeof(sw_bits)), sw_bits) < 0)
		return -1;
	size_t idx = (size_t)SW_MUTE_DEVICE / (sizeof(long) * 8);
	size_t bit = (size_t)SW_MUTE_DEVICE % (sizeof(long) * 8);
	*muted_out = (sw_bits[idx] & (1UL << bit)) ? 1 : 0;
	return 0;
}

static int open_mute_evdev(int *initial_muted)
{
	*initial_muted = 0;
	for (int i = 0; i < 16; i++) {
		char path[32];
		snprintf(path, sizeof(path), "/dev/input/event%d", i);
		int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
		if (fd < 0)
			continue;
		unsigned long sw_cap[(SW_MAX + sizeof(long) * 8) / (sizeof(long) * 8)];
		memset(sw_cap, 0, sizeof(sw_cap));
		if (ioctl(fd, EVIOCGBIT(EV_SW, sizeof(sw_cap)), sw_cap) >= 0) {
			size_t idx = (size_t)SW_MUTE_DEVICE / (sizeof(long) * 8);
			size_t bit = (size_t)SW_MUTE_DEVICE % (sizeof(long) * 8);
			if (sw_cap[idx] & (1UL << bit)) {
				(void)evdev_query_mute(fd, initial_muted);
				return fd;
			}
		}
		close(fd);
	}
	return -1;
}

#endif /* ECHO_MIC_USE_ALSA */

static void timespec_add_ns(struct timespec *ts, uint64_t ns)
{
	ts->tv_nsec += (long)(ns % 1000000000ULL);
	ts->tv_sec += (time_t)(ns / 1000000000ULL);
	if (ts->tv_nsec >= 1000000000L) {
		ts->tv_nsec -= 1000000000L;
		ts->tv_sec += 1;
	}
}

echo_mic_hw_t *echo_mic_hw_open(const echo_mic_hw_cfg_t *cfg, char *err, size_t err_sz)
{
	echo_mic_hw_t *hw = calloc(1, sizeof(*hw));
	if (!hw) {
		if (err && err_sz)
			snprintf(err, err_sz, "out of memory");
		return NULL;
	}
	pthread_mutex_init(&hw->ctl_mu, NULL);
	hw->mock_fd = -1;
	hw->evdev_fd = -1;

	hw->board_id = (cfg && cfg->board_id) ? cfg->board_id : echo_mic_detect_board();
	int gain_db = (cfg && cfg->init_gain_db >= 0) ? cfg->init_gain_db : 20;

	if (cfg && cfg->mock_mode) {
		hw->mock_mode = 1;
		hw->mock_fast = cfg->mock_fast;
		hw->sku = ECHO_MIC_SKU_MOCK;
		hw->rate = cfg->mock_rate ? cfg->mock_rate
					  : ((hw->board_id == ECHO_MIC_BOARD_CHURRO) ? 48000u : 96000u);
		hw->block_frames = hw->rate / 50u; /* 20 ms */
		hw->ref_valid = 1;
		if (cfg->mock_file && cfg->mock_file[0]) {
			hw->mock_fd = open(cfg->mock_file, O_RDONLY | O_CLOEXEC);
			if (hw->mock_fd < 0) {
				if (err && err_sz)
					snprintf(err, err_sz, "open mock file %s: %s",
						 cfg->mock_file, strerror(errno));
				echo_mic_hw_close(hw);
				return NULL;
			}
		}
		clock_gettime(CLOCK_MONOTONIC, &hw->next_tick);
		return hw;
	}

#ifdef ECHO_MIC_USE_ALSA
	const char *card = (cfg && cfg->alsa_card && cfg->alsa_card[0]) ? cfg->alsa_card : "hw:0";
	const char *pcm_dev = (cfg && cfg->alsa_pcm && cfg->alsa_pcm[0]) ? cfg->alsa_pcm : "hw:0,9";

	hw->evdev_fd = open_mute_evdev(&hw->hw_muted);

	int rc = snd_ctl_open(&hw->ctl, card, 0);
	if (rc < 0) {
		if (err && err_sz)
			snprintf(err, err_sz, "snd_ctl_open(%s): %s", card, snd_strerror(rc));
		echo_mic_hw_close(hw);
		return NULL;
	}

	hw->sku = detect_sku(hw->ctl, hw->board_id);
	hw->rate = (hw->board_id == ECHO_MIC_BOARD_CHURRO) ? 48000u : 96000u;
	hw->block_frames = hw->rate / 50u; /* 1920 @ 96k, 960 @ 48k */

	int start_cut = (cfg && cfg->start_cut) || hw->hw_muted;
	apply_sku_init(hw, start_cut);
	(void)apply_gain_locked(hw, gain_db);

	rc = snd_pcm_open(&hw->pcm, pcm_dev, SND_PCM_STREAM_CAPTURE, 0);
	if (rc < 0) {
		if (err && err_sz)
			snprintf(err, err_sz, "snd_pcm_open(%s): %s", pcm_dev, snd_strerror(rc));
		echo_mic_hw_close(hw);
		return NULL;
	}

	snd_pcm_hw_params_t *hwp;
	snd_pcm_hw_params_alloca(&hwp);
	snd_pcm_hw_params_any(hw->pcm, hwp);

	unsigned int rate = hw->rate;
	/* Fit cleanly inside MT8519 UL9's 256 KiB DMA cap: 4 x 20 ms = 80 ms @ 96 kHz (184 KiB). */
	snd_pcm_uframes_t period = hw->block_frames / 2u; /* 10 ms periods */
	snd_pcm_uframes_t buf_frames = period * 8u;       /* 80 ms buffer */

	if ((rc = snd_pcm_hw_params_set_access(hw->pcm, hwp, SND_PCM_ACCESS_RW_INTERLEAVED)) < 0 ||
	    (rc = snd_pcm_hw_params_set_format(hw->pcm, hwp, SND_PCM_FORMAT_S32_LE)) < 0 ||
	    (rc = snd_pcm_hw_params_set_channels(hw->pcm, hwp, UL9_HW_CHANNELS)) < 0 ||
	    (rc = snd_pcm_hw_params_set_rate_near(hw->pcm, hwp, &rate, NULL)) < 0 ||
	    (rc = snd_pcm_hw_params_set_period_size_near(hw->pcm, hwp, &period, NULL)) < 0 ||
	    (rc = snd_pcm_hw_params_set_buffer_size_near(hw->pcm, hwp, &buf_frames)) < 0 ||
	    (rc = snd_pcm_hw_params(hw->pcm, hwp)) < 0 ||
	    (rc = snd_pcm_prepare(hw->pcm)) < 0) {
		if (err && err_sz)
			snprintf(err, err_sz, "hw_params(%s): %s", pcm_dev, snd_strerror(rc));
		echo_mic_hw_close(hw);
		return NULL;
	}
	if (rate != hw->rate) {
		if (err && err_sz)
			snprintf(err, err_sz, "ALSA negotiated rate %u != %u", rate, hw->rate);
		echo_mic_hw_close(hw);
		return NULL;
	}
	return hw;
#else
	(void)gain_db;
	if (err && err_sz)
		snprintf(err, err_sz, "built without ALSA support; pass --mock-rate for host mode");
	echo_mic_hw_close(hw);
	return NULL;
#endif
}

void echo_mic_hw_close(echo_mic_hw_t *hw)
{
	if (!hw)
		return;
#ifdef ECHO_MIC_USE_ALSA
	if (hw->pcm)
		snd_pcm_close(hw->pcm);
	if (hw->ctl)
		snd_ctl_close(hw->ctl);
#endif
	if (hw->mock_fd >= 0)
		close(hw->mock_fd);
	if (hw->evdev_fd >= 0)
		close(hw->evdev_fd);
	pthread_mutex_destroy(&hw->ctl_mu);
	free(hw);
}

uint32_t echo_mic_hw_board(const echo_mic_hw_t *hw)        { return hw ? hw->board_id : 0u; }
uint32_t echo_mic_hw_rate(const echo_mic_hw_t *hw)         { return hw ? hw->rate : 0u; }
uint32_t echo_mic_hw_block_frames(const echo_mic_hw_t *hw) { return hw ? hw->block_frames : 0u; }
int      echo_mic_hw_ref_valid(const echo_mic_hw_t *hw)    { return hw ? hw->ref_valid : 0; }
int      echo_mic_hw_evdev_fd(const echo_mic_hw_t *hw)     { return hw ? hw->evdev_fd : -1; }

int echo_mic_hw_set_gain(echo_mic_hw_t *hw, int gain_db)
{
	if (!hw || hw->mock_mode)
		return 0;
#ifdef ECHO_MIC_USE_ALSA
	pthread_mutex_lock(&hw->ctl_mu);
	int rc = apply_gain_locked(hw, gain_db);
	pthread_mutex_unlock(&hw->ctl_mu);
	return rc;
#else
	(void)gain_db;
	return 0;
#endif
}

void echo_mic_hw_set_codec_cut(echo_mic_hw_t *hw, int cut)
{
	if (!hw || hw->mock_mode)
		return;
#ifdef ECHO_MIC_USE_ALSA
	pthread_mutex_lock(&hw->ctl_mu);
	long en = cut ? 0 : 1;
	if (hw->sku == ECHO_MIC_SKU_TLV320ADC5140 && hw->ctl) {
		(void)ctl_set_int(hw->ctl, "CH1_ASI_EN Switch", en);
		(void)ctl_set_int(hw->ctl, "CH2_ASI_EN Switch", en);
		(void)ctl_set_int(hw->ctl, "CH3_ASI_EN Switch", en);
		(void)ctl_set_int(hw->ctl, "CH4_ASI_EN Switch", en);
	} else if (hw->sku == ECHO_MIC_SKU_TLV320ADC5120 && hw->ctl) {
		(void)ctl_set_int(hw->ctl, "ADC0 CH1_ASI_EN Switch", en);
		(void)ctl_set_int(hw->ctl, "ADC0 CH2_ASI_EN Switch", en);
		(void)ctl_set_int(hw->ctl, "ADC1 CH1_ASI_EN Switch", en);
		(void)ctl_set_int(hw->ctl, "ADC1 CH2_ASI_EN Switch", en);
	}
	pthread_mutex_unlock(&hw->ctl_mu);
#else
	(void)cut;
#endif
}

int echo_mic_hw_read_mute(echo_mic_hw_t *hw, int *muted_out)
{
	if (!hw || !muted_out)
		return -1;
	*muted_out = hw->hw_muted;
#ifdef ECHO_MIC_USE_ALSA
	if (hw->evdev_fd < 0)
		return 0;
	struct input_event ev;
	int need_resync = 0;
	for (;;) {
		ssize_t n = read(hw->evdev_fd, &ev, sizeof(ev));
		if (n < 0) {
			if (errno == EAGAIN || errno == EWOULDBLOCK)
				break;
			if (errno == EINTR)
				continue;
			need_resync = 1;
			break;
		}
		if ((size_t)n < sizeof(ev))
			break;
		if (ev.type == EV_SYN && ev.code == SYN_DROPPED)
			need_resync = 1;
		else if (ev.type == EV_SW && ev.code == SW_MUTE_DEVICE)
			hw->hw_muted = ev.value ? 1 : 0;
	}
	if (need_resync)
		(void)evdev_query_mute(hw->evdev_fd, &hw->hw_muted);
	*muted_out = hw->hw_muted;
#endif
	return 0;
}

int echo_mic_hw_read_block(echo_mic_hw_t *hw, int32_t *out_5ch, int *discont_out,
			   volatile int *stop_flag)
{
	if (discont_out)
		*discont_out = 0;
	if (!hw || !out_5ch)
		return -1;

	if (hw->mock_mode) {
		uint64_t step_ns = hw->mock_fast ? 2000000ULL : 20000000ULL;
		timespec_add_ns(&hw->next_tick, step_ns);
		struct timespec now;
		clock_gettime(CLOCK_MONOTONIC, &now);
		if (hw->next_tick.tv_sec > now.tv_sec ||
		    (hw->next_tick.tv_sec == now.tv_sec && hw->next_tick.tv_nsec > now.tv_nsec)) {
			struct timespec rem;
			rem.tv_sec = hw->next_tick.tv_sec - now.tv_sec;
			rem.tv_nsec = hw->next_tick.tv_nsec - now.tv_nsec;
			if (rem.tv_nsec < 0) {
				rem.tv_sec -= 1;
				rem.tv_nsec += 1000000000L;
			}
			(void)nanosleep(&rem, NULL);
		}
		if (stop_flag && *stop_flag)
			return -1;

		size_t need = (size_t)hw->block_frames * ECHO_MIC_RAW_CHANNELS * sizeof(int32_t);
		if (hw->mock_fd >= 0) {
			uint8_t *dst = (uint8_t *)out_5ch;
			size_t got = 0;
			while (got < need) {
				ssize_t r = read(hw->mock_fd, dst + got, need - got);
				if (r == 0) {
					if (lseek(hw->mock_fd, 0, SEEK_SET) < 0) {
						memset(dst + got, 0, need - got);
						break;
					}
					if (got == 0 && lseek(hw->mock_fd, 0, SEEK_END) == 0) {
						memset(dst, 0, need);
						break;
					}
					(void)lseek(hw->mock_fd, 0, SEEK_SET);
					continue;
				}
				if (r < 0) {
					if (errno == EINTR) {
						if (stop_flag && *stop_flag)
							return -1;
						continue;
					}
					return -1;
				}
				got += (size_t)r;
			}
		} else {
			/* Synthetic 1 kHz gentle sine on mics so live tests see non-zero waveform. */
			for (uint32_t i = 0; i < hw->block_frames; i++) {
				double t = (double)(hw->mock_sample_idx++) / (double)hw->rate;
				int32_t v = (int32_t)llround(0.05 * 2147483647.0 * sin(2.0 * 3.14159265358979323846 * 1000.0 * t));
				out_5ch[i * 5u + 0] = v;
				out_5ch[i * 5u + 1] = v;
				out_5ch[i * 5u + 2] = v;
				out_5ch[i * 5u + 3] = 0;
				out_5ch[i * 5u + 4] = 0;
			}
		}
		return 0;
	}

#ifdef ECHO_MIC_USE_ALSA
	uint32_t got = 0;
	while (got < hw->block_frames) {
		if (stop_flag && *stop_flag)
			return -1;
		snd_pcm_sframes_t n = snd_pcm_readi(
			hw->pcm, hw->raw6 + (size_t)got * UL9_HW_CHANNELS,
			(snd_pcm_uframes_t)(hw->block_frames - got));
		if (n < 0) {
			if (n == -EINTR)
				continue;
			if (n == -EPIPE || n == -ESTRPIPE) {
				if (discont_out)
					*discont_out = 1;
				int rec = snd_pcm_recover(hw->pcm, (int)n, 1);
				if (rec < 0)
					return -1;
				continue;
			}
			return -1;
		}
		got += (uint32_t)n;
	}

	/* Canonicalize 6-ch UL9 [m0, m1, m2, unwired, refL, refR] -> 5-ch [m0, m1, m2, refL, refR]. */
	for (uint32_t i = 0; i < hw->block_frames; i++) {
		const int32_t *s = hw->raw6 + (size_t)i * UL9_HW_CHANNELS;
		int32_t *d = out_5ch + (size_t)i * ECHO_MIC_RAW_CHANNELS;
		d[0] = s[0];
		d[1] = s[1];
		d[2] = s[2];
		d[3] = s[4];
		d[4] = s[5];
	}
	return 0;
#else
	return -1;
#endif
}
