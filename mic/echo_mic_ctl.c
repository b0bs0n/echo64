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
 *   echo-mic-ctl [--run-dir <dir>] load <model.tflite> [--window N] [--threshold F]
 *   echo-mic-ctl [--run-dir <dir>] unload
 */
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif
#define _POSIX_C_SOURCE 200809L

#include "echo_mic_abi.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

static volatile sig_atomic_t g_stop = 0;

static void on_sig(int sig)
{
	(void)sig;
	g_stop = 1;
}

static int send_exact(int fd, const void *buf, size_t len)
{
	const uint8_t *p = (const uint8_t *)buf;
	size_t done = 0;
	while (done < len) {
		ssize_t w = send(fd, p + done, len - done,
#ifdef MSG_NOSIGNAL
				 MSG_NOSIGNAL
#else
				 0
#endif
		);
		if (w < 0) {
			if (errno == EINTR) continue;
			return -errno;
		}
		if (w == 0) return -EPIPE;
		done += (size_t)w;
	}
	return 0;
}

static int recv_exact(int fd, void *buf, size_t len)
{
	uint8_t *p = (uint8_t *)buf;
	size_t done = 0;
	while (done < len) {
		ssize_t r = recv(fd, p + done, len - done, 0);
		if (r < 0) {
			if (errno == EINTR) {
				if (g_stop) return -EINTR;
				continue;
			}
			return -errno;
		}
		if (r == 0) return -EPIPE;
		done += (size_t)r;
	}
	return 0;
}

static int connect_sock(const char *run_dir)
{
	int fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0) {
		perror("socket");
		return -1;
	}
	struct sockaddr_un sun;
	memset(&sun, 0, sizeof(sun));
	sun.sun_family = AF_UNIX;
	int n = snprintf(sun.sun_path, sizeof(sun.sun_path), "%s/%s", run_dir, ECHO_MIC_SOCK_NAME);
	if (n <= 0 || (size_t)n >= sizeof(sun.sun_path)) {
		fprintf(stderr, "echo-mic-ctl: socket path too long\n");
		close(fd);
		return -1;
	}
	if (connect(fd, (struct sockaddr *)&sun, sizeof(sun)) < 0) {
		perror("connect ctl.sock");
		close(fd);
		return -1;
	}
	return fd;
}

static int rpc_simple(const char *run_dir, uint16_t type, const void *payload, uint32_t len,
		      echo_mic_reply_t *rep_out)
{
	int fd = connect_sock(run_dir);
	if (fd < 0)
		return 1;
	echo_mic_msg_hdr_t h;
	h.magic       = ECHO_MIC_MSG_MAGIC;
	h.type        = type;
	h.flags       = 0;
	h.payload_len = len;
	h.seq         = 1u;

	if (send_exact(fd, &h, sizeof(h)) < 0 ||
	    (len > 0 && send_exact(fd, payload, len) < 0)) {
		perror("send");
		close(fd);
		return 1;
	}

	echo_mic_msg_hdr_t rh;
	echo_mic_reply_t rep;
	if (recv_exact(fd, &rh, sizeof(rh)) < 0 ||
	    rh.magic != ECHO_MIC_MSG_MAGIC ||
	    rh.type != ECHO_MIC_MSG_REPLY ||
	    rh.payload_len != sizeof(rep) ||
	    recv_exact(fd, &rep, sizeof(rep)) < 0) {
		fprintf(stderr, "echo-mic-ctl: invalid reply\n");
		close(fd);
		return 1;
	}
	close(fd);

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

static int cmd_status(const char *run_dir)
{
	char path[384];
	snprintf(path, sizeof(path), "%s/%s", run_dir, ECHO_MIC_STATE_NAME);
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		perror("open state");
		return 1;
	}
	struct stat st;
	if (fstat(fd, &st) < 0 || st.st_size < (off_t)sizeof(echo_mic_state_t)) {
		fprintf(stderr, "echo-mic-ctl: state file uninitialized\n");
		close(fd);
		return 1;
	}
	const echo_mic_state_t *shm = mmap(NULL, sizeof(*shm), PROT_READ, MAP_SHARED, fd, 0);
	close(fd);
	if (shm == MAP_FAILED) {
		perror("mmap state");
		return 1;
	}
	echo_mic_state_t s;
	int ok = echo_mic_state_snapshot(shm, &s);
	munmap((void *)shm, sizeof(*shm));
	if (!ok) {
		fprintf(stderr, "echo-mic-ctl: invalid state snapshot\n");
		return 1;
	}

	int alive = daemon_lock_alive(run_dir);
	const char *board = (s.board_id == ECHO_MIC_BOARD_CANNOLI) ? "cannoli" :
			    (s.board_id == ECHO_MIC_BOARD_CHURRO)  ? "churro"  : "unknown";
	printf("alive=%d running=%d gen=%" PRIu64 " board=%s raw=%uHz/%uch clean=%uHz\n",
	       alive, (s.flags & ECHO_MIC_ST_RUNNING) ? 1 : 0, s.daemon_gen,
	       board, s.raw_rate, s.raw_channels, s.clean_rate);
	printf("ref_valid=%d hw_muted=%d soft_muted=%d hushed=%d gain_hw=%ddB xruns=%u\n",
	       (s.flags & ECHO_MIC_ST_REF_VALID) ? 1 : 0,
	       (s.flags & ECHO_MIC_ST_HW_MUTED) ? 1 : 0,
	       (s.flags & ECHO_MIC_ST_SOFT_MUTED) ? 1 : 0,
	       (s.flags & ECHO_MIC_ST_HUSHED) ? 1 : 0,
	       s.mic_gain_db, s.xruns);
	printf("wake_en=%d aec_adapt=%d leveling=%d threshold=%.3f window=%u model_gen=%u err_gen=%u\n",
	       (s.flags & ECHO_MIC_ST_ENABLE_WAKE) ? 1 : 0,
	       (s.flags & ECHO_MIC_ST_AEC_ADAPT) ? 1 : 0,
	       (s.flags & ECHO_MIC_ST_LEVELING) ? 1 : 0,
	       s.wake_threshold, s.sliding_window, s.model_gen, s.model_err_gen);
	printf("doa=%.1fdeg has_doa=%d locked=%d canceling=%d level_gain=%.2fdB peak_score=%.3f\n",
	       s.doa_deg, (s.flags & ECHO_MIC_ST_HAS_DOA) ? 1 : 0,
	       (s.flags & ECHO_MIC_ST_LOCKED) ? 1 : 0,
	       (s.flags & ECHO_MIC_ST_CANCELING) ? 1 : 0,
	       s.gain_db, s.peak_score);
	printf("wake_seq=%u last_wake_frame=%" PRIu64 " last_wake_score=%.3f last_wake_doa=%.1f last_wake_flags=0x%x\n",
	       s.wake_seq, s.last_wake_frame, s.last_wake_score, s.last_wake_doa, s.last_wake_flags);
	return 0;
}

static int cmd_watch(const char *run_dir)
{
	int fd = connect_sock(run_dir);
	if (fd < 0)
		return 1;
	echo_mic_msg_hdr_t h = {
		.magic = ECHO_MIC_MSG_MAGIC,
		.type = ECHO_MIC_MSG_SUB_EVENTS,
		.flags = 0,
		.payload_len = 0,
		.seq = 1u,
	};
	if (send_exact(fd, &h, sizeof(h)) < 0) {
		perror("send");
		close(fd);
		return 1;
	}
	echo_mic_msg_hdr_t rh;
	echo_mic_reply_t rep;
	if (recv_exact(fd, &rh, sizeof(rh)) < 0 || recv_exact(fd, &rep, sizeof(rep)) < 0 ||
	    rep.status != ECHO_MIC_OK) {
		fprintf(stderr, "echo-mic-ctl: subscribe failed\n");
		close(fd);
		return 1;
	}

	while (!g_stop) {
		echo_mic_msg_hdr_t eh;
		if (recv_exact(fd, &eh, sizeof(eh)) < 0)
			break;
		if (eh.magic != ECHO_MIC_MSG_MAGIC || eh.payload_len != 32u)
			break;
		uint8_t body[32];
		if (recv_exact(fd, body, sizeof(body)) < 0)
			break;

		if (eh.type == ECHO_MIC_MSG_EVT_WAKE) {
			echo_mic_evt_wake_t w;
			memcpy(&w, body, sizeof(w));
			printf("{\"event\":\"wake\",\"seq\":%u,\"frame\":%" PRIu64 ",\"score\":%.4f,\"doa\":%.1f,\"flush\":%d,\"locked\":%d,\"locked_beam\":%d}\n",
			       w.wake_seq, w.clean_frame, w.score, w.doa_deg,
			       (w.flags & ECHO_MIC_CLN_FLUSH) ? 1 : 0,
			       (w.flags & ECHO_MIC_CLN_LOCKED) ? 1 : 0,
			       (w.flags & ECHO_MIC_CLN_LOCKED_BEAM) ? 1 : 0);
		} else if (eh.type == ECHO_MIC_MSG_EVT_DOA) {
			echo_mic_evt_doa_t d;
			memcpy(&d, body, sizeof(d));
			printf("{\"event\":\"doa\",\"doa\":%.1f,\"locked\":%d,\"canceling\":%d,\"gain_db\":%.2f,\"score\":%.4f}\n",
			       d.doa_deg, (d.flags & ECHO_MIC_CLN_LOCKED) ? 1 : 0,
			       (d.flags & ECHO_MIC_CLN_CANCELING) ? 1 : 0,
			       d.gain_db, d.peak_score);
		} else if (eh.type == ECHO_MIC_MSG_EVT_STATE) {
			echo_mic_evt_state_t s;
			memcpy(&s, body, sizeof(s));
			printf("{\"event\":\"state\",\"flags\":\"0x%x\",\"model_gen\":%u,\"err_gen\":%u,\"gain_hw\":%d,\"xruns\":%u}\n",
			       s.state_flags, s.model_gen, s.model_err_gen, s.mic_gain_db, s.xruns);
		}
		fflush(stdout);
	}
	close(fd);
	return 0;
}

static int cmd_load_model(const char *run_dir, int argc, char **argv)
{
	if (argc < 1) {
		fprintf(stderr, "usage: echo-mic-ctl load <model.tflite> [--window N] [--threshold F]\n");
		return 2;
	}
	const char *path = argv[0];
	uint32_t win = 0;
	float th = 0.0f;
	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--window") == 0 && i + 1 < argc)
			win = (uint32_t)strtoul(argv[++i], NULL, 10);
		else if (strcmp(argv[i], "--threshold") == 0 && i + 1 < argc)
			th = strtof(argv[++i], NULL);
		else {
			fprintf(stderr, "echo-mic-ctl: unknown load option %s\n", argv[i]);
			return 2;
		}
	}

	int fd = open(path, O_RDONLY);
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
	mh.sliding_window = win;
	mh.threshold = th;
	mh.model_bytes = mlen;
	memcpy(buf, &mh, sizeof(mh));

	size_t got = 0;
	while (got < mlen) {
		ssize_t r = read(fd, buf + sizeof(mh) + got, mlen - got);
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
	int rc = rpc_simple(run_dir, ECHO_MIC_MSG_LOAD_MODEL, buf, (uint32_t)total, &rep);
	free(buf);
	if (rc == 0) {
		/* Explicitly enable wake detection after CLI model load (daemon does not toggle it implicitly). */
		echo_mic_set_ctl_req_t en;
		memset(&en, 0, sizeof(en));
		en.mask = ECHO_MIC_SET_ENABLE_WAKE;
		en.values = ECHO_MIC_SET_ENABLE_WAKE;
		(void)rpc_simple(run_dir, ECHO_MIC_MSG_SET_CTL, &en, sizeof(en), NULL);
		printf("model_gen=%u bytes=%u\n", rep.model_gen, mlen);
	}
	return rc;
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
			"usage: echo-mic-ctl [--run-dir <dir>] <status|watch|mute|hush|wake|aec-adapt|leveling|gain|threshold|force-lock|load|unload> [args]\n");
		return 2;
	}

	const char *cmd = argv[argi++];
	if (strcmp(cmd, "status") == 0)
		return cmd_status(run_dir);
	if (strcmp(cmd, "watch") == 0)
		return cmd_watch(run_dir);
	if (strcmp(cmd, "force-lock") == 0)
		return rpc_simple(run_dir, ECHO_MIC_MSG_FORCE_LOCK, NULL, 0, NULL);
	if (strcmp(cmd, "unload") == 0)
		return rpc_simple(run_dir, ECHO_MIC_MSG_UNLOAD_MODEL, NULL, 0, NULL);
	if (strcmp(cmd, "load") == 0)
		return cmd_load_model(run_dir, argc - argi, argv + argi);

	if (argi >= argc) {
		fprintf(stderr, "echo-mic-ctl: missing argument for %s\n", cmd);
		return 2;
	}

	echo_mic_set_ctl_req_t req;
	memset(&req, 0, sizeof(req));
	const char *val = argv[argi];

	if (strcmp(cmd, "mute") == 0) {
		req.mask = ECHO_MIC_SET_SOFT_MUTE;
		req.values = atoi(val) ? ECHO_MIC_SET_SOFT_MUTE : 0u;
	} else if (strcmp(cmd, "hush") == 0) {
		req.mask = ECHO_MIC_SET_HUSH;
		req.values = atoi(val) ? ECHO_MIC_SET_HUSH : 0u;
	} else if (strcmp(cmd, "wake") == 0) {
		req.mask = ECHO_MIC_SET_ENABLE_WAKE;
		req.values = atoi(val) ? ECHO_MIC_SET_ENABLE_WAKE : 0u;
	} else if (strcmp(cmd, "aec-adapt") == 0) {
		req.mask = ECHO_MIC_SET_AEC_ADAPT;
		req.values = atoi(val) ? ECHO_MIC_SET_AEC_ADAPT : 0u;
	} else if (strcmp(cmd, "leveling") == 0) {
		req.mask = ECHO_MIC_SET_LEVELING;
		req.values = atoi(val) ? ECHO_MIC_SET_LEVELING : 0u;
	} else if (strcmp(cmd, "gain") == 0) {
		req.mask = ECHO_MIC_SET_GAIN_DB;
		req.mic_gain_db = atoi(val);
	} else if (strcmp(cmd, "threshold") == 0) {
		req.mask = ECHO_MIC_SET_THRESHOLD;
		req.threshold = strtof(val, NULL);
	} else {
		fprintf(stderr, "echo-mic-ctl: unknown command %s\n", cmd);
		return 2;
	}

	return rpc_simple(run_dir, ECHO_MIC_MSG_SET_CTL, &req, sizeof(req), NULL);
}
