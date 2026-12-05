/*
 * alsa_extplug_cannoli.c — ALSA extplug PCM plugin for Echo Dot 5th Gen (cannoli).
 *
 * Accepts 96 kHz stereo S16_LE or S32_LE from any ALSA client, runs the
 * malloc-free ARMv8 NEON cannoli_dsp chain, and writes 96 kHz stereo S16_LE
 * to the slave hardware PCM (hw:0,1, MT8519 DL2 -> ETDM2 -> MAX98396 / TAS2764).
 *
 * Reads live volume/EQ/flags/ultrasound lock-free from /run/echo-dsp/state
 * (keeping the last valid state if a snapshot read races) and polls cached
 * thermal zone sysfs paths every 15 s when thermal_mode is auto (-1).
 */
#define _POSIX_C_SOURCE 200809L

#include "cannoli_dsp.h"
#include "echo_dsp_ctl.h"

#include <alsa/asoundlib.h>
#include <alsa/pcm_external.h>
#include <alsa/pcm_extplug.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define MAX_SYSFS_SCAN  32
#define THERMAL_ZONES   4 /* cpu_virtual/soc_max/cpu-thermal, skin_virtual, case_virtual, back_virtual */
#define THERMAL_POLL_S  15.0

typedef struct {
	snd_pcm_extplug_t ext;
	cannoli_dsp_t     dsp;

	/* Shared control mmap + last known good state (never reverts to defaults on retry). */
	int               shm_fd;
	echo_dsp_state_t *shm;
	echo_dsp_state_t  last_good;
	struct timespec   last_shm_try;

	/* Cached sysfs thermal paths (discovered once in open, polled every 15 s in auto mode). */
	char              thermal_zone_path[THERMAL_ZONES][64];
	char              cooler_path[64];
	struct timespec   last_thermal_poll;
	int               thermal_at[THERMAL_ZONES];
	int               thermal_tier;
	int               last_thermal_mode;

	/* Non-interleaved fallback scratch buffers (kept off the RT callback stack). */
	int32_t           ni_in[CANNOLI_DSP_FRAME * 2];
	int16_t           ni_out[CANNOLI_DSP_FRAME * 2];
} cannoli_extplug_t;

static double elapsed_sec(const struct timespec *a, const struct timespec *b)
{
	return (double)(b->tv_sec - a->tv_sec) + (double)(b->tv_nsec - a->tv_nsec) * 1e-9;
}

static int read_sysfs_str(const char *path, char *buf, size_t sz)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	ssize_t n = read(fd, buf, sz - 1);
	close(fd);
	if (n <= 0)
		return -1;
	buf[n] = '\0';
	while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' '))
		buf[--n] = '\0';
	return 0;
}

static int read_sysfs_int(const char *path, int *out)
{
	char buf[32];
	if (read_sysfs_str(path, buf, sizeof(buf)) < 0)
		return -1;
	char *end = NULL;
	long v = strtol(buf, &end, 10);
	if (end == buf || (*end != '\0'))
		return -1;
	*out = (int)v;
	return 0;
}

static void try_map_shm(cannoli_extplug_t *p)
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
	if (m == MAP_FAILED) {
		close(fd);
		return;
	}
	p->shm_fd = fd;
	p->shm    = (echo_dsp_state_t *)m;
}

static int step_hysteresis(int temp, int at, const int trips[6], const int hyst[6])
{
	while (at < 6 && temp >= trips[at])
		at++;
	while (at > 0 && temp < trips[at - 1] - hyst[at - 1])
		at--;
	return at;
}

/* Discover matching sysfs thermal zone and audio_cooler paths once at plugin open (zero malloc). */
static void discover_thermal_paths(cannoli_extplug_t *p)
{
	int zone_prio[THERMAL_ZONES] = { 0, 0, 0, 0 }; /* cpu_virtual(3) > soc_max(2) > cpu-thermal(1) */
	char path[96];
	char type[48];

	memset(p->thermal_zone_path, 0, sizeof(p->thermal_zone_path));
	memset(p->cooler_path, 0, sizeof(p->cooler_path));

	for (int i = 0; i < MAX_SYSFS_SCAN; i++) {
		snprintf(path, sizeof(path), "/sys/class/thermal/thermal_zone%d/type", i);
		if (read_sysfs_str(path, type, sizeof(type)) < 0)
			continue;

		int z = -1;
		int prio = 1;
		if (strcmp(type, "cpu_virtual") == 0)       { z = 0; prio = 3; }
		else if (strcmp(type, "soc_max") == 0)      { z = 0; prio = 2; }
		else if (strcmp(type, "cpu-thermal") == 0)  { z = 0; prio = 1; }
		else if (strcmp(type, "skin_virtual") == 0) { z = 1; }
		else if (strcmp(type, "case_virtual") == 0) { z = 2; }
		else if (strcmp(type, "back_virtual") == 0) { z = 3; }
		else continue;

		if (prio <= zone_prio[z])
			continue;

		snprintf(p->thermal_zone_path[z], sizeof(p->thermal_zone_path[z]),
		         "/sys/class/thermal/thermal_zone%d/temp", i);
		zone_prio[z] = prio;
	}

	for (int i = 0; i < MAX_SYSFS_SCAN; i++) {
		snprintf(path, sizeof(path), "/sys/class/thermal/cooling_device%d/type", i);
		if (read_sysfs_str(path, type, sizeof(type)) < 0)
			continue;
		if (strcmp(type, "audio_cooler") != 0)
			continue;
		snprintf(p->cooler_path, sizeof(p->cooler_path),
		         "/sys/class/thermal/cooling_device%d/cur_state", i);
		break;
	}
}

static void poll_thermal(cannoli_extplug_t *p)
{
	static const int cpu_trips[6]  = { 88000, 90000, 92000, 94000, 95500, 97000 };
	static const int cpu_hyst[6]   = {     0,  1900,  1900,  1900,  1400,  1400 };
	static const int skin_trips[6] = { 56000, 57000, 57500, 58500, 59000, 60000 };
	static const int skin_hyst[6]  = {     0,   900,   400,   900,   400,   900 };
	static const int tier_map[6]   = {     0,     0,     1,     2,     3,     3 };

	int best_tier = 0;

	if (p->cooler_path[0] != '\0') {
		int state = 0;
		if (read_sysfs_int(p->cooler_path, &state) == 0 && state > best_tier)
			best_tier = state;
	}

	for (int z = 0; z < THERMAL_ZONES; z++) {
		if (p->thermal_zone_path[z][0] == '\0') {
			p->thermal_at[z] = 0;
			continue;
		}
		int temp = 0;
		if (read_sysfs_int(p->thermal_zone_path[z], &temp) < 0) {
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

static void refresh_controls(cannoli_extplug_t *p)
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

	/* Poll cached sysfs thermal paths every 15 s in auto mode, or immediately on forced -> auto. */
	int is_auto    = (p->last_good.thermal_mode < 0 || p->last_good.thermal_mode > 3);
	int was_forced = (p->last_thermal_mode >= 0 && p->last_thermal_mode <= 3);
	if (is_auto && (was_forced || elapsed_sec(&p->last_thermal_poll, &now) >= THERMAL_POLL_S)) {
		p->last_thermal_poll = now;
		poll_thermal(p);
	}
	p->last_thermal_mode = p->last_good.thermal_mode;

	cannoli_dsp_apply_state(&p->dsp, &p->last_good, p->thermal_tier);
}

static snd_pcm_sframes_t cannoli_transfer(snd_pcm_extplug_t *ext,
                                          const snd_pcm_channel_area_t *dst_areas,
                                          snd_pcm_uframes_t dst_offset,
                                          const snd_pcm_channel_area_t *src_areas,
                                          snd_pcm_uframes_t src_offset,
                                          snd_pcm_uframes_t size)
{
	cannoli_extplug_t *p = (cannoli_extplug_t *)ext->private_data;
	refresh_controls(p);

	int src_interleaved = (src_areas[0].addr == src_areas[1].addr &&
	                       src_areas[0].step == src_areas[1].step &&
	                       ((ext->format == SND_PCM_FORMAT_S16_LE && src_areas[0].step == 32 &&
	                         src_areas[1].first - src_areas[0].first == 16) ||
	                        (ext->format == SND_PCM_FORMAT_S32_LE && src_areas[0].step == 64 &&
	                         src_areas[1].first - src_areas[0].first == 32)));
	int dst_interleaved = (dst_areas[0].addr == dst_areas[1].addr &&
	                       dst_areas[0].step == 32 && dst_areas[1].step == 32 &&
	                       dst_areas[1].first - dst_areas[0].first == 16);

	if (src_interleaved && dst_interleaved) {
		uint8_t *dst_base = (uint8_t *)dst_areas[0].addr + (dst_areas[0].first / 8);
		const uint8_t *src_base = (const uint8_t *)src_areas[0].addr + (src_areas[0].first / 8);
		int16_t *out = (int16_t *)(dst_base + dst_offset * 4);
		if (ext->format == SND_PCM_FORMAT_S16_LE) {
			const int16_t *in = (const int16_t *)(src_base + src_offset * 4);
			cannoli_dsp_process_s16_to_s16(&p->dsp, in, out, (size_t)size);
		} else {
			const int32_t *in = (const int32_t *)(src_base + src_offset * 8);
			cannoli_dsp_process_s32_to_s16(&p->dsp, in, out, (size_t)size);
		}
		return (snd_pcm_sframes_t)size;
	}

	/* Generic fallback for non-interleaved / unusual channel layouts (zero malloc, zero RT stack). */
	size_t off = 0;
	while (off < (size_t)size) {
		size_t n = (size_t)size - off;
		if (n > CANNOLI_DSP_FRAME)
			n = CANNOLI_DSP_FRAME;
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
		cannoli_dsp_process_s32_to_s16(&p->dsp, p->ni_in, p->ni_out, n);
		for (size_t i = 0; i < n; i++) {
			for (int ch = 0; ch < 2; ch++) {
				uint8_t *dp = (uint8_t *)dst_areas[ch].addr +
				              (dst_areas[ch].first + (dst_offset + off + i) * dst_areas[ch].step) / 8;
				*(int16_t *)dp = p->ni_out[i * 2 + ch];
			}
		}
		off += n;
	}
	return (snd_pcm_sframes_t)size;
}

static int cannoli_init(snd_pcm_extplug_t *ext)
{
	cannoli_extplug_t *p = (cannoli_extplug_t *)ext->private_data;
	if (ext->rate != CANNOLI_DSP_RATE) {
		SNDERR("cannoli_dsp requires %d Hz (got %u Hz)", CANNOLI_DSP_RATE, ext->rate);
		return -EINVAL;
	}
	/* Apply current controls first so cannoli_dsp_reset snaps vol_gain to the active target. */
	refresh_controls(p);
	cannoli_dsp_reset(&p->dsp);
	return 0;
}

static int cannoli_close(snd_pcm_extplug_t *ext)
{
	cannoli_extplug_t *p = (cannoli_extplug_t *)ext->private_data;
	if (p) {
		if (p->shm)
			munmap(p->shm, sizeof(*p->shm));
		if (p->shm_fd >= 0)
			close(p->shm_fd);
		free(p);
	}
	return 0;
}

static const snd_pcm_extplug_callback_t cannoli_callback = {
	.transfer = cannoli_transfer,
	.init     = cannoli_init,
	.close    = cannoli_close,
};

__attribute__((visibility("default")))
SND_PCM_PLUGIN_DEFINE_FUNC(cannoli_dsp)
{
	snd_config_iterator_t i, next;
	snd_config_t *sconf = NULL;

	if (stream != SND_PCM_STREAM_PLAYBACK) {
		SNDERR("cannoli_dsp supports playback only");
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
		SNDERR("cannoli_dsp: unknown field %s", id);
		return -EINVAL;
	}

	if (!sconf) {
		SNDERR("cannoli_dsp: missing slave definition");
		return -EINVAL;
	}

	cannoli_extplug_t *p = calloc(1, sizeof(*p));
	if (!p)
		return -ENOMEM;
	p->shm_fd = -1;
	echo_dsp_state_defaults(&p->last_good);
	p->last_thermal_mode = p->last_good.thermal_mode;
	cannoli_dsp_init(&p->dsp, CANNOLI_DSP_RATE);
	try_map_shm(p);
	discover_thermal_paths(p);
	poll_thermal(p);
	clock_gettime(CLOCK_MONOTONIC, &p->last_shm_try);
	p->last_thermal_poll = p->last_shm_try;

	p->ext.version      = SND_PCM_EXTPLUG_VERSION;
	p->ext.name         = "Echo Dot 5th Gen (cannoli) DSP";
	p->ext.callback     = &cannoli_callback;
	p->ext.private_data = p;

	int err = snd_pcm_extplug_create(&p->ext, name, root, sconf, stream, mode);
	if (err < 0) {
		if (p->shm) munmap(p->shm, sizeof(*p->shm));
		if (p->shm_fd >= 0) close(p->shm_fd);
		free(p);
		return err;
	}

	static const unsigned int fmts[2] = { SND_PCM_FORMAT_S16_LE, SND_PCM_FORMAT_S32_LE };
	snd_pcm_extplug_set_param_minmax(&p->ext, SND_PCM_EXTPLUG_HW_CHANNELS, 2, 2);
	snd_pcm_extplug_set_param_list(&p->ext, SND_PCM_EXTPLUG_HW_FORMAT, 2, fmts);

	snd_pcm_extplug_set_slave_param_minmax(&p->ext, SND_PCM_EXTPLUG_HW_CHANNELS, 2, 2);
	snd_pcm_extplug_set_slave_param(&p->ext, SND_PCM_EXTPLUG_HW_FORMAT, SND_PCM_FORMAT_S16_LE);

	*pcmp = p->ext.pcm;
	return 0;
}

__attribute__((visibility("default")))
SND_PCM_PLUGIN_SYMBOL(cannoli_dsp);
