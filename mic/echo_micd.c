/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * echo_micd.c — Unified resident capture daemon for echo64 (cannoli & churro).
 *
 * Four-thread zero-stall architecture:
 *   Thread 0 (Capture RT): owns hw:0,9 (UL9), canonicalizes 5-ch S32_LE -> raw.ring.
 *   Thread 2 (Processor):  reads raw.ring, decimates 96/48->16 kHz (240/120-tap Kaiser FIR),
 *                          runs in-process FlushLock (NEON Kalman NL-AEC + 6x6 WPD +
 *                          multi-slot SNR-selected .lkww wake) -> clean.ring + state.
 *   Thread 1 (Control):    single owner of ctl.sock, per-client wakeups (eventfd/pipe),
 *                          evdev SW_MUTE_DEVICE, and control mutations.
 *   Thread 3 (Model Prep): offloads wake-model parsing and warmup off Thread 1 so uploads
 *                          never delay hardware mute handling.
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

#define MAX_CLIENTS    16
#define CLIENT_OUT_CAP 4096

#ifdef MSG_NOSIGNAL
#define SEND_FLAGS (MSG_NOSIGNAL | MSG_DONTWAIT)
#else
#define SEND_FLAGS MSG_DONTWAIT
#endif

/*
 * ctl_bits holds the ECHO_MIC_SET_* booleans plus a private hardware-mute bit that only
 * the evdev switch sets; SET_CTL masks to ECHO_MIC_SET_BOOL_MASK so clients cannot forge it.
 */
#define CTL_HW_MUTED  (1u << 31)
#define CTL_CUT       (CTL_HW_MUTED | ECHO_MIC_SET_SOFT_MUTE | ECHO_MIC_SET_HUSH)
#define CTL_PERSIST   (CTL_HW_MUTED | ECHO_MIC_SET_SOFT_MUTE) /* codec cut + history scrub */

_Static_assert((CTL_HW_MUTED & ECHO_MIC_SET_BOOL_MASK) == 0, "hardware mute must stay private");

static const struct {
	uint32_t ctl;
	uint32_t st;
} k_ctl_state[] = {
	{ CTL_HW_MUTED,             ECHO_MIC_ST_HW_MUTED },
	{ ECHO_MIC_SET_SOFT_MUTE,   ECHO_MIC_ST_SOFT_MUTED },
	{ ECHO_MIC_SET_HUSH,        ECHO_MIC_ST_HUSHED },
	{ ECHO_MIC_SET_ENABLE_WAKE, ECHO_MIC_ST_ENABLE_WAKE },
	{ ECHO_MIC_SET_AEC_ADAPT,   ECHO_MIC_ST_AEC_ADAPT },
	{ ECHO_MIC_SET_LEVELING,    ECHO_MIC_ST_LEVELING },
};

/* State words refreshed on every publish; the remaining words are written once at startup. */
static const struct {
	uint8_t lo, hi;
} k_dyn_words[] = {
	{ ECHO_MIC_STATE_WORD(flags), ECHO_MIC_STATE_WORD(flags) + 1u },
	{ ECHO_MIC_STATE_WORD(heartbeat_ns), ECHO_MIC_STATE_WORD(board_id) },
	{ ECHO_MIC_STATE_WORD(slot_mask), ECHO_MIC_STATE_WORD(slot_gen) + (ECHO_MIC_WAKE_SLOTS - 1u) },
};

#define N_OF(a) (sizeof(a) / sizeof((a)[0]))

typedef struct {
	int      fd;
	int      sub_ring;       /* 0 = none, 1 = raw, 2 = clean */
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
	uint8_t                *prep_req_buf;
	uint32_t                prep_req_len;
	float                   prep_req_th;
	uint32_t                prep_req_th_epoch;
	uint32_t                prep_req_gen;
	echo_mic_fl_prepared_t *pending_prep;
	uint32_t                pending_gen;
	float                   pending_th;
	uint32_t                pending_th_epoch;
	int                     pending_dirty;
	uint32_t                th_epoch;
	uint32_t                active_gen;
} model_slot_t;

typedef struct {
	char     run_dir[256];
	int      allow_unpriv_ctl;
	int      lock_fd;
	int      state_fd;
	echo_mic_state_words_t *state_shm;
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

	/* Controls (accessed via __atomic_*; Thread 1 is the only writer unless noted). */
	uint32_t ctl_bits;
	int      mic_gain_db;
	uint32_t slot_disable_mask;
	uint32_t slot_threshold_bits[ECHO_MIC_WAKE_SLOTS];
	int      force_lock_pending; /* consumed by Thread 2 */
	int      raw_scrub_req;      /* consumed by Thread 0 */
	int      clean_scrub_req;    /* consumed by Thread 2 */
	uint32_t xruns;              /* written by Thread 0 */

	/* Async per-slot model preparation & handoff (Thread 1 -> Prep -> Thread 2), under model_mu. */
	pthread_mutex_t model_mu;
	pthread_cond_t  model_cv;
	model_slot_t    slots[ECHO_MIC_WAKE_SLOTS];
	uint32_t        next_model_gen;
} daemon_t;

static daemon_t *g_daemon = NULL;

static void notify_fd_nb(int fd, const void *buf, size_t n)
{
	if (fd >= 0 && write(fd, buf, n) < 0)
		(void)0;
}

static void notify_pipe_byte(int fd, uint8_t b)
{
	notify_fd_nb(fd, &b, 1);
}

static int stop_requested(const daemon_t *d)
{
	return __atomic_load_n(&d->stop, __ATOMIC_ACQUIRE) != 0;
}

static void request_stop(daemon_t *d)
{
	__atomic_store_n(&d->stop, 1, __ATOMIC_RELEASE);
	notify_pipe_byte(d->cap_to_proc[1], 'Q');
	notify_pipe_byte(d->notify_ctl[1], 'Q');
}

static void on_sig(int sig)
{
	(void)sig;
	if (g_daemon)
		request_stop(g_daemon);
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

static uint32_t load_ctl(const daemon_t *d)
{
	return __atomic_load_n(&d->ctl_bits, __ATOMIC_ACQUIRE);
}

/*
 * Thread 1 only: replace the masked ctl_bits, then drive the persistent-mute edge. The codec
 * ASI cut follows both edges; on engage, both rings are scrubbed (T0 owns raw.ring, T2 owns
 * clean.ring) so pre-mute audio is gone even when hush had already cut capture.
 */
static void set_ctl_bits(daemon_t *d, uint32_t mask, uint32_t values)
{
	uint32_t old = __atomic_load_n(&d->ctl_bits, __ATOMIC_RELAXED);
	uint32_t now = (old & ~mask) | (values & mask);
	__atomic_store_n(&d->ctl_bits, now, __ATOMIC_RELEASE);

	int was_cut = (old & CTL_PERSIST) != 0;
	int is_cut = (now & CTL_PERSIST) != 0;
	if (was_cut == is_cut)
		return;
	echo_mic_hw_set_codec_cut(d->hw, is_cut);
	if (is_cut) {
		__atomic_store_n(&d->raw_scrub_req, 1, __ATOMIC_RELEASE);
		__atomic_store_n(&d->clean_scrub_req, 1, __ATOMIC_RELEASE);
	}
}

static void store_slot_threshold(daemon_t *d, uint32_t slot, float th)
{
	if (slot >= ECHO_MIC_WAKE_SLOTS)
		return;
	uint32_t bits;
	memcpy(&bits, &th, sizeof(bits));
	__atomic_store_n(&d->slot_threshold_bits[slot], bits, __ATOMIC_RELEASE);
}

static void set_slot_enabled(daemon_t *d, uint32_t slot, int enable)
{
	if (slot >= ECHO_MIC_WAKE_SLOTS)
		return;
	uint32_t bit = 1u << slot;
	uint32_t old = __atomic_load_n(&d->slot_disable_mask, __ATOMIC_RELAXED);
	uint32_t now = enable ? (old & ~bit) : (old | bit);
	__atomic_store_n(&d->slot_disable_mask, now, __ATOMIC_RELEASE);
}

/* Stage a prepared model (or unload when gen == 0) under model_mu; caller frees returned old prep. */
static echo_mic_fl_prepared_t *stage_pending_locked(model_slot_t *ms, uint32_t gen,
						    echo_mic_fl_prepared_t *prep, float th,
						    uint32_t th_epoch)
{
	echo_mic_fl_prepared_t *old = ms->pending_prep;
	ms->pending_prep     = prep;
	ms->pending_gen      = gen;
	ms->pending_th       = th;
	ms->pending_th_epoch = th_epoch;
	ms->pending_dirty    = 1;
	return old;
}

/* Prepare a model synchronously before worker threads start (--model startup preload). */
static uint32_t queue_model_sync(daemon_t *d, uint32_t slot, uint8_t *buf, uint32_t len)
{
	if (slot >= ECHO_MIC_WAKE_SLOTS) {
		free(buf);
		return 0u;
	}
	echo_mic_fl_prepared_t *prep = echo_mic_fl_prepare_model(buf, len);
	if (!prep)
		return 0u;

	pthread_mutex_lock(&d->model_mu);
	model_slot_t *ms = &d->slots[slot];
	uint32_t gen = ++d->next_model_gen;
	ms->active_gen = gen;
	echo_mic_fl_prepared_t *old = stage_pending_locked(ms, gen, prep, 0.0f, ms->th_epoch);
	pthread_mutex_unlock(&d->model_mu);
	echo_mic_fl_free_prepared(old);
	return gen;
}

/*
 * Queue a per-slot model load/unload from Thread 1 without blocking evdev mute handling.
 * Unloads take effect directly; loads hand off to Thread 3 for off-thread parsing/warmup.
 */
static uint32_t queue_model_async(daemon_t *d, uint32_t slot, uint8_t *buf, uint32_t len,
				  float load_th)
{
	if (slot >= ECHO_MIC_WAKE_SLOTS) {
		free(buf);
		return 0u;
	}
	uint8_t *old_buf = NULL;
	echo_mic_fl_prepared_t *old_prep = NULL;
	uint32_t gen = 0u;

	pthread_mutex_lock(&d->model_mu);
	model_slot_t *ms = &d->slots[slot];
	old_buf          = ms->prep_req_buf;
	ms->prep_req_buf = NULL;
	ms->prep_req_len = 0;

	if (buf == NULL) {
		ms->active_gen = 0u;
		ms->th_epoch++;
		store_slot_threshold(d, slot, 0.0f);
		old_prep = stage_pending_locked(ms, 0u, NULL, 0.0f, ms->th_epoch);
	} else {
		gen                   = ++d->next_model_gen;
		ms->active_gen        = gen;
		ms->prep_req_buf      = buf;
		ms->prep_req_len      = len;
		ms->prep_req_th       = load_th;
		ms->prep_req_th_epoch = ms->th_epoch;
		ms->prep_req_gen      = gen;
		/* Drop any superseded prepared handoff so Thread 2 never installs a stale model. */
		old_prep              = ms->pending_prep;
		ms->pending_prep      = NULL;
		ms->pending_dirty     = 0;
		pthread_cond_signal(&d->model_cv);
	}
	pthread_mutex_unlock(&d->model_mu);

	free(old_buf);
	echo_mic_fl_free_prepared(old_prep);
	return gen;
}

/* Atomically unload all wake slots under a single lock acquisition so Thread 2 sees them together. */
static void queue_model_unload_all_async(daemon_t *d)
{
	uint8_t *old_bufs[ECHO_MIC_WAKE_SLOTS] = { NULL };
	echo_mic_fl_prepared_t *old_preps[ECHO_MIC_WAKE_SLOTS] = { NULL };

	pthread_mutex_lock(&d->model_mu);
	for (uint32_t s = 0; s < ECHO_MIC_WAKE_SLOTS; s++) {
		model_slot_t *ms = &d->slots[s];
		old_bufs[s]      = ms->prep_req_buf;
		ms->prep_req_buf = NULL;
		ms->prep_req_len = 0;
		ms->active_gen   = 0u;
		ms->th_epoch++;
		store_slot_threshold(d, s, 0.0f);
		old_preps[s] = stage_pending_locked(ms, 0u, NULL, 0.0f, ms->th_epoch);
	}
	pthread_mutex_unlock(&d->model_mu);

	for (uint32_t s = 0; s < ECHO_MIC_WAKE_SLOTS; s++) {
		free(old_bufs[s]);
		echo_mic_fl_free_prepared(old_preps[s]);
	}
}

/* ==================== Thread 3: Model Preparation Worker ==================== */

static int find_prep_slot_locked(const daemon_t *d, uint32_t *rr_cursor)
{
	for (uint32_t i = 0; i < ECHO_MIC_WAKE_SLOTS; i++) {
		uint32_t s = (*rr_cursor + i) % ECHO_MIC_WAKE_SLOTS;
		if (d->slots[s].prep_req_buf != NULL) {
			*rr_cursor = (s + 1u) % ECHO_MIC_WAKE_SLOTS;
			return (int)s;
		}
	}
	return -1;
}

static void *prep_thread_main(void *arg)
{
	daemon_t *d = (daemon_t *)arg;
	uint32_t rr = 0u;
	for (;;) {
		pthread_mutex_lock(&d->model_mu);
		int slot = -1;
		while ((slot = find_prep_slot_locked(d, &rr)) < 0 && !stop_requested(d))
			pthread_cond_wait(&d->model_cv, &d->model_mu);
		if (stop_requested(d)) {
			uint8_t *left[ECHO_MIC_WAKE_SLOTS];
			for (uint32_t s = 0; s < ECHO_MIC_WAKE_SLOTS; s++) {
				left[s] = d->slots[s].prep_req_buf;
				d->slots[s].prep_req_buf = NULL;
				d->slots[s].prep_req_len = 0;
			}
			pthread_mutex_unlock(&d->model_mu);
			for (uint32_t s = 0; s < ECHO_MIC_WAKE_SLOTS; s++)
				free(left[s]);
			break;
		}
		model_slot_t *ms  = &d->slots[slot];
		uint8_t *buf      = ms->prep_req_buf;
		uint32_t len      = ms->prep_req_len;
		float    th       = ms->prep_req_th;
		uint32_t th_epoch = ms->prep_req_th_epoch;
		uint32_t gen      = ms->prep_req_gen;
		ms->prep_req_buf  = NULL;
		ms->prep_req_len  = 0;
		pthread_mutex_unlock(&d->model_mu);

		echo_mic_fl_prepared_t *prep = echo_mic_fl_prepare_model(buf, len);

		echo_mic_fl_prepared_t *old_prep = NULL;
		pthread_mutex_lock(&d->model_mu);
		if (gen != ms->active_gen || stop_requested(d)) {
			pthread_mutex_unlock(&d->model_mu);
			echo_mic_fl_free_prepared(prep);
			continue;
		}
		old_prep = stage_pending_locked(ms, gen, prep, th, th_epoch);
		pthread_mutex_unlock(&d->model_mu);
		echo_mic_fl_free_prepared(old_prep);
	}
	return NULL;
}

static void state_store_words(daemon_t *d, const echo_mic_state_words_t *st, size_t lo, size_t hi)
{
	for (size_t i = lo; i < hi; i++)
		__atomic_store_n(&d->state_shm->w[i], st->w[i], __ATOMIC_RELAXED);
}

/* Write the constant header words once (dynamic words start zeroed, RUNNING clear). */
static void state_init(daemon_t *d)
{
	echo_mic_state_words_t st;
	memset(&st, 0, sizeof(st));
	st.s.magic        = ECHO_MIC_STATE_MAGIC;
	st.s.version      = ECHO_MIC_ABI_VERSION;
	st.s.daemon_gen   = d->daemon_gen;
	st.s.board_id     = echo_mic_hw_board(d->hw);
	st.s.raw_rate     = echo_mic_hw_rate(d->hw);
	st.s.raw_channels = ECHO_MIC_RAW_CHANNELS;
	st.s.clean_rate   = ECHO_MIC_CLEAN_RATE;

	uint32_t seq = echo_mic_seqlock_begin(d->state_shm);
	state_store_words(d, &st, 0, ECHO_MIC_STATE_WORD(seq));
	state_store_words(d, &st, ECHO_MIC_STATE_WORD(seq) + 1u, N_OF(st.w));
	echo_mic_seqlock_end(d->state_shm, seq);
}

/*
 * Publish one state snapshot. The caller fills the DSP fields of *st (flags holds only the
 * LOCKED/CANCELING/HAS_DOA bits); control-derived fields are filled in here from ctl.
 */
static void state_publish(daemon_t *d, echo_mic_state_words_t *st, uint32_t ctl)
{
	uint32_t flags = st->s.flags | ECHO_MIC_ST_RUNNING;
	for (size_t i = 0; i < N_OF(k_ctl_state); i++) {
		if (ctl & k_ctl_state[i].ctl)
			flags |= k_ctl_state[i].st;
	}
	if (echo_mic_hw_ref_valid(d->hw))
		flags |= ECHO_MIC_ST_REF_VALID;
	if ((st->s.slot_mask & ((1u << ECHO_MIC_WAKE_SLOTS) - 1u)) != 0u || st->s.model_gen > 0u)
		flags |= ECHO_MIC_ST_MODEL_LOADED;
	if (st->s.model_gen > 0u && st->s.model_err_gen == st->s.model_gen)
		flags |= ECHO_MIC_ST_MODEL_ERR;

	st->s.flags        = flags;
	st->s.heartbeat_ns = now_mono_ns();
	st->s.mic_gain_db  = __atomic_load_n(&d->mic_gain_db, __ATOMIC_RELAXED);
	st->s.xruns        = __atomic_load_n(&d->xruns, __ATOMIC_RELAXED);
	st->w[ECHO_MIC_STATE_WORD(wake_threshold)] =
		__atomic_load_n(&d->slot_threshold_bits[0], __ATOMIC_RELAXED);

	uint32_t seq = echo_mic_seqlock_begin(d->state_shm);
	for (size_t r = 0; r < N_OF(k_dyn_words); r++)
		state_store_words(d, st, k_dyn_words[r].lo, k_dyn_words[r].hi);
	echo_mic_seqlock_end(d->state_shm, seq);
}

/* ==================== Thread 0: Hardware Capture RT ==================== */

static void *capture_thread_main(void *arg)
{
	daemon_t *d = (daemon_t *)arg;
	static int32_t raw_buf[ECHO_MIC_RAW_MAX_BLOCK * ECHO_MIC_RAW_CHANNELS];
	const uint32_t block_frames = echo_mic_hw_block_frames(d->hw);
	const size_t block_bytes = (size_t)block_frames * ECHO_MIC_RAW_CHANNELS * sizeof(int32_t);
	int fail_streak = 0;

	while (!stop_requested(d)) {
		int discont = 0;
		if (echo_mic_hw_read_block(d->hw, raw_buf, &discont, &d->stop) < 0) {
			if (__atomic_exchange_n(&d->raw_scrub_req, 0, __ATOMIC_ACQ_REL))
				echo_mic_ring_scrub(&d->raw_ring, ECHO_MIC_RAW_CUT);
			if (stop_requested(d))
				break;
			if (++fail_streak >= 10) {
				fprintf(stderr, "echo-micd: capture read failed %d times, exiting\n", fail_streak);
				request_stop(d);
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
		int cut = (load_ctl(d) & CTL_CUT) != 0;

		if (cut)
			memset(raw_buf, 0, block_bytes);

		uint32_t rflags = 0;
		if (cut)
			rflags |= ECHO_MIC_RAW_CUT;
		if (discont)
			rflags |= ECHO_MIC_RAW_DISCONT;
		if (echo_mic_hw_ref_valid(d->hw))
			rflags |= ECHO_MIC_RAW_REF_VALID;

		(void)echo_mic_ring_write(&d->raw_ring, raw_buf, rflags, 0, 0, 0.0f, 0.0f, 0.0f, 0u);

		notify_pipe_byte(d->cap_to_proc[1], 'R');
		notify_pipe_byte(d->notify_ctl[1], 'R');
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
		request_stop(d);
		return NULL;
	}

	static int32_t raw_5ch[ECHO_MIC_RAW_MAX_BLOCK * ECHO_MIC_RAW_CHANNELS];
	static double mics_320[ECHO_MIC_CLEAN_BLOCK * ECHO_MIC_RAW_MICS];
	static double ref_320[ECHO_MIC_CLEAN_BLOCK];
	static int16_t clean_s16[ECHO_MIC_CLEAN_BLOCK];

	echo_mic_state_words_t pub; /* wake history persists across blocks */
	memset(&pub, 0, sizeof(pub));
	uint64_t next_block = 0;
	uint32_t installed_gen[ECHO_MIC_WAKE_SLOTS] = { 0 };
	int pending_discont = 0;

	while (!stop_requested(d)) {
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
			next_block = echo_mic_ring_latest(&raw_rd);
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

		/* One atomic control snapshot per block. */
		const uint32_t ctl = load_ctl(d);
		int cut_in = ((rsh.flags & ECHO_MIC_RAW_CUT) != 0) || ((ctl & CTL_CUT) != 0);
		int discont = pending_discont || ((rsh.flags & ECHO_MIC_RAW_DISCONT) != 0);
		pending_discont = 0;
		int ref_valid = ((rsh.flags & ECHO_MIC_RAW_REF_VALID) != 0);

		if (discont) {
			echo_mic_decim_reset(&d->decim);
			echo_mic_fl_reset_queues();
		}

		/* High-stopband 240/120-tap direct-form Kaiser decimation (96/48 kHz -> 16 kHz). */
		echo_mic_decim_process(&d->decim, raw_5ch, rsh.frames, mics_320, ref_320);

		/* Apply any pre-parsed wake model hot-swaps or unloads (constant-time pointer swaps). */
		echo_mic_fl_prepared_t *new_preps[ECHO_MIC_WAKE_SLOTS] = { NULL };
		uint32_t dirty_mask = 0u;
		pthread_mutex_lock(&d->model_mu);
		for (uint32_t s = 0; s < ECHO_MIC_WAKE_SLOTS; s++) {
			model_slot_t *ms = &d->slots[s];
			if (!ms->pending_dirty)
				continue;
			dirty_mask |= (1u << s);
			new_preps[s]     = ms->pending_prep;
			installed_gen[s] = ms->pending_gen;
			if (installed_gen[s] != 0u && new_preps[s] != NULL &&
			    ms->pending_th > 0.0f && ms->pending_th_epoch == ms->th_epoch) {
				store_slot_threshold(d, s, ms->pending_th);
			}
			ms->pending_prep  = NULL;
			ms->pending_dirty = 0;
		}
		pthread_mutex_unlock(&d->model_mu);
		for (uint32_t s = 0; s < ECHO_MIC_WAKE_SLOTS; s++) {
			if (dirty_mask & (1u << s))
				echo_mic_fl_install_prepared(s, installed_gen[s], new_preps[s]);
		}

		echo_mic_fl_ctrl_t fctrl;
		memset(&fctrl, 0, sizeof(fctrl));
		fctrl.enable_wake       = (ctl & ECHO_MIC_SET_ENABLE_WAKE) != 0;
		fctrl.aec_adapt         = (ctl & ECHO_MIC_SET_AEC_ADAPT) != 0;
		fctrl.leveling          = (ctl & ECHO_MIC_SET_LEVELING) != 0;
		fctrl.muted             = cut_in;
		fctrl.force_lock        = __atomic_exchange_n(&d->force_lock_pending, 0, __ATOMIC_ACQ_REL);
		fctrl.mic_gain_db       = __atomic_load_n(&d->mic_gain_db, __ATOMIC_RELAXED);
		fctrl.slot_disable_mask = __atomic_load_n(&d->slot_disable_mask, __ATOMIC_RELAXED);
		for (uint32_t s = 0; s < ECHO_MIC_WAKE_SLOTS; s++) {
			uint32_t bits = __atomic_load_n(&d->slot_threshold_bits[s], __ATOMIC_RELAXED);
			memcpy(&fctrl.slot_threshold[s], &bits, sizeof(bits));
		}
		fctrl.wake_threshold = fctrl.slot_threshold[0];

		echo_mic_fl_out_t fout;
		echo_mic_fl_process(mics_320, ref_320, ref_valid, &fctrl, clean_s16, &fout);
		uint32_t cflags = fout.clean_flags;
		float score = fout.score;

		/* Second privacy gate right before publication: never publish audio/wakes when cut. */
		const uint32_t ctl_pub = load_ctl(d);
		if (cut_in || (ctl_pub & CTL_CUT)) {
			memset(clean_s16, 0, sizeof(clean_s16));
			cflags |= ECHO_MIC_CLN_CUT;
			cflags &= ~ECHO_MIC_CLN_FIRED;
			score = 0.0f;
		}
		if (discont)
			cflags |= ECHO_MIC_CLN_DISCONT;

		int fired = (cflags & ECHO_MIC_CLN_FIRED) != 0;
		uint32_t wake_slot = (fired && fout.wake_slot < ECHO_MIC_WAKE_SLOTS) ? fout.wake_slot : 0u;
		uint32_t pub_mgen = fired ? installed_gen[wake_slot] : installed_gen[0];
		if (fired)
			pub.s.wake_seq++;

		uint64_t cid = echo_mic_ring_write(&d->clean_ring, clean_s16, cflags, pub.s.wake_seq,
						   pub_mgen, score, fout.doa_deg, fout.gain_db,
						   wake_slot);
		if (fired) {
			pub.s.last_wake_frame = (cid + 1u) * (uint64_t)ECHO_MIC_CLEAN_BLOCK;
			pub.s.last_wake_score = score;
			pub.s.last_wake_doa   = fout.doa_deg;
			pub.s.last_wake_flags = cflags;
			pub.s.last_wake_slot  = wake_slot;
		}

		pub.s.flags = 0;
		if (cflags & ECHO_MIC_CLN_LOCKED)    pub.s.flags |= ECHO_MIC_ST_LOCKED;
		if (cflags & ECHO_MIC_CLN_CANCELING) pub.s.flags |= ECHO_MIC_ST_CANCELING;
		if (cflags & ECHO_MIC_CLN_HAS_DOA)   pub.s.flags |= ECHO_MIC_ST_HAS_DOA;
		pub.s.doa_deg       = fout.doa_deg;
		pub.s.gain_db       = fout.gain_db;
		pub.s.peak_score    = score;
		pub.s.model_gen     = installed_gen[0];
		pub.s.model_err_gen = fout.model_err_gen;
		pub.s.slot_mask     = fout.slot_mask;
		for (uint32_t s = 1u; s < ECHO_MIC_WAKE_SLOTS; s++)
			pub.s.slot_gen[s - 1u] = installed_gen[s];
		state_publish(d, &pub, ctl_pub);

		notify_pipe_byte(d->notify_ctl[1], 'C');
	}

	echo_mic_ring_reader_close(&raw_rd);
	return NULL;
}

/* ==================== Thread 1: Control & Privacy ==================== */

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
	if (c->fd >= 0)
		close(c->fd);
	if (c->notify_wr_fd >= 0)
		close(c->notify_wr_fd);
	free(c->rx_body);
	memset(c, 0, sizeof(*c));
	c->fd = -1;
	c->notify_wr_fd = -1;
}

static echo_mic_msg_hdr_t msg_hdr(uint16_t type, uint32_t seq, uint32_t len)
{
	echo_mic_msg_hdr_t h = { .magic = ECHO_MIC_MSG_MAGIC, .type = type, .flags = 0,
				 .payload_len = len, .seq = seq };
	return h;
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

	echo_mic_msg_hdr_t h = msg_hdr(type, seq, len);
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
		ssize_t w = send(c->fd, c->tx_buf + c->tx_off, c->tx_len, SEND_FLAGS);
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
	pkt.h = msg_hdr(ECHO_MIC_MSG_REPLY, seq, sizeof(echo_mic_reply_t));
	pkt.r = *rep;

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

	ssize_t w = sendmsg(c->fd, &msg, SEND_FLAGS);
	return (w == (ssize_t)sizeof(pkt)) ? 0 : -1;
}

/* (Re)create the client's ring wakeup; returns the read end to pass over SCM_RIGHTS. */
static int client_make_notify(client_t *c)
{
	if (c->notify_wr_fd >= 0) {
		close(c->notify_wr_fd);
		c->notify_wr_fd = -1;
	}
#ifdef __linux__
	int efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
	c->notify_wr_fd = efd;
	return efd;
#else
	int pfd[2];
	if (pipe(pfd) < 0)
		return -1;
	set_nonblock_cloexec(pfd[0]);
	set_nonblock_cloexec(pfd[1]);
	c->notify_wr_fd = pfd[1];
	return pfd[0];
#endif
}

static int handle_client_msg(daemon_t *d, client_t *c)
{
	const uint32_t seq = c->rx_hdr.seq;
	const uint32_t len = c->rx_hdr.payload_len;
	const uint8_t *body = c->rx_body;

	echo_mic_reply_t rep;
	memset(&rep, 0, sizeof(rep));
	rep.status = ECHO_MIC_OK;
	rep.daemon_gen = d->daemon_gen;
	pthread_mutex_lock(&d->model_mu);
	rep.model_gen = d->slots[0].active_gen;
	pthread_mutex_unlock(&d->model_mu);

	switch (c->rx_hdr.type) {
	case ECHO_MIC_MSG_SUB_RING: {
		echo_mic_sub_ring_req_t req;
		if (len != sizeof(req)) {
			rep.status = ECHO_MIC_ERR_INVAL;
			break;
		}
		memcpy(&req, body, sizeof(req));
		int ring_fd = (req.ring_kind == ECHO_MIC_RING_RAW)   ? d->raw_ro_fd :
			      (req.ring_kind == ECHO_MIC_RING_CLEAN) ? d->clean_ro_fd : -1;
		if (ring_fd < 0) {
			rep.status = ECHO_MIC_ERR_INVAL;
			break;
		}
		int notify_rd = client_make_notify(c);
		if (notify_rd < 0) {
			rep.status = ECHO_MIC_ERR_IO;
			break;
		}
		c->sub_ring = (int)req.ring_kind;
		int rc = send_reply_with_fds(c, seq, &rep, notify_rd, ring_fd);
#ifndef __linux__
		close(notify_rd);
#endif
		return rc;
	}

	case ECHO_MIC_MSG_SET_CTL: {
		echo_mic_set_ctl_req_t req;
		if (len != sizeof(req)) {
			rep.status = ECHO_MIC_ERR_INVAL;
			break;
		}
		memcpy(&req, body, sizeof(req));
		/* Privacy bits first so capture observes a mute as early as possible. */
		set_ctl_bits(d, req.mask & ECHO_MIC_SET_BOOL_MASK, req.values);
		if (req.mask & ECHO_MIC_SET_GAIN_DB) {
			int g = echo_mic_clamp_gain_db(req.mic_gain_db);
			__atomic_store_n(&d->mic_gain_db, g, __ATOMIC_RELEASE);
			(void)echo_mic_hw_set_gain(d->hw, g);
		}
		if (req.mask & ECHO_MIC_SET_THRESHOLD) {
			pthread_mutex_lock(&d->model_mu);
			d->slots[0].th_epoch++;
			store_slot_threshold(d, 0u, echo_mic_clamp_threshold(req.threshold));
			pthread_mutex_unlock(&d->model_mu);
		}
		break;
	}

	case ECHO_MIC_MSG_FORCE_LOCK:
		__atomic_store_n(&d->force_lock_pending, 1, __ATOMIC_RELEASE);
		break;

	case ECHO_MIC_MSG_LOAD_MODEL: {
		echo_mic_load_model_hdr_t mhdr;
		if (len < sizeof(mhdr)) {
			rep.status = ECHO_MIC_ERR_INVAL;
			break;
		}
		memcpy(&mhdr, body, sizeof(mhdr));
		if (mhdr.wake_slot >= ECHO_MIC_WAKE_SLOTS) {
			rep.status = ECHO_MIC_ERR_INVAL;
			break;
		}
		if (mhdr.model_bytes == 0 || mhdr.model_bytes > ECHO_MIC_MAX_MODEL_SIZE ||
		    len != sizeof(mhdr) + mhdr.model_bytes) {
			rep.status = ECHO_MIC_ERR_TOOBIG;
			break;
		}
		uint8_t *mbuf = malloc(mhdr.model_bytes);
		if (!mbuf) {
			rep.status = ECHO_MIC_ERR_IO;
			break;
		}
		memcpy(mbuf, body + sizeof(mhdr), mhdr.model_bytes);
		float load_th = echo_mic_clamp_threshold(mhdr.threshold);
		rep.model_gen = queue_model_async(d, mhdr.wake_slot, mbuf, mhdr.model_bytes, load_th);
		/* Do not implicitly override enable_wake; callers control wake enable via SET_CTL. */
		break;
	}

	case ECHO_MIC_MSG_UNLOAD_MODEL:
		if (len == 0u) {
			rep.model_gen = queue_model_async(d, 0u, NULL, 0, 0.0f);
		} else if (len == sizeof(echo_mic_unload_model_req_t)) {
			echo_mic_unload_model_req_t ureq;
			memcpy(&ureq, body, sizeof(ureq));
			if (ureq.wake_slot == ECHO_MIC_SLOT_ALL) {
				queue_model_unload_all_async(d);
				rep.model_gen = 0u;
			} else if (ureq.wake_slot < ECHO_MIC_WAKE_SLOTS) {
				rep.model_gen = queue_model_async(d, ureq.wake_slot, NULL, 0, 0.0f);
			} else {
				rep.status = ECHO_MIC_ERR_INVAL;
			}
		} else {
			rep.status = ECHO_MIC_ERR_INVAL;
		}
		break;

	case ECHO_MIC_MSG_SET_SLOT_CTL: {
		echo_mic_set_slot_ctl_req_t sreq;
		if (len != sizeof(sreq)) {
			rep.status = ECHO_MIC_ERR_INVAL;
			break;
		}
		memcpy(&sreq, body, sizeof(sreq));
		if (sreq.wake_slot >= ECHO_MIC_WAKE_SLOTS ||
		    (sreq.mask & ~ECHO_MIC_SLOT_CTL_MASK) != 0u ||
		    ((sreq.mask & ECHO_MIC_SLOT_SET_ENABLE) != 0u && sreq.enable > 1u)) {
			rep.status = ECHO_MIC_ERR_INVAL;
			break;
		}
		if (sreq.mask & ECHO_MIC_SLOT_SET_ENABLE)
			set_slot_enabled(d, sreq.wake_slot, sreq.enable != 0u);
		if (sreq.mask & ECHO_MIC_SLOT_SET_THRESHOLD) {
			pthread_mutex_lock(&d->model_mu);
			d->slots[sreq.wake_slot].th_epoch++;
			store_slot_threshold(d, sreq.wake_slot, echo_mic_clamp_threshold(sreq.threshold));
			pthread_mutex_unlock(&d->model_mu);
		}
		break;
	}

	case ECHO_MIC_MSG_SUB_EVENTS:
		rep.status = ECHO_MIC_ERR_UNSUP;
		break;

	default:
		rep.status = ECHO_MIC_ERR_INVAL;
		break;
	}
	return client_queue_msg(c, ECHO_MIC_MSG_REPLY, seq, &rep, sizeof(rep));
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
		if (c->rx_body_cap > 65536u) {
			free(c->rx_body);
			c->rx_body = NULL;
			c->rx_body_cap = 0;
		}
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
		notify_fd_nb(clients[i].notify_wr_fd, &one, sizeof(one));
#else
		notify_pipe_byte(clients[i].notify_wr_fd, 1);
#endif
	}
}

/* Unauthorized peers are refused at accept() so they never occupy a client slot. */
static void accept_clients(daemon_t *d, client_t clients[MAX_CLIENTS])
{
	for (;;) {
		int cfd = accept(d->listen_fd, NULL, NULL);
		if (cfd < 0)
			return;
		set_nonblock_cloexec(cfd);
		uid_t uid = (uid_t)-1;
		int slot = -1;
		if (d->allow_unpriv_ctl || (get_peer_uid(cfd, &uid) == 0 && uid == 0)) {
			for (int i = 0; i < MAX_CLIENTS && slot < 0; i++) {
				if (clients[i].fd < 0)
					slot = i;
			}
		}
		if (slot < 0) {
			close(cfd);
			continue;
		}
		clients[slot].fd = cfd;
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

	while (!stop_requested(d)) {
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
		if (pr == 0)
			continue;

		/* 1. Block notifications from Thread 0 / Thread 2 */
		if (pfds[idx_notify].revents & POLLIN) {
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

		/* 2. Hardware SW_MUTE_DEVICE evdev updates */
		if (idx_evdev >= 0 && pfds[idx_evdev].revents != 0) {
			if (pfds[idx_evdev].revents & (POLLHUP | POLLNVAL)) {
				/* Detach removed input device so poll() never spins at 100% CPU. */
				evdev_fd = -1;
			} else if (pfds[idx_evdev].revents & (POLLIN | POLLERR)) {
				int muted = 0;
				if (echo_mic_hw_read_mute(d->hw, &muted) == 0)
					set_ctl_bits(d, CTL_HW_MUTED, muted ? CTL_HW_MUTED : 0u);
			}
		}

		/* 3. Accept new clients */
		if (pfds[idx_listen].revents & POLLIN)
			accept_clients(d, clients);

		/* 4. Existing client I/O */
		for (int i = 0; i < MAX_CLIENTS; i++) {
			int pi = client_pfd[i];
			if (pi < 0 || clients[i].fd < 0)
				continue;
			short rev = pfds[pi].revents;
			if ((rev & (POLLHUP | POLLERR | POLLNVAL)) ||
			    ((rev & POLLIN) && client_on_readable(d, &clients[i]) < 0) ||
			    ((rev & POLLOUT) && client_flush_tx(&clients[i]) < 0))
				client_close(&clients[i]);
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
		"  --model <path.lkww>          preload primary wake word model into slot 0\n"
		"  --threshold <0.01..0.99>     initial wake threshold (0 = model default)\n"
		"  --mock-rate <Hz>             host mock mode (96000, 48000, or 16000)\n"
		"  --mock-file <raw_5ch_s32>    raw 5-ch S32_LE file for mock mode\n"
		"  --mock-fast                  accelerated pacing for tests\n"
		"  --allow-unprivileged-ctl     allow non-root ctl clients (testing only)\n",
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
		if (r < 0 && errno == EINTR)
			continue;
		if (r <= 0) {
			free(mbuf);
			close(fd);
			return -1;
		}
		got += (size_t)r;
	}
	close(fd);
	return (queue_model_sync(d, 0u, mbuf, (uint32_t)need) > 0u) ? 0 : -1;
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
	pthread_cond_init(&d->model_cv, NULL);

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
	d->state_shm = (echo_mic_state_words_t *)sp;

	echo_mic_state_t prev_st;
	if (echo_mic_state_snapshot(d->state_shm, &prev_st) && prev_st.daemon_gen > 0)
		d->daemon_gen = prev_st.daemon_gen + 1u;
	else
		d->daemon_gen = 1u;

	/* Initialize default controls before opening hardware. */
	uint32_t ctl = ECHO_MIC_SET_AEC_ADAPT | ECHO_MIC_SET_LEVELING;
	if (start_muted)
		ctl |= ECHO_MIC_SET_SOFT_MUTE;
	__atomic_store_n(&d->mic_gain_db, hw_cfg.init_gain_db, __ATOMIC_RELEASE);
	store_slot_threshold(d, 0u, init_threshold);
	if (init_model_path) {
		if (preload_model_file(d, init_model_path) == 0)
			ctl |= ECHO_MIC_SET_ENABLE_WAKE;
		else
			fprintf(stderr, "echo-micd: failed to preload model %s\n", init_model_path);
	}

	hw_cfg.start_cut = start_muted;
	char err[256];
	d->hw = echo_mic_hw_open(&hw_cfg, err, sizeof(err));
	if (!d->hw) {
		fprintf(stderr, "echo-micd: hw open failed: %s\n", err);
		return 1;
	}
	int init_hw_mute = 0;
	(void)echo_mic_hw_read_mute(d->hw, &init_hw_mute);
	if (init_hw_mute)
		ctl |= CTL_HW_MUTED;
	__atomic_store_n(&d->ctl_bits, ctl, __ATOMIC_RELEASE);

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

	/* Publish the initial RUNNING snapshot before launching worker threads. */
	state_init(d);
	{
		echo_mic_state_words_t init_st;
		memset(&init_st, 0, sizeof(init_st));
		init_st.s.model_gen = d->slots[0].active_gen;
		for (uint32_t s = 0; s < ECHO_MIC_WAKE_SLOTS; s++)
			init_st.s.slot_mask |= ECHO_MIC_SLOT_ENABLED_BIT(s);
		if (d->slots[0].active_gen > 0u)
			init_st.s.slot_mask |= ECHO_MIC_SLOT_LOADED_BIT(0u);
		state_publish(d, &init_st, ctl);
	}

	/* musl's default pthread stack (128 KiB) is too small for FlushLock DSP frames under GCC -O3. */
	pthread_attr_t th_attr;
	pthread_attr_init(&th_attr);
	if (pthread_attr_setstacksize(&th_attr, 1024u * 1024u) != 0) {
		fprintf(stderr, "echo-micd: pthread_attr_setstacksize failed\n");
		pthread_attr_destroy(&th_attr);
		return 1;
	}

	pthread_t th_cap, th_proc, th_prep;
	int rc_prep = pthread_create(&th_prep, &th_attr, prep_thread_main, d);
	int rc_proc = (rc_prep == 0) ? pthread_create(&th_proc, &th_attr, proc_thread_main, d) : -1;
	int rc_cap = (rc_proc == 0) ? pthread_create(&th_cap, &th_attr, capture_thread_main, d) : -1;
	pthread_attr_destroy(&th_attr);
	if (rc_prep != 0 || rc_proc != 0 || rc_cap != 0) {
		int rc_err = (rc_prep != 0) ? rc_prep : ((rc_proc != 0) ? rc_proc : rc_cap);
		fprintf(stderr, "echo-micd: pthread_create: %s\n", strerror(rc_err));
		request_stop(d);
		if (rc_prep == 0) {
			pthread_mutex_lock(&d->model_mu);
			pthread_cond_broadcast(&d->model_cv);
			pthread_mutex_unlock(&d->model_mu);
			pthread_join(th_prep, NULL);
		}
		if (rc_proc == 0)
			pthread_join(th_proc, NULL);
		return 1;
	}

	/* Main thread acts as Thread 1 (Control & Privacy). */
	run_ctl_loop(d);

	request_stop(d);
	pthread_mutex_lock(&d->model_mu);
	pthread_cond_broadcast(&d->model_cv);
	pthread_mutex_unlock(&d->model_mu);
	pthread_join(th_prep, NULL);
	pthread_join(th_cap, NULL);
	pthread_join(th_proc, NULL);

	/* Mark state stopped cleanly before exit. */
	{
		uint32_t seq = echo_mic_seqlock_begin(d->state_shm);
		uint32_t *fl = &d->state_shm->w[ECHO_MIC_STATE_WORD(flags)];
		__atomic_store_n(fl, __atomic_load_n(fl, __ATOMIC_RELAXED) & ~ECHO_MIC_ST_RUNNING, __ATOMIC_RELAXED);
		echo_mic_seqlock_end(d->state_shm, seq);
		munmap(d->state_shm, sizeof(echo_mic_state_t));
	}

	echo_mic_fl_deinit();
	for (uint32_t s = 0; s < ECHO_MIC_WAKE_SLOTS; s++) {
		free(d->slots[s].prep_req_buf);
		echo_mic_fl_free_prepared(d->slots[s].pending_prep);
	}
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
	pthread_cond_destroy(&d->model_cv);
	pthread_mutex_destroy(&d->model_mu);
	free(d);
	return 0;
}
