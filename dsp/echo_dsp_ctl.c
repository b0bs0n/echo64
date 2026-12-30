/*
 * echo_dsp_ctl.c — Static CLI for inspecting and updating /run/echo-dsp/state.
 *
 * Usage:
 *   echo-dsp-ctl init
 *   echo-dsp-ctl status
 *   echo-dsp-ctl volume <0.0..1.0>
 *   echo-dsp-ctl bass <-6..+6>
 *   echo-dsp-ctl mid <-6..+6>
 *   echo-dsp-ctl treble <-6..+6>
 *   echo-dsp-ctl speech <0|1>
 *   echo-dsp-ctl bypass <0|1>
 *   echo-dsp-ctl mute <0|1>
 *   echo-dsp-ctl thermal <-1|0|1|2|3>
 *   echo-dsp-ctl ultrasound <0|24000..44000>
 */
#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L

#include "echo_dsp_ctl.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

static float clampf(float v, float lo, float hi)
{
	if (v < lo) return lo;
	if (v > hi) return hi;
	return v;
}

static int parse_float(const char *s, float *out)
{
	char *end = NULL;
	errno = 0;
	float v = strtof(s, &end);
	if (errno != 0 || end == s || *end != '\0' || !isfinite(v))
		return -1;
	*out = v;
	return 0;
}

static int parse_int(const char *s, int *out)
{
	char *end = NULL;
	errno = 0;
	long v = strtol(s, &end, 10);
	if (errno != 0 || end == s || *end != '\0' || v < INT_MIN || v > INT_MAX)
		return -1;
	*out = (int)v;
	return 0;
}

static void write_begin(echo_dsp_state_t *s)
{
	uint32_t seq = __atomic_load_n(&s->seq, __ATOMIC_RELAXED);
	if (seq & 1u)
		seq++;
	__atomic_store_n(&s->seq, seq + 1u, __ATOMIC_RELAXED);
	__atomic_thread_fence(__ATOMIC_RELEASE);
}

static void write_end(echo_dsp_state_t *s)
{
	uint32_t seq = __atomic_load_n(&s->seq, __ATOMIC_RELAXED);
	__atomic_store_n(&s->seq, seq + 1u, __ATOMIC_RELEASE);
}

static echo_dsp_state_t *open_state(int *fd_out, int writable)
{
	if (writable) {
		if (mkdir(ECHO_DSP_STATE_DIR, 0755) < 0 && errno != EEXIST) {
			perror("mkdir " ECHO_DSP_STATE_DIR);
			return NULL;
		}
	}
	int flags = (writable ? (O_RDWR | O_CREAT) : O_RDONLY) | O_CLOEXEC;
	int fd = open(ECHO_DSP_STATE_PATH, flags, 0644);
	if (fd < 0) {
		perror("open " ECHO_DSP_STATE_PATH);
		return NULL;
	}
	if (writable) {
		while (flock(fd, LOCK_EX) < 0) {
			if (errno == EINTR)
				continue;
			perror("flock");
			close(fd);
			return NULL;
		}
		struct stat st;
		if (fstat(fd, &st) < 0) {
			perror("fstat");
			close(fd);
			return NULL;
		}
		if (st.st_size < (off_t)sizeof(echo_dsp_state_t)) {
			if (ftruncate(fd, (off_t)sizeof(echo_dsp_state_t)) < 0) {
				perror("ftruncate");
				close(fd);
				return NULL;
			}
		}
	} else {
		struct stat st;
		if (fstat(fd, &st) < 0 || st.st_size < (off_t)sizeof(echo_dsp_state_t)) {
			fprintf(stderr, "echo-dsp-ctl: state file too small or uninitialized\n");
			close(fd);
			return NULL;
		}
	}
	int prot = writable ? (PROT_READ | PROT_WRITE) : PROT_READ;
	void *p = mmap(NULL, sizeof(echo_dsp_state_t), prot, MAP_SHARED, fd, 0);
	if (p == MAP_FAILED) {
		perror("mmap");
		close(fd);
		return NULL;
	}
	echo_dsp_state_t *s = (echo_dsp_state_t *)p;
	if (writable) {
		uint32_t magic = __atomic_load_n(&s->magic, __ATOMIC_RELAXED);
		uint32_t ver   = __atomic_load_n(&s->version, __ATOMIC_RELAXED);
		if (magic != ECHO_DSP_MAGIC || ver != ECHO_DSP_VERSION) {
			echo_dsp_state_t def;
			echo_dsp_state_defaults(&def);
			write_begin(s);
			__atomic_store_n(&s->flags, def.flags, __ATOMIC_RELAXED);
			echo_dsp_store_f32(&s->volume, def.volume);
			echo_dsp_store_f32(&s->bass_db, def.bass_db);
			echo_dsp_store_f32(&s->mid_db, def.mid_db);
			echo_dsp_store_f32(&s->treble_db, def.treble_db);
			__atomic_store_n(&s->thermal_mode, def.thermal_mode, __ATOMIC_RELAXED);
			__atomic_store_n(&s->ultrasound_hz, def.ultrasound_hz, __ATOMIC_RELAXED);
			for (size_t i = 0; i < 6; i++)
				__atomic_store_n(&s->reserved[i], 0u, __ATOMIC_RELAXED);
			__atomic_store_n(&s->version, def.version, __ATOMIC_RELAXED);
			__atomic_store_n(&s->magic, def.magic, __ATOMIC_RELAXED);
			write_end(s);
		}
	}
	*fd_out = fd;
	return s;
}

static void usage(void)
{
	fprintf(stderr,
		"usage: echo-dsp-ctl <cmd> [val]\n"
		"  init | status\n"
		"  volume <0.0..1.0>\n"
		"  bass|mid|treble <-6.0..6.0>\n"
		"  speech|bypass|mute|headphone <0|1>\n"
		"  thermal <-1|0|1|2|3>\n"
		"  ultrasound <0|24000..44000>\n");
}

int main(int argc, char **argv)
{
	if (argc < 2) {
		usage();
		return 2;
	}
	const char *cmd = argv[1];

	if (strcmp(cmd, "status") == 0) {
		if (argc != 2) {
			usage();
			return 2;
		}
		int fd = -1;
		echo_dsp_state_t *shm = open_state(&fd, 0);
		if (!shm)
			return 1;
		echo_dsp_state_t snap;
		if (!echo_dsp_state_snapshot(shm, &snap)) {
			fprintf(stderr, "echo-dsp-ctl: state uninitialized\n");
			munmap(shm, sizeof(*shm));
			close(fd);
			return 1;
		}
		printf("volume=%.4f bass=%.1f mid=%.1f treble=%.1f speech=%u bypass=%u mute=%u headphone=%u thermal=%d ultrasound=%u seq=%u\n",
			snap.volume, snap.bass_db, snap.mid_db, snap.treble_db,
			(snap.flags & ECHO_DSP_FLAG_SPEECH_CUT) ? 1u : 0u,
			(snap.flags & ECHO_DSP_FLAG_BYPASS) ? 1u : 0u,
			(snap.flags & ECHO_DSP_FLAG_MUTE) ? 1u : 0u,
			(snap.flags & ECHO_DSP_FLAG_HEADPHONE) ? 1u : 0u,
			snap.thermal_mode, snap.ultrasound_hz, snap.seq);
		munmap(shm, sizeof(*shm));
		close(fd);
		return 0;
	}

	/* Parse and validate command/arguments before touching /run/echo-dsp/state. */
	enum {
		CMD_INIT, CMD_VOLUME, CMD_BASS, CMD_MID, CMD_TREBLE,
		CMD_FLAG, CMD_THERMAL, CMD_ULTRASOUND
	} op;
	float fval = 0.0f;
	int ival = 0;
	uint32_t flag_bit = 0;

	if (strcmp(cmd, "init") == 0) {
		if (argc != 2) { usage(); return 2; }
		op = CMD_INIT;
	} else if (argc != 3) {
		usage();
		return 2;
	} else if (strcmp(cmd, "volume") == 0) {
		if (parse_float(argv[2], &fval) < 0) { usage(); return 2; }
		fval = clampf(fval, 0.0f, 1.0f);
		op = CMD_VOLUME;
	} else if (strcmp(cmd, "bass") == 0 || strcmp(cmd, "mid") == 0 || strcmp(cmd, "treble") == 0) {
		if (parse_float(argv[2], &fval) < 0) { usage(); return 2; }
		fval = clampf(fval, -6.0f, 6.0f);
		op = (cmd[0] == 'b') ? CMD_BASS : (cmd[0] == 'm') ? CMD_MID : CMD_TREBLE;
	} else if (strcmp(cmd, "speech") == 0 || strcmp(cmd, "bypass") == 0 ||
	           strcmp(cmd, "mute") == 0 || strcmp(cmd, "headphone") == 0) {
		if (parse_int(argv[2], &ival) < 0 || (ival != 0 && ival != 1)) { usage(); return 2; }
		flag_bit = (cmd[0] == 's') ? ECHO_DSP_FLAG_SPEECH_CUT :
		           (cmd[0] == 'b') ? ECHO_DSP_FLAG_BYPASS :
		           (cmd[0] == 'h') ? ECHO_DSP_FLAG_HEADPHONE : ECHO_DSP_FLAG_MUTE;
		op = CMD_FLAG;
	} else if (strcmp(cmd, "thermal") == 0) {
		if (parse_int(argv[2], &ival) < 0 || ival < -1 || ival > 3) { usage(); return 2; }
		op = CMD_THERMAL;
	} else if (strcmp(cmd, "ultrasound") == 0) {
		if (parse_int(argv[2], &ival) < 0 ||
		    (ival != 0 && (ival < (int)ECHO_DSP_US_MIN_HZ || ival > (int)ECHO_DSP_US_MAX_HZ))) {
			usage();
			return 2;
		}
		op = CMD_ULTRASOUND;
	} else {
		usage();
		return 2;
	}

	int fd = -1;
	echo_dsp_state_t *s = open_state(&fd, 1);
	if (!s)
		return 1;

	switch (op) {
	case CMD_INIT:
		break;
	case CMD_VOLUME:
		write_begin(s);
		echo_dsp_store_f32(&s->volume, fval);
		write_end(s);
		break;
	case CMD_BASS:
	case CMD_MID:
	case CMD_TREBLE:
		write_begin(s);
		if (op == CMD_BASS) echo_dsp_store_f32(&s->bass_db, fval);
		else if (op == CMD_MID) echo_dsp_store_f32(&s->mid_db, fval);
		else echo_dsp_store_f32(&s->treble_db, fval);
		write_end(s);
		break;
	case CMD_FLAG: {
		uint32_t flags = __atomic_load_n(&s->flags, __ATOMIC_RELAXED);
		if (ival) flags |= flag_bit;
		else      flags &= ~flag_bit;
		write_begin(s);
		__atomic_store_n(&s->flags, flags, __ATOMIC_RELAXED);
		write_end(s);
		break;
	}
	case CMD_THERMAL:
		write_begin(s);
		__atomic_store_n(&s->thermal_mode, (int32_t)ival, __ATOMIC_RELAXED);
		write_end(s);
		break;
	case CMD_ULTRASOUND:
		write_begin(s);
		__atomic_store_n(&s->ultrasound_hz, (uint32_t)ival, __ATOMIC_RELAXED);
		write_end(s);
		break;
	}

	munmap(s, sizeof(*s));
	close(fd);
	return 0;
}
