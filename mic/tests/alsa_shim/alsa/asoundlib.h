/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * alsa/asoundlib.h — Test-only, header-only fake of the ALSA subset used by echo_mic_hw.c.
 *
 * Simulates one card whose mixer exposes a configurable control table and records every
 * (control name, value index, value) written through snd_ctl_elem_write in chronological
 * order. PCM calls succeed and remember the negotiated hw_params. All state lives in one
 * static instance, so include this header from exactly one translation unit.
 */
#ifndef ECHO_MIC_ALSA_SHIM_H
#define ECHO_MIC_ALSA_SHIM_H

#include <alloca.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifndef ESTRPIPE
#define ESTRPIPE 86 /* Linux value; absent from non-Linux errno.h */
#endif

#define ALSA_SHIM_NAME_MAX 64
#define ALSA_SHIM_MAX_LOG  1024
#define ALSA_SHIM_MAX_VALS 8

/* ---- Control types ---- */

typedef enum {
	SND_CTL_ELEM_IFACE_CARD  = 0,
	SND_CTL_ELEM_IFACE_HWDEP = 1,
	SND_CTL_ELEM_IFACE_MIXER = 2,
} snd_ctl_elem_iface_t;

typedef enum {
	SND_CTL_ELEM_TYPE_NONE       = 0,
	SND_CTL_ELEM_TYPE_BOOLEAN    = 1,
	SND_CTL_ELEM_TYPE_INTEGER    = 2,
	SND_CTL_ELEM_TYPE_ENUMERATED = 3,
} snd_ctl_elem_type_t;

typedef struct {
	snd_ctl_elem_iface_t iface;
	char                 name[ALSA_SHIM_NAME_MAX];
} snd_ctl_elem_id_t;

typedef struct {
	snd_ctl_elem_id_t   id;
	snd_ctl_elem_type_t type;
	unsigned int        count;
	long                min;
	long                max;
} snd_ctl_elem_info_t;

typedef struct {
	snd_ctl_elem_id_t id;
	long              val[ALSA_SHIM_MAX_VALS];
} snd_ctl_elem_value_t;

typedef struct {
	int  open;
	char name[ALSA_SHIM_NAME_MAX];
} snd_ctl_t;

/* ---- PCM types ---- */

typedef unsigned long snd_pcm_uframes_t;
typedef long          snd_pcm_sframes_t;

typedef enum {
	SND_PCM_STREAM_PLAYBACK = 0,
	SND_PCM_STREAM_CAPTURE  = 1,
} snd_pcm_stream_t;

typedef enum {
	SND_PCM_ACCESS_RW_INTERLEAVED = 3,
} snd_pcm_access_t;

typedef enum {
	SND_PCM_FORMAT_S32_LE = 10,
} snd_pcm_format_t;

typedef struct {
	int               access;
	int               format;
	unsigned int      channels;
	unsigned int      rate;
	snd_pcm_uframes_t period;
	snd_pcm_uframes_t buffer;
} snd_pcm_hw_params_t;

typedef struct {
	int                 open;
	int                 prepared;
	int                 stream;
	char                name[ALSA_SHIM_NAME_MAX];
	snd_pcm_hw_params_t params;
} snd_pcm_t;

/* ---- Shim configuration and recorded state ---- */

typedef struct {
	const char         *name;
	snd_ctl_elem_type_t type;
	long                min;
	long                max;
	unsigned int        count;
} alsa_shim_ctl_def_t;

typedef struct {
	char         name[ALSA_SHIM_NAME_MAX];
	unsigned int index;
	long         value;
} alsa_shim_write_t;

typedef struct {
	char   name[ALSA_SHIM_NAME_MAX];
	size_t at_write; /* number of writes recorded before this failed lookup */
} alsa_shim_miss_t;

static struct {
	const alsa_shim_ctl_def_t *ctls;
	size_t                     n_ctls;
	alsa_shim_write_t          log[ALSA_SHIM_MAX_LOG];
	size_t                     n_log;
	alsa_shim_miss_t           miss[ALSA_SHIM_MAX_LOG];
	size_t                     n_miss;
	unsigned int               range_errors;
	unsigned int               overflow;
	snd_ctl_t                  ctl;
	snd_pcm_t                  pcm;
} alsa_shim;

static inline void alsa_shim_reset(const alsa_shim_ctl_def_t *ctls, size_t n_ctls)
{
	memset(&alsa_shim, 0, sizeof(alsa_shim));
	alsa_shim.ctls = ctls;
	alsa_shim.n_ctls = n_ctls;
}

static inline void alsa_shim_copy_name(char dst[ALSA_SHIM_NAME_MAX], const char *src)
{
	size_t n = strlen(src);
	if (n >= ALSA_SHIM_NAME_MAX)
		n = ALSA_SHIM_NAME_MAX - 1;
	memcpy(dst, src, n);
	dst[n] = '\0';
}

static inline const alsa_shim_ctl_def_t *alsa_shim_find(const snd_ctl_elem_id_t *id)
{
	if (id->iface != SND_CTL_ELEM_IFACE_MIXER)
		return NULL;
	for (size_t i = 0; i < alsa_shim.n_ctls; i++) {
		if (strcmp(alsa_shim.ctls[i].name, id->name) == 0)
			return &alsa_shim.ctls[i];
	}
	return NULL;
}

static inline void alsa_shim_note_miss(const char *name)
{
	if (alsa_shim.n_miss >= ALSA_SHIM_MAX_LOG) {
		alsa_shim.overflow++;
		return;
	}
	alsa_shim_copy_name(alsa_shim.miss[alsa_shim.n_miss].name, name);
	alsa_shim.miss[alsa_shim.n_miss].at_write = alsa_shim.n_log;
	alsa_shim.n_miss++;
}

/* ---- alloca helpers (zeroed, like the real macros) ---- */

#define snd_ctl_elem_id_alloca(ptr) \
	do { *(ptr) = (snd_ctl_elem_id_t *)alloca(sizeof(snd_ctl_elem_id_t)); \
	     memset(*(ptr), 0, sizeof(snd_ctl_elem_id_t)); } while (0)
#define snd_ctl_elem_info_alloca(ptr) \
	do { *(ptr) = (snd_ctl_elem_info_t *)alloca(sizeof(snd_ctl_elem_info_t)); \
	     memset(*(ptr), 0, sizeof(snd_ctl_elem_info_t)); } while (0)
#define snd_ctl_elem_value_alloca(ptr) \
	do { *(ptr) = (snd_ctl_elem_value_t *)alloca(sizeof(snd_ctl_elem_value_t)); \
	     memset(*(ptr), 0, sizeof(snd_ctl_elem_value_t)); } while (0)
#define snd_pcm_hw_params_alloca(ptr) \
	do { *(ptr) = (snd_pcm_hw_params_t *)alloca(sizeof(snd_pcm_hw_params_t)); \
	     memset(*(ptr), 0, sizeof(snd_pcm_hw_params_t)); } while (0)

/* ---- snd_ctl_* ---- */

static inline const char *snd_strerror(int err)
{
	return err < 0 ? "alsa shim error" : "success";
}

static inline int snd_ctl_open(snd_ctl_t **ctl, const char *name, int mode)
{
	(void)mode;
	alsa_shim.ctl.open = 1;
	alsa_shim_copy_name(alsa_shim.ctl.name, name);
	*ctl = &alsa_shim.ctl;
	return 0;
}

static inline int snd_ctl_close(snd_ctl_t *ctl)
{
	ctl->open = 0;
	return 0;
}

static inline void snd_ctl_elem_id_set_interface(snd_ctl_elem_id_t *id, snd_ctl_elem_iface_t iface)
{
	id->iface = iface;
}

static inline void snd_ctl_elem_id_set_name(snd_ctl_elem_id_t *id, const char *name)
{
	alsa_shim_copy_name(id->name, name);
}

static inline void snd_ctl_elem_info_set_id(snd_ctl_elem_info_t *info, const snd_ctl_elem_id_t *id)
{
	info->id = *id;
}

static inline int snd_ctl_elem_info(snd_ctl_t *ctl, snd_ctl_elem_info_t *info)
{
	if (!ctl || !ctl->open)
		return -EBADF;
	const alsa_shim_ctl_def_t *d = alsa_shim_find(&info->id);
	if (!d) {
		alsa_shim_note_miss(info->id.name);
		return -ENOENT;
	}
	info->type = d->type;
	info->count = d->count ? d->count : 1u;
	info->min = d->min;
	info->max = d->max;
	return 0;
}

static inline snd_ctl_elem_type_t snd_ctl_elem_info_get_type(const snd_ctl_elem_info_t *info)
{
	return info->type;
}

static inline unsigned int snd_ctl_elem_info_get_count(const snd_ctl_elem_info_t *info)
{
	return info->count;
}

static inline long snd_ctl_elem_info_get_min(const snd_ctl_elem_info_t *info)
{
	return info->min;
}

static inline long snd_ctl_elem_info_get_max(const snd_ctl_elem_info_t *info)
{
	return info->max;
}

static inline void snd_ctl_elem_value_set_id(snd_ctl_elem_value_t *ev, const snd_ctl_elem_id_t *id)
{
	ev->id = *id;
}

static inline void alsa_shim_set_val(snd_ctl_elem_value_t *ev, unsigned int idx, long v)
{
	if (idx < ALSA_SHIM_MAX_VALS)
		ev->val[idx] = v;
	else
		alsa_shim.overflow++;
}

static inline void snd_ctl_elem_value_set_boolean(snd_ctl_elem_value_t *ev, unsigned int idx, long v)
{
	alsa_shim_set_val(ev, idx, v);
}

static inline void snd_ctl_elem_value_set_integer(snd_ctl_elem_value_t *ev, unsigned int idx, long v)
{
	alsa_shim_set_val(ev, idx, v);
}

static inline void snd_ctl_elem_value_set_enumerated(snd_ctl_elem_value_t *ev, unsigned int idx,
						     unsigned int v)
{
	alsa_shim_set_val(ev, idx, (long)v);
}

static inline int snd_ctl_elem_write(snd_ctl_t *ctl, snd_ctl_elem_value_t *ev)
{
	if (!ctl || !ctl->open)
		return -EBADF;
	const alsa_shim_ctl_def_t *d = alsa_shim_find(&ev->id);
	if (!d) {
		alsa_shim_note_miss(ev->id.name);
		return -ENOENT;
	}
	unsigned int count = d->count ? d->count : 1u;
	for (unsigned int i = 0; i < count && i < ALSA_SHIM_MAX_VALS; i++) {
		long v = ev->val[i];
		if (d->type == SND_CTL_ELEM_TYPE_BOOLEAN ? (v != 0 && v != 1) : (v < d->min || v > d->max))
			alsa_shim.range_errors++;
		if (alsa_shim.n_log >= ALSA_SHIM_MAX_LOG) {
			alsa_shim.overflow++;
			continue;
		}
		alsa_shim_write_t *w = &alsa_shim.log[alsa_shim.n_log++];
		alsa_shim_copy_name(w->name, ev->id.name);
		w->index = i;
		w->value = v;
	}
	return 0;
}

/* ---- snd_pcm_* ---- */

static inline int snd_pcm_open(snd_pcm_t **pcm, const char *name, snd_pcm_stream_t stream, int mode)
{
	(void)mode;
	memset(&alsa_shim.pcm, 0, sizeof(alsa_shim.pcm));
	alsa_shim.pcm.open = 1;
	alsa_shim.pcm.stream = (int)stream;
	alsa_shim_copy_name(alsa_shim.pcm.name, name);
	*pcm = &alsa_shim.pcm;
	return 0;
}

static inline int snd_pcm_close(snd_pcm_t *pcm)
{
	pcm->open = 0;
	return 0;
}

static inline int snd_pcm_hw_params_any(snd_pcm_t *pcm, snd_pcm_hw_params_t *p)
{
	(void)pcm;
	memset(p, 0, sizeof(*p));
	return 0;
}

static inline int snd_pcm_hw_params_set_access(snd_pcm_t *pcm, snd_pcm_hw_params_t *p, snd_pcm_access_t a)
{
	(void)pcm;
	p->access = (int)a;
	return 0;
}

static inline int snd_pcm_hw_params_set_format(snd_pcm_t *pcm, snd_pcm_hw_params_t *p, snd_pcm_format_t f)
{
	(void)pcm;
	p->format = (int)f;
	return 0;
}

static inline int snd_pcm_hw_params_set_channels(snd_pcm_t *pcm, snd_pcm_hw_params_t *p, unsigned int ch)
{
	(void)pcm;
	p->channels = ch;
	return 0;
}

static inline int snd_pcm_hw_params_set_rate_near(snd_pcm_t *pcm, snd_pcm_hw_params_t *p,
						  unsigned int *val, int *dir)
{
	(void)pcm;
	if (dir)
		*dir = 0;
	p->rate = *val;
	return 0;
}

static inline int snd_pcm_hw_params_set_period_size_near(snd_pcm_t *pcm, snd_pcm_hw_params_t *p,
							 snd_pcm_uframes_t *val, int *dir)
{
	(void)pcm;
	if (dir)
		*dir = 0;
	p->period = *val;
	return 0;
}

static inline int snd_pcm_hw_params_set_buffer_size_near(snd_pcm_t *pcm, snd_pcm_hw_params_t *p,
							 snd_pcm_uframes_t *val)
{
	(void)pcm;
	p->buffer = *val;
	return 0;
}

static inline int snd_pcm_hw_params(snd_pcm_t *pcm, snd_pcm_hw_params_t *p)
{
	pcm->params = *p;
	return 0;
}

static inline int snd_pcm_prepare(snd_pcm_t *pcm)
{
	pcm->prepared = 1;
	return 0;
}

static inline snd_pcm_sframes_t snd_pcm_readi(snd_pcm_t *pcm, void *buf, snd_pcm_uframes_t frames)
{
	(void)pcm;
	(void)buf;
	(void)frames;
	return -EIO;
}

static inline int snd_pcm_recover(snd_pcm_t *pcm, int err, int silent)
{
	(void)pcm;
	(void)silent;
	return err;
}

/*
 * Non-Linux hosts: echo_mic_hw.c also includes <linux/input.h>, which the Makefile
 * satisfies with an empty placeholder. Provide the few evdev names it uses here.
 */
#ifndef __linux__
#ifndef EV_SYN
#define EV_SYN          0x00
#define EV_SW           0x05
#define SYN_DROPPED     3
#define SW_MUTE_DEVICE  0x0e
#define SW_MAX          0x10
#define EVIOCGBIT(ev, len) 0ul /* never reached: /dev/input/event* does not exist */
#define EVIOCGSW(len)      0ul
struct input_event {
	long     tv_sec;
	long     tv_usec;
	uint16_t type;
	uint16_t code;
	int32_t  value;
};
#endif
#endif

#endif /* ECHO_MIC_ALSA_SHIM_H */
