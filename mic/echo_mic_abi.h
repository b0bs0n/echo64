/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * echo_mic_abi.h — Shared binary ABI v2 for the echo64 unified mic capture stack.
 *
 * All runtime files live under /run/echo-mic/ (overridable via ECHO_MIC_RUN_DIR
 * or --run-dir for testing):
 *   - /run/echo-mic/lock       exclusive flock(LOCK_EX) held by live echo-micd
 *   - /run/echo-mic/state      192-byte read-only (0644) seqlock telemetry & config snapshot
 *   - /run/echo-mic/raw.ring   versioned SPMC block ring (native 96/48 kHz 5-ch S32_LE)
 *   - /run/echo-mic/clean.ring versioned SPMC block ring (16 kHz mono S16_LE + WAKE/DOA)
 *   - /run/echo-mic/ctl.sock   AF_UNIX SOCK_STREAM for ring subscriptions and mutations
 *
 * Little-endian wire convention throughout (AArch64 / x86_64).
 */
#ifndef ECHO_MIC_ABI_H
#define ECHO_MIC_ABI_H

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define ECHO_MIC_RUN_DIR_DEFAULT "/run/echo-mic"
#define ECHO_MIC_LOCK_NAME       "lock"
#define ECHO_MIC_STATE_NAME      "state"
#define ECHO_MIC_RAW_RING_NAME   "raw.ring"
#define ECHO_MIC_CLEAN_RING_NAME "clean.ring"
#define ECHO_MIC_SOCK_NAME       "ctl.sock"

#define ECHO_MIC_ABI_VERSION 2u

#define ECHO_MIC_STATE_MAGIC 0x54534D45u /* "EMST" in LE bytes */
#define ECHO_MIC_RING_MAGIC  0x47524D45u /* "EMRG" in LE bytes */
#define ECHO_MIC_MSG_MAGIC   0x47534D45u /* "EMSG" in LE bytes */

/* Board identifiers */
#define ECHO_MIC_BOARD_UNKNOWN 0u
#define ECHO_MIC_BOARD_CANNOLI 1u
#define ECHO_MIC_BOARD_CHURRO  2u
#define ECHO_MIC_BOARD_CROWN   3u

/* Ring kinds */
#define ECHO_MIC_RING_RAW   1u
#define ECHO_MIC_RING_CLEAN 2u

/* Sample formats */
#define ECHO_MIC_FMT_S16_LE 1u
#define ECHO_MIC_FMT_S32_LE 3u

/* Geometry constants (legacy 3-mic macros kept for compatibility) */
#define ECHO_MIC_RAW_CHANNELS     5u    /* ch0..2 canonical mics + ch3..4 hw AEC ref */
#define ECHO_MIC_RAW_MICS         3u
#define ECHO_MIC_RAW_REFS         2u    /* stereo hw AEC ref channels following mics */
#define ECHO_MIC_RAW_MAX_MICS     4u    /* max mic channels across supported boards */
#define ECHO_MIC_RAW_MAX_CHANNELS (ECHO_MIC_RAW_MAX_MICS + ECHO_MIC_RAW_REFS) /* 6 */
#define ECHO_MIC_CLEAN_CHANNELS   1u
#define ECHO_MIC_CLEAN_RATE       16000u
#define ECHO_MIC_CLEAN_BLOCK      320u  /* 20 ms @ 16 kHz */
#define ECHO_MIC_RAW_MAX_BLOCK    1920u /* raw frames per 20 ms block @ 96 kHz (largest rate) */
#define ECHO_MIC_RAW_SLOTS        32u   /* 640 ms @ 20 ms/slot (power of 2) */
#define ECHO_MIC_CLEAN_SLOTS      128u  /* 2.56 s @ 20 ms/slot (power of 2) */
#define ECHO_MIC_WAKE_SLOTS       4u    /* concurrent .lkww wake-word slots (0 = primary) */
#define ECHO_MIC_SLOT_ALL         0xFFFFFFFFu
#define ECHO_MIC_MAX_MODEL_SIZE   (8u * 1024u * 1024u)

static inline uint32_t echo_mic_board_mics(uint32_t board_id)
{
	return (board_id == ECHO_MIC_BOARD_CROWN) ? 4u : 3u;
}

static inline uint32_t echo_mic_board_raw_channels(uint32_t board_id)
{
	return echo_mic_board_mics(board_id) + ECHO_MIC_RAW_REFS;
}

/* Bit helpers for echo_mic_state_t.slot_mask */
#define ECHO_MIC_SLOT_LOADED_BIT(s)  (1u << (s))
#define ECHO_MIC_SLOT_ENABLED_BIT(s) (1u << (8u + (s)))
#define ECHO_MIC_SLOT_ERR_BIT(s)     (1u << (16u + (s)))

/* State bitmask (echo_mic_state_t.flags) */
#define ECHO_MIC_ST_RUNNING     (1u << 0)
#define ECHO_MIC_ST_HW_MUTED    (1u << 1)
#define ECHO_MIC_ST_SOFT_MUTED  (1u << 2)
#define ECHO_MIC_ST_HUSHED      (1u << 3)
#define ECHO_MIC_ST_LOCKED      (1u << 4)
#define ECHO_MIC_ST_CANCELING   (1u << 5)
#define ECHO_MIC_ST_HAS_DOA     (1u << 6)
#define ECHO_MIC_ST_REF_VALID   (1u << 7)
#define ECHO_MIC_ST_ENABLE_WAKE (1u << 8)
#define ECHO_MIC_ST_AEC_ADAPT   (1u << 9)
#define ECHO_MIC_ST_LEVELING    (1u << 10)

/* Raw slot flags (echo_mic_slot_hdr_t.flags on raw.ring) */
#define ECHO_MIC_RAW_CUT       (1u << 0) /* privacy muted/hushed on this block */
#define ECHO_MIC_RAW_DISCONT   (1u << 1) /* discontinuity/XRUN preceded this block */
#define ECHO_MIC_RAW_REF_VALID (1u << 2) /* hardware AEC ref channels active */

/* Clean slot flags (echo_mic_slot_hdr_t.flags on clean.ring & wake events) */
#define ECHO_MIC_CLN_CUT         (1u << 0)
#define ECHO_MIC_CLN_DISCONT     (1u << 1)
#define ECHO_MIC_CLN_FIRED       (1u << 2) /* wake word triggered on this block */
#define ECHO_MIC_CLN_LOCKED      (1u << 3) /* directional beamformer currently locked */
#define ECHO_MIC_CLN_LOCKED_BEAM (1u << 4) /* wake fired while directional focus was held */
#define ECHO_MIC_CLN_CANCELING   (1u << 5) /* echo canceler actively canceling playback */
#define ECHO_MIC_CLN_HAS_DOA     (1u << 6) /* doa_deg is valid */

/*
 * 192-byte (3 cache lines) read-only state snapshot written exclusively by echo-micd.
 * Every 64-bit field is 8-byte aligned; no hidden padding.
 */
typedef struct {
	/* Cache line 0: identity, controls, hardware geometry, live DSP telemetry */
	uint32_t magic;                                /* offset   0: ECHO_MIC_STATE_MAGIC */
	uint32_t version;                              /* offset   4: ECHO_MIC_ABI_VERSION */
	uint32_t seq;                                  /* offset   8: seqlock (even = stable) */
	uint32_t flags;                                /* offset  12: ECHO_MIC_ST_* */
	uint64_t daemon_gen;                           /* offset  16: monotonic daemon instance id */
	uint64_t heartbeat_ns;                         /* offset  24: CLOCK_MONOTONIC ns */
	int32_t  mic_gain_db;                          /* offset  32: active hardware mic gain (0..59 dB) */
	uint32_t xruns;                                /* offset  36: capture xrun count */
	uint32_t board_id;                             /* offset  40: ECHO_MIC_BOARD_* */
	uint32_t raw_rate;                             /* offset  44: native raw sample rate (96000 or 48000) */
	uint32_t raw_channels;                         /* offset  48: 5 */
	uint32_t clean_rate;                           /* offset  52: 16000 */
	float    doa_deg;                              /* offset  56: live heading [0, 360) */
	float    gain_db;                              /* offset  60: latest applied leveler gain (dB) */
	/* Cache line 1: wake history & per-slot generations */
	uint64_t last_wake_frame;                      /* offset  64: clean.ring frame_end of reporting block */
	float    peak_score;                           /* offset  72: latest live peak wake score across active slots */
	uint32_t wake_seq;                             /* offset  76: monotonic wake count */
	float    last_wake_score;                      /* offset  80: score of last wake */
	float    last_wake_doa;                        /* offset  84: heading of last wake */
	uint32_t last_wake_flags;                      /* offset  88: ECHO_MIC_CLN_* flags of last wake */
	uint32_t last_wake_slot;                       /* offset  92: firing wake slot (0..3) of last wake */
	uint32_t slot_mask;                            /* offset  96: bits 0..3 loaded, 8..11 enabled, 16..19 error */
	uint32_t reserved0[3];                         /* offset 100..111: zeroed */
	uint32_t slot_gen[ECHO_MIC_WAKE_SLOTS];        /* offset 112..127: installed model_gen per slot 0..3 */
	/* Cache line 2: per-slot error generations & thresholds */
	uint32_t slot_err_gen[ECHO_MIC_WAKE_SLOTS];    /* offset 128..143: rejected model_gen per slot 0..3 */
	float    slot_threshold[ECHO_MIC_WAKE_SLOTS];  /* offset 144..159: configured threshold per slot (0 = model default) */
	uint32_t reserved1[8];                         /* offset 160..191: zeroed */
} echo_mic_state_t;

/* Frozen wire layout shared with readers: pin every field offset at compile time. */
#define ECHO_MIC_PIN(T, f, off) _Static_assert(offsetof(T, f) == (off), #T "." #f " offset")

_Static_assert(sizeof(echo_mic_state_t) == 192, "echo_mic_state_t must be 192 bytes");
ECHO_MIC_PIN(echo_mic_state_t, magic, 0);
ECHO_MIC_PIN(echo_mic_state_t, version, 4);
ECHO_MIC_PIN(echo_mic_state_t, seq, 8);
ECHO_MIC_PIN(echo_mic_state_t, flags, 12);
ECHO_MIC_PIN(echo_mic_state_t, daemon_gen, 16);
ECHO_MIC_PIN(echo_mic_state_t, heartbeat_ns, 24);
ECHO_MIC_PIN(echo_mic_state_t, mic_gain_db, 32);
ECHO_MIC_PIN(echo_mic_state_t, xruns, 36);
ECHO_MIC_PIN(echo_mic_state_t, board_id, 40);
ECHO_MIC_PIN(echo_mic_state_t, raw_rate, 44);
ECHO_MIC_PIN(echo_mic_state_t, raw_channels, 48);
ECHO_MIC_PIN(echo_mic_state_t, clean_rate, 52);
ECHO_MIC_PIN(echo_mic_state_t, doa_deg, 56);
ECHO_MIC_PIN(echo_mic_state_t, gain_db, 60);
ECHO_MIC_PIN(echo_mic_state_t, last_wake_frame, 64);
ECHO_MIC_PIN(echo_mic_state_t, peak_score, 72);
ECHO_MIC_PIN(echo_mic_state_t, wake_seq, 76);
ECHO_MIC_PIN(echo_mic_state_t, last_wake_score, 80);
ECHO_MIC_PIN(echo_mic_state_t, last_wake_doa, 84);
ECHO_MIC_PIN(echo_mic_state_t, last_wake_flags, 88);
ECHO_MIC_PIN(echo_mic_state_t, last_wake_slot, 92);
ECHO_MIC_PIN(echo_mic_state_t, slot_mask, 96);
ECHO_MIC_PIN(echo_mic_state_t, reserved0, 100);
ECHO_MIC_PIN(echo_mic_state_t, slot_gen, 112);
ECHO_MIC_PIN(echo_mic_state_t, slot_err_gen, 128);
ECHO_MIC_PIN(echo_mic_state_t, slot_threshold, 144);
ECHO_MIC_PIN(echo_mic_state_t, reserved1, 160);

/* Word view of the state page: the seqlock copies it one relaxed 32-bit atomic at a time. */
typedef union {
	echo_mic_state_t s;
	uint32_t         w[sizeof(echo_mic_state_t) / 4u];
} echo_mic_state_words_t;

_Static_assert(sizeof(echo_mic_state_t) % 4u == 0, "state must be whole 32-bit words");
_Static_assert(sizeof(echo_mic_state_words_t) == sizeof(echo_mic_state_t), "state union size");

#define ECHO_MIC_STATE_WORD(f) (offsetof(echo_mic_state_t, f) / 4u)

/*
 * 128-byte ring buffer header (two 64-byte cache lines).
 * Followed immediately by slot_count slots of size slot_stride bytes.
 */
typedef struct {
	/* Cache line 0: immutable while daemon_gen is active */
	uint32_t magic;        /* offset  0: ECHO_MIC_RING_MAGIC */
	uint32_t version;      /* offset  4: ECHO_MIC_ABI_VERSION */
	uint32_t kind;         /* offset  8: ECHO_MIC_RING_RAW / CLEAN */
	uint32_t format;       /* offset 12: ECHO_MIC_FMT_S16_LE / S32_LE */
	uint32_t rate;         /* offset 16: sample rate in Hz */
	uint32_t channels;     /* offset 20: channel count */
	uint32_t frame_bytes;  /* offset 24: bytes per interleaved frame */
	uint32_t block_frames; /* offset 28: frames per slot (20 ms) */
	uint32_t slot_count;   /* offset 32: power of 2 */
	uint32_t slot_stride;  /* offset 36: 64-byte aligned total slot bytes */
	uint64_t daemon_gen;   /* offset 40: matches echo_mic_state_t.daemon_gen */
	uint32_t reserved0[4]; /* offset 48..63 */
	/* Cache line 1: hot producer cursor */
	uint64_t latest_block; /* offset 64: total committed blocks (0 = empty) */
	uint64_t reserved1[7]; /* offset 72..127 */
} echo_mic_ring_hdr_t;

_Static_assert(sizeof(echo_mic_ring_hdr_t) == 128, "echo_mic_ring_hdr_t must be 128 bytes");
ECHO_MIC_PIN(echo_mic_ring_hdr_t, magic, 0);
ECHO_MIC_PIN(echo_mic_ring_hdr_t, version, 4);
ECHO_MIC_PIN(echo_mic_ring_hdr_t, kind, 8);
ECHO_MIC_PIN(echo_mic_ring_hdr_t, format, 12);
ECHO_MIC_PIN(echo_mic_ring_hdr_t, rate, 16);
ECHO_MIC_PIN(echo_mic_ring_hdr_t, channels, 20);
ECHO_MIC_PIN(echo_mic_ring_hdr_t, frame_bytes, 24);
ECHO_MIC_PIN(echo_mic_ring_hdr_t, block_frames, 28);
ECHO_MIC_PIN(echo_mic_ring_hdr_t, slot_count, 32);
ECHO_MIC_PIN(echo_mic_ring_hdr_t, slot_stride, 36);
ECHO_MIC_PIN(echo_mic_ring_hdr_t, daemon_gen, 40);
ECHO_MIC_PIN(echo_mic_ring_hdr_t, reserved0, 48);
ECHO_MIC_PIN(echo_mic_ring_hdr_t, latest_block, 64);
ECHO_MIC_PIN(echo_mic_ring_hdr_t, reserved1, 72);

/*
 * 64-byte versioned block slot header (followed immediately by block_frames * frame_bytes PCM).
 *
 * Torn-read safety invariant:
 *   Writer:
 *     1. atomic_store_release(&slot->seq_begin, block_id * 2 + 1)
 *     2. write header fields & PCM payload
 *     3. atomic_store_release(&slot->seq_end,   block_id * 2 + 2)
 *     4. atomic_store_release(&hdr->latest_block, block_id + 1)
 *   Reader (for target block_id):
 *     1. s_end = atomic_load_acquire(&slot->seq_end); require s_end == block_id * 2 + 2
 *     2. copy header fields & PCM payload
 *     3. atomic_thread_fence(ACQUIRE)
 *     4. s_beg = atomic_load_acquire(&slot->seq_begin); require s_beg == block_id * 2 + 1
 */
typedef struct {
	uint64_t seq_begin;   /* offset  0: 2*block_id + 1 written BEFORE payload */
	uint64_t seq_end;     /* offset  8: 2*block_id + 2 written AFTER payload */
	uint64_t block_id;    /* offset 16: monotonic block index (0, 1, 2, ...) */
	uint64_t frame_start; /* offset 24: block_id * block_frames */
	uint32_t frames;      /* offset 32: frames in payload (== block_frames) */
	uint32_t flags;       /* offset 36: ECHO_MIC_RAW_* or ECHO_MIC_CLN_* */
	uint32_t wake_seq;    /* offset 40: clean ring wake counter */
	uint32_t model_gen;   /* offset 44: model generation of firing slot (or slot 0) */
	float    score;       /* offset 48: clean ring wake score */
	float    doa_deg;     /* offset 52: clean ring heading [0, 360) */
	float    gain_db;     /* offset 56: clean ring applied leveler gain dB */
	uint32_t wake_slot;   /* offset 60: firing wake slot (0..3) when FIRED */
} echo_mic_slot_hdr_t;

_Static_assert(sizeof(echo_mic_slot_hdr_t) == 64, "echo_mic_slot_hdr_t must be 64 bytes");
ECHO_MIC_PIN(echo_mic_slot_hdr_t, seq_begin, 0);
ECHO_MIC_PIN(echo_mic_slot_hdr_t, seq_end, 8);
ECHO_MIC_PIN(echo_mic_slot_hdr_t, block_id, 16);
ECHO_MIC_PIN(echo_mic_slot_hdr_t, frame_start, 24);
ECHO_MIC_PIN(echo_mic_slot_hdr_t, frames, 32);
ECHO_MIC_PIN(echo_mic_slot_hdr_t, flags, 36);
ECHO_MIC_PIN(echo_mic_slot_hdr_t, wake_seq, 40);
ECHO_MIC_PIN(echo_mic_slot_hdr_t, model_gen, 44);
ECHO_MIC_PIN(echo_mic_slot_hdr_t, score, 48);
ECHO_MIC_PIN(echo_mic_slot_hdr_t, doa_deg, 52);
ECHO_MIC_PIN(echo_mic_slot_hdr_t, gain_db, 56);
ECHO_MIC_PIN(echo_mic_slot_hdr_t, wake_slot, 60);

/*
 * Control socket framing (AF_UNIX SOCK_STREAM, request/reply). Peers must be root unless
 * the daemon runs with --allow-unprivileged-ctl. Wake, heading, and state changes are read
 * from clean.ring slots and the state page, not pushed over the socket.
 */
enum {
	ECHO_MIC_MSG_REPLY        = 1,
	ECHO_MIC_MSG_SUB_RING     = 2, /* payload: echo_mic_sub_ring_req_t; reply sends 2 fds */
	ECHO_MIC_MSG_SET_CTL      = 3, /* payload: echo_mic_set_ctl_req_t */
	ECHO_MIC_MSG_FORCE_LOCK   = 4, /* payload: empty */
	ECHO_MIC_MSG_LOAD_MODEL   = 5, /* payload: echo_mic_load_model_hdr_t + raw .lkww */
	ECHO_MIC_MSG_UNLOAD_MODEL = 6, /* payload: echo_mic_unload_model_req_t */
	ECHO_MIC_MSG_SET_SLOT_CTL = 7, /* payload: echo_mic_set_slot_ctl_req_t */
};

/* Reply status codes */
enum {
	ECHO_MIC_OK         = 0,
	ECHO_MIC_ERR_INVAL  = 1,
	ECHO_MIC_ERR_UNSUP  = 2,
	ECHO_MIC_ERR_TOOBIG = 3,
	ECHO_MIC_ERR_IO     = 4,
};

/* Mask bits for ECHO_MIC_MSG_SET_CTL */
#define ECHO_MIC_SET_SOFT_MUTE   (1u << 0)
#define ECHO_MIC_SET_HUSH        (1u << 1)
#define ECHO_MIC_SET_ENABLE_WAKE (1u << 2)
#define ECHO_MIC_SET_AEC_ADAPT   (1u << 3)
#define ECHO_MIC_SET_LEVELING    (1u << 4)
#define ECHO_MIC_SET_GAIN_DB     (1u << 5)
#define ECHO_MIC_SET_BOOL_MASK   (ECHO_MIC_SET_SOFT_MUTE | ECHO_MIC_SET_HUSH | ECHO_MIC_SET_ENABLE_WAKE | \
				  ECHO_MIC_SET_AEC_ADAPT | ECHO_MIC_SET_LEVELING)

typedef struct {
	uint32_t magic;       /* ECHO_MIC_MSG_MAGIC */
	uint16_t type;        /* ECHO_MIC_MSG_* */
	uint16_t flags;       /* message-specific flags */
	uint32_t payload_len; /* bytes following this header */
	uint32_t seq;         /* request sequence echoed in reply */
} echo_mic_msg_hdr_t;

_Static_assert(sizeof(echo_mic_msg_hdr_t) == 16, "echo_mic_msg_hdr_t must be 16 bytes");

typedef struct {
	uint32_t status;      /* ECHO_MIC_OK / ERR_* */
	uint32_t model_gen;   /* assigned model_gen for LOAD_MODEL (0 otherwise) */
	uint64_t daemon_gen;  /* current daemon_gen */
} echo_mic_reply_t;

_Static_assert(sizeof(echo_mic_reply_t) == 16, "echo_mic_reply_t must be 16 bytes");

typedef struct {
	uint32_t ring_kind;   /* ECHO_MIC_RING_RAW or ECHO_MIC_RING_CLEAN */
	uint32_t reserved;
} echo_mic_sub_ring_req_t;

_Static_assert(sizeof(echo_mic_sub_ring_req_t) == 8, "echo_mic_sub_ring_req_t must be 8 bytes");

typedef struct {
	uint32_t mask;        /* ECHO_MIC_SET_* bits selecting fields to apply */
	uint32_t values;      /* boolean values for ECHO_MIC_SET_BOOL_MASK */
	int32_t  mic_gain_db; /* 0..59 dB when ECHO_MIC_SET_GAIN_DB set */
	uint32_t reserved;
} echo_mic_set_ctl_req_t;

_Static_assert(sizeof(echo_mic_set_ctl_req_t) == 16, "echo_mic_set_ctl_req_t must be 16 bytes");

typedef struct {
	uint32_t wake_slot;   /* offset  0: 0..ECHO_MIC_WAKE_SLOTS-1 (0 = primary wake word) */
	float    threshold;   /* offset  4: 0 = model default, else [0.01, 0.99] */
	uint32_t model_bytes; /* offset  8: raw .lkww payload bytes following this header */
	uint32_t reserved;    /* offset 12: must be 0 */
} echo_mic_load_model_hdr_t;

_Static_assert(sizeof(echo_mic_load_model_hdr_t) == 16, "echo_mic_load_model_hdr_t must be 16 bytes");
ECHO_MIC_PIN(echo_mic_load_model_hdr_t, wake_slot, 0);
ECHO_MIC_PIN(echo_mic_load_model_hdr_t, threshold, 4);
ECHO_MIC_PIN(echo_mic_load_model_hdr_t, model_bytes, 8);
ECHO_MIC_PIN(echo_mic_load_model_hdr_t, reserved, 12);

typedef struct {
	uint32_t wake_slot;   /* 0..ECHO_MIC_WAKE_SLOTS-1, or ECHO_MIC_SLOT_ALL */
} echo_mic_unload_model_req_t;

_Static_assert(sizeof(echo_mic_unload_model_req_t) == 4, "echo_mic_unload_model_req_t must be 4 bytes");

/* Mask bits for ECHO_MIC_MSG_SET_SLOT_CTL */
#define ECHO_MIC_SLOT_SET_ENABLE    (1u << 0)
#define ECHO_MIC_SLOT_SET_THRESHOLD (1u << 1)
#define ECHO_MIC_SLOT_CTL_MASK      (ECHO_MIC_SLOT_SET_ENABLE | ECHO_MIC_SLOT_SET_THRESHOLD)

typedef struct {
	uint32_t wake_slot;   /* 0..ECHO_MIC_WAKE_SLOTS-1 */
	uint32_t mask;        /* non-zero ECHO_MIC_SLOT_SET_* bitmask */
	uint32_t enable;      /* 0 or 1 when ECHO_MIC_SLOT_SET_ENABLE set */
	float    threshold;   /* 0 = model default, else [0.01, 0.99] when SET_THRESHOLD set */
} echo_mic_set_slot_ctl_req_t;

_Static_assert(sizeof(echo_mic_set_slot_ctl_req_t) == 16, "echo_mic_set_slot_ctl_req_t must be 16 bytes");

#define ECHO_MIC_GAIN_DB_MIN   0
#define ECHO_MIC_GAIN_DB_MAX   59
#define ECHO_MIC_THRESHOLD_MIN 0.01f
#define ECHO_MIC_THRESHOLD_MAX 0.99f

/* Single gain clamp shared by CLI, SET_CTL, hardware mixer, and FlushLock normalization. */
static inline int32_t echo_mic_clamp_gain_db(int32_t g)
{
	if (g < ECHO_MIC_GAIN_DB_MIN)
		return ECHO_MIC_GAIN_DB_MIN;
	if (g > ECHO_MIC_GAIN_DB_MAX)
		return ECHO_MIC_GAIN_DB_MAX;
	return g;
}

/* Wake threshold clamp; non-finite or <= 0 maps to 0 (use model default). */
static inline float echo_mic_clamp_threshold(float t)
{
	if (!isfinite(t) || t <= 0.0f)
		return 0.0f;
	if (t < ECHO_MIC_THRESHOLD_MIN)
		return ECHO_MIC_THRESHOLD_MIN;
	if (t > ECHO_MIC_THRESHOLD_MAX)
		return ECHO_MIC_THRESHOLD_MAX;
	return t;
}

static inline uint32_t echo_mic_align64(uint32_t n)
{
	return (n + 63u) & ~63u;
}

static inline size_t echo_mic_ring_bytes(uint32_t block_frames, uint32_t frame_bytes, uint32_t slot_count)
{
	uint32_t stride = echo_mic_align64((uint32_t)sizeof(echo_mic_slot_hdr_t) + block_frames * frame_bytes);
	return sizeof(echo_mic_ring_hdr_t) + (size_t)stride * (size_t)slot_count;
}

/*
 * Seqlock writer bracket (single writer). seq is odd while words are being stored;
 * a stale odd value from a crashed writer is skipped.
 */
static inline uint32_t echo_mic_seqlock_begin(echo_mic_state_words_t *shm)
{
	uint32_t *seq = &shm->w[ECHO_MIC_STATE_WORD(seq)];
	uint32_t s = __atomic_load_n(seq, __ATOMIC_RELAXED);
	if (s & 1u)
		s++;
	__atomic_store_n(seq, s + 1u, __ATOMIC_RELAXED);
	__atomic_thread_fence(__ATOMIC_RELEASE);
	return s;
}

static inline void echo_mic_seqlock_end(echo_mic_state_words_t *shm, uint32_t s)
{
	__atomic_store_n(&shm->w[ECHO_MIC_STATE_WORD(seq)], s + 2u, __ATOMIC_RELEASE);
}

/* Lock-free bounded seqlock snapshot of /run/echo-mic/state. Returns 1 on valid snapshot, 0 otherwise. */
static inline int echo_mic_state_snapshot(const echo_mic_state_words_t *shm, echo_mic_state_t *out)
{
	if (!shm || !out)
		return 0;
	const uint32_t *seq = &shm->w[ECHO_MIC_STATE_WORD(seq)];
	for (int tries = 0; tries < 8; tries++) {
		uint32_t s1 = __atomic_load_n(seq, __ATOMIC_ACQUIRE);
		if (s1 & 1u)
			continue;
		echo_mic_state_words_t tmp;
		for (size_t i = 0; i < sizeof(tmp.w) / sizeof(tmp.w[0]); i++)
			tmp.w[i] = __atomic_load_n(&shm->w[i], __ATOMIC_RELAXED);
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		if (__atomic_load_n(seq, __ATOMIC_RELAXED) != s1)
			continue;
		if (tmp.s.magic != ECHO_MIC_STATE_MAGIC || tmp.s.version != ECHO_MIC_ABI_VERSION)
			return 0;
		*out = tmp.s;
		return 1;
	}
	return 0;
}

#endif /* ECHO_MIC_ABI_H */
