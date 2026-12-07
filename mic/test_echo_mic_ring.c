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
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void test_abi_golden_offsets(void)
{
	assert(sizeof(echo_mic_state_t) == 128);
	assert(offsetof(echo_mic_state_t, magic) == 0);
	assert(offsetof(echo_mic_state_t, version) == 4);
	assert(offsetof(echo_mic_state_t, seq) == 8);
	assert(offsetof(echo_mic_state_t, flags) == 12);
	assert(offsetof(echo_mic_state_t, daemon_gen) == 16);
	assert(offsetof(echo_mic_state_t, heartbeat_ns) == 24);
	assert(offsetof(echo_mic_state_t, mic_gain_db) == 32);
	assert(offsetof(echo_mic_state_t, wake_threshold) == 36);
	assert(offsetof(echo_mic_state_t, model_gen) == 40);
	assert(offsetof(echo_mic_state_t, model_err_gen) == 44);
	assert(offsetof(echo_mic_state_t, doa_deg) == 48);
	assert(offsetof(echo_mic_state_t, gain_db) == 52);
	assert(offsetof(echo_mic_state_t, peak_score) == 56);
	assert(offsetof(echo_mic_state_t, wake_seq) == 60);
	assert(offsetof(echo_mic_state_t, last_wake_frame) == 64);
	assert(offsetof(echo_mic_state_t, last_wake_score) == 72);
	assert(offsetof(echo_mic_state_t, last_wake_doa) == 76);
	assert(offsetof(echo_mic_state_t, last_wake_flags) == 80);
	assert(offsetof(echo_mic_state_t, xruns) == 84);
	assert(offsetof(echo_mic_state_t, board_id) == 88);
	assert(offsetof(echo_mic_state_t, raw_rate) == 92);
	assert(offsetof(echo_mic_state_t, raw_channels) == 96);
	assert(offsetof(echo_mic_state_t, clean_rate) == 100);
	assert(offsetof(echo_mic_state_t, sliding_window) == 104);
	assert(offsetof(echo_mic_state_t, reserved) == 108);

	assert(sizeof(echo_mic_ring_hdr_t) == 128);
	assert(offsetof(echo_mic_ring_hdr_t, daemon_gen) == 40);
	assert(offsetof(echo_mic_ring_hdr_t, latest_block) == 64);

	assert(sizeof(echo_mic_slot_hdr_t) == 64);
	assert(offsetof(echo_mic_slot_hdr_t, seq_begin) == 0);
	assert(offsetof(echo_mic_slot_hdr_t, seq_end) == 8);
	assert(offsetof(echo_mic_slot_hdr_t, block_id) == 16);
	assert(offsetof(echo_mic_slot_hdr_t, frame_start) == 24);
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
						  0.75f, (float)(b * 10), 6.5f);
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
		for (int i = 0; i < 320; i++)
			assert(out[i] == (int16_t)((b * 320 + (uint64_t)i) & 0x7fff));
	}

	/* Partial slice read check */
	int16_t slice[100];
	assert(echo_mic_ring_read_slice(&r, 19, 50, 100, slice, &sh) == 1);
	for (int i = 0; i < 100; i++)
		assert(slice[i] == (int16_t)((19 * 320 + 50 + i) & 0x7fff));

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
	(void)echo_mic_ring_write(&w, pcm, 0, 0, 0, 0, 0, 0);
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
	int         *done;
	uint64_t     valid_reads;
	uint64_t     overruns;
} stress_reader_t;

static void *stress_reader_fn(void *arg)
{
	stress_reader_t *sr = (stress_reader_t *)arg;
	echo_mic_ring_reader_t r;
	assert(echo_mic_ring_reader_open(&r, sr->path, ECHO_MIC_RING_CLEAN) == 0);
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

	int done = 0;
	pthread_t th[4];
	stress_reader_t sr[4];
	for (int i = 0; i < 4; i++) {
		memset(&sr[i], 0, sizeof(sr[i]));
		sr[i].path = tmpl;
		sr[i].done = &done;
		assert(pthread_create(&th[i], NULL, stress_reader_fn, &sr[i]) == 0);
	}

	int16_t buf[320];
	for (uint64_t b = 0; b < 4000; b++) {
		int16_t val = (int16_t)((b * 37u) & 0x7fff);
		for (int i = 0; i < 320; i++)
			buf[i] = val;
		(void)echo_mic_ring_write(&w, buf, 0, 0, 0, 0, 0, 0);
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
	test_abi_golden_offsets();
	test_ring_wrap_and_torn_read();
	test_concurrent_stress();
	printf("test_echo_mic_ring: ALL PASSED\n");
	return 0;
}
