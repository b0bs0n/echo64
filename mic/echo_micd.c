/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * echo_micd.c — Unified resident capture daemon for echo64 (cannoli & churro).
 *
 * Three-thread zero-stall architecture:
 *   Thread 0 (Capture RT): owns hw:0,9 (UL9), canonicalizes 5-ch S32_LE -> raw.ring.
 *   Thread 2 (Processor):  reads raw.ring, decimates 96/48->16 kHz (240/120-tap Kaiser FIR),
 *                          runs in-process FlushLock v2 (NEON Kalman AEC + WPE + WPD +
 *                          quiet-idle 1-MWW / noisy 8-9-MWW wake) -> clean.ring + state.
 *   Thread 1 (Control):    single owner of ctl.sock, per-client wakeups (eventfd/pipe),
 *                          evdev SW_MUTE_DEVICE, model uploads, and event fan-out.
 */
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#elif defined(__linux__)
#define _GNU_SOURCE
#endif
#define _POSIX_C_SOURCE 200809L

#include "echo_mic_abi.h"
#include "echo_mic_dsp.h"
#include "echo_mic_flushlock.h"
#include "echo_mic_hw.h"
#include "echo_mic_ring.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#ifdef __linux__
#include <sys/eventfd.h>
#endif

#define MAX_CLIENTS     16
#define CLIENT_OUT_CAP  4096
#define EVT_QUEUE_CAP   64
#define MAX_RAW_FRAMES  1920u

typedef struct {
	uint16_t type;
	uint8_t  payload[32];
} queued_evt_t;

typedef struct {
	int      fd;
	uid_t    peer_uid;
	int      sub_ring;       /* 0 = none, 1 = raw, 2 = clean */
	int      sub_events;
	int      notify_wr_fd;   /* owned exclusively by Thread 1 */

	/* Incremental non-blocking receive state */
	echo_mic_msg_hdr_t rx_hdr;
	size_t   rx_hdr_got;
	uint8_t *rx_body;
	size_t   rx_body_cap;
	size_t   rx_body_got;
	uint32_t rx_body_need;

	/* Incremental non-blocking transmit buffer */
	uint8_t  tx_buf[CLIENT_OUT_CAP];
	size_t   tx_off;
	size_t   tx_len;
} client_t;

typedef struct {
	char     run_dir[256];
	int      allow_unpriv_ctl;
	int      lock_fd;
	int      state_fd;
	echo_mic_state_t *state_shm;
	uint64_t daemon_gen;

	echo_mic_hw_t   *hw;
	echo_mic_decim_t decim;

	echo_mic_ring_writer_t raw_ring;
	echo_mic_ring_writer_t clean_ring;
	int      raw_ro_fd;
	int      clean_ro_fd;

	int      cap_to_proc[2];
	int      notify_ctl[2];
	int      listen_fd;

	volatile int stop;

	/* Shared atomic control flags (accessed via __atomic_*; written by Thread 1, read by 0 & 2) */
	int      hw_muted;
	int      soft_muted;
	int      hushed;
	int      enable_wake;
	int      aec_adapt;
	int      leveling;
	int      mic_gain_db;
	uint32_t wake_threshold_bits;
	uint32_t sliding_window;
	int      force_lock_pending;
	int      clean_scrub_req;
	int      raw_scrub_req;   /* set with clean_scrub_req on persistent mute 0 -> 1 */
	uint32_t xruns;

	/* Owned heap-buffer model handoff (Thread 1 -> Thread 2 -> FlushLock MWWModel) */
	pthread_mutex_t model_mu;
	uint8_t *pending_model_buf;
	uint32_t pending_model_len;
	uint32_t pending_model_gen;
	uint32_t pending_model_sw;
	int      pending_model_dirty;
	uint32_t active_model_gen;
	uint32_t next_model_gen;

	/* Bounded event queue (Thread 2 -> Thread 1) */
	pthread_mutex_t evt_mu;
	queued_evt_t    evt_q[EVT_QUEUE_CAP];
	uint32_t        evt_head;
	uint32_t        evt_tail;

	/* Cached snapshot for state-change broadcasts */
	uint32_t        last_broadcast_flags;
	uint64_t        last_doa_evt_ns;
	float           last_doa_evt_deg;
} daemon_t;

static daemon_t *g_daemon = NULL;

static void on_sig(int sig)
{
	(void)sig;
	if (g_daemon) {
		g_daemon->stop = 1;
		uint8_t b = 'Q';
		if (g_daemon->cap_to_proc[1] >= 0)
			(void)write(g_daemon->cap_to_proc[1], &b, 1);
		if (g_daemon->notify_ctl[1] >= 0)
			(void)write(g_daemon->notify_ctl[1], &b, 1);
	}
}

static uint64_t now_mono_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void set_nonblock_cloexec(int fd)
{
	int fl = fcntl(fd, F_GETFL, 0);
	if (fl >= 0)
		(void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
	(void)fcntl(fd, F_SETFD, FD_CLOEXEC);
}

static void drain_pipe(int fd)
{
	uint8_t buf[64];
	while (read(fd, buf, sizeof(buf)) > 0)
		;
}

static int effective_cut(const daemon_t *d)
{
	return (__atomic_load_n(&d->hw_muted, __ATOMIC_ACQUIRE) ||
		__atomic_load_n(&d->soft_muted, __ATOMIC_ACQUIRE) ||
		__atomic_load_n(&d->hushed, __ATOMIC_ACQUIRE)) ? 1 : 0;
}

static int effective_hw_mute(const daemon_t *d)
{
	return (__atomic_load_n(&d->hw_muted, __ATOMIC_ACQUIRE) ||
		__atomic_load_n(&d->soft_muted, __ATOMIC_ACQUIRE)) ? 1 : 0;
}

/* Persistent mute just engaged: scrub both rings (T0 owns raw.ring, T2 owns clean.ring). */
static void request_scrub(daemon_t *d)
{
	__atomic_store_n(&d->raw_scrub_req, 1, __ATOMIC_RELEASE);
	__atomic_store_n(&d->clean_scrub_req, 1, __ATOMIC_RELEASE);
}

static void push_evt(daemon_t *d, uint16_t type, const void *payload)
{
	pthread_mutex_lock(&d->evt_mu);
	uint32_t next = (d->evt_head + 1u) % EVT_QUEUE_CAP;
	if (next == d->evt_tail) {
		/* Never evict a pending WAKE event; drop incoming non-wake if queue is full. */
		if (type != ECHO_MIC_MSG_EVT_WAKE) {
			pthread_mutex_unlock(&d->evt_mu);
			return;
		}
		/* Find oldest non-wake entry to overwrite, or drop oldest as last resort. */
		uint32_t cur = d->evt_tail;
		int evicted = 0;
		while (cur != d->evt_head) {
			if (d->evt_q[cur].type != ECHO_MIC_MSG_EVT_WAKE) {
				d->evt_q[cur].type = type;
				memcpy(d->evt_q[cur].payload, payload, 32);
				evicted = 1;
				break;
			}
			cur = (cur + 1u) % EVT_QUEUE_CAP;
		}
		if (!evicted) {
			d->evt_tail = (d->evt_tail + 1u) % EVT_QUEUE_CAP;
			d->evt_q[d->evt_head].type = type;
			memcpy(d->evt_q[d->evt_head].payload, payload, 32);
			d->evt_head = next;
		}
	} else {
		d->evt_q[d->evt_head].type = type;
		memcpy(d->evt_q[d->evt_head].payload, payload, 32);
		d->evt_head = next;
	}
	pthread_mutex_unlock(&d->evt_mu);

	uint8_t b = 'E';
	(void)write(d->notify_ctl[1], &b, 1);
}

static void state_publish(daemon_t *d, uint32_t dyn_flags, float doa_deg, float gain_db,
			  float peak_score, uint32_t wake_seq, uint64_t last_wake_frame,
			  float last_wake_score, float last_wake_doa, uint32_t last_wake_flags,
			  uint32_t model_gen, uint32_t model_err_gen)
{
	echo_mic_state_t *s = d->state_shm;
	if (!s)
		return;

	uint32_t flags = ECHO_MIC_ST_RUNNING | dyn_flags;
	if (__atomic_load_n(&d->hw_muted, __ATOMIC_RELAXED))    flags |= ECHO_MIC_ST_HW_MUTED;
	if (__atomic_load_n(&d->soft_muted, __ATOMIC_RELAXED))  flags |= ECHO_MIC_ST_SOFT_MUTED;
	if (__atomic_load_n(&d->hushed, __ATOMIC_RELAXED))      flags |= ECHO_MIC_ST_HUSHED;
	if (echo_mic_hw_ref_valid(d->hw))                       flags |= ECHO_MIC_ST_REF_VALID;
	if (__atomic_load_n(&d->enable_wake, __ATOMIC_RELAXED)) flags |= ECHO_MIC_ST_ENABLE_WAKE;
	if (__atomic_load_n(&d->aec_adapt, __ATOMIC_RELAXED))   flags |= ECHO_MIC_ST_AEC_ADAPT;
	if (__atomic_load_n(&d->leveling, __ATOMIC_RELAXED))    flags |= ECHO_MIC_ST_LEVELING;
	if (model_gen > 0)                                      flags |= ECHO_MIC_ST_MODEL_LOADED;
	if (model_gen > 0 && model_err_gen == model_gen)        flags |= ECHO_MIC_ST_MODEL_ERR;

	uint32_t seq = __atomic_load_n(&s->seq, __ATOMIC_RELAXED);
	if (seq & 1u)
		seq++;
	__atomic_store_n(&s->seq, seq + 1u, __ATOMIC_RELAXED);
	__atomic_thread_fence(__ATOMIC_RELEASE);

	uint32_t th_bits = __atomic_load_n(&d->wake_threshold_bits, __ATOMIC_RELAXED);
	float th_val;
	memcpy(&th_val, &th_bits, sizeof(th_val));

	__atomic_store_n(&s->magic, ECHO_MIC_STATE_MAGIC, __ATOMIC_RELAXED);
	__atomic_store_n(&s->version, ECHO_MIC_ABI_VERSION, __ATOMIC_RELAXED);
	__atomic_store_n(&s->flags, flags, __ATOMIC_RELAXED);
	__atomic_store_n(&s->daemon_gen, d->daemon_gen, __ATOMIC_RELAXED);
	__atomic_store_n(&s->heartbeat_ns, now_mono_ns(), __ATOMIC_RELAXED);
	__atomic_store_n(&s->mic_gain_db, __atomic_load_n(&d->mic_gain_db, __ATOMIC_RELAXED), __ATOMIC_RELAXED);
	echo_mic_store_f32(&s->wake_threshold, th_val);
	__atomic_store_n(&s->model_gen, model_gen, __ATOMIC_RELAXED);
	__atomic_store_n(&s->model_err_gen, model_err_gen, __ATOMIC_RELAXED);
	echo_mic_store_f32(&s->doa_deg, doa_deg);
	echo_mic_store_f32(&s->gain_db, gain_db);
	echo_mic_store_f32(&s->peak_score, peak_score);
	__atomic_store_n(&s->wake_seq, wake_seq, __ATOMIC_RELAXED);
	__atomic_store_n(&s->last_wake_frame, last_wake_frame, __ATOMIC_RELAXED);
	echo_mic_store_f32(&s->last_wake_score, last_wake_score);
	echo_mic_store_f32(&s->last_wake_doa, last_wake_doa);
	__atomic_store_n(&s->last_wake_flags, last_wake_flags, __ATOMIC_RELAXED);
	__atomic_store_n(&s->xruns, __atomic_load_n(&d->xruns, __ATOMIC_RELAXED), __ATOMIC_RELAXED);
	__atomic_store_n(&s->board_id, echo_mic_hw_board(d->hw), __ATOMIC_RELAXED);
	__atomic_store_n(&s->raw_rate, echo_mic_hw_rate(d->hw), __ATOMIC_RELAXED);
	__atomic_store_n(&s->raw_channels, ECHO_MIC_RAW_CHANNELS, __ATOMIC_RELAXED);
	__atomic_store_n(&s->clean_rate, ECHO_MIC_CLEAN_RATE, __ATOMIC_RELAXED);
	__atomic_store_n(&s->sliding_window, __atomic_load_n(&d->sliding_window, __ATOMIC_RELAXED), __ATOMIC_RELAXED);
	for (size_t i = 0; i < 5; i++)
		__atomic_store_n(&s->reserved[i], 0u, __ATOMIC_RELAXED);

	__atomic_store_n(&s->seq, seq + 2u, __ATOMIC_RELEASE);

	if (flags != d->last_broadcast_flags) {
		d->last_broadcast_flags = flags;
		echo_mic_evt_state_t ev;
		memset(&ev, 0, sizeof(ev));
		ev.daemon_gen    = d->daemon_gen;
		ev.state_flags   = flags;
		ev.model_gen     = model_gen;
		ev.model_err_gen = model_err_gen;
		ev.mic_gain_db   = __atomic_load_n(&d->mic_gain_db, __ATOMIC_RELAXED);
		ev.xruns         = __atomic_load_n(&d->xruns, __ATOMIC_RELAXED);
		push_evt(d, ECHO_MIC_MSG_EVT_STATE, &ev);
	}
}

/* ==================== Thread 0: Hardware Capture RT ==================== */

static void *capture_thread_main(void *arg)
{
	daemon_t *d = (daemon_t *)arg;
	static int32_t raw_buf[MAX_RAW_FRAMES * ECHO_MIC_RAW_CHANNELS];
	const uint32_t block_frames = echo_mic_hw_block_frames(d->hw);
	const size_t block_bytes = (size_t)block_frames * ECHO_MIC_RAW_CHANNELS * sizeof(int32_t);
	int fail_streak = 0;

	while (!d->stop) {
		int discont = 0;
		if (echo_mic_hw_read_block(d->hw, raw_buf, &discont, &d->stop) < 0) {
			if (__atomic_exchange_n(&d->raw_scrub_req, 0, __ATOMIC_ACQ_REL))
				echo_mic_ring_scrub(&d->raw_ring, ECHO_MIC_RAW_CUT);
			if (d->stop)
				break;
			if (++fail_streak >= 10) {
				fprintf(stderr, "echo-micd: capture read failed %d times, exiting\n", fail_streak);
				d->stop = 1;
				uint8_t q = 'Q';
				(void)write(d->notify_ctl[1], &q, 1);
				break;
			}
			struct timespec ts = { 0, 10000000L };
			nanosleep(&ts, NULL);
			continue;
		}
		fail_streak = 0;
		if (discont)
			__atomic_fetch_add(&d->xruns, 1u, __ATOMIC_RELAXED);

		/* Persistent mute (hw or soft) scrubs history even if hush already cut capture.
		 * Consume the request before sampling cut so this block observes the mute. */
		if (__atomic_exchange_n(&d->raw_scrub_req, 0, __ATOMIC_ACQ_REL))
			echo_mic_ring_scrub(&d->raw_ring, ECHO_MIC_RAW_CUT);
		int cut = effective_cut(d);

		if (cut)
			memset(raw_buf, 0, block_bytes);

		uint32_t rflags = 0;
		if (cut)
			rflags |= ECHO_MIC_RAW_CUT;
		if (discont)
			rflags |= ECHO_MIC_RAW_DISCONT;
		if (echo_mic_hw_ref_valid(d->hw))
			rflags |= ECHO_MIC_RAW_REF_VALID;

		(void)echo_mic_ring_write(&d->raw_ring, raw_buf, rflags, 0, 0, 0.0f, 0.0f, 0.0f);

		uint8_t sig = 'R';
		(void)write(d->cap_to_proc[1], &sig, 1);
		(void)write(d->notify_ctl[1], &sig, 1);
	}
	return NULL;
}

/* ==================== Thread 2: Processing Worker ==================== */

static void *proc_thread_main(void *arg)
{
	daemon_t *d = (daemon_t *)arg;
	echo_mic_ring_reader_t raw_rd;
	int dup_fd = dup(d->raw_ro_fd);
	if (dup_fd < 0 || echo_mic_ring_reader_map_fd(&raw_rd, dup_fd, ECHO_MIC_RING_RAW) < 0) {
		if (dup_fd >= 0) close(dup_fd);
		fprintf(stderr, "echo-micd: proc thread failed to map raw.ring, exiting\n");
		d->stop = 1;
		uint8_t q = 'Q';
		(void)write(d->notify_ctl[1], &q, 1);
		return NULL;
	}

	static int32_t raw_5ch[MAX_RAW_FRAMES * ECHO_MIC_RAW_CHANNELS];
	static double mics_320[ECHO_MIC_CLEAN_BLOCK * ECHO_MIC_RAW_MICS];
	static double ref_320[ECHO_MIC_CLEAN_BLOCK];
	static int16_t clean_s16[ECHO_MIC_CLEAN_BLOCK];

	uint64_t next_block = 0;
	uint32_t wake_seq = 0;
	uint64_t last_wake_frame = 0;
	float last_wake_score = 0.0f;
	float last_wake_doa = 0.0f;
	uint32_t last_wake_flags = 0;
	uint32_t model_err_gen = 0;
	int pending_discont = 0;

	while (!d->stop) {
		uint64_t latest = echo_mic_ring_latest(&raw_rd);
		if (next_block >= latest) {
			struct pollfd pfd = { .fd = d->cap_to_proc[0], .events = POLLIN };
			(void)poll(&pfd, 1, 50);
			drain_pipe(d->cap_to_proc[0]);
			continue;
		}

		if (latest - next_block > (uint64_t)raw_rd.slot_count) {
			next_block = latest - 1u;
			pending_discont = 1;
		}

		echo_mic_slot_hdr_t rsh;
		int rr = echo_mic_ring_read_block(&raw_rd, next_block, raw_5ch, &rsh);
		if (rr == 0)
			continue;
		if (rr < 0) {
			uint64_t cur = echo_mic_ring_latest(&raw_rd);
			next_block = (cur > 0) ? (cur - 1u) : 0u;
			pending_discont = 1;
			continue;
		}
		next_block++;

		if (__atomic_exchange_n(&d->clean_scrub_req, 0, __ATOMIC_ACQ_REL)) {
			echo_mic_ring_scrub(&d->clean_ring, ECHO_MIC_CLN_CUT);
			echo_mic_decim_reset(&d->decim);
			echo_mic_fl_reset_queues();
			pending_discont = 1;
		}

		int cut_in = ((rsh.flags & ECHO_MIC_RAW_CUT) != 0) || effective_cut(d);
		int discont = pending_discont || ((rsh.flags & ECHO_MIC_RAW_DISCONT) != 0);
		pending_discont = 0;
		int ref_valid = ((rsh.flags & ECHO_MIC_RAW_REF_VALID) != 0);

		if (discont) {
			echo_mic_decim_reset(&d->decim);
			echo_mic_fl_reset_queues();
		}

		/* High-stopband 240/120-tap direct-form Kaiser decimation (96/48 kHz -> 16 kHz). */
		echo_mic_decim_process(&d->decim, raw_5ch, rsh.frames, mics_320, ref_320);

		/* Apply any pending wake model hot-swap or unload (takes heap buffer ownership). */
		uint8_t *new_mbuf = NULL;
		uint32_t new_mlen = 0, new_mgen = 0, new_msw = 0;
		int model_dirty = 0;
		uint32_t mgen = 0;
		pthread_mutex_lock(&d->model_mu);
		mgen = d->active_model_gen;
		if (d->pending_model_dirty) {
			model_dirty = 1;
			new_mbuf = d->pending_model_buf;
			new_mlen = d->pending_model_len;
			new_mgen = d->pending_model_gen;
			new_msw  = d->pending_model_sw;
			d->pending_model_buf = NULL;
			d->pending_model_len = 0;
			d->pending_model_dirty = 0;
		}
		pthread_mutex_unlock(&d->model_mu);
		if (model_dirty) {
			if (new_mgen == 0) {
				free(new_mbuf);
				echo_mic_fl_unload_model();
			} else {
				echo_mic_fl_load_model(new_mgen, new_mbuf, new_mlen, new_msw);
			}
		}

		uint32_t th_bits = __atomic_load_n(&d->wake_threshold_bits, __ATOMIC_RELAXED);
		float wake_th = 0.0f;
		memcpy(&wake_th, &th_bits, sizeof(wake_th));

		echo_mic_fl_ctrl_t fctrl;
		memset(&fctrl, 0, sizeof(fctrl));
		fctrl.enable_wake    = __atomic_load_n(&d->enable_wake, __ATOMIC_RELAXED);
		fctrl.aec_adapt      = __atomic_load_n(&d->aec_adapt, __ATOMIC_RELAXED);
		fctrl.muted          = cut_in;
		fctrl.force_lock     = __atomic_exchange_n(&d->force_lock_pending, 0, __ATOMIC_ACQ_REL);
		fctrl.leveling       = __atomic_load_n(&d->leveling, __ATOMIC_RELAXED);
		fctrl.mic_gain_db    = __atomic_load_n(&d->mic_gain_db, __ATOMIC_RELAXED);
		fctrl.wake_threshold = wake_th;

		echo_mic_fl_out_t fout;
		echo_mic_fl_process(mics_320, ref_320, ref_valid, &fctrl, clean_s16, &fout);
		uint32_t cflags = fout.clean_flags;
		float doa_deg   = fout.doa_deg;
		float gain_db   = fout.gain_db;
		float score     = fout.score;
		int fired       = ((cflags & ECHO_MIC_CLN_FIRED) != 0);
		model_err_gen   = fout.model_err_gen;

		/* Second privacy gate right before publication: never publish audio/wakes when cut. */
		int cut_pub = cut_in || effective_cut(d);
		if (cut_pub) {
			memset(clean_s16, 0, sizeof(clean_s16));
			cflags |= ECHO_MIC_CLN_CUT;
			cflags &= ~ECHO_MIC_CLN_FIRED;
			fired = 0;
			score = 0.0f;
		}
		if (discont)
			cflags |= ECHO_MIC_CLN_DISCONT;

		uint32_t cur_wake_seq = wake_seq;
		if (fired) {
			wake_seq++;
			cur_wake_seq = wake_seq;
		}

		uint64_t cid = echo_mic_ring_write(&d->clean_ring, clean_s16, cflags,
						   cur_wake_seq, mgen, score, doa_deg, gain_db);
		uint64_t frame_end = (cid + 1u) * (uint64_t)ECHO_MIC_CLEAN_BLOCK;

		if (fired) {
			last_wake_frame = frame_end;
			last_wake_score = score;
			last_wake_doa   = doa_deg;
			last_wake_flags = cflags;

			echo_mic_evt_wake_t wev;
			memset(&wev, 0, sizeof(wev));
			wev.daemon_gen  = d->daemon_gen;
			wev.clean_frame = frame_end;
			wev.wake_seq    = wake_seq;
			wev.flags       = cflags;
			wev.score       = score;
			wev.doa_deg     = doa_deg;
			push_evt(d, ECHO_MIC_MSG_EVT_WAKE, &wev);
		}

		uint64_t now = now_mono_ns();
		if ((cflags & (ECHO_MIC_CLN_HAS_DOA | ECHO_MIC_CLN_LOCKED)) &&
		    (now - d->last_doa_evt_ns >= 100000000ULL ||
		     fabsf(doa_deg - d->last_doa_evt_deg) >= 2.0f)) {
			d->last_doa_evt_ns = now;
			d->last_doa_evt_deg = doa_deg;
			echo_mic_evt_doa_t dev;
			memset(&dev, 0, sizeof(dev));
			dev.daemon_gen = d->daemon_gen;
			dev.flags      = cflags;
			dev.doa_deg    = doa_deg;
			dev.gain_db    = gain_db;
			dev.peak_score = score;
			push_evt(d, ECHO_MIC_MSG_EVT_DOA, &dev);
		}

		uint32_t dyn = 0;
		if (cflags & ECHO_MIC_CLN_LOCKED)    dyn |= ECHO_MIC_ST_LOCKED;
		if (cflags & ECHO_MIC_CLN_CANCELING) dyn |= ECHO_MIC_ST_CANCELING;
		if (cflags & ECHO_MIC_CLN_HAS_DOA)   dyn |= ECHO_MIC_ST_HAS_DOA;

		state_publish(d, dyn, doa_deg, gain_db, score, wake_seq, last_wake_frame,
			      last_wake_score, last_wake_doa, last_wake_flags, mgen, model_err_gen);

		uint8_t sig = 'C';
		(void)write(d->notify_ctl[1], &sig, 1);
	}

	echo_mic_ring_reader_close(&raw_rd);
	return NULL;
}

/* ==================== Thread 1: Control, Privacy & Events ==================== */

static int get_peer_uid(int fd, uid_t *uid_out)
{
#ifdef __linux__
	struct ucred cr;
	socklen_t len = sizeof(cr);
	if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cr, &len) < 0)
		return -1;
	*uid_out = cr.uid;
	return 0;
#else
	gid_t gid = 0;
	return getpeereid(fd, uid_out, &gid);
#endif
}

static void client_close(client_t *c)
{
	if (c->fd >= 0) {
		close(c->fd);
		c->fd = -1;
	}
	if (c->notify_wr_fd >= 0) {
		close(c->notify_wr_fd);
		c->notify_wr_fd = -1;
	}
	free(c->rx_body);
	memset(c, 0, sizeof(*c));
	c->fd = -1;
	c->notify_wr_fd = -1;
}

static int client_queue_msg(client_t *c, uint16_t type, uint32_t seq,
			    const void *payload, uint32_t len)
{
	size_t total = sizeof(echo_mic_msg_hdr_t) + len;
	if (c->tx_len > 0 && c->tx_off > 0) {
		memmove(c->tx_buf, c->tx_buf + c->tx_off, c->tx_len);
		c->tx_off = 0;
	}
	if (c->tx_len + total > sizeof(c->tx_buf))
		return -1;

	echo_mic_msg_hdr_t h;
	h.magic       = ECHO_MIC_MSG_MAGIC;
	h.type        = type;
	h.flags       = 0;
	h.payload_len = len;
	h.seq         = seq;

	memcpy(c->tx_buf + c->tx_len, &h, sizeof(h));
	c->tx_len += sizeof(h);
	if (len > 0 && payload) {
		memcpy(c->tx_buf + c->tx_len, payload, len);
		c->tx_len += len;
	}
	return 0;
}

static int client_flush_tx(client_t *c)
{
	while (c->tx_len > 0) {
		ssize_t w = send(c->fd, c->tx_buf + c->tx_off, c->tx_len,
#ifdef MSG_NOSIGNAL
				 MSG_NOSIGNAL | MSG_DONTWAIT
#else
				 MSG_DONTWAIT
#endif
		);
		if (w < 0) {
			if (errno == EAGAIN || errno == EWOULDBLOCK)
				return 0;
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (w == 0)
			return -1;
		c->tx_off += (size_t)w;
		c->tx_len -= (size_t)w;
		if (c->tx_len == 0)
			c->tx_off = 0;
	}
	return 0;
}

static int send_reply_with_fds(client_t *c, uint32_t seq, const echo_mic_reply_t *rep,
			       int fd0, int fd1)
{
	/* Flush any pending bytes first so SCM_RIGHTS stays aligned with reply header. */
	if (client_flush_tx(c) < 0 || c->tx_len > 0)
		return -1;

	struct {
		echo_mic_msg_hdr_t h;
		echo_mic_reply_t   r;
	} pkt;
	pkt.h.magic       = ECHO_MIC_MSG_MAGIC;
	pkt.h.type        = ECHO_MIC_MSG_REPLY;
	pkt.h.flags       = 0;
	pkt.h.payload_len = sizeof(echo_mic_reply_t);
	pkt.h.seq         = seq;
	pkt.r             = *rep;

	struct iovec iov = { .iov_base = &pkt, .iov_len = sizeof(pkt) };
	union {
		char buf[CMSG_SPACE(sizeof(int) * 2)];
		struct cmsghdr align;
	} ctrl;
	memset(&ctrl, 0, sizeof(ctrl));

	struct msghdr msg;
	memset(&msg, 0, sizeof(msg));
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	msg.msg_control = ctrl.buf;
	msg.msg_controllen = sizeof(ctrl.buf);

	struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
	cm->cmsg_level = SOL_SOCKET;
	cm->cmsg_type = SCM_RIGHTS;
	cm->cmsg_len = CMSG_LEN(sizeof(int) * 2);
	int fds[2] = { fd0, fd1 };
	memcpy(CMSG_DATA(cm), fds, sizeof(fds));

	ssize_t w = sendmsg(c->fd, &msg,
#ifdef MSG_NOSIGNAL
			    MSG_NOSIGNAL | MSG_DONTWAIT
#else
			    MSG_DONTWAIT
#endif
	);
	return (w == (ssize_t)sizeof(pkt)) ? 0 : -1;
}

static int client_authorized_mut(const daemon_t *d, const client_t *c)
{
	if (d->allow_unpriv_ctl)
		return 1;
	return (c->peer_uid == 0) ? 1 : 0;
}

static int handle_client_msg(daemon_t *d, client_t *c)
{
	echo_mic_reply_t rep;
	memset(&rep, 0, sizeof(rep));
	rep.status = ECHO_MIC_OK;
	rep.daemon_gen = d->daemon_gen;

	pthread_mutex_lock(&d->model_mu);
	rep.model_gen = d->active_model_gen;
	pthread_mutex_unlock(&d->model_mu);

	switch (c->rx_hdr.type) {
	case ECHO_MIC_MSG_SUB_RING: {
		if (c->rx_hdr.payload_len != sizeof(echo_mic_sub_ring_req_t)) {
			rep.status = ECHO_MIC_ERR_INVAL;
			return client_queue_msg(c, ECHO_MIC_MSG_REPLY, c->rx_hdr.seq, &rep, sizeof(rep));
		}
		echo_mic_sub_ring_req_t req;
		memcpy(&req, c->rx_body, sizeof(req));
		int ring_fd = -1;
		if (req.ring_kind == ECHO_MIC_RING_RAW)
			ring_fd = d->raw_ro_fd;
		else if (req.ring_kind == ECHO_MIC_RING_CLEAN)
			ring_fd = d->clean_ro_fd;
		else {
			rep.status = ECHO_MIC_ERR_INVAL;
			return client_queue_msg(c, ECHO_MIC_MSG_REPLY, c->rx_hdr.seq, &rep, sizeof(rep));
		}

		if (c->notify_wr_fd >= 0) {
			close(c->notify_wr_fd);
			c->notify_wr_fd = -1;
		}
		int client_notify_fd = -1;
#ifdef __linux__
		int efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
		if (efd < 0) {
			rep.status = ECHO_MIC_ERR_IO;
			return client_queue_msg(c, ECHO_MIC_MSG_REPLY, c->rx_hdr.seq, &rep, sizeof(rep));
		}
		c->notify_wr_fd = efd;
		client_notify_fd = efd;
#else
		int pfd[2];
		if (pipe(pfd) < 0) {
			rep.status = ECHO_MIC_ERR_IO;
			return client_queue_msg(c, ECHO_MIC_MSG_REPLY, c->rx_hdr.seq, &rep, sizeof(rep));
		}
		set_nonblock_cloexec(pfd[0]);
		set_nonblock_cloexec(pfd[1]);
		c->notify_wr_fd = pfd[1];
		client_notify_fd = pfd[0];
#endif
		c->sub_ring = (int)req.ring_kind;
		int rc = send_reply_with_fds(c, c->rx_hdr.seq, &rep, client_notify_fd, ring_fd);
#ifndef __linux__
		close(client_notify_fd);
#endif
		return rc;
	}

	case ECHO_MIC_MSG_SUB_EVENTS:
		c->sub_events = 1;
		return client_queue_msg(c, ECHO_MIC_MSG_REPLY, c->rx_hdr.seq, &rep, sizeof(rep));

	case ECHO_MIC_MSG_SET_CTL: {
		if (c->rx_hdr.payload_len != sizeof(echo_mic_set_ctl_req_t)) {
			rep.status = ECHO_MIC_ERR_INVAL;
			return client_queue_msg(c, ECHO_MIC_MSG_REPLY, c->rx_hdr.seq, &rep, sizeof(rep));
		}
		echo_mic_set_ctl_req_t req;
		memcpy(&req, c->rx_body, sizeof(req));
		int was_hw_cut = effective_hw_mute(d);

		if (req.mask & ECHO_MIC_SET_SOFT_MUTE)
			__atomic_store_n(&d->soft_muted, (req.values & ECHO_MIC_SET_SOFT_MUTE) ? 1 : 0, __ATOMIC_RELEASE);
		if (req.mask & ECHO_MIC_SET_HUSH)
			__atomic_store_n(&d->hushed, (req.values & ECHO_MIC_SET_HUSH) ? 1 : 0, __ATOMIC_RELEASE);
		if (req.mask & ECHO_MIC_SET_ENABLE_WAKE)
			__atomic_store_n(&d->enable_wake, (req.values & ECHO_MIC_SET_ENABLE_WAKE) ? 1 : 0, __ATOMIC_RELEASE);
		if (req.mask & ECHO_MIC_SET_AEC_ADAPT)
			__atomic_store_n(&d->aec_adapt, (req.values & ECHO_MIC_SET_AEC_ADAPT) ? 1 : 0, __ATOMIC_RELEASE);
		if (req.mask & ECHO_MIC_SET_LEVELING)
			__atomic_store_n(&d->leveling, (req.values & ECHO_MIC_SET_LEVELING) ? 1 : 0, __ATOMIC_RELEASE);
		if (req.mask & ECHO_MIC_SET_GAIN_DB) {
			int g = echo_mic_clamp_gain_db(req.mic_gain_db);
			__atomic_store_n(&d->mic_gain_db, g, __ATOMIC_RELEASE);
			(void)echo_mic_hw_set_gain(d->hw, g);
		}
		if (req.mask & ECHO_MIC_SET_THRESHOLD) {
			float th = echo_mic_clamp_threshold(req.threshold);
			uint32_t bits;
			memcpy(&bits, &th, sizeof(bits));
			__atomic_store_n(&d->wake_threshold_bits, bits, __ATOMIC_RELEASE);
		}

		int now_hw_cut = effective_hw_mute(d);
		if (now_hw_cut != was_hw_cut) {
			echo_mic_hw_set_codec_cut(d->hw, now_hw_cut);
			if (now_hw_cut)
				request_scrub(d);
		}
		return client_queue_msg(c, ECHO_MIC_MSG_REPLY, c->rx_hdr.seq, &rep, sizeof(rep));
	}

	case ECHO_MIC_MSG_FORCE_LOCK:
		__atomic_store_n(&d->force_lock_pending, 1, __ATOMIC_RELEASE);
		return client_queue_msg(c, ECHO_MIC_MSG_REPLY, c->rx_hdr.seq, &rep, sizeof(rep));

	case ECHO_MIC_MSG_LOAD_MODEL: {
		if (c->rx_hdr.payload_len < sizeof(echo_mic_load_model_hdr_t)) {
			rep.status = ECHO_MIC_ERR_INVAL;
			return client_queue_msg(c, ECHO_MIC_MSG_REPLY, c->rx_hdr.seq, &rep, sizeof(rep));
		}
		echo_mic_load_model_hdr_t mhdr;
		memcpy(&mhdr, c->rx_body, sizeof(mhdr));
		if (mhdr.model_bytes == 0 || mhdr.model_bytes > ECHO_MIC_MAX_MODEL_SIZE ||
		    c->rx_hdr.payload_len != sizeof(mhdr) + mhdr.model_bytes) {
			rep.status = ECHO_MIC_ERR_TOOBIG;
			return client_queue_msg(c, ECHO_MIC_MSG_REPLY, c->rx_hdr.seq, &rep, sizeof(rep));
		}
		if (mhdr.sliding_window > 32u) {
			rep.status = ECHO_MIC_ERR_INVAL;
			return client_queue_msg(c, ECHO_MIC_MSG_REPLY, c->rx_hdr.seq, &rep, sizeof(rep));
		}

		uint8_t *mbuf = malloc(mhdr.model_bytes);
		if (!mbuf) {
			rep.status = ECHO_MIC_ERR_IO;
			return client_queue_msg(c, ECHO_MIC_MSG_REPLY, c->rx_hdr.seq, &rep, sizeof(rep));
		}
		memcpy(mbuf, c->rx_body + sizeof(mhdr), mhdr.model_bytes);

		pthread_mutex_lock(&d->model_mu);
		free(d->pending_model_buf);
		d->next_model_gen++;
		d->pending_model_buf = mbuf;
		d->pending_model_len = mhdr.model_bytes;
		d->pending_model_gen = d->next_model_gen;
		d->pending_model_sw  = mhdr.sliding_window;
		d->pending_model_dirty = 1;
		d->active_model_gen = d->next_model_gen;
		rep.model_gen = d->active_model_gen;
		pthread_mutex_unlock(&d->model_mu);

		__atomic_store_n(&d->sliding_window, mhdr.sliding_window, __ATOMIC_RELEASE);
		float load_th = echo_mic_clamp_threshold(mhdr.threshold);
		if (load_th > 0.0f) {
			uint32_t bits;
			memcpy(&bits, &load_th, sizeof(bits));
			__atomic_store_n(&d->wake_threshold_bits, bits, __ATOMIC_RELEASE);
		}
		/* Do not implicitly override enable_wake; callers control wake enable via SET_CTL. */
		return client_queue_msg(c, ECHO_MIC_MSG_REPLY, c->rx_hdr.seq, &rep, sizeof(rep));
	}

	case ECHO_MIC_MSG_UNLOAD_MODEL:
		pthread_mutex_lock(&d->model_mu);
		free(d->pending_model_buf);
		d->pending_model_buf = NULL;
		d->pending_model_len = 0;
		d->pending_model_gen = 0;
		d->pending_model_sw  = 0;
		d->pending_model_dirty = 1;
		d->active_model_gen = 0;
		pthread_mutex_unlock(&d->model_mu);
		rep.model_gen = 0;
		return client_queue_msg(c, ECHO_MIC_MSG_REPLY, c->rx_hdr.seq, &rep, sizeof(rep));

	default:
		rep.status = ECHO_MIC_ERR_INVAL;
		return client_queue_msg(c, ECHO_MIC_MSG_REPLY, c->rx_hdr.seq, &rep, sizeof(rep));
	}
}

static int client_on_readable(daemon_t *d, client_t *c)
{
	for (;;) {
		if (c->rx_hdr_got < sizeof(c->rx_hdr)) {
			ssize_t n = recv(c->fd, (uint8_t *)&c->rx_hdr + c->rx_hdr_got,
					 sizeof(c->rx_hdr) - c->rx_hdr_got, MSG_DONTWAIT);
			if (n < 0) {
				if (errno == EAGAIN || errno == EWOULDBLOCK)
					return 0;
				if (errno == EINTR)
					continue;
				return -1;
			}
			if (n == 0)
				return -1;
			c->rx_hdr_got += (size_t)n;
			if (c->rx_hdr_got < sizeof(c->rx_hdr))
				return 0;

			if (c->rx_hdr.magic != ECHO_MIC_MSG_MAGIC)
				return -1;
			if (!client_authorized_mut(d, c))
				return -1;
			uint32_t max_len = (c->rx_hdr.type == ECHO_MIC_MSG_LOAD_MODEL)
						   ? (sizeof(echo_mic_load_model_hdr_t) + ECHO_MIC_MAX_MODEL_SIZE)
						   : 256u;
			if (c->rx_hdr.payload_len > max_len)
				return -1;

			c->rx_body_need = c->rx_hdr.payload_len;
			c->rx_body_got = 0;
			if (c->rx_body_need > c->rx_body_cap) {
				uint8_t *nb = realloc(c->rx_body, c->rx_body_need);
				if (!nb)
					return -1;
				c->rx_body = nb;
				c->rx_body_cap = c->rx_body_need;
			}
		}

		if (c->rx_body_got < c->rx_body_need) {
			ssize_t n = recv(c->fd, c->rx_body + c->rx_body_got,
					 c->rx_body_need - c->rx_body_got, MSG_DONTWAIT);
			if (n < 0) {
				if (errno == EAGAIN || errno == EWOULDBLOCK)
					return 0;
				if (errno == EINTR)
					continue;
				return -1;
			}
			if (n == 0)
				return -1;
			c->rx_body_got += (size_t)n;
			if (c->rx_body_got < c->rx_body_need)
				return 0;
		}

		int rc = handle_client_msg(d, c);
		c->rx_hdr_got = 0;
		c->rx_body_got = 0;
		c->rx_body_need = 0;
		if (rc < 0)
			return -1;
		if (client_flush_tx(c) < 0)
			return -1;
	}
}

static void signal_ring_subscribers(client_t clients[MAX_CLIENTS], int kind)
{
	for (int i = 0; i < MAX_CLIENTS; i++) {
		if (clients[i].fd < 0 || clients[i].sub_ring != kind || clients[i].notify_wr_fd < 0)
			continue;
#ifdef __linux__
		uint64_t one = 1;
		(void)write(clients[i].notify_wr_fd, &one, sizeof(one));
#else
		uint8_t one = 1;
		(void)write(clients[i].notify_wr_fd, &one, 1);
#endif
	}
}

static void run_ctl_loop(daemon_t *d)
{
	client_t clients[MAX_CLIENTS];
	for (int i = 0; i < MAX_CLIENTS; i++) {
		memset(&clients[i], 0, sizeof(clients[i]));
		clients[i].fd = -1;
		clients[i].notify_wr_fd = -1;
	}

	int evdev_fd = echo_mic_hw_evdev_fd(d->hw);

	while (!d->stop) {
		struct pollfd pfds[3 + MAX_CLIENTS];
		int nfds = 0;

		int idx_listen = nfds++;
		pfds[idx_listen].fd = d->listen_fd;
		pfds[idx_listen].events = POLLIN;

		int idx_notify = nfds++;
		pfds[idx_notify].fd = d->notify_ctl[0];
		pfds[idx_notify].events = POLLIN;

		int idx_evdev = -1;
		if (evdev_fd >= 0) {
			idx_evdev = nfds++;
			pfds[idx_evdev].fd = evdev_fd;
			pfds[idx_evdev].events = POLLIN;
		}

		int client_pfd[MAX_CLIENTS];
		for (int i = 0; i < MAX_CLIENTS; i++) {
			if (clients[i].fd < 0) {
				client_pfd[i] = -1;
				continue;
			}
			client_pfd[i] = nfds;
			pfds[nfds].fd = clients[i].fd;
			pfds[nfds].events = POLLIN | (clients[i].tx_len > 0 ? POLLOUT : 0);
			nfds++;
		}

		int pr = poll(pfds, (nfds_t)nfds, 100);
		if (pr < 0) {
			if (errno == EINTR)
				continue;
			break;
		}

		/* 1. Internal notifications from Thread 0 / Thread 2 */
		if (pr > 0 && (pfds[idx_notify].revents & POLLIN)) {
			uint8_t buf[64];
			int sig_raw = 0, sig_clean = 0;
			ssize_t n;
			while ((n = read(d->notify_ctl[0], buf, sizeof(buf))) > 0) {
				for (ssize_t k = 0; k < n; k++) {
					if (buf[k] == 'R') sig_raw = 1;
					else if (buf[k] == 'C') sig_clean = 1;
				}
			}
			if (sig_raw)
				signal_ring_subscribers(clients, ECHO_MIC_RING_RAW);
			if (sig_clean)
				signal_ring_subscribers(clients, ECHO_MIC_RING_CLEAN);
		}

		/* Always drain event queue even if a prior 'E' byte hit EAGAIN on a full pipe. */
		for (;;) {
			queued_evt_t ev;
			pthread_mutex_lock(&d->evt_mu);
			if (d->evt_tail == d->evt_head) {
				pthread_mutex_unlock(&d->evt_mu);
				break;
			}
			ev = d->evt_q[d->evt_tail];
			d->evt_tail = (d->evt_tail + 1u) % EVT_QUEUE_CAP;
			pthread_mutex_unlock(&d->evt_mu);

			for (int i = 0; i < MAX_CLIENTS; i++) {
				if (clients[i].fd < 0 || !clients[i].sub_events)
					continue;
				if (client_queue_msg(&clients[i], ev.type, 0, ev.payload, 32) < 0 ||
				    client_flush_tx(&clients[i]) < 0) {
					client_close(&clients[i]);
				}
			}
		}

		if (pr == 0)
			continue;

		/* 2. Hardware SW_MUTE_DEVICE evdev updates */
		if (idx_evdev >= 0 && pfds[idx_evdev].revents != 0) {
			if (pfds[idx_evdev].revents & (POLLHUP | POLLNVAL)) {
				/* Detach removed input device so poll() never spins at 100% CPU. */
				evdev_fd = -1;
			} else if (pfds[idx_evdev].revents & (POLLIN | POLLERR)) {
				int muted = 0;
				if (echo_mic_hw_read_mute(d->hw, &muted) == 0) {
					int was_hw_cut = effective_hw_mute(d);
					__atomic_store_n(&d->hw_muted, muted ? 1 : 0, __ATOMIC_RELEASE);
					int now_hw_cut = effective_hw_mute(d);
					if (now_hw_cut != was_hw_cut) {
						echo_mic_hw_set_codec_cut(d->hw, now_hw_cut);
						if (now_hw_cut)
							request_scrub(d);
					}
				}
			}
		}

		/* 3. Accept new clients */
		if (pfds[idx_listen].revents & POLLIN) {
			for (;;) {
				int cfd = accept(d->listen_fd, NULL, NULL);
				if (cfd < 0)
					break;
				set_nonblock_cloexec(cfd);
				int slot = -1;
				for (int i = 0; i < MAX_CLIENTS; i++) {
					if (clients[i].fd < 0) {
						slot = i;
						break;
					}
				}
				if (slot < 0) {
					close(cfd);
					continue;
				}
				uid_t uid = (uid_t)-1;
				(void)get_peer_uid(cfd, &uid);
				clients[slot].fd = cfd;
				clients[slot].peer_uid = uid;
			}
		}

		/* 4. Existing client I/O */
		for (int i = 0; i < MAX_CLIENTS; i++) {
			int pi = client_pfd[i];
			if (pi < 0 || clients[i].fd < 0)
				continue;
			short rev = pfds[pi].revents;
			if (rev & (POLLHUP | POLLERR | POLLNVAL)) {
				client_close(&clients[i]);
				continue;
			}
			if (rev & POLLIN) {
				if (client_on_readable(d, &clients[i]) < 0) {
					client_close(&clients[i]);
					continue;
				}
			}
			if (rev & POLLOUT) {
				if (client_flush_tx(&clients[i]) < 0) {
					client_close(&clients[i]);
					continue;
				}
			}
		}
	}

	for (int i = 0; i < MAX_CLIENTS; i++)
		client_close(&clients[i]);
}

static void usage(void)
{
	fprintf(stderr,
		"usage: echo-micd [options]\n"
		"  --run-dir <dir>              runtime dir (default %s)\n"
		"  --board cannoli|churro       override board auto-detection\n"
		"  --card <alsa_ctl>            ALSA ctl device (default hw:0)\n"
		"  --pcm <alsa_pcm>             ALSA capture PCM (default hw:0,9)\n"
		"  --gain <0..59>               initial mic gain dB (default 20)\n"
		"  --start-muted                start soft-muted until cleared via ctl.sock\n"
		"  --model <path.tflite>        preload wake word model at startup\n"
		"  --threshold <0.01..0.99>     initial wake threshold (0 = model default)\n"
		"  --mock-rate <Hz>             host mock mode (96000, 48000, or 16000)\n"
		"  --mock-file <raw_5ch_s32>    raw 5-ch S32_LE file for mock mode\n"
		"  --mock-fast                  accelerated pacing for tests\n"
		"  --allow-unprivileged-ctl     allow non-root ctl mutations (testing only)\n",
		ECHO_MIC_RUN_DIR_DEFAULT);
}

static int preload_model_file(daemon_t *d, const char *path)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	struct stat st;
	if (fstat(fd, &st) < 0 || st.st_size <= 0 || (size_t)st.st_size > ECHO_MIC_MAX_MODEL_SIZE) {
		close(fd);
		return -1;
	}
	size_t need = (size_t)st.st_size;
	uint8_t *mbuf = malloc(need);
	if (!mbuf) {
		close(fd);
		return -1;
	}
	size_t got = 0;
	while (got < need) {
		ssize_t r = read(fd, mbuf + got, need - got);
		if (r <= 0) {
			free(mbuf);
			close(fd);
			return -1;
		}
		got += (size_t)r;
	}
	close(fd);
	free(d->pending_model_buf);
	d->pending_model_buf = mbuf;
	d->pending_model_len = (uint32_t)need;
	d->pending_model_gen = 1u;
	d->pending_model_sw  = 0u;
	d->pending_model_dirty = 1;
	d->active_model_gen = 1u;
	d->next_model_gen = 1u;
	__atomic_store_n(&d->enable_wake, 1, __ATOMIC_RELEASE);
	return 0;
}

int main(int argc, char **argv)
{
	daemon_t *d = calloc(1, sizeof(*d));
	if (!d)
		return 1;
	g_daemon = d;
	snprintf(d->run_dir, sizeof(d->run_dir), "%s", ECHO_MIC_RUN_DIR_DEFAULT);
	d->lock_fd = -1;
	d->state_fd = -1;
	d->raw_ro_fd = -1;
	d->clean_ro_fd = -1;
	d->cap_to_proc[0] = d->cap_to_proc[1] = -1;
	d->notify_ctl[0] = d->notify_ctl[1] = -1;
	d->listen_fd = -1;
	pthread_mutex_init(&d->model_mu, NULL);
	pthread_mutex_init(&d->evt_mu, NULL);

	echo_mic_hw_cfg_t hw_cfg;
	memset(&hw_cfg, 0, sizeof(hw_cfg));
	hw_cfg.init_gain_db = 20;

	const char *init_model_path = NULL;
	int start_muted = 0;
	float init_threshold = 0.0f;

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--run-dir") == 0 && i + 1 < argc) {
			snprintf(d->run_dir, sizeof(d->run_dir), "%s", argv[++i]);
		} else if (strcmp(argv[i], "--board") == 0 && i + 1 < argc) {
			const char *b = argv[++i];
			if (strcmp(b, "cannoli") == 0) hw_cfg.board_id = ECHO_MIC_BOARD_CANNOLI;
			else if (strcmp(b, "churro") == 0) hw_cfg.board_id = ECHO_MIC_BOARD_CHURRO;
			else { usage(); return 2; }
		} else if (strcmp(argv[i], "--card") == 0 && i + 1 < argc) {
			hw_cfg.alsa_card = argv[++i];
		} else if (strcmp(argv[i], "--pcm") == 0 && i + 1 < argc) {
			hw_cfg.alsa_pcm = argv[++i];
		} else if (strcmp(argv[i], "--gain") == 0 && i + 1 < argc) {
			hw_cfg.init_gain_db = echo_mic_clamp_gain_db(atoi(argv[++i]));
		} else if (strcmp(argv[i], "--start-muted") == 0) {
			start_muted = 1;
		} else if (strcmp(argv[i], "--model") == 0 && i + 1 < argc) {
			init_model_path = argv[++i];
		} else if (strcmp(argv[i], "--threshold") == 0 && i + 1 < argc) {
			init_threshold = echo_mic_clamp_threshold(strtof(argv[++i], NULL));
		} else if (strcmp(argv[i], "--mock-rate") == 0 && i + 1 < argc) {
			hw_cfg.mock_mode = 1;
			hw_cfg.mock_rate = (uint32_t)strtoul(argv[++i], NULL, 10);
		} else if (strcmp(argv[i], "--mock-file") == 0 && i + 1 < argc) {
			hw_cfg.mock_mode = 1;
			hw_cfg.mock_file = argv[++i];
		} else if (strcmp(argv[i], "--mock-fast") == 0) {
			hw_cfg.mock_fast = 1;
		} else if (strcmp(argv[i], "--allow-unprivileged-ctl") == 0) {
			d->allow_unpriv_ctl = 1;
		} else {
			usage();
			return 2;
		}
	}

	signal(SIGPIPE, SIG_IGN);
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_sig;
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);

	if (mkdir(d->run_dir, 0755) < 0 && errno != EEXIST) {
		perror("mkdir run_dir");
		return 1;
	}

	/* Acquire exclusive daemon liveness lock BEFORE touching hardware or state. */
	char path[384];
	snprintf(path, sizeof(path), "%s/%s", d->run_dir, ECHO_MIC_LOCK_NAME);
	d->lock_fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
	if (d->lock_fd < 0 || flock(d->lock_fd, LOCK_EX | LOCK_NB) < 0) {
		fprintf(stderr, "echo-micd: another instance holds %s\n", path);
		return 1;
	}

	/* Open or initialize /run/echo-mic/state without truncating live readers. */
	snprintf(path, sizeof(path), "%s/%s", d->run_dir, ECHO_MIC_STATE_NAME);
	d->state_fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
	if (d->state_fd < 0) {
		perror("open state");
		return 1;
	}
	struct stat st;
	if (fstat(d->state_fd, &st) < 0) {
		perror("fstat state");
		return 1;
	}
	if (st.st_size < (off_t)sizeof(echo_mic_state_t)) {
		if (ftruncate(d->state_fd, (off_t)sizeof(echo_mic_state_t)) < 0) {
			perror("ftruncate state");
			return 1;
		}
	}
	void *sp = mmap(NULL, sizeof(echo_mic_state_t), PROT_READ | PROT_WRITE, MAP_SHARED, d->state_fd, 0);
	if (sp == MAP_FAILED) {
		perror("mmap state");
		return 1;
	}
	d->state_shm = (echo_mic_state_t *)sp;

	echo_mic_state_t prev_st;
	if (echo_mic_state_snapshot(d->state_shm, &prev_st) && prev_st.daemon_gen > 0)
		d->daemon_gen = prev_st.daemon_gen + 1u;
	else
		d->daemon_gen = 1u;

	/* Initialize default controls before opening hardware. */
	__atomic_store_n(&d->soft_muted, start_muted ? 1 : 0, __ATOMIC_RELEASE);
	__atomic_store_n(&d->hushed, 0, __ATOMIC_RELEASE);
	__atomic_store_n(&d->aec_adapt, 1, __ATOMIC_RELEASE);
	__atomic_store_n(&d->leveling, 1, __ATOMIC_RELEASE);
	__atomic_store_n(&d->mic_gain_db, hw_cfg.init_gain_db, __ATOMIC_RELEASE);
	{
		uint32_t bits;
		memcpy(&bits, &init_threshold, sizeof(bits));
		__atomic_store_n(&d->wake_threshold_bits, bits, __ATOMIC_RELEASE);
	}
	if (init_model_path) {
		if (preload_model_file(d, init_model_path) < 0)
			fprintf(stderr, "echo-micd: failed to preload model %s\n", init_model_path);
	}

	hw_cfg.start_cut = start_muted;
	char err[256];
	d->hw = echo_mic_hw_open(&hw_cfg, err, sizeof(err));
	if (!d->hw) {
		fprintf(stderr, "echo-micd: hw open failed: %s\n", err);
		return 1;
	}
	{
		int init_hw_mute = 0;
		(void)echo_mic_hw_read_mute(d->hw, &init_hw_mute);
		__atomic_store_n(&d->hw_muted, init_hw_mute, __ATOMIC_RELEASE);
	}

	echo_mic_decim_init(&d->decim, echo_mic_hw_rate(d->hw));
	if (echo_mic_fl_init(echo_mic_hw_board(d->hw)) < 0) {
		fprintf(stderr, "echo-micd: FlushLock init failed\n");
		return 1;
	}

	/* Create fresh-inode raw & clean rings (0600 root-only; authorized clients get ro FDs via ctl.sock). */
	snprintf(path, sizeof(path), "%s/%s", d->run_dir, ECHO_MIC_RAW_RING_NAME);
	if (echo_mic_ring_writer_create(&d->raw_ring, path, 0600, ECHO_MIC_RING_RAW,
					ECHO_MIC_FMT_S32_LE, echo_mic_hw_rate(d->hw),
					ECHO_MIC_RAW_CHANNELS,
					ECHO_MIC_RAW_CHANNELS * (uint32_t)sizeof(int32_t),
					echo_mic_hw_block_frames(d->hw), ECHO_MIC_RAW_SLOTS,
					d->daemon_gen) < 0) {
		perror("create raw.ring");
		return 1;
	}
	d->raw_ro_fd = open(path, O_RDONLY | O_CLOEXEC);

	snprintf(path, sizeof(path), "%s/%s", d->run_dir, ECHO_MIC_CLEAN_RING_NAME);
	if (echo_mic_ring_writer_create(&d->clean_ring, path, 0600, ECHO_MIC_RING_CLEAN,
					ECHO_MIC_FMT_S16_LE, ECHO_MIC_CLEAN_RATE,
					ECHO_MIC_CLEAN_CHANNELS,
					ECHO_MIC_CLEAN_CHANNELS * (uint32_t)sizeof(int16_t),
					ECHO_MIC_CLEAN_BLOCK, ECHO_MIC_CLEAN_SLOTS,
					d->daemon_gen) < 0) {
		perror("create clean.ring");
		return 1;
	}
	d->clean_ro_fd = open(path, O_RDONLY | O_CLOEXEC);
	if (d->raw_ro_fd < 0 || d->clean_ro_fd < 0) {
		perror("open ro ring fds");
		return 1;
	}

	if (pipe(d->cap_to_proc) < 0 || pipe(d->notify_ctl) < 0) {
		perror("pipe");
		return 1;
	}
	set_nonblock_cloexec(d->cap_to_proc[0]);
	set_nonblock_cloexec(d->cap_to_proc[1]);
	set_nonblock_cloexec(d->notify_ctl[0]);
	set_nonblock_cloexec(d->notify_ctl[1]);

	/* Bind ctl.sock */
	snprintf(path, sizeof(path), "%s/%s", d->run_dir, ECHO_MIC_SOCK_NAME);
	(void)unlink(path);
	d->listen_fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (d->listen_fd < 0) {
		perror("socket");
		return 1;
	}
	set_nonblock_cloexec(d->listen_fd);
	struct sockaddr_un sun;
	memset(&sun, 0, sizeof(sun));
	sun.sun_family = AF_UNIX;
	if (strlen(path) >= sizeof(sun.sun_path)) {
		fprintf(stderr, "echo-micd: socket path too long: %s\n", path);
		return 1;
	}
	snprintf(sun.sun_path, sizeof(sun.sun_path), "%s", path);
	if (bind(d->listen_fd, (struct sockaddr *)&sun, sizeof(sun)) < 0 ||
	    listen(d->listen_fd, 16) < 0) {
		perror("bind/listen ctl.sock");
		return 1;
	}
	(void)chmod(path, d->allow_unpriv_ctl ? 0666 : 0600);

	/* Publish initial RUNNING state snapshot before launching worker threads. */
	state_publish(d, 0, 0.0f, 0.0f, 0.0f, 0, 0, 0.0f, 0.0f, 0, d->active_model_gen, 0);

	/* musl's default pthread stack (128 KiB) is too small for FlushLock DSP frames under GCC -O3. */
	pthread_attr_t th_attr;
	pthread_attr_init(&th_attr);
	pthread_attr_setstacksize(&th_attr, 1024u * 1024u);

	pthread_t th_cap, th_proc;
	int rc_proc = pthread_create(&th_proc, &th_attr, proc_thread_main, d);
	int rc_cap = (rc_proc == 0) ? pthread_create(&th_cap, &th_attr, capture_thread_main, d) : -1;
	pthread_attr_destroy(&th_attr);
	if (rc_proc != 0 || rc_cap != 0) {
		perror("pthread_create");
		return 1;
	}

	/* Main thread acts as Thread 1 (Control, Privacy & Events). */
	run_ctl_loop(d);

	d->stop = 1;
	uint8_t q = 'Q';
	(void)write(d->cap_to_proc[1], &q, 1);
	pthread_join(th_cap, NULL);
	pthread_join(th_proc, NULL);

	/* Mark state stopped cleanly before exit. */
	if (d->state_shm) {
		uint32_t seq = __atomic_load_n(&d->state_shm->seq, __ATOMIC_RELAXED);
		if (seq & 1u) seq++;
		__atomic_store_n(&d->state_shm->seq, seq + 1u, __ATOMIC_RELAXED);
		__atomic_thread_fence(__ATOMIC_RELEASE);
		uint32_t fl = __atomic_load_n(&d->state_shm->flags, __ATOMIC_RELAXED);
		__atomic_store_n(&d->state_shm->flags, fl & ~ECHO_MIC_ST_RUNNING, __ATOMIC_RELAXED);
		__atomic_store_n(&d->state_shm->seq, seq + 2u, __ATOMIC_RELEASE);
		munmap(d->state_shm, sizeof(echo_mic_state_t));
	}

	echo_mic_fl_deinit();
	free(d->pending_model_buf);
	echo_mic_ring_writer_close(&d->raw_ring);
	echo_mic_ring_writer_close(&d->clean_ring);
	echo_mic_hw_close(d->hw);
	if (d->raw_ro_fd >= 0) close(d->raw_ro_fd);
	if (d->clean_ro_fd >= 0) close(d->clean_ro_fd);
	if (d->listen_fd >= 0) close(d->listen_fd);
	if (d->cap_to_proc[0] >= 0) close(d->cap_to_proc[0]);
	if (d->cap_to_proc[1] >= 0) close(d->cap_to_proc[1]);
	if (d->notify_ctl[0] >= 0) close(d->notify_ctl[0]);
	if (d->notify_ctl[1] >= 0) close(d->notify_ctl[1]);
	if (d->state_fd >= 0) close(d->state_fd);
	if (d->lock_fd >= 0) close(d->lock_fd);
	pthread_mutex_destroy(&d->model_mu);
	pthread_mutex_destroy(&d->evt_mu);
	free(d);
	return 0;
}
