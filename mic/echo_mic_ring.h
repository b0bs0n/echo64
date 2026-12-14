/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * echo_mic_ring.h — Lock-free versioned SPMC block ring helpers.
 *
 * Each ring file is created as a fresh inode per daemon generation (unlinking
 * any previous pathname first so existing mappings remain valid and are never
 * shrunk or truncated, avoiding SIGBUS).
 */
#ifndef ECHO_MIC_RING_H
#define ECHO_MIC_RING_H

#include "echo_mic_abi.h"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct {
	int                  fd;
	void                *base;
	size_t               map_bytes;
	echo_mic_ring_hdr_t *hdr;
	uint32_t             slot_mask;
	uint32_t             slot_stride;
	uint32_t             payload_bytes;
	uint64_t             next_block_id;
} echo_mic_ring_writer_t;

typedef struct {
	int                        fd;
	const void                *base;
	size_t                     map_bytes;
	const echo_mic_ring_hdr_t *hdr;
	uint32_t                   slot_count;
	uint32_t                   slot_mask;
	uint32_t                   slot_stride;
	uint32_t                   block_frames;
	uint32_t                   frame_bytes;
	uint32_t                   payload_bytes;
	uint64_t                   daemon_gen;
} echo_mic_ring_reader_t;

static inline int echo_mic_is_pow2(uint32_t x)
{
	return x != 0 && (x & (x - 1u)) == 0;
}

static inline int echo_mic_ring_validate_hdr(const echo_mic_ring_hdr_t *h, size_t file_bytes,
					     uint32_t want_kind)
{
	if (!h || file_bytes < sizeof(*h))
		return -1;
	if (__atomic_load_n(&h->magic, __ATOMIC_ACQUIRE) != ECHO_MIC_RING_MAGIC)
		return -1;
	if (h->version != ECHO_MIC_ABI_VERSION)
		return -1;
	if (want_kind != 0 && h->kind != want_kind)
		return -1;
	if (!echo_mic_is_pow2(h->slot_count) || h->slot_count < 4u || h->slot_count > 4096u)
		return -1;
	if (h->block_frames == 0 || h->block_frames > 16384u)
		return -1;
	if (h->channels == 0 || h->channels > 16u)
		return -1;
	if (h->frame_bytes == 0 || h->frame_bytes > 64u)
		return -1;
	uint64_t payload = (uint64_t)h->block_frames * (uint64_t)h->frame_bytes;
	uint64_t min_stride = (uint64_t)sizeof(echo_mic_slot_hdr_t) + payload;
	if (h->slot_stride < min_stride || (h->slot_stride & 63u) != 0)
		return -1;
	uint64_t need = (uint64_t)sizeof(*h) + (uint64_t)h->slot_stride * (uint64_t)h->slot_count;
	if (need > (uint64_t)file_bytes)
		return -1;
	return 0;
}

static inline int echo_mic_ring_writer_create(echo_mic_ring_writer_t *w, const char *path,
					      mode_t mode, uint32_t kind, uint32_t format,
					      uint32_t rate, uint32_t channels,
					      uint32_t frame_bytes, uint32_t block_frames,
					      uint32_t slot_count, uint64_t daemon_gen)
{
	memset(w, 0, sizeof(*w));
	w->fd = -1;
	if (!echo_mic_is_pow2(slot_count) || slot_count < 4u)
		return -EINVAL;

	uint32_t payload_bytes = block_frames * frame_bytes;
	uint32_t slot_stride = echo_mic_align64((uint32_t)sizeof(echo_mic_slot_hdr_t) + payload_bytes);
	size_t total = echo_mic_ring_bytes(block_frames, frame_bytes, slot_count);

	/* Replace with a fresh inode so any lingering readers on an old inode never hit SIGBUS. */
	(void)unlink(path);
	int fd = open(path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, mode);
	if (fd < 0)
		return -errno;
	if (ftruncate(fd, (off_t)total) < 0) {
		int e = errno;
		close(fd);
		(void)unlink(path);
		return -e;
	}
	void *base = mmap(NULL, total, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (base == MAP_FAILED) {
		int e = errno;
		close(fd);
		(void)unlink(path);
		return -e;
	}
	memset(base, 0, total);

	echo_mic_ring_hdr_t *h = (echo_mic_ring_hdr_t *)base;
	h->version      = ECHO_MIC_ABI_VERSION;
	h->kind         = kind;
	h->format       = format;
	h->rate         = rate;
	h->channels     = channels;
	h->frame_bytes  = frame_bytes;
	h->block_frames = block_frames;
	h->slot_count   = slot_count;
	h->slot_stride  = slot_stride;
	h->daemon_gen   = daemon_gen;
	__atomic_store_n(&h->latest_block, 0, __ATOMIC_RELAXED);
	/* Publish magic last with release semantics so concurrent opens see valid geometry. */
	__atomic_store_n(&h->magic, ECHO_MIC_RING_MAGIC, __ATOMIC_RELEASE);

	w->fd            = fd;
	w->base          = base;
	w->map_bytes     = total;
	w->hdr           = h;
	w->slot_mask     = slot_count - 1u;
	w->slot_stride   = slot_stride;
	w->payload_bytes = payload_bytes;
	w->next_block_id = 0;
	return 0;
}

static inline void echo_mic_ring_writer_close(echo_mic_ring_writer_t *w)
{
	if (!w)
		return;
	if (w->base && w->base != MAP_FAILED)
		munmap(w->base, w->map_bytes);
	if (w->fd >= 0)
		close(w->fd);
	memset(w, 0, sizeof(*w));
	w->fd = -1;
}

static inline uint8_t *echo_mic_ring_slot_ptr_mut(echo_mic_ring_writer_t *w, uint64_t block_id)
{
	size_t idx = (size_t)(block_id & (uint64_t)w->slot_mask);
	return (uint8_t *)w->base + sizeof(echo_mic_ring_hdr_t) + idx * (size_t)w->slot_stride;
}

static inline const uint8_t *echo_mic_ring_slot_ptr_ro(const echo_mic_ring_reader_t *r, uint64_t block_id)
{
	size_t idx = (size_t)(block_id & (uint64_t)r->slot_mask);
	return (const uint8_t *)r->base + sizeof(echo_mic_ring_hdr_t) + idx * (size_t)r->slot_stride;
}

/*
 * Commit one versioned block into the ring (single writer, lock-free).
 * Returns the assigned block_id.
 */
static inline uint64_t echo_mic_ring_write(echo_mic_ring_writer_t *w, const void *pcm,
					   uint32_t flags, uint32_t wake_seq, uint32_t model_gen,
					   float score, float doa_deg, float gain_db,
					   uint32_t wake_slot)
{
	uint64_t id = w->next_block_id;
	uint8_t *slot_mem = echo_mic_ring_slot_ptr_mut(w, id);
	echo_mic_slot_hdr_t *sh = (echo_mic_slot_hdr_t *)slot_mem;
	uint8_t *dst = slot_mem + sizeof(echo_mic_slot_hdr_t);

	/* Step 1: mark slot in-progress BEFORE touching any payload byte. */
	__atomic_store_n(&sh->seq_begin, id * 2u + 1u, __ATOMIC_RELEASE);
	__atomic_thread_fence(__ATOMIC_RELEASE);

	/* Step 2: write payload and metadata. */
	if (pcm)
		memcpy(dst, pcm, w->payload_bytes);
	else
		memset(dst, 0, w->payload_bytes);

	sh->block_id    = id;
	sh->frame_start = id * (uint64_t)w->hdr->block_frames;
	sh->frames      = w->hdr->block_frames;
	sh->flags       = flags;
	sh->wake_seq    = wake_seq;
	sh->model_gen   = model_gen;
	sh->score       = score;
	sh->doa_deg     = doa_deg;
	sh->gain_db     = gain_db;
	sh->wake_slot   = wake_slot;

	/* Step 3: publish slot completion, then advance latest_block. */
	__atomic_store_n(&sh->seq_end, id * 2u + 2u, __ATOMIC_RELEASE);
	w->next_block_id = id + 1u;
	__atomic_store_n(&w->hdr->latest_block, w->next_block_id, __ATOMIC_RELEASE);
	return id;
}

/*
 * Scrub all retained PCM history in-place (called on privacy mute transition so
 * pre-mute speech is no longer readable from older ring slots).
 */
static inline void echo_mic_ring_scrub(echo_mic_ring_writer_t *w, uint32_t cut_flag)
{
	if (!w || !w->hdr)
		return;
	uint32_t n = w->hdr->slot_count;
	for (uint32_t i = 0; i < n; i++) {
		uint8_t *slot_mem = (uint8_t *)w->base + sizeof(echo_mic_ring_hdr_t) +
				    (size_t)i * (size_t)w->slot_stride;
		echo_mic_slot_hdr_t *sh = (echo_mic_slot_hdr_t *)slot_mem;
		uint64_t old_beg = __atomic_load_n(&sh->seq_begin, __ATOMIC_RELAXED);
		if (old_beg == 0)
			continue;
		/* Invalidate slot with a sentinel BEFORE zeroing so no concurrent reader passes seq_begin. */
		__atomic_store_n(&sh->seq_begin, UINT64_MAX, __ATOMIC_RELEASE);
		__atomic_thread_fence(__ATOMIC_RELEASE);
		memset(slot_mem + sizeof(echo_mic_slot_hdr_t), 0, w->payload_bytes);
		sh->flags |= cut_flag;
		sh->flags &= ~(ECHO_MIC_CLN_FIRED);
		__atomic_store_n(&sh->seq_end, 0, __ATOMIC_RELEASE);
	}
}

/* Map an already-open read-only ring FD (e.g. received via SCM_RIGHTS or open(O_RDONLY)). */
static inline int echo_mic_ring_reader_map_fd(echo_mic_ring_reader_t *r, int fd, uint32_t want_kind)
{
	memset(r, 0, sizeof(*r));
	r->fd = -1;
	struct stat st;
	if (fstat(fd, &st) < 0 || st.st_size < (off_t)sizeof(echo_mic_ring_hdr_t))
		return -EINVAL;
	size_t sz = (size_t)st.st_size;
	void *base = mmap(NULL, sz, PROT_READ, MAP_SHARED, fd, 0);
	if (base == MAP_FAILED)
		return -errno;
	const echo_mic_ring_hdr_t *h = (const echo_mic_ring_hdr_t *)base;
	if (echo_mic_ring_validate_hdr(h, sz, want_kind) < 0) {
		munmap(base, sz);
		return -EINVAL;
	}
	r->fd            = fd;
	r->base          = base;
	r->map_bytes     = sz;
	r->hdr           = h;
	r->slot_count    = h->slot_count;
	r->slot_mask     = h->slot_count - 1u;
	r->slot_stride   = h->slot_stride;
	r->block_frames  = h->block_frames;
	r->frame_bytes   = h->frame_bytes;
	r->payload_bytes = h->block_frames * h->frame_bytes;
	r->daemon_gen    = h->daemon_gen;
	return 0;
}

static inline int echo_mic_ring_reader_open(echo_mic_ring_reader_t *r, const char *path,
					    uint32_t want_kind)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	int rc = echo_mic_ring_reader_map_fd(r, fd, want_kind);
	if (rc < 0)
		close(fd);
	return rc;
}

static inline void echo_mic_ring_reader_close(echo_mic_ring_reader_t *r)
{
	if (!r)
		return;
	if (r->base && r->base != MAP_FAILED)
		munmap((void *)r->base, r->map_bytes);
	if (r->fd >= 0)
		close(r->fd);
	memset(r, 0, sizeof(*r));
	r->fd = -1;
}

static inline uint64_t echo_mic_ring_latest(const echo_mic_ring_reader_t *r)
{
	return __atomic_load_n(&r->hdr->latest_block, __ATOMIC_ACQUIRE);
}

/*
 * Lock-free torn-read-verified read of a specific block_id (or a slice of it).
 * Returns:
 *   1  = valid block copied
 *   0  = block_id not yet published
 *  -1  = block overwritten/scrubbed (overrun — caller must resync or signal XRUN)
 */
static inline int echo_mic_ring_read_slice(const echo_mic_ring_reader_t *r, uint64_t block_id,
					   uint32_t frame_off, uint32_t nframes,
					   void *dst_pcm, echo_mic_slot_hdr_t *out_hdr)
{
	uint64_t latest = echo_mic_ring_latest(r);
	if (block_id >= latest)
		return 0;
	if (latest - block_id > (uint64_t)r->slot_count)
		return -1;
	if (frame_off > r->block_frames || nframes > r->block_frames - frame_off)
		return -1;

	const uint8_t *slot_mem = echo_mic_ring_slot_ptr_ro(r, block_id);
	const echo_mic_slot_hdr_t *sh = (const echo_mic_slot_hdr_t *)slot_mem;

	uint64_t want_end = block_id * 2u + 2u;
	uint64_t want_beg = block_id * 2u + 1u;

	/* Step 1: verify target block was committed and not scrubbed. */
	if (__atomic_load_n(&sh->seq_end, __ATOMIC_ACQUIRE) != want_end)
		return -1;

	/* Step 2: copy metadata and requested PCM slice. */
	echo_mic_slot_hdr_t hdr_copy;
	memcpy(&hdr_copy, sh, sizeof(hdr_copy));
	if (dst_pcm && nframes > 0) {
		const uint8_t *src = slot_mem + sizeof(echo_mic_slot_hdr_t) +
				     (size_t)frame_off * (size_t)r->frame_bytes;
		memcpy(dst_pcm, src, (size_t)nframes * (size_t)r->frame_bytes);
	}

	/* Step 3: acquire fence + verify writer did not begin overwriting this slot. */
	__atomic_thread_fence(__ATOMIC_ACQUIRE);
	if (__atomic_load_n(&sh->seq_begin, __ATOMIC_ACQUIRE) != want_beg)
		return -1;

	if (out_hdr)
		*out_hdr = hdr_copy;
	return 1;
}

static inline int echo_mic_ring_read_block(const echo_mic_ring_reader_t *r, uint64_t block_id,
					   void *dst_pcm, echo_mic_slot_hdr_t *out_hdr)
{
	return echo_mic_ring_read_slice(r, block_id, 0, r->block_frames, dst_pcm, out_hdr);
}

#endif /* ECHO_MIC_RING_H */
