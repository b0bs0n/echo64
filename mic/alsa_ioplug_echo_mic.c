/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * alsa_ioplug_echo_mic.c — ALSA ioplug capture plugin for echo64 unified mic rings.
 *
 * Exposes /run/echo-mic/clean.ring (16 kHz mono S16_LE) and /run/echo-mic/raw.ring
 * (native 96/48 kHz 5-ch S32_LE) as standard ALSA capture PCMs for root clients
 * (rings and ctl.sock are 0600 root-only; clients obtain read-only ring FDs via SCM_RIGHTS).
 *
 * /etc/asound.conf example:
 *   pcm.echo_mic_clean {
 *       type echo_mic
 *       stream "clean"
 *   }
 *   pcm.echo_mic_raw {
 *       type echo_mic
 *       stream "raw"
 *   }
 */
#define _POSIX_C_SOURCE 200809L
#define _GNU_SOURCE

#include "echo_mic_abi.h"
#include "echo_mic_ring.h"

#include <alsa/asoundlib.h>
#include <alsa/pcm_external.h>
#include <alsa/pcm_ioplug.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

typedef struct {
	snd_pcm_ioplug_t       io;
	int                    ctl_fd;
	int                    notify_fd;
	echo_mic_ring_reader_t ring;
	uint64_t               daemon_gen;

	int                    running;
	int                    dead;
	uint64_t               start_frame;
	uint64_t               consumed_frames;
	snd_pcm_uframes_t      avail_min;
} echo_mic_ioplug_t;

static int write_exact_sock(int fd, const void *buf, size_t len)
{
	const uint8_t *p = (const uint8_t *)buf;
	size_t done = 0;
	while (done < len) {
		ssize_t w = send(fd, p + done, len - done, MSG_NOSIGNAL);
		if (w < 0) {
			if (errno == EINTR)
				continue;
			return -errno;
		}
		if (w == 0)
			return -EPIPE;
		done += (size_t)w;
	}
	return 0;
}

static int subscribe_ring(const char *run_dir, uint32_t ring_kind,
			  int *ctl_fd_out, int *notify_fd_out, int *ring_fd_out,
			  uint64_t *gen_out)
{
	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return -errno;

	struct sockaddr_un sun;
	memset(&sun, 0, sizeof(sun));
	sun.sun_family = AF_UNIX;
	int n = snprintf(sun.sun_path, sizeof(sun.sun_path), "%s/%s", run_dir, ECHO_MIC_SOCK_NAME);
	if (n <= 0 || (size_t)n >= sizeof(sun.sun_path)) {
		close(fd);
		return -ENAMETOOLONG;
	}
	if (connect(fd, (struct sockaddr *)&sun, sizeof(sun)) < 0) {
		int e = errno;
		close(fd);
		return -e;
	}

	/* Bounded handshake timeout so snd_pcm_open cannot hang forever if echo-micd wedges. */
	struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
	(void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	(void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

	struct {
		echo_mic_msg_hdr_t      h;
		echo_mic_sub_ring_req_t req;
	} msg_out;
	memset(&msg_out, 0, sizeof(msg_out));
	msg_out.h.magic       = ECHO_MIC_MSG_MAGIC;
	msg_out.h.type        = ECHO_MIC_MSG_SUB_RING;
	msg_out.h.payload_len = sizeof(msg_out.req);
	msg_out.h.seq         = 1u;
	msg_out.req.ring_kind = ring_kind;

	int rc = write_exact_sock(fd, &msg_out, sizeof(msg_out));
	if (rc < 0) {
		close(fd);
		return rc;
	}

	struct {
		echo_mic_msg_hdr_t h;
		echo_mic_reply_t   r;
	} pkt;
	memset(&pkt, 0, sizeof(pkt));

	struct iovec iov = { .iov_base = &pkt, .iov_len = sizeof(pkt) };
	union {
		char buf[CMSG_SPACE(sizeof(int) * 2)];
		struct cmsghdr align;
	} cbuf;
	memset(&cbuf, 0, sizeof(cbuf));

	struct msghdr mh;
	memset(&mh, 0, sizeof(mh));
	mh.msg_iov = &iov;
	mh.msg_iovlen = 1;
	mh.msg_control = cbuf.buf;
	mh.msg_controllen = sizeof(cbuf.buf);

	ssize_t r;
	do {
		r = recvmsg(fd, &mh, MSG_CMSG_CLOEXEC);
	} while (r < 0 && errno == EINTR);

	/* Extract any received FDs FIRST so even malformed/truncated replies never leak FDs. */
	int fds[2] = { -1, -1 };
	if (r > 0) {
#if defined(__clang__) || defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsign-compare"
#endif
		for (struct cmsghdr *cm = CMSG_FIRSTHDR(&mh); cm != NULL; cm = CMSG_NXTHDR(&mh, cm)) {
			if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) {
				size_t nfd = (cm->cmsg_len - CMSG_LEN(0)) / sizeof(int);
				int tmp[8];
				if (nfd > 8) nfd = 8;
				memcpy(tmp, CMSG_DATA(cm), nfd * sizeof(int));
				for (size_t k = 0; k < nfd; k++) {
					if (k < 2 && fds[k] < 0)
						fds[k] = tmp[k];
					else if (tmp[k] >= 0)
						close(tmp[k]);
				}
			}
		}
#if defined(__clang__) || defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
	}

	if (r != (ssize_t)sizeof(pkt) || (mh.msg_flags & MSG_CTRUNC) ||
	    pkt.h.magic != ECHO_MIC_MSG_MAGIC || pkt.h.type != ECHO_MIC_MSG_REPLY ||
	    pkt.r.status != ECHO_MIC_OK || fds[0] < 0 || fds[1] < 0) {
		if (fds[0] >= 0) close(fds[0]);
		if (fds[1] >= 0) close(fds[1]);
		close(fd);
		return -EIO;
	}

	/* Clear timeouts after handshake. */
	struct timeval tv0 = { .tv_sec = 0, .tv_usec = 0 };
	(void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv0, sizeof(tv0));
	(void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv0, sizeof(tv0));

	*ctl_fd_out = fd;
	*notify_fd_out = fds[0];
	*ring_fd_out = fds[1];
	*gen_out = pkt.r.daemon_gen;
	return 0;
}

static void drain_notify(int fd)
{
	if (fd < 0)
		return;
	uint64_t val = 0;
	while (read(fd, &val, sizeof(val)) > 0)
		;
}

static int check_daemon_alive(echo_mic_ioplug_t *p)
{
	if (p->dead)
		return -ENODEV;
	if (__atomic_load_n(&p->ring.hdr->daemon_gen, __ATOMIC_ACQUIRE) != p->daemon_gen) {
		p->dead = 1;
		return -ENODEV;
	}
	struct pollfd pfd = { .fd = p->ctl_fd, .events = POLLHUP | POLLERR, .revents = 0 };
	int pr = poll(&pfd, 1, 0);
	if (pr > 0 && (pfd.revents & (POLLHUP | POLLERR | POLLNVAL))) {
		p->dead = 1;
		return -ENODEV;
	}
	return 0;
}

static int ioplug_prepare(snd_pcm_ioplug_t *io)
{
	echo_mic_ioplug_t *p = io->private_data;
	int rc = check_daemon_alive(p);
	if (rc < 0)
		return rc;
	p->running = 0;
	p->consumed_frames = 0;
	p->start_frame = echo_mic_ring_latest(&p->ring) * (uint64_t)p->ring.block_frames;
	drain_notify(p->notify_fd);
	return 0;
}

static int ioplug_start(snd_pcm_ioplug_t *io)
{
	echo_mic_ioplug_t *p = io->private_data;
	int rc = check_daemon_alive(p);
	if (rc < 0)
		return rc;
	p->start_frame = echo_mic_ring_latest(&p->ring) * (uint64_t)p->ring.block_frames;
	p->consumed_frames = 0;
	p->running = 1;
	drain_notify(p->notify_fd);
	return 0;
}

static int ioplug_stop(snd_pcm_ioplug_t *io)
{
	echo_mic_ioplug_t *p = io->private_data;
	p->running = 0;
	drain_notify(p->notify_fd);
	return 0;
}

static int ioplug_sw_params(snd_pcm_ioplug_t *io, snd_pcm_sw_params_t *params)
{
	echo_mic_ioplug_t *p = io->private_data;
	snd_pcm_uframes_t amin = 0;
	if (snd_pcm_sw_params_get_avail_min(params, &amin) == 0 && amin > 0)
		p->avail_min = amin;
	else
		p->avail_min = io->period_size;
	return 0;
}

static snd_pcm_sframes_t ioplug_pointer(snd_pcm_ioplug_t *io)
{
	echo_mic_ioplug_t *p = io->private_data;
	int rc = check_daemon_alive(p);
	if (rc < 0)
		return rc;
	if (!p->running)
		return 0;

	uint64_t latest_blk = echo_mic_ring_latest(&p->ring);
	uint64_t committed = latest_blk * (uint64_t)p->ring.block_frames;
	uint64_t read_pos = p->start_frame + p->consumed_frames;

	if (committed < read_pos)
		return (snd_pcm_sframes_t)(p->consumed_frames % io->buffer_size);

	uint64_t unread = committed - read_pos;
	uint64_t read_blk = read_pos / (uint64_t)p->ring.block_frames;

	/* Detect overrun against BOTH negotiated ALSA buffer_size and physical ring retention. */
	if (unread > (uint64_t)io->buffer_size ||
	    (latest_blk > read_blk && (latest_blk - read_blk) >= (uint64_t)(p->ring.slot_count - 1u))) {
		snd_pcm_ioplug_set_state(io, SND_PCM_STATE_XRUN);
		return -EPIPE;
	}

	uint64_t delta = committed - p->start_frame;
	return (snd_pcm_sframes_t)(delta % (uint64_t)io->buffer_size);
}

static snd_pcm_sframes_t ioplug_transfer(snd_pcm_ioplug_t *io,
					 const snd_pcm_channel_area_t *areas,
					 snd_pcm_uframes_t offset,
					 snd_pcm_uframes_t size)
{
	echo_mic_ioplug_t *p = io->private_data;
	int rc = check_daemon_alive(p);
	if (rc < 0)
		return rc;
	if (!p->running)
		return 0;

	/* Verify interleaved byte-aligned destination area. */
	const uint32_t fb = p->ring.frame_bytes;
	if (!areas || !areas[0].addr || (areas[0].first & 7u) != 0 ||
	    areas[0].step != fb * 8u) {
		return -EINVAL;
	}

	uint8_t *dst_base = (uint8_t *)areas[0].addr + (areas[0].first / 8u) +
			    (size_t)offset * (size_t)fb;

	snd_pcm_uframes_t done = 0;
	while (done < size) {
		uint64_t abs_frame = p->start_frame + p->consumed_frames;
		uint64_t blk = abs_frame / (uint64_t)p->ring.block_frames;
		uint32_t foff = (uint32_t)(abs_frame % (uint64_t)p->ring.block_frames);
		uint32_t chunk = p->ring.block_frames - foff;
		if ((snd_pcm_uframes_t)chunk > (size - done))
			chunk = (uint32_t)(size - done);

		int rr = echo_mic_ring_read_slice(&p->ring, blk, foff, chunk,
						  dst_base + (size_t)done * (size_t)fb, NULL);
		if (rr == 0)
			break;
		if (rr < 0) {
			snd_pcm_ioplug_set_state(io, SND_PCM_STATE_XRUN);
			return -EPIPE;
		}

		done += (snd_pcm_uframes_t)chunk;
		p->consumed_frames += (uint64_t)chunk;
	}
	return (snd_pcm_sframes_t)done;
}

static int ioplug_poll_descriptors_count(snd_pcm_ioplug_t *io)
{
	(void)io;
	return 2;
}

static int ioplug_poll_descriptors(snd_pcm_ioplug_t *io, struct pollfd *pfd, unsigned int space)
{
	echo_mic_ioplug_t *p = io->private_data;
	if (space < 2)
		return -EINVAL;
	pfd[0].fd = p->notify_fd;
	pfd[0].events = POLLIN;
	pfd[0].revents = 0;
	pfd[1].fd = p->ctl_fd;
	pfd[1].events = POLLHUP | POLLERR;
	pfd[1].revents = 0;
	return 2;
}

static int ioplug_poll_revents(snd_pcm_ioplug_t *io, struct pollfd *pfd,
			       unsigned int nfds, unsigned short *revents)
{
	echo_mic_ioplug_t *p = io->private_data;
	*revents = 0;

	if (nfds >= 1 && (pfd[0].revents & POLLIN))
		drain_notify(p->notify_fd);

	if ((nfds >= 2 && (pfd[1].revents & (POLLHUP | POLLERR | POLLNVAL))) ||
	    check_daemon_alive(p) < 0) {
		*revents = POLLERR;
		return 0;
	}
	if (!p->running)
		return 0;

	/* Level-sensitive readiness: check actual unread frames AFTER draining eventfd. */
	uint64_t latest_blk = echo_mic_ring_latest(&p->ring);
	uint64_t committed = latest_blk * (uint64_t)p->ring.block_frames;
	uint64_t read_pos = p->start_frame + p->consumed_frames;
	if (committed < read_pos)
		return 0;

	uint64_t unread = committed - read_pos;
	uint64_t read_blk = read_pos / (uint64_t)p->ring.block_frames;
	if (unread > (uint64_t)io->buffer_size ||
	    (latest_blk > read_blk && (latest_blk - read_blk) >= (uint64_t)(p->ring.slot_count - 1u))) {
		snd_pcm_ioplug_set_state(io, SND_PCM_STATE_XRUN);
		*revents = POLLERR;
		return 0;
	}

	snd_pcm_uframes_t amin = p->avail_min ? p->avail_min : io->period_size;
	if (unread >= (uint64_t)amin)
		*revents = POLLIN;
	return 0;
}

static int ioplug_close(snd_pcm_ioplug_t *io)
{
	echo_mic_ioplug_t *p = io->private_data;
	if (p) {
		echo_mic_ring_reader_close(&p->ring);
		if (p->notify_fd >= 0) close(p->notify_fd);
		if (p->ctl_fd >= 0) close(p->ctl_fd);
		free(p);
	}
	return 0;
}

static const snd_pcm_ioplug_callback_t g_echo_mic_cb = {
	.start                  = ioplug_start,
	.stop                   = ioplug_stop,
	.pointer                = ioplug_pointer,
	.transfer               = ioplug_transfer,
	.close                  = ioplug_close,
	.prepare                = ioplug_prepare,
	.sw_params              = ioplug_sw_params,
	.poll_descriptors_count = ioplug_poll_descriptors_count,
	.poll_descriptors       = ioplug_poll_descriptors,
	.poll_revents           = ioplug_poll_revents,
};

static int set_hw_constraints(echo_mic_ioplug_t *p)
{
	unsigned int access_list[1] = { SND_PCM_ACCESS_RW_INTERLEAVED };
	unsigned int fmt = (p->ring.hdr->format == ECHO_MIC_FMT_S32_LE)
				   ? SND_PCM_FORMAT_S32_LE
				   : SND_PCM_FORMAT_S16_LE;
	unsigned int rate = p->ring.hdr->rate;
	unsigned int ch = p->ring.hdr->channels;
	unsigned int period_bytes = p->ring.block_frames * p->ring.frame_bytes;
	unsigned int max_periods = (p->ring.slot_count > 4u) ? (p->ring.slot_count - 2u) : 2u;

	int err;
	if ((err = snd_pcm_ioplug_set_param_list(&p->io, SND_PCM_IOPLUG_HW_ACCESS, 1, access_list)) < 0 ||
	    (err = snd_pcm_ioplug_set_param_list(&p->io, SND_PCM_IOPLUG_HW_FORMAT, 1, &fmt)) < 0 ||
	    (err = snd_pcm_ioplug_set_param_minmax(&p->io, SND_PCM_IOPLUG_HW_CHANNELS, ch, ch)) < 0 ||
	    (err = snd_pcm_ioplug_set_param_minmax(&p->io, SND_PCM_IOPLUG_HW_RATE, rate, rate)) < 0 ||
	    (err = snd_pcm_ioplug_set_param_minmax(&p->io, SND_PCM_IOPLUG_HW_PERIOD_BYTES,
						   period_bytes, period_bytes)) < 0 ||
	    (err = snd_pcm_ioplug_set_param_minmax(&p->io, SND_PCM_IOPLUG_HW_PERIODS,
						   2u, max_periods)) < 0) {
		return err;
	}
	return 0;
}

__attribute__((visibility("default")))
SND_PCM_PLUGIN_DEFINE_FUNC(echo_mic)
{
	(void)root;
	if (stream != SND_PCM_STREAM_CAPTURE)
		return -EINVAL;

	const char *stream_name = "clean";
	const char *run_dir = ECHO_MIC_RUN_DIR_DEFAULT;

	snd_config_iterator_t i, next;
	snd_config_for_each(i, next, conf) {
		snd_config_t *n = snd_config_iterator_entry(i);
		const char *id = NULL;
		if (snd_config_get_id(n, &id) < 0)
			continue;
		if (strcmp(id, "comment") == 0 || strcmp(id, "type") == 0 || strcmp(id, "hint") == 0)
			continue;
		if (strcmp(id, "stream") == 0) {
			if (snd_config_get_string(n, &stream_name) < 0)
				return -EINVAL;
		} else if (strcmp(id, "run_dir") == 0) {
			if (snd_config_get_string(n, &run_dir) < 0)
				return -EINVAL;
		} else {
			return -EINVAL;
		}
	}

	uint32_t kind = 0;
	if (strcmp(stream_name, "clean") == 0)
		kind = ECHO_MIC_RING_CLEAN;
	else if (strcmp(stream_name, "raw") == 0)
		kind = ECHO_MIC_RING_RAW;
	else
		return -EINVAL;

	echo_mic_ioplug_t *p = calloc(1, sizeof(*p));
	if (!p)
		return -ENOMEM;
	p->ctl_fd = -1;
	p->notify_fd = -1;
	p->ring.fd = -1;

	int ring_fd = -1;
	int err = subscribe_ring(run_dir, kind, &p->ctl_fd, &p->notify_fd, &ring_fd, &p->daemon_gen);
	if (err < 0) {
		free(p);
		return err;
	}

	err = echo_mic_ring_reader_map_fd(&p->ring, ring_fd, kind);
	if (err < 0) {
		close(ring_fd);
		close(p->notify_fd);
		close(p->ctl_fd);
		free(p);
		return err;
	}

	p->io.version      = SND_PCM_IOPLUG_VERSION;
	p->io.name         = "echo64 unified mic";
	p->io.flags        = SND_PCM_IOPLUG_FLAG_LISTED;
	p->io.callback     = &g_echo_mic_cb;
	p->io.private_data = p;

	err = snd_pcm_ioplug_create(&p->io, name, stream, mode);
	if (err < 0) {
		echo_mic_ring_reader_close(&p->ring);
		close(p->notify_fd);
		close(p->ctl_fd);
		free(p);
		return err;
	}

	err = set_hw_constraints(p);
	if (err < 0) {
		snd_pcm_ioplug_delete(&p->io);
		return err;
	}

	*pcmp = p->io.pcm;
	return 0;
}

__attribute__((visibility("default")))
SND_PCM_PLUGIN_SYMBOL(echo_mic);
