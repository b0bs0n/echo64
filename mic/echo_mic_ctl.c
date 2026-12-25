/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * echo_mic_ctl.c — Static CLI for inspecting and controlling echo-micd.
 *
 * Usage:
 *   echo-mic-ctl [--run-dir <dir>] status
 *   echo-mic-ctl [--run-dir <dir>] watch
 *   echo-mic-ctl [--run-dir <dir>] mute <0|1>
 *   echo-mic-ctl [--run-dir <dir>] hush <0|1>
 *   echo-mic-ctl [--run-dir <dir>] wake <0|1>
 *   echo-mic-ctl [--run-dir <dir>] aec-adapt <0|1>
 *   echo-mic-ctl [--run-dir <dir>] leveling <0|1>
 *   echo-mic-ctl [--run-dir <dir>] gain <0..59>
 *   echo-mic-ctl [--run-dir <dir>] threshold <0.0..1.0>
 *   echo-mic-ctl [--run-dir <dir>] force-lock
 *   echo-mic-ctl [--run-dir <dir>] load <model.lkww> [--slot 0..3] [--threshold F]
 *   echo-mic-ctl [--run-dir <dir>] unload [--slot 0..3|all]
 *   echo-mic-ctl [--run-dir <dir>] slot <0..3> [--enable 0|1] [--threshold F]
 *
 * watch prints one JSON object per line: "wake" for each fired clean.ring block, "doa"
 * for heading updates (at most every 100 ms unless it moves >= 2 degrees), and "state"
 * whenever the state page flags change (including once at start).
 */
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#elif defined(__linux__)
#define _GNU_SOURCE
#endif
#define _POSIX_C_SOURCE 200809L

#include "echo_mic_abi.h"
#include "echo_mic_client.h"
#include "echo_mic_ring.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define N_OF(a) (sizeof(a) / sizeof((a)[0]))

static volatile sig_atomic_t g_stop = 0;

static void on_sig(int sig)
{
	(void)sig;
	g_stop = 1;
}

static int rpc(const char *run_dir, uint16_t type, const void *payload, uint32_t len,
	       echo_mic_reply_t *rep_out)
{
	int fd = echo_mic_connect(run_dir);
	if (fd < 0) {
		fprintf(stderr, "echo-mic-ctl: connect %s/%s: %s\n", run_dir, ECHO_MIC_SOCK_NAME, strerror(-fd));
		return 1;
	}
	echo_mic_reply_t rep;
	int rc = echo_mic_rpc(fd, type, payload, len, &rep);
	close(fd);
	if (rc < 0) {
		fprintf(stderr, "echo-mic-ctl: request failed: %s\n", strerror(-rc));
		return 1;
	}
	if (rep_out)
		*rep_out = rep;
	if (rep.status != ECHO_MIC_OK) {
		fprintf(stderr, "echo-mic-ctl: daemon error status=%u\n", rep.status);
		return 1;
	}
	return 0;
}

static int daemon_lock_alive(const char *run_dir)
{
	char path[384];
	snprintf(path, sizeof(path), "%s/%s", run_dir, ECHO_MIC_LOCK_NAME);
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return 0;
	int locked = (flock(fd, LOCK_EX | LOCK_NB) < 0 && (errno == EWOULDBLOCK || errno == EAGAIN));
	if (!locked)
		(void)flock(fd, LOCK_UN);
	close(fd);
	return locked ? 1 : 0;
}

/* Map the read-only state page (munmap with sizeof(echo_mic_state_t)); NULL on failure. */
static const echo_mic_state_words_t *map_state(const char *run_dir)
{
	char path[384];
	snprintf(path, sizeof(path), "%s/%s", run_dir, ECHO_MIC_STATE_NAME);
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		perror("open state");
		return NULL;
	}
	struct stat st;
	if (fstat(fd, &st) < 0 || st.st_size < (off_t)sizeof(echo_mic_state_t)) {
		fprintf(stderr, "echo-mic-ctl: state file uninitialized\n");
		close(fd);
		return NULL;
	}
	void *p = mmap(NULL, sizeof(echo_mic_state_t), PROT_READ, MAP_SHARED, fd, 0);
	close(fd);
	if (p == MAP_FAILED) {
		perror("mmap state");
		return NULL;
	}
	return (const echo_mic_state_words_t *)p;
}

static void unmap_state(const echo_mic_state_words_t *shm)
{
	munmap((void *)shm, sizeof(echo_mic_state_t));
}

static int cmd_status(const char *run_dir)
{
	const echo_mic_state_words_t *shm = map_state(run_dir);
	if (!shm)
		return 1;
	echo_mic_state_t s;
	int ok = echo_mic_state_snapshot(shm, &s);
	unmap_state(shm);
	if (!ok) {
		fprintf(stderr, "echo-mic-ctl: invalid state snapshot\n");
		return 1;
	}

	int alive = daemon_lock_alive(run_dir);
	const char *board = (s.board_id == ECHO_MIC_BOARD_CANNOLI) ? "cannoli" :
			    (s.board_id == ECHO_MIC_BOARD_CHURRO)  ? "churro"  :
			    (s.board_id == ECHO_MIC_BOARD_CROWN)   ? "crown"   : "unknown";
	printf("alive=%d running=%d gen=%" PRIu64 " board=%s raw=%uHz/%uch clean=%uHz\n",
	       alive, (s.flags & ECHO_MIC_ST_RUNNING) ? 1 : 0, s.daemon_gen,
	       board, s.raw_rate, s.raw_channels, s.clean_rate);
	printf("ref_valid=%d hw_muted=%d soft_muted=%d hushed=%d gain_hw=%ddB xruns=%u\n",
	       (s.flags & ECHO_MIC_ST_REF_VALID) ? 1 : 0,
	       (s.flags & ECHO_MIC_ST_HW_MUTED) ? 1 : 0,
	       (s.flags & ECHO_MIC_ST_SOFT_MUTED) ? 1 : 0,
	       (s.flags & ECHO_MIC_ST_HUSHED) ? 1 : 0,
	       s.mic_gain_db, s.xruns);
	_Static_assert(ECHO_MIC_WAKE_SLOTS == 4u, "status format expects 4 wake slots");
	printf("wake_en=%d aec_adapt=%d leveling=%d slots=0x%x slot_gens=%u,%u,%u,%u slot_errs=%u,%u,%u,%u slot_ths=%.3f,%.3f,%.3f,%.3f\n",
	       (s.flags & ECHO_MIC_ST_ENABLE_WAKE) ? 1 : 0,
	       (s.flags & ECHO_MIC_ST_AEC_ADAPT) ? 1 : 0,
	       (s.flags & ECHO_MIC_ST_LEVELING) ? 1 : 0,
	       s.slot_mask,
	       s.slot_gen[0], s.slot_gen[1], s.slot_gen[2], s.slot_gen[3],
	       s.slot_err_gen[0], s.slot_err_gen[1], s.slot_err_gen[2], s.slot_err_gen[3],
	       s.slot_threshold[0], s.slot_threshold[1], s.slot_threshold[2], s.slot_threshold[3]);
	printf("doa=%.1fdeg has_doa=%d locked=%d canceling=%d level_gain=%.2fdB peak_score=%.3f\n",
	       s.doa_deg, (s.flags & ECHO_MIC_ST_HAS_DOA) ? 1 : 0,
	       (s.flags & ECHO_MIC_ST_LOCKED) ? 1 : 0,
	       (s.flags & ECHO_MIC_ST_CANCELING) ? 1 : 0,
	       s.gain_db, s.peak_score);
	printf("wake_seq=%u last_wake_slot=%u last_wake_frame=%" PRIu64 " last_wake_score=%.3f last_wake_doa=%.1f last_wake_flags=0x%x\n",
	       s.wake_seq, s.last_wake_slot, s.last_wake_frame, s.last_wake_score, s.last_wake_doa,
	       s.last_wake_flags);
	return 0;
}

static uint64_t mono_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

typedef struct {
	uint64_t last_doa_ns;
	float    last_doa;
} watch_doa_t;

static void watch_block(const echo_mic_slot_hdr_t *sh, uint32_t block_frames, watch_doa_t *w)
{
	uint32_t f = sh->flags;
	if (f & ECHO_MIC_CLN_FIRED) {
		printf("{\"event\":\"wake\",\"seq\":%u,\"slot\":%u,\"frame\":%" PRIu64 ",\"score\":%.4f,\"doa\":%.1f,"
		       "\"locked\":%d,\"locked_beam\":%d}\n",
		       sh->wake_seq, sh->wake_slot, (sh->block_id + 1u) * (uint64_t)block_frames,
		       sh->score, sh->doa_deg,
		       (f & ECHO_MIC_CLN_LOCKED) ? 1 : 0, (f & ECHO_MIC_CLN_LOCKED_BEAM) ? 1 : 0);
	}
	uint64_t now = mono_ns();
	if ((f & (ECHO_MIC_CLN_HAS_DOA | ECHO_MIC_CLN_LOCKED)) &&
	    (now - w->last_doa_ns >= 100000000ULL || fabsf(sh->doa_deg - w->last_doa) >= 2.0f)) {
		w->last_doa_ns = now;
		w->last_doa = sh->doa_deg;
		printf("{\"event\":\"doa\",\"doa\":%.1f,\"locked\":%d,\"canceling\":%d,\"gain_db\":%.2f,\"score\":%.4f}\n",
		       sh->doa_deg, (f & ECHO_MIC_CLN_LOCKED) ? 1 : 0, (f & ECHO_MIC_CLN_CANCELING) ? 1 : 0,
		       sh->gain_db, sh->score);
	}
}

static int cmd_watch(const char *run_dir)
{
	const echo_mic_state_words_t *shm = map_state(run_dir);
	if (!shm)
		return 1;
	int ctl_fd = -1, notify_fd = -1, ring_fd = -1;
	int rc = echo_mic_sub_ring(run_dir, ECHO_MIC_RING_CLEAN, &ctl_fd, &notify_fd, &ring_fd);
	if (rc < 0) {
		fprintf(stderr, "echo-mic-ctl: subscribe failed: %s\n", strerror(-rc));
		unmap_state(shm);
		return 1;
	}
	echo_mic_ring_reader_t ring;
	rc = echo_mic_ring_reader_map_fd(&ring, ring_fd, ECHO_MIC_RING_CLEAN);
	if (rc < 0) {
		fprintf(stderr, "echo-mic-ctl: map clean.ring: %s\n", strerror(-rc));
		close(ring_fd);
		close(notify_fd);
		close(ctl_fd);
		unmap_state(shm);
		return 1;
	}

	uint64_t next = echo_mic_ring_latest(&ring);
	watch_doa_t doa = { 0, 0.0f };
	uint32_t last_flags = 0, last_slot_mask = 0;
	int have_state = 0;

	while (!g_stop) {
		echo_mic_state_t s;
		if (echo_mic_state_snapshot(shm, &s) &&
		    (!have_state || s.flags != last_flags || s.slot_mask != last_slot_mask)) {
			have_state = 1;
			last_flags = s.flags;
			last_slot_mask = s.slot_mask;
			printf("{\"event\":\"state\",\"flags\":\"0x%x\",\"slots\":\"0x%x\","
			       "\"gain_hw\":%d,\"xruns\":%u}\n",
			       s.flags, s.slot_mask, s.mic_gain_db, s.xruns);
		}

		for (;;) {
			echo_mic_slot_hdr_t sh;
			int rr = echo_mic_ring_read_block(&ring, next, NULL, &sh);
			if (rr == 0)
				break;
			if (rr < 0) {
				/* Overrun or privacy scrub: resume at the newest block. */
				uint64_t latest = echo_mic_ring_latest(&ring);
				if (next >= latest)
					break;
				next = latest;
				continue;
			}
			next++;
			watch_block(&sh, ring.block_frames, &doa);
		}
		if (fflush(stdout) != 0 || ferror(stdout))
			break;

		struct pollfd pfd[2] = {
			{ .fd = notify_fd, .events = POLLIN, .revents = 0 },
			{ .fd = ctl_fd, .events = POLLIN, .revents = 0 },
		};
		int pr = poll(pfd, 2, 200);
		if (pr < 0 && errno != EINTR)
			break;
		if (pr > 0 && pfd[1].revents != 0)
			break; /* the daemon never writes unprompted: readable or hangup means it exited */
		if (pr > 0 && (pfd[0].revents & POLLIN)) {
			uint8_t buf[64];
			while (read(notify_fd, buf, sizeof(buf)) > 0)
				;
		}
	}

	echo_mic_ring_reader_close(&ring);
	close(notify_fd);
	close(ctl_fd);
	unmap_state(shm);
	return 0;
}

static int parse_slot_index(const char *s, uint32_t *out)
{
	if (!s || !s[0])
		return -1;
	char *end = NULL;
	unsigned long v = strtoul(s, &end, 10);
	if (!end || *end != '\0' || v >= ECHO_MIC_WAKE_SLOTS)
		return -1;
	*out = (uint32_t)v;
	return 0;
}

static int parse_threshold_arg(const char *s, float *out)
{
	if (!s || !s[0])
		return -1;
	char *end = NULL;
	float v = strtof(s, &end);
	if (!end || *end != '\0')
		return -1;
	*out = v;
	return 0;
}

static int cmd_load_model(const char *run_dir, int argc, char **argv)
{
	if (argc < 1) {
		fprintf(stderr, "usage: echo-mic-ctl load <model.lkww> [--slot 0..%u] [--threshold F]\n",
			ECHO_MIC_WAKE_SLOTS - 1u);
		return 2;
	}
	const char *path = argv[0];
	uint32_t slot = 0;
	float th = 0.0f;
	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--slot") == 0 && i + 1 < argc) {
			if (parse_slot_index(argv[++i], &slot) < 0) {
				fprintf(stderr, "echo-mic-ctl: invalid wake slot (expected 0..%u)\n",
					ECHO_MIC_WAKE_SLOTS - 1u);
				return 2;
			}
		} else if (strcmp(argv[i], "--threshold") == 0 && i + 1 < argc) {
			if (parse_threshold_arg(argv[++i], &th) < 0) {
				fprintf(stderr, "echo-mic-ctl: invalid threshold\n");
				return 2;
			}
		} else {
			fprintf(stderr, "echo-mic-ctl: unknown load option %s\n", argv[i]);
			return 2;
		}
	}

	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		perror(path);
		return 1;
	}
	struct stat st;
	if (fstat(fd, &st) < 0 || st.st_size <= 0 || (size_t)st.st_size > ECHO_MIC_MAX_MODEL_SIZE) {
		fprintf(stderr, "echo-mic-ctl: model file invalid or > %u bytes\n", ECHO_MIC_MAX_MODEL_SIZE);
		close(fd);
		return 1;
	}

	uint32_t mlen = (uint32_t)st.st_size;
	size_t total = sizeof(echo_mic_load_model_hdr_t) + mlen;
	uint8_t *buf = malloc(total);
	if (!buf) {
		close(fd);
		return 1;
	}
	echo_mic_load_model_hdr_t mh;
	memset(&mh, 0, sizeof(mh));
	mh.wake_slot = slot;
	mh.threshold = th;
	mh.model_bytes = mlen;
	memcpy(buf, &mh, sizeof(mh));

	size_t got = 0;
	while (got < mlen) {
		ssize_t r = read(fd, buf + sizeof(mh) + got, mlen - got);
		if (r < 0 && errno == EINTR)
			continue;
		if (r <= 0) {
			perror("read model");
			free(buf);
			close(fd);
			return 1;
		}
		got += (size_t)r;
	}
	close(fd);

	echo_mic_reply_t rep;
	int rc = rpc(run_dir, ECHO_MIC_MSG_LOAD_MODEL, buf, (uint32_t)total, &rep);
	free(buf);
	if (rc == 0) {
		/* Explicitly enable wake detection after CLI model load (daemon does not toggle it implicitly). */
		echo_mic_set_ctl_req_t en;
		memset(&en, 0, sizeof(en));
		en.mask = ECHO_MIC_SET_ENABLE_WAKE;
		en.values = ECHO_MIC_SET_ENABLE_WAKE;
		rc = rpc(run_dir, ECHO_MIC_MSG_SET_CTL, &en, sizeof(en), NULL);
		if (rc == 0)
			printf("slot=%u model_gen=%u bytes=%u\n", slot, rep.model_gen, mlen);
	}
	return rc;
}

static int cmd_unload_model(const char *run_dir, int argc, char **argv)
{
	echo_mic_unload_model_req_t req = { .wake_slot = 0u };
	if (argc == 0)
		return rpc(run_dir, ECHO_MIC_MSG_UNLOAD_MODEL, &req, sizeof(req), NULL);
	if (argc == 2 && strcmp(argv[0], "--slot") == 0) {
		if (strcmp(argv[1], "all") == 0) {
			req.wake_slot = ECHO_MIC_SLOT_ALL;
		} else if (parse_slot_index(argv[1], &req.wake_slot) < 0) {
			fprintf(stderr, "echo-mic-ctl: invalid wake slot %s\n", argv[1]);
			return 2;
		}
		return rpc(run_dir, ECHO_MIC_MSG_UNLOAD_MODEL, &req, sizeof(req), NULL);
	}
	fprintf(stderr, "usage: echo-mic-ctl unload [--slot 0..%u|all]\n", ECHO_MIC_WAKE_SLOTS - 1u);
	return 2;
}

static int cmd_threshold(const char *run_dir, const char *val)
{
	echo_mic_set_slot_ctl_req_t req;
	memset(&req, 0, sizeof(req));
	req.wake_slot = 0u;
	req.mask = ECHO_MIC_SLOT_SET_THRESHOLD;
	if (parse_threshold_arg(val, &req.threshold) < 0) {
		fprintf(stderr, "echo-mic-ctl: invalid threshold\n");
		return 2;
	}
	return rpc(run_dir, ECHO_MIC_MSG_SET_SLOT_CTL, &req, sizeof(req), NULL);
}

static int cmd_slot_ctl(const char *run_dir, int argc, char **argv)
{
	if (argc < 3) {
		fprintf(stderr, "usage: echo-mic-ctl slot <0..%u> [--enable 0|1] [--threshold F]\n",
			ECHO_MIC_WAKE_SLOTS - 1u);
		return 2;
	}
	echo_mic_set_slot_ctl_req_t req;
	memset(&req, 0, sizeof(req));
	if (parse_slot_index(argv[0], &req.wake_slot) < 0) {
		fprintf(stderr, "echo-mic-ctl: invalid wake slot %s\n", argv[0]);
		return 2;
	}
	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--enable") == 0 && i + 1 < argc) {
			const char *ev = argv[++i];
			if (strcmp(ev, "0") != 0 && strcmp(ev, "1") != 0) {
				fprintf(stderr, "echo-mic-ctl: --enable expects 0 or 1\n");
				return 2;
			}
			req.mask |= ECHO_MIC_SLOT_SET_ENABLE;
			req.enable = (ev[0] == '1') ? 1u : 0u;
		} else if (strcmp(argv[i], "--threshold") == 0 && i + 1 < argc) {
			if (parse_threshold_arg(argv[++i], &req.threshold) < 0) {
				fprintf(stderr, "echo-mic-ctl: invalid threshold\n");
				return 2;
			}
			req.mask |= ECHO_MIC_SLOT_SET_THRESHOLD;
		} else {
			fprintf(stderr, "echo-mic-ctl: unknown slot option %s\n", argv[i]);
			return 2;
		}
	}
	if (req.mask == 0u) {
		fprintf(stderr, "echo-mic-ctl: specify --enable and/or --threshold\n");
		return 2;
	}
	return rpc(run_dir, ECHO_MIC_MSG_SET_SLOT_CTL, &req, sizeof(req), NULL);
}

enum { ARG_BOOL, ARG_GAIN };

static const struct {
	const char *name;
	uint32_t    mask;
	int         kind;
} k_set_cmds[] = {
	{ "mute",      ECHO_MIC_SET_SOFT_MUTE,   ARG_BOOL },
	{ "hush",      ECHO_MIC_SET_HUSH,        ARG_BOOL },
	{ "wake",      ECHO_MIC_SET_ENABLE_WAKE, ARG_BOOL },
	{ "aec-adapt", ECHO_MIC_SET_AEC_ADAPT,   ARG_BOOL },
	{ "leveling",  ECHO_MIC_SET_LEVELING,    ARG_BOOL },
	{ "gain",      ECHO_MIC_SET_GAIN_DB,     ARG_GAIN },
};

static int cmd_set(const char *run_dir, size_t idx, const char *val)
{
	echo_mic_set_ctl_req_t req;
	memset(&req, 0, sizeof(req));
	req.mask = k_set_cmds[idx].mask;
	if (k_set_cmds[idx].kind == ARG_BOOL)
		req.values = atoi(val) ? req.mask : 0u;
	else
		req.mic_gain_db = atoi(val);
	return rpc(run_dir, ECHO_MIC_MSG_SET_CTL, &req, sizeof(req), NULL);
}

int main(int argc, char **argv)
{
	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);
	signal(SIGPIPE, SIG_IGN);

	const char *run_dir = ECHO_MIC_RUN_DIR_DEFAULT;
	int argi = 1;
	if (argi + 1 < argc && strcmp(argv[argi], "--run-dir") == 0) {
		run_dir = argv[argi + 1];
		argi += 2;
	}
	if (argi >= argc) {
		fprintf(stderr,
			"usage: echo-mic-ctl [--run-dir <dir>] <status|watch|mute|hush|wake|aec-adapt|leveling|gain|threshold|force-lock|load|unload|slot> [args]\n");
		return 2;
	}

	const char *cmd = argv[argi++];
	if (strcmp(cmd, "status") == 0)
		return cmd_status(run_dir);
	if (strcmp(cmd, "watch") == 0)
		return cmd_watch(run_dir);
	if (strcmp(cmd, "force-lock") == 0)
		return rpc(run_dir, ECHO_MIC_MSG_FORCE_LOCK, NULL, 0, NULL);
	if (strcmp(cmd, "unload") == 0)
		return cmd_unload_model(run_dir, argc - argi, argv + argi);
	if (strcmp(cmd, "load") == 0)
		return cmd_load_model(run_dir, argc - argi, argv + argi);
	if (strcmp(cmd, "slot") == 0)
		return cmd_slot_ctl(run_dir, argc - argi, argv + argi);
	if (strcmp(cmd, "threshold") == 0) {
		if (argi >= argc) {
			fprintf(stderr, "echo-mic-ctl: missing argument for threshold\n");
			return 2;
		}
		return cmd_threshold(run_dir, argv[argi]);
	}

	for (size_t i = 0; i < N_OF(k_set_cmds); i++) {
		if (strcmp(cmd, k_set_cmds[i].name) != 0)
			continue;
		if (argi >= argc) {
			fprintf(stderr, "echo-mic-ctl: missing argument for %s\n", cmd);
			return 2;
		}
		return cmd_set(run_dir, i, argv[argi]);
	}
	fprintf(stderr, "echo-mic-ctl: unknown command %s\n", cmd);
	return 2;
}
