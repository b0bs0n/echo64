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

#define MAX_HW_CHANNELS 6u

#ifdef ECHO_MIC_USE_ALSA
/*
 * Gain control kinds. DIRECT writes dB as-is; HALF_DB writes 2 * dB (0.5 dB steps);
 * COARSE/FINE split dB into a 3 dB analog step plus a digital trim:
 *   coarse = clamp(floor(dB / 3), 0, coarse_max)
 *   fine   = clamp(fine_base + round((dB - 3 * coarse) / fine_step), 0, 255)
 */
enum { GAIN_DIRECT, GAIN_COARSE, GAIN_FINE, GAIN_HALF_DB };

typedef struct {
	const char *name;
	long        val;
} ctl_kv_t;

typedef struct {
	const char *name;
	int         kind;
} gain_ctl_t;

/* Declarative per-codec setup; every list is NULL-terminated and written in order. */
typedef struct {
	uint32_t           sku;
	uint32_t           board;
	const char        *probe_glob;  /* NULL with probe_ctl = board fallback */
	const char        *probe_ctl;
	int                has_mt8519_xbar;
	const char        *default_card;
	const char        *default_pcm;
	uint32_t           default_rate;
	uint32_t           hw_channels;
	uint32_t           n_mics;
	int                slot_map[ECHO_MIC_RAW_MAX_CHANNELS]; /* hw slot for each canonical ch */
	int                route_in[4]; /* I4x feeding O26..O29 (when has_mt8519_xbar) */
	const char *const *asi_en;      /* TI ASI enables: written first at open and on privacy cut */
	const ctl_kv_t    *init;
	const gain_ctl_t  *gain;
	long               coarse_max;
	long               fine_base;
	double             fine_step;
} sku_desc_t;

static const ctl_kv_t ak5704_init[] = {
	{ "AK5704 Pull-down Disable bits PSW0N", 1 },
	{ "AK5704 Pull-down Disable bits PSW1N", 1 },
	{ "AK5704 Pull-down Disable bits PSW2N", 1 },
	{ "AK5704 Clock Mode Select", 2 },
	{ "AK5704 SDTO Data Length", 2 },
	{ "AK5704 TDM Mode Select", 1 },
	{ "AK5704 ADC1A Enable", 1 },
	{ "AK5704 ADC1B Enable", 1 },
	{ "AK5704 ADC2A Enable", 1 },
	{ "AK5704 ADC2B Enable", 1 },
	{ "AK5704 SDTO1 MUX", 0 },
	{ "AK5704 SDTO2 MUX", 0 },
	{ NULL, 0 },
};

static const gain_ctl_t ak5704_gain[] = {
	{ "AK5704 MIC Amp Gain 1A", GAIN_COARSE }, { "AK5704 Input Digital Volume 1A", GAIN_FINE },
	{ "AK5704 MIC Amp Gain 1B", GAIN_COARSE }, { "AK5704 Input Digital Volume 1B", GAIN_FINE },
	{ "AK5704 MIC Amp Gain 2A", GAIN_COARSE }, { "AK5704 Input Digital Volume 2A", GAIN_FINE },
	{ "AK5704 MIC Amp Gain 2B", GAIN_COARSE }, { "AK5704 Input Digital Volume 2B", GAIN_FINE },
	{ NULL, 0 },
};

static const char *const tlv5140_asi_en[] = {
	"CH1_ASI_EN Switch", "CH2_ASI_EN Switch", "CH3_ASI_EN Switch", "CH4_ASI_EN Switch", NULL,
};

static const ctl_kv_t tlv5140_init[] = {
	{ "Digital CH1 Out Volume", 201 }, { "Digital CH2 Out Volume", 201 },
	{ "Digital CH3 Out Volume", 201 }, { "Digital CH4 Out Volume", 201 },
	{ NULL, 0 },
};

static const gain_ctl_t tlv5140_gain[] = {
	{ "Analog CH1 Mic Gain Volume", GAIN_DIRECT }, { "Analog CH2 Mic Gain Volume", GAIN_DIRECT },
	{ "Analog CH3 Mic Gain Volume", GAIN_DIRECT }, { "Analog CH4 Mic Gain Volume", GAIN_DIRECT },
	{ NULL, 0 },
};

static const char *const tlv5120_asi_en[] = {
	"ADC0 CH1_ASI_EN Switch", "ADC0 CH2_ASI_EN Switch",
	"ADC1 CH1_ASI_EN Switch", "ADC1 CH2_ASI_EN Switch", NULL,
};

static const ctl_kv_t tlv5120_init[] = {
	{ "ADC0 Digital CH1 Out Volume", 201 }, { "ADC0 Digital CH2 Out Volume", 201 },
	{ "ADC1 Digital CH1 Out Volume", 201 }, { "ADC1 Digital CH2 Out Volume", 201 },
	{ NULL, 0 },
};

static const gain_ctl_t tlv5120_gain[] = {
	{ "ADC0 Analog CH1 Mic Gain Volume", GAIN_DIRECT }, { "ADC0 Analog CH2 Mic Gain Volume", GAIN_DIRECT },
	{ "ADC1 Analog CH1 Mic Gain Volume", GAIN_DIRECT }, { "ADC1 Analog CH2 Mic Gain Volume", GAIN_DIRECT },
	{ NULL, 0 },
};

/* Never write the ES7243L ADC Mute Switch: the codec driver's mute_stream owns it. */
static const gain_ctl_t es7243l_gain[] = {
	{ "ADC0 PGA1 Gain", GAIN_COARSE }, { "ADC0 PGA2 Gain", GAIN_COARSE },
	{ "ADC0 ADC Capture Volume", GAIN_FINE },
	{ "ADC1 PGA1 Gain", GAIN_COARSE }, { "ADC1 PGA2 Gain", GAIN_COARSE },
	{ "ADC1 ADC Capture Volume", GAIN_FINE },
	{ NULL, 0 },
};

/* Dual TLV320AIC3101 on crown (0.5 dB steps, 0..119 = 0..59.5 dB). */
static const gain_ctl_t tlv3101_gain[] = {
	{ "ADC_A MICPGA Volume Ctrl", GAIN_HALF_DB },
	{ "ADC_B MICPGA Volume Ctrl", GAIN_HALF_DB },
	{ NULL, 0 },
};

/* Probed entries precede their board's fallback. */
static const sku_desc_t k_skus[] = {
	{ ECHO_MIC_SKU_AK5704, ECHO_MIC_BOARD_CANNOLI,
	  "/sys/bus/i2c/drivers/ak5704/*-0010", "AK5704 Clock Mode Select",
	  1, "hw:0", "hw:0,9", 96000u, 6u, 3u, { 0, 1, 2, 4, 5, -1 },
	  { 45, 44, 43, 42 }, NULL, ak5704_init, ak5704_gain, 15, 145, 0.375 },
	{ ECHO_MIC_SKU_TLV320ADC5140, ECHO_MIC_BOARD_CANNOLI, NULL, NULL,
	  1, "hw:0", "hw:0,9", 96000u, 6u, 3u, { 0, 1, 2, 4, 5, -1 },
	  { 42, 43, 44, 45 }, tlv5140_asi_en, tlv5140_init, tlv5140_gain, 0, 0, 0.0 },
	/* Unverified on hardware; mirrors the measured ES7243L slot order. */
	{ ECHO_MIC_SKU_TLV320ADC5120, ECHO_MIC_BOARD_CHURRO,
	  "/sys/bus/i2c/drivers/tlv320adcx140-codec/*-004e", "ADC0 CH1_ASI_EN Switch",
	  1, "hw:0", "hw:0,9", 48000u, 6u, 3u, { 0, 1, 2, 4, 5, -1 },
	  { 42, 43, 45, 44 }, tlv5120_asi_en, tlv5120_init, tlv5120_gain, 0, 0, 0.0 },
	{ ECHO_MIC_SKU_ES7243L, ECHO_MIC_BOARD_CHURRO, NULL, NULL,
	  1, "hw:0", "hw:0,9", 48000u, 6u, 3u, { 0, 1, 2, 4, 5, -1 },
	  { 42, 43, 45, 44 }, NULL, NULL, es7243l_gain, 14, 191, 0.5 },
	/* Echo Show 8 1st Gen: Lattice SPI 6-ch 16 kHz FPGA + dual TLV320AIC3101 ADCs. */
	{ ECHO_MIC_SKU_CROWN_FPGA, ECHO_MIC_BOARD_CROWN, NULL, NULL,
	  0, "hw:0", "plughw:0,1", 16000u, 6u, 4u, { 0, 1, 2, 3, 4, 5 },
	  { 0, 0, 0, 0 }, NULL, NULL, tlv3101_gain, 0, 0, 0.0 },
};
#endif /* ECHO_MIC_USE_ALSA */

struct echo_mic_hw {
	pthread_mutex_t ctl_mu;
	uint32_t        board_id;
	uint32_t        sku;
	uint32_t        rate;
	uint32_t        block_frames;
	uint32_t        n_mics;
	uint32_t        raw_channels;
	uint32_t        hw_channels;
	int             ref_valid;
	int             mock_mode;
	int             mock_fast;
	int             mock_fd;
	uint64_t        mock_sample_idx;
	struct timespec next_tick;
	int             evdev_fd;
	int             mute_sysfs_fd;
	int             hw_muted;
#ifdef ECHO_MIC_USE_ALSA
	const sku_desc_t *desc;
	snd_ctl_t      *ctl;
	snd_pcm_t      *pcm;
	int32_t         raw6[ECHO_MIC_RAW_MAX_BLOCK * MAX_HW_CHANNELS];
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
	if (strstr(buf, "crown") != NULL)
		return ECHO_MIC_BOARD_CROWN;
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

static void set_xbar(snd_ctl_t *ctl, int out, int in, long on)
{
	char name[32];
	snprintf(name, sizeof(name), "O%d I%d Switch", out, in);
	(void)ctl_set_int(ctl, name, on);
}

static const sku_desc_t *detect_sku(snd_ctl_t *ctl, uint32_t board_id)
{
	uint32_t board = (board_id == ECHO_MIC_BOARD_CHURRO || board_id == ECHO_MIC_BOARD_CROWN)
				 ? board_id
				 : ECHO_MIC_BOARD_CANNOLI;
	const sku_desc_t *fallback = NULL;
	for (size_t i = 0; i < sizeof(k_skus) / sizeof(k_skus[0]); i++) {
		const sku_desc_t *k = &k_skus[i];
		if (k->board != board)
			continue;
		if (!k->probe_glob && !k->probe_ctl)
			fallback = k;
		else if ((k->probe_glob && glob_exists(k->probe_glob)) ||
			 (k->probe_ctl && ctl_exists(ctl, k->probe_ctl)))
			return k;
	}
	return fallback;
}

static void set_asi_en(echo_mic_hw_t *hw, long en)
{
	for (const char *const *n = hw->desc->asi_en; n && *n; n++)
		(void)ctl_set_int(hw->ctl, *n, en);
}

static void apply_sku_init(echo_mic_hw_t *hw, int start_cut)
{
	snd_ctl_t *ctl = hw->ctl;
	const sku_desc_t *k = hw->desc;

	if (k->has_mt8519_xbar) {
		/* Clear all O26..O29 x I42..I45 switches first so stale init routes never cross-mix. */
		for (int o = 26; o <= 29; o++) {
			for (int in = 42; in <= 45; in++)
				set_xbar(ctl, o, in, 0);
		}
	}
	set_asi_en(hw, start_cut ? 0 : 1);
	for (const ctl_kv_t *kv = k->init; kv && kv->name; kv++)
		(void)ctl_set_int(ctl, kv->name, kv->val);
	if (k->has_mt8519_xbar) {
		for (int o = 0; o < 4; o++)
			set_xbar(ctl, 26 + o, k->route_in[o], 1);

		/* Hardware AEC reference loopback: DL2 (I40/I41) -> UL9 ch4..5 (O30/O31). */
		int r0 = ctl_set_int(ctl, "O30 I40 Switch", 1);
		int r1 = ctl_set_int(ctl, "O31 I41 Switch", 1);
		hw->ref_valid = (r0 == 0 && r1 == 0) ? 1 : 0;
	} else {
		/* Lattice SPI FPGA delivers 4 mics + 2 hardware AEC refs directly on ch0..5. */
		hw->ref_valid = 1;
	}
}

static int apply_gain_locked(echo_mic_hw_t *hw, int db)
{
	const sku_desc_t *k = hw->desc;
	if (!hw->ctl || !k)
		return 0;
	db = echo_mic_clamp_gain_db(db);

	long coarse = (long)floor((double)db / 3.0);
	if (coarse < 0) coarse = 0;
	if (coarse > k->coarse_max) coarse = k->coarse_max;
	long fine = 0;
	if (k->fine_step > 0.0) {
		fine = k->fine_base + (long)llround(((double)db - 3.0 * (double)coarse) / k->fine_step);
		if (fine < 0) fine = 0;
		if (fine > 255) fine = 255;
	}
	for (const gain_ctl_t *g = k->gain; g && g->name; g++) {
		long v = (g->kind == GAIN_COARSE)  ? coarse :
			 (g->kind == GAIN_FINE)    ? fine :
			 (g->kind == GAIN_HALF_DB) ? ((long)db * 2L) : (long)db;
		(void)ctl_set_int(hw->ctl, g->name, v);
	}
	return 0;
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

int echo_mic_mute_sysfs_read(int fd, int *muted_out)
{
	if (fd < 0 || !muted_out)
		return -1;
	char buf[32];
	ssize_t n;
	do {
		n = pread(fd, buf, sizeof(buf) - 1, 0);
	} while (n < 0 && errno == EINTR);
	if (n <= 0)
		return -1;
	buf[n] = '\0';

	char *p = buf;
	while (*p == ' ' || *p == '\t')
		p++;
	if (*p == '\0' || *p == '\n' || *p == '\r')
		return -1;
	char *end = NULL;
	errno = 0;
	long val = strtol(p, &end, 10);
	if (errno != 0 || end == p)
		return -1;
	while (*end == ' ' || *end == '\t' || *end == '\r' || *end == '\n')
		end++;
	if (*end != '\0')
		return -1;
	*muted_out = (val != 0) ? 1 : 0;
	return 0;
}

int echo_mic_mute_sysfs_open(const char *path, int *initial_muted)
{
	if (initial_muted)
		*initial_muted = 0;
	const char *p = (path && path[0]) ? path : ECHO_MIC_MUTE_SYSFS_PATH;
	int fd = open(p, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	int m = 0;
	if (echo_mic_mute_sysfs_read(fd, &m) < 0) {
		close(fd);
		return -1;
	}
	if (initial_muted)
		*initial_muted = m;
	return fd;
}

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
	hw->mute_sysfs_fd = -1;

	hw->board_id = (cfg && cfg->board_id) ? cfg->board_id : echo_mic_detect_board();
	hw->n_mics = echo_mic_board_mics(hw->board_id);
	hw->raw_channels = echo_mic_board_raw_channels(hw->board_id);
	hw->hw_channels = MAX_HW_CHANNELS;
	int gain_db = cfg ? echo_mic_clamp_gain_db(cfg->init_gain_db) : 20;

	if (cfg && cfg->mock_mode) {
		hw->mock_mode = 1;
		hw->mock_fast = cfg->mock_fast;
		hw->sku = ECHO_MIC_SKU_MOCK;
		uint32_t def_rate = (hw->board_id == ECHO_MIC_BOARD_CROWN)  ? 16000u :
				    (hw->board_id == ECHO_MIC_BOARD_CHURRO) ? 48000u : 96000u;
		hw->rate = cfg->mock_rate ? cfg->mock_rate : def_rate;
		if (hw->rate != 96000u && hw->rate != 48000u && hw->rate != 16000u) {
			if (err && err_sz)
				snprintf(err, err_sz, "unsupported mock rate %u (use 96000, 48000, or 16000)",
					 hw->rate);
			echo_mic_hw_close(hw);
			return NULL;
		}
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
		if (cfg->mute_sysfs_path && cfg->mute_sysfs_path[0])
			hw->mute_sysfs_fd = echo_mic_mute_sysfs_open(cfg->mute_sysfs_path, &hw->hw_muted);
		clock_gettime(CLOCK_MONOTONIC, &hw->next_tick);
		return hw;
	}

#ifdef ECHO_MIC_USE_ALSA
	const char *card = (cfg && cfg->alsa_card && cfg->alsa_card[0]) ? cfg->alsa_card : "hw:0";

	hw->evdev_fd = open_mute_evdev(&hw->hw_muted);
	if (hw->evdev_fd < 0)
		hw->mute_sysfs_fd = echo_mic_mute_sysfs_open(
			cfg ? cfg->mute_sysfs_path : NULL, &hw->hw_muted);

	int rc = snd_ctl_open(&hw->ctl, card, 0);
	if (rc < 0) {
		if (err && err_sz)
			snprintf(err, err_sz, "snd_ctl_open(%s): %s", card, snd_strerror(rc));
		echo_mic_hw_close(hw);
		return NULL;
	}

	hw->desc = detect_sku(hw->ctl, hw->board_id);
	hw->sku = hw->desc->sku;
	hw->rate = hw->desc->default_rate;
	hw->n_mics = hw->desc->n_mics;
	hw->raw_channels = hw->n_mics + ECHO_MIC_RAW_REFS;
	hw->hw_channels = hw->desc->hw_channels;
	hw->block_frames = hw->rate / 50u; /* 1920 @ 96k, 960 @ 48k, 320 @ 16k */

	const char *pcm_dev = (cfg && cfg->alsa_pcm && cfg->alsa_pcm[0])
				      ? cfg->alsa_pcm
				      : hw->desc->default_pcm;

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
	    (rc = snd_pcm_hw_params_set_channels(hw->pcm, hwp, hw->hw_channels)) < 0 ||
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
	if (hw->mute_sysfs_fd >= 0)
		close(hw->mute_sysfs_fd);
	pthread_mutex_destroy(&hw->ctl_mu);
	free(hw);
}

uint32_t echo_mic_hw_board(const echo_mic_hw_t *hw)        { return hw ? hw->board_id : 0u; }
uint32_t echo_mic_hw_rate(const echo_mic_hw_t *hw)         { return hw ? hw->rate : 0u; }
uint32_t echo_mic_hw_block_frames(const echo_mic_hw_t *hw) { return hw ? hw->block_frames : 0u; }
uint32_t echo_mic_hw_mics(const echo_mic_hw_t *hw)         { return hw ? hw->n_mics : 0u; }
uint32_t echo_mic_hw_channels(const echo_mic_hw_t *hw)     { return hw ? hw->raw_channels : 0u; }
int      echo_mic_hw_ref_valid(const echo_mic_hw_t *hw)    { return hw ? hw->ref_valid : 0; }
int      echo_mic_hw_evdev_fd(const echo_mic_hw_t *hw)     { return hw ? hw->evdev_fd : -1; }
int      echo_mic_hw_mute_sysfs_fd(const echo_mic_hw_t *hw){ return hw ? hw->mute_sysfs_fd : -1; }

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
	if (hw->ctl && hw->desc)
		set_asi_en(hw, cut ? 0 : 1);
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
	if (hw->evdev_fd >= 0) {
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
		return 0;
	}
#endif
	if (hw->mute_sysfs_fd >= 0) {
		int m = hw->hw_muted;
		if (echo_mic_mute_sysfs_read(hw->mute_sysfs_fd, &m) == 0)
			hw->hw_muted = m;
		*muted_out = hw->hw_muted;
	}
	return 0;
}

int echo_mic_hw_read_block(echo_mic_hw_t *hw, int32_t *out_raw, int *discont_out,
			   volatile int *stop_flag)
{
	if (discont_out)
		*discont_out = 0;
	if (!hw || !out_raw)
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
		if (stop_flag && __atomic_load_n(stop_flag, __ATOMIC_ACQUIRE))
			return -1;

		const uint32_t out_ch = hw->raw_channels;
		size_t need = (size_t)hw->block_frames * out_ch * sizeof(int32_t);
		if (hw->mock_fd >= 0) {
			uint8_t *dst = (uint8_t *)out_raw;
			size_t got = 0;
			int rewound = 0;
			while (got < need) {
				ssize_t r = read(hw->mock_fd, dst + got, need - got);
				if (r == 0) {
					/* Loop at EOF; EOF right after a rewind (empty file) or an unseekable file pads silence. */
					if (rewound || lseek(hw->mock_fd, 0, SEEK_SET) < 0) {
						memset(dst + got, 0, need - got);
						break;
					}
					rewound = 1;
					continue;
				}
				if (r < 0) {
					if (errno == EINTR) {
						if (stop_flag && __atomic_load_n(stop_flag, __ATOMIC_ACQUIRE))
							return -1;
						continue;
					}
					return -1;
				}
				got += (size_t)r;
				rewound = 0;
			}
		} else {
			/* Synthetic 1 kHz gentle sine on mics so live tests see non-zero waveform. */
			for (uint32_t i = 0; i < hw->block_frames; i++) {
				double t = (double)(hw->mock_sample_idx++) / (double)hw->rate;
				int32_t v = (int32_t)llround(0.05 * 2147483647.0 * sin(2.0 * 3.14159265358979323846 * 1000.0 * t));
				int32_t *d = out_raw + (size_t)i * out_ch;
				for (uint32_t m = 0; m < hw->n_mics; m++)
					d[m] = v;
				for (uint32_t r = hw->n_mics; r < out_ch; r++)
					d[r] = 0;
			}
		}
		return 0;
	}

#ifdef ECHO_MIC_USE_ALSA
	const uint32_t hw_ch = hw->hw_channels;
	const uint32_t out_ch = hw->raw_channels;
	uint32_t got = 0;
	while (got < hw->block_frames) {
		if (stop_flag && __atomic_load_n(stop_flag, __ATOMIC_ACQUIRE))
			return -1;
		snd_pcm_sframes_t n = snd_pcm_readi(
			hw->pcm, hw->raw6 + (size_t)got * hw_ch,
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

	/* Canonicalize hardware slots into [m0..mN-1, refL, refR] per SKU slot_map. */
	for (uint32_t i = 0; i < hw->block_frames; i++) {
		const int32_t *s = hw->raw6 + (size_t)i * hw_ch;
		int32_t *d = out_raw + (size_t)i * out_ch;
		for (uint32_t c = 0; c < out_ch; c++) {
			int src = hw->desc->slot_map[c];
			d[c] = (src >= 0 && (uint32_t)src < hw_ch) ? s[src] : 0;
		}
	}
	return 0;
#else
	return -1;
#endif
}
