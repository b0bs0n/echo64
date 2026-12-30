/*
 * alsa_extplug.c — ALSA extplug PCM plugin shared by all echo64 playback DSP boards.
 *
 * Compiled once per board (-DEDSP_BOARD_CANNOLI, -DEDSP_BOARD_CHURRO, or
 * -DEDSP_BOARD_CROWN, see board.h) into libasound_module_pcm_<board>_dsp.so.
 * Accepts stereo S16_LE or S32_LE at the board rate, runs the malloc-free board
 * DSP chain, and writes the board's output format (S16_LE, S24_LE, or S32_LE)
 * to the slave hardware PCM.
 *
 * Reads live controls lock-free from /run/echo-dsp/state (keeping the last valid
 * state if a snapshot read races). The thermal zone and audio_cooler files are
 * opened once at plugin open and re-read with pread() every 15 s in auto thermal
 * mode (-1), so the transfer callback never resolves a sysfs path.
 */
#define _POSIX_C_SOURCE 200809L

#include "board.h"
#include "echo_dsp_ctl.h"

#include <alsa/asoundlib.h>
#include <alsa/pcm_external.h>
#include <alsa/pcm_extplug.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define MAX_SYSFS_SCAN    32
#define MAX_THERMAL_ZONES 4 /* cpu_virtual/soc_max/cpu-thermal, skin/board0, case/board1, back/board2 */
#define THERMAL_POLL_S    15.0

#define OUT_BITS   (8u * (unsigned int)sizeof(board_out_t))
#define OUT_FORMAT EDSP_BOARD_OUT_FMT

typedef struct {
	snd_pcm_extplug_t ext;
	board_dsp_t       dsp;

	/* Shared control mmap + last known good state (never reverts to defaults on retry). */
	echo_dsp_state_t *shm;
	echo_dsp_state_t  last_good;
	struct timespec   last_shm_try;

	/* Thermal sysfs files held open from plugin open (-1 = absent). */
	int               zone_fd[MAX_THERMAL_ZONES];
	int               cooler_fd;
	struct timespec   last_thermal_poll;
	int               thermal_at[MAX_THERMAL_ZONES];
	int               thermal_tier;
	int               last_thermal_mode;

	/* Non-interleaved fallback scratch buffers (kept off the RT callback stack). */
	int32_t           ni_in[EDSP_BOARD_FRAME * 2];
	board_out_t       ni_out[EDSP_BOARD_FRAME * 2];
} plugin_t;

static double elapsed_sec(const struct timespec *a, const struct timespec *b)
{
	return (double)(b->tv_sec - a->tv_sec) + (double)(b->tv_nsec - a->tv_nsec) * 1e-9;
}

/* sysfs attributes regenerate on every read at offset 0, so one fd serves every poll. */
static int pread_str(int fd, char *buf, size_t sz)
{
	ssize_t n;
	do {
		n = pread(fd, buf, sz - 1, 0);
	} while (n < 0 && errno == EINTR);
	if (n <= 0)
		return -1;
	buf[n] = '\0';
	while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' '))
		buf[--n] = '\0';
	return 0;
}

static int pread_int(int fd, int *out)
{
	char buf[32];
	if (fd < 0 || pread_str(fd, buf, sizeof(buf)) < 0)
		return -1;
	char *end = NULL;
	long v = strtol(buf, &end, 10);
	if (end == buf || *end != '\0')
		return -1;
	*out = (int)v;
	return 0;
}

static int read_path_str(const char *path, char *buf, size_t sz)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	int rc = pread_str(fd, buf, sz);
	close(fd);
	return rc;
}

static void try_map_shm(plugin_t *p)
{
	if (p->shm)
		return;
	int fd = open(ECHO_DSP_STATE_PATH, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return;
	struct stat st;
	if (fstat(fd, &st) < 0 || st.st_size < (off_t)sizeof(echo_dsp_state_t)) {
		close(fd);
		return;
	}
	void *m = mmap(NULL, sizeof(echo_dsp_state_t), PROT_READ, MAP_SHARED, fd, 0);
	close(fd); /* the mapping stays valid without the fd */
	if (m == MAP_FAILED)
		return;
	p->shm = (echo_dsp_state_t *)m;
}

static int step_hysteresis(int temp, int at, const int trips[6], const int hyst[6])
{
	while (at < 6 && temp >= trips[at])
		at++;
	while (at > 0 && temp < trips[at - 1] - hyst[at - 1])
		at--;
	return at;
}

/* Replace *slot with a fresh O_RDONLY fd for path; keeps the old fd if open fails. */
static int reopen_into(int *slot, const char *path)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	if (*slot >= 0)
		close(*slot);
	*slot = fd;
	return 0;
}

/* Find the matching thermal zones and audio_cooler once at plugin open and keep them open. */
static void open_thermal_files(plugin_t *p)
{
	int zone_prio[MAX_THERMAL_ZONES] = { 0 }; /* higher priority wins per slot */
	char path[96];
	char type[48];

	for (int i = 0; i < MAX_SYSFS_SCAN; i++) {
		snprintf(path, sizeof(path), "/sys/class/thermal/thermal_zone%d/type", i);
		if (read_path_str(path, type, sizeof(type)) < 0)
			continue;

		int z = -1;
		int prio = 1;
		if (strcmp(type, "cpu_virtual") == 0)         { z = 0; prio = 3; }
		else if (strcmp(type, "soc_max") == 0)        { z = 0; prio = 2; }
		else if (strcmp(type, "cpu-thermal") == 0)    { z = 0; prio = 1; }
		else if (strcmp(type, "skin_virtual") == 0)   { z = 1; prio = 2; }
		else if (strcmp(type, "board0-thermal") == 0) { z = 1; prio = 1; }
		else if (strcmp(type, "case_virtual") == 0)   { z = 2; prio = 2; }
		else if (strcmp(type, "board1-thermal") == 0) { z = 2; prio = 1; }
		else if (strcmp(type, "back_virtual") == 0)   { z = 3; prio = 2; }
		else if (strcmp(type, "board2-thermal") == 0) { z = 3; prio = 1; }
		else continue;

		if (prio <= zone_prio[z])
			continue;
		snprintf(path, sizeof(path), "/sys/class/thermal/thermal_zone%d/temp", i);
		if (reopen_into(&p->zone_fd[z], path) == 0)
			zone_prio[z] = prio;
	}

	for (int i = 0; i < MAX_SYSFS_SCAN; i++) {
		snprintf(path, sizeof(path), "/sys/class/thermal/cooling_device%d/type", i);
		if (read_path_str(path, type, sizeof(type)) < 0 || strcmp(type, "audio_cooler") != 0)
			continue;
		snprintf(path, sizeof(path), "/sys/class/thermal/cooling_device%d/cur_state", i);
		if (reopen_into(&p->cooler_fd, path) == 0)
			break;
	}
}

static void close_thermal_files(plugin_t *p)
{
	for (int z = 0; z < MAX_THERMAL_ZONES; z++) {
		if (p->zone_fd[z] >= 0)
			close(p->zone_fd[z]);
		p->zone_fd[z] = -1;
	}
	if (p->cooler_fd >= 0)
		close(p->cooler_fd);
	p->cooler_fd = -1;
}

static void poll_thermal(plugin_t *p)
{
	static const int cpu_trips[6]  = { 88000, 90000, 92000, 94000, 95500, 97000 };
	static const int cpu_hyst[6]   = {     0,  1900,  1900,  1900,  1400,  1400 };
#if defined(EDSP_BOARD_CROWN)
	/* Match crown skin_virtual envelope (48..56 C). */
	static const int skin_trips[6] = { 48000, 50000, 52000, 54000, 55000, 56000 };
	static const int skin_hyst[6]  = {     0,  1000,  1000,  1000,   500,   500 };
#else
	static const int skin_trips[6] = { 56000, 57000, 57500, 58500, 59000, 60000 };
	static const int skin_hyst[6]  = {     0,   900,   400,   900,   400,   900 };
#endif
	static const int tier_map[6]   = {     0,     0,     1,     2,     3,     3 };

	int best_tier = 0;
	int state = 0;
	if (pread_int(p->cooler_fd, &state) == 0 && state > best_tier)
		best_tier = state;

	for (int z = 0; z < MAX_THERMAL_ZONES; z++) {
		int temp = 0;
		if (pread_int(p->zone_fd[z], &temp) < 0) {
			p->thermal_at[z] = 0;
			continue;
		}
		const int *trips = (z == 0) ? cpu_trips : skin_trips;
		const int *hyst  = (z == 0) ? cpu_hyst  : skin_hyst;
		int at = step_hysteresis(temp, p->thermal_at[z], trips, hyst);
		p->thermal_at[z] = at;
		if (at > 0 && tier_map[at - 1] > best_tier)
			best_tier = tier_map[at - 1];
	}

	if (best_tier > 3)
		best_tier = 3;
	p->thermal_tier = best_tier;
}

static void refresh_controls(plugin_t *p)
{
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);

	if (!p->shm && elapsed_sec(&p->last_shm_try, &now) >= 1.0) {
		p->last_shm_try = now;
		try_map_shm(p);
	}

	echo_dsp_state_t snap;
	if (p->shm && echo_dsp_state_snapshot(p->shm, &snap))
		p->last_good = snap;

	/* Poll every 15 s in auto mode, or immediately on a forced -> auto switch. */
	int is_auto    = (p->last_good.thermal_mode < 0 || p->last_good.thermal_mode > 3);
	int was_forced = (p->last_thermal_mode >= 0 && p->last_thermal_mode <= 3);
	if (is_auto && (was_forced || elapsed_sec(&p->last_thermal_poll, &now) >= THERMAL_POLL_S)) {
		p->last_thermal_poll = now;
		poll_thermal(p);
	}
	p->last_thermal_mode = p->last_good.thermal_mode;

	board_dsp_apply(&p->dsp, &p->last_good, p->thermal_tier);
}

static snd_pcm_sframes_t plugin_transfer(snd_pcm_extplug_t *ext,
                                         const snd_pcm_channel_area_t *dst_areas,
                                         snd_pcm_uframes_t dst_offset,
                                         const snd_pcm_channel_area_t *src_areas,
                                         snd_pcm_uframes_t src_offset,
                                         snd_pcm_uframes_t size)
{
	plugin_t *p = (plugin_t *)ext->private_data;
	refresh_controls(p);

	int src_interleaved = (src_areas[0].addr == src_areas[1].addr &&
	                       (src_areas[0].first & 7u) == 0 &&
	                       src_areas[0].step == src_areas[1].step &&
	                       ((ext->format == SND_PCM_FORMAT_S16_LE && src_areas[0].step == 32 &&
	                         src_areas[1].first == src_areas[0].first + 16) ||
	                        (ext->format == SND_PCM_FORMAT_S32_LE && src_areas[0].step == 64 &&
	                         src_areas[1].first == src_areas[0].first + 32)));
	int dst_interleaved = (dst_areas[0].addr == dst_areas[1].addr &&
	                       (dst_areas[0].first & 7u) == 0 &&
	                       dst_areas[0].step == 2 * OUT_BITS && dst_areas[1].step == 2 * OUT_BITS &&
	                       dst_areas[1].first == dst_areas[0].first + OUT_BITS);

	if (src_interleaved && dst_interleaved) {
		uint8_t *dst_base = (uint8_t *)dst_areas[0].addr + (dst_areas[0].first / 8);
		const uint8_t *src_base = (const uint8_t *)src_areas[0].addr + (src_areas[0].first / 8);
		board_out_t *out = (board_out_t *)(dst_base + dst_offset * 2 * sizeof(board_out_t));
		if (ext->format == SND_PCM_FORMAT_S16_LE) {
			const int16_t *in = (const int16_t *)(src_base + src_offset * 4);
			board_dsp_from_s16(&p->dsp, in, out, (size_t)size);
		} else {
			const int32_t *in = (const int32_t *)(src_base + src_offset * 8);
			board_dsp_from_s32(&p->dsp, in, out, (size_t)size);
		}
		return (snd_pcm_sframes_t)size;
	}

	/* Generic fallback for non-interleaved / unusual channel layouts (zero malloc, zero RT stack). */
	size_t off = 0;
	while (off < (size_t)size) {
		size_t n = (size_t)size - off;
		if (n > EDSP_BOARD_FRAME)
			n = EDSP_BOARD_FRAME;
		for (size_t i = 0; i < n; i++) {
			for (int ch = 0; ch < 2; ch++) {
				const uint8_t *sp = (const uint8_t *)src_areas[ch].addr +
				                    (src_areas[ch].first + (src_offset + off + i) * src_areas[ch].step) / 8;
				if (ext->format == SND_PCM_FORMAT_S16_LE)
					p->ni_in[i * 2 + ch] = (int32_t)(*(const int16_t *)sp) * 65536;
				else
					p->ni_in[i * 2 + ch] = *(const int32_t *)sp;
			}
		}
		board_dsp_from_s32(&p->dsp, p->ni_in, p->ni_out, n);
		for (size_t i = 0; i < n; i++) {
			for (int ch = 0; ch < 2; ch++) {
				uint8_t *dp = (uint8_t *)dst_areas[ch].addr +
				              (dst_areas[ch].first + (dst_offset + off + i) * dst_areas[ch].step) / 8;
				*(board_out_t *)dp = p->ni_out[i * 2 + ch];
			}
		}
		off += n;
	}
	return (snd_pcm_sframes_t)size;
}

static int plugin_init(snd_pcm_extplug_t *ext)
{
	plugin_t *p = (plugin_t *)ext->private_data;
	if (ext->rate != EDSP_BOARD_RATE) {
		SNDERR(EDSP_PLUGIN_NAME " requires %d Hz (got %u Hz)", EDSP_BOARD_RATE, ext->rate);
		return -EINVAL;
	}
	/* Apply current controls first so the reset snaps vol_gain to the active target. */
	refresh_controls(p);
	board_dsp_reset(&p->dsp);
	return 0;
}

static void plugin_free(plugin_t *p)
{
	if (p->shm)
		munmap(p->shm, sizeof(*p->shm));
	close_thermal_files(p);
	free(p);
}

static int plugin_close(snd_pcm_extplug_t *ext)
{
	plugin_t *p = (plugin_t *)ext->private_data;
	if (p)
		plugin_free(p);
	return 0;
}

static const snd_pcm_extplug_callback_t plugin_callback = {
	.transfer = plugin_transfer,
	.init     = plugin_init,
	.close    = plugin_close,
};

/* Two-step so EDSP_PLUGIN expands (cannoli_dsp) before alsa-lib pastes the entry names. */
#define PLUGIN_DEFINE_FUNC(id) SND_PCM_PLUGIN_DEFINE_FUNC(id)
#define PLUGIN_SYMBOL(id)      SND_PCM_PLUGIN_SYMBOL(id)

__attribute__((visibility("default")))
PLUGIN_DEFINE_FUNC(EDSP_PLUGIN)
{
	snd_config_iterator_t i, next;
	snd_config_t *sconf = NULL;

	if (stream != SND_PCM_STREAM_PLAYBACK) {
		SNDERR(EDSP_PLUGIN_NAME " supports playback only");
		return -EINVAL;
	}

	snd_config_for_each(i, next, conf) {
		snd_config_t *n = snd_config_iterator_entry(i);
		const char *id;
		if (snd_config_get_id(n, &id) < 0)
			continue;
		if (strcmp(id, "comment") == 0 || strcmp(id, "type") == 0 || strcmp(id, "hint") == 0)
			continue;
		if (strcmp(id, "slave") == 0) {
			sconf = n;
			continue;
		}
		SNDERR(EDSP_PLUGIN_NAME ": unknown field %s", id);
		return -EINVAL;
	}

	if (!sconf) {
		SNDERR(EDSP_PLUGIN_NAME ": missing slave definition");
		return -EINVAL;
	}

	plugin_t *p = calloc(1, sizeof(*p));
	if (!p)
		return -ENOMEM;
	for (int z = 0; z < MAX_THERMAL_ZONES; z++)
		p->zone_fd[z] = -1;
	p->cooler_fd = -1;
	echo_dsp_state_defaults(&p->last_good);
	p->last_thermal_mode = p->last_good.thermal_mode;
	board_dsp_init(&p->dsp, EDSP_BOARD_RATE);
	try_map_shm(p);
	open_thermal_files(p);
	poll_thermal(p);
	clock_gettime(CLOCK_MONOTONIC, &p->last_shm_try);
	p->last_thermal_poll = p->last_shm_try;

	p->ext.version      = SND_PCM_EXTPLUG_VERSION;
	p->ext.name         = EDSP_BOARD_DESC;
	p->ext.callback     = &plugin_callback;
	p->ext.private_data = p;

	int err = snd_pcm_extplug_create(&p->ext, name, root, sconf, stream, mode);
	if (err < 0) {
		plugin_free(p);
		return err;
	}

	static const unsigned int fmts[2] = { SND_PCM_FORMAT_S16_LE, SND_PCM_FORMAT_S32_LE };
	if ((err = snd_pcm_extplug_set_param_minmax(&p->ext, SND_PCM_EXTPLUG_HW_CHANNELS, 2, 2)) < 0 ||
	    (err = snd_pcm_extplug_set_param_list(&p->ext, SND_PCM_EXTPLUG_HW_FORMAT, 2, fmts)) < 0 ||
	    (err = snd_pcm_extplug_set_slave_param_minmax(&p->ext, SND_PCM_EXTPLUG_HW_CHANNELS, 2, 2)) < 0 ||
	    (err = snd_pcm_extplug_set_slave_param(&p->ext, SND_PCM_EXTPLUG_HW_FORMAT, OUT_FORMAT)) < 0) {
		snd_pcm_extplug_delete(&p->ext);
		return err;
	}

	*pcmp = p->ext.pcm;
	return 0;
}

__attribute__((visibility("default")))
PLUGIN_SYMBOL(EDSP_PLUGIN);
