/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_echo_mic_ring.c — ABI, torn-read interleaving, scrub, and concurrent stress tests.
 */
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif
#define _POSIX_C_SOURCE 200809L

#include "echo_mic_abi.h"
#include "echo_mic_ring.h"

#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* ABI field offsets are pinned with _Static_assert in echo_mic_abi.h. */

/* Seqlock round trip through the word view: every field survives, odd seq is rejected. */
static void test_state_seqlock(void)
{
	echo_mic_state_words_t shm, src;
	memset(&shm, 0, sizeof(shm));
	memset(&src, 0, sizeof(src));
	src.s.magic = ECHO_MIC_STATE_MAGIC;
	src.s.version = ECHO_MIC_ABI_VERSION;
	src.s.daemon_gen = 0x1122334455667788ull;
	src.s.last_wake_frame = 0x0102030405060708ull;
	src.s.doa_deg = 123.5f;
	src.s.slot_mask = 0x0F03u;
	src.s.last_wake_slot = 2u;
	src.s.slot_gen[0] = 11u;
	src.s.slot_gen[1] = 22u;
	src.s.slot_gen[2] = 33u;
	src.s.slot_gen[3] = 44u;
	src.s.slot_err_gen[0] = 5u;
	src.s.slot_err_gen[3] = 9u;
	src.s.slot_threshold[0] = 0.40f;
	src.s.slot_threshold[2] = 0.35f;
	src.s.reserved1[7] = 7u;

	uint32_t seq = echo_mic_seqlock_begin(&shm);
	assert((shm.s.seq & 1u) == 1u);
	echo_mic_state_t out;
	assert(echo_mic_state_snapshot(&shm, &out) == 0);
	for (size_t i = 0; i < sizeof(src.w) / sizeof(src.w[0]); i++) {
		if (i != ECHO_MIC_STATE_WORD(seq))
			shm.w[i] = src.w[i];
	}
	echo_mic_seqlock_end(&shm, seq);

	assert(echo_mic_state_snapshot(&shm, &out) == 1);
	assert(out.seq == 2u);
	assert(out.daemon_gen == src.s.daemon_gen && out.last_wake_frame == src.s.last_wake_frame);
	assert(out.doa_deg == 123.5f && out.slot_mask == 0x0F03u && out.last_wake_slot == 2u &&
	       out.slot_gen[0] == 11u && out.slot_gen[1] == 22u && out.slot_gen[2] == 33u &&
	       out.slot_gen[3] == 44u && out.slot_err_gen[0] == 5u && out.slot_err_gen[3] == 9u &&
	       out.slot_threshold[0] == 0.40f && out.slot_threshold[2] == 0.35f &&
	       out.reserved1[7] == 7u);

	/* A stale odd seq (crashed writer) is skipped by the next writer. */
	shm.s.seq = 5u;
	seq = echo_mic_seqlock_begin(&shm);
	assert(seq == 6u && shm.s.seq == 7u);
	echo_mic_seqlock_end(&shm, seq);
	assert(echo_mic_state_snapshot(&shm, &out) == 1 && out.seq == 8u);
}

static void test_ring_wrap_and_torn_read(void)
{
	char tmpl[] = "/tmp/echo_mic_ring_test_XXXXXX";
	int tmpfd = mkstemp(tmpl);
	assert(tmpfd >= 0);
	close(tmpfd);

	echo_mic_ring_writer_t w;
	assert(echo_mic_ring_writer_create(&w, tmpl, 0600, ECHO_MIC_RING_CLEAN,
					   ECHO_MIC_FMT_S16_LE, 16000, 1, 2, 320, 8, 42) == 0);

	echo_mic_ring_reader_t r;
	assert(echo_mic_ring_reader_open(&r, tmpl, ECHO_MIC_RING_CLEAN) == 0);
	assert(r.daemon_gen == 42);
	assert(echo_mic_ring_latest(&r) == 0);

	int16_t pcm[320];
	int16_t out[320];
	echo_mic_slot_hdr_t sh;

	/* Not yet written -> returns 0 */
	assert(echo_mic_ring_read_block(&r, 0, out, &sh) == 0);

	/* Write 20 blocks across an 8-slot ring */
	for (uint64_t b = 0; b < 20; b++) {
		for (int i = 0; i < 320; i++)
			pcm[i] = (int16_t)((b * 320 + (uint64_t)i) & 0x7fff);
		uint64_t id = echo_mic_ring_write(&w, pcm, ECHO_MIC_CLN_HAS_DOA, (uint32_t)b, 3,
						  0.75f, (float)(b * 10), 6.5f, (uint32_t)(b & 3u));
		assert(id == b);
	}

	/* Block 0..11 must be reported overwritten (-1); block 12..19 readable (1). */
	assert(echo_mic_ring_read_block(&r, 11, out, &sh) == -1);
	for (uint64_t b = 12; b < 20; b++) {
		assert(echo_mic_ring_read_block(&r, b, out, &sh) == 1);
		assert(sh.block_id == b);
		assert(sh.frame_start == b * 320);
		assert(sh.wake_seq == (uint32_t)b);
		assert(sh.model_gen == 3);
		assert(sh.wake_slot == (uint32_t)(b & 3u));
		for (int i = 0; i < 320; i++)
			assert(out[i] == (int16_t)((b * 320 + (uint64_t)i) & 0x7fff));
	}

	/* Partial slice read check + uint32 addition overflow guard */
	int16_t slice[100];
	assert(echo_mic_ring_read_slice(&r, 19, 50, 100, slice, &sh) == 1);
	for (int i = 0; i < 100; i++)
		assert(slice[i] == (int16_t)((19 * 320 + 50 + i) & 0x7fff));
	assert(echo_mic_ring_read_slice(&r, 19, UINT32_MAX - 10u, 20u, slice, &sh) == -1);
	assert(echo_mic_ring_read_slice(&r, 19, 321u, 0u, slice, &sh) == -1);

	/*
	 * Explicit mid-overwrite torn-read test:
	 * Block 12 sits in slot (12 & 7) = 4, which block 20 will reuse next.
	 * Simulate writer pausing right after bumping seq_begin for block 20
	 * (before seq_end or latest_block updates!). Reader reading block 12 MUST
	 * reject the slot with -1 because seq_begin no longer equals 12*2+1.
	 */
	uint8_t *slot4 = echo_mic_ring_slot_ptr_mut(&w, 20);
	echo_mic_slot_hdr_t *sh4 = (echo_mic_slot_hdr_t *)slot4;
	__atomic_store_n(&sh4->seq_begin, 20u * 2u + 1u, __ATOMIC_RELEASE);
	assert(echo_mic_ring_read_block(&r, 12, out, &sh) == -1);

	/* Finish writing block 20 cleanly */
	(void)echo_mic_ring_write(&w, pcm, 0, 0, 0, 0, 0, 0, 0u);
	assert(echo_mic_ring_read_block(&r, 20, out, &sh) == 1);

	/* Privacy scrub must zero payload and reject reads of previously committed blocks. */
	echo_mic_ring_scrub(&w, ECHO_MIC_CLN_CUT);
	assert(echo_mic_ring_read_block(&r, 20, out, &sh) == -1);
	const uint8_t *ro_slot = echo_mic_ring_slot_ptr_ro(&r, 20);
	const int16_t *ro_pcm = (const int16_t *)(ro_slot + sizeof(echo_mic_slot_hdr_t));
	for (int i = 0; i < 320; i++)
		assert(ro_pcm[i] == 0);

	echo_mic_ring_reader_close(&r);
	echo_mic_ring_writer_close(&w);
	unlink(tmpl);
}

typedef struct {
	const char  *path;
	int         *ready;
	int         *done;
	uint64_t     valid_reads;
	uint64_t     overruns;
} stress_reader_t;

static void *stress_reader_fn(void *arg)
{
	stress_reader_t *sr = (stress_reader_t *)arg;
	echo_mic_ring_reader_t r;
	assert(echo_mic_ring_reader_open(&r, sr->path, ECHO_MIC_RING_CLEAN) == 0);
	__atomic_fetch_add(sr->ready, 1, __ATOMIC_RELEASE);
	int16_t buf[320];
	echo_mic_slot_hdr_t sh;
	uint64_t cur = 0;

	while (!__atomic_load_n(sr->done, __ATOMIC_ACQUIRE)) {
		uint64_t latest = echo_mic_ring_latest(&r);
		if (cur >= latest)
			continue;
		int rc = echo_mic_ring_read_block(&r, cur, buf, &sh);
		if (rc == 1) {
			/* Every sample in block `id` must match exact expected pattern (zero tearing!). */
			assert(sh.block_id == cur);
			int16_t expect = (int16_t)((cur * 37u) & 0x7fff);
			for (int i = 0; i < 320; i++)
				assert(buf[i] == expect);
			sr->valid_reads++;
			cur++;
		} else if (rc < 0) {
			sr->overruns++;
			cur = echo_mic_ring_latest(&r);
		}
	}
	echo_mic_ring_reader_close(&r);
	return NULL;
}

static void test_concurrent_stress(void)
{
	char tmpl[] = "/tmp/echo_mic_stress_XXXXXX";
	int tmpfd = mkstemp(tmpl);
	assert(tmpfd >= 0);
	close(tmpfd);

	echo_mic_ring_writer_t w;
	assert(echo_mic_ring_writer_create(&w, tmpl, 0600, ECHO_MIC_RING_CLEAN,
					   ECHO_MIC_FMT_S16_LE, 16000, 1, 2, 320, 16, 7) == 0);

	int ready = 0;
	int done = 0;
	pthread_t th[4];
	stress_reader_t sr[4];
	for (int i = 0; i < 4; i++) {
		memset(&sr[i], 0, sizeof(sr[i]));
		sr[i].path = tmpl;
		sr[i].ready = &ready;
		sr[i].done = &done;
		assert(pthread_create(&th[i], NULL, stress_reader_fn, &sr[i]) == 0);
	}
	while (__atomic_load_n(&ready, __ATOMIC_ACQUIRE) < 4)
		sched_yield();

	int16_t buf[320];
	for (uint64_t b = 0; b < 4000; b++) {
		int16_t val = (int16_t)((b * 37u) & 0x7fff);
		for (int i = 0; i < 320; i++)
			buf[i] = val;
		(void)echo_mic_ring_write(&w, buf, 0, 0, 0, 0, 0, 0, 0u);
		if ((b & 31u) == 0)
			sched_yield();
	}
	__atomic_store_n(&done, 1, __ATOMIC_RELEASE);

	uint64_t total_ok = 0;
	for (int i = 0; i < 4; i++) {
		pthread_join(th[i], NULL);
		total_ok += sr[i].valid_reads;
	}
	assert(total_ok > 0);
	printf("test_echo_mic_ring: stress OK (valid_reads=%llu across 4 readers, 0 torn reads)\n",
	       (unsigned long long)total_ok);

	echo_mic_ring_writer_close(&w);
	unlink(tmpl);
}

int main(void)
{
	test_state_seqlock();
	test_ring_wrap_and_torn_read();
	test_concurrent_stress();
	printf("test_echo_mic_ring: ALL PASSED\n");
	return 0;
}
