/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * echo_mic_client.h — Header-only ctl.sock client: bounded-timeout connect, framed RPC,
 * and SUB_RING (SCM_RIGHTS) subscription. Shared by echo-mic-ctl and the ALSA plugin.
 *
 * All functions return 0 (or an fd) on success and -errno on failure.
 */
#ifndef ECHO_MIC_CLIENT_H
#define ECHO_MIC_CLIENT_H

#include "echo_mic_abi.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <unistd.h>

#define ECHO_MIC_CLIENT_TIMEOUT_S 2

#ifdef MSG_NOSIGNAL
#define ECHO_MIC_SEND_FLAGS MSG_NOSIGNAL
#else
#define ECHO_MIC_SEND_FLAGS 0
#endif

#ifdef MSG_CMSG_CLOEXEC
#define ECHO_MIC_RECVMSG_FLAGS MSG_CMSG_CLOEXEC
#else
#define ECHO_MIC_RECVMSG_FLAGS 0
#endif

static inline void echo_mic_set_cloexec(int fd)
{
	(void)fcntl(fd, F_SETFD, FD_CLOEXEC);
}

/* 0 clears the timeouts (blocking forever). */
static inline void echo_mic_set_timeout(int fd, int seconds)
{
	struct timeval tv = { .tv_sec = seconds, .tv_usec = 0 };
	(void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	(void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

static inline int echo_mic_send_all(int fd, const void *buf, size_t len)
{
	const uint8_t *p = (const uint8_t *)buf;
	while (len > 0) {
		ssize_t w = send(fd, p, len, ECHO_MIC_SEND_FLAGS);
		if (w < 0) {
			if (errno == EINTR)
				continue;
			return -errno;
		}
		if (w == 0)
			return -EPIPE;
		p += w;
		len -= (size_t)w;
	}
	return 0;
}

static inline int echo_mic_recv_all(int fd, void *buf, size_t len)
{
	uint8_t *p = (uint8_t *)buf;
	while (len > 0) {
		ssize_t r = recv(fd, p, len, 0);
		if (r < 0) {
			if (errno == EINTR)
				continue;
			return -errno;
		}
		if (r == 0)
			return -EPIPE;
		p += r;
		len -= (size_t)r;
	}
	return 0;
}

/* Connect to <run_dir>/ctl.sock with close-on-exec and 2 s send/receive timeouts. */
static inline int echo_mic_connect(const char *run_dir)
{
#ifdef SOCK_CLOEXEC
	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
#else
	int fd = socket(AF_UNIX, SOCK_STREAM, 0);
#endif
	if (fd < 0)
		return -errno;
	echo_mic_set_cloexec(fd);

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
	echo_mic_set_timeout(fd, ECHO_MIC_CLIENT_TIMEOUT_S);
	return fd;
}

static inline int echo_mic_send_msg(int fd, uint16_t type, const void *payload, uint32_t len)
{
	echo_mic_msg_hdr_t h = {
		.magic = ECHO_MIC_MSG_MAGIC, .type = type, .flags = 0, .payload_len = len, .seq = 1u,
	};
	int rc = echo_mic_send_all(fd, &h, sizeof(h));
	if (rc == 0 && len > 0)
		rc = echo_mic_send_all(fd, payload, len);
	return rc;
}

static inline int echo_mic_reply_ok(const echo_mic_msg_hdr_t *h, const echo_mic_reply_t *r)
{
	return h->magic == ECHO_MIC_MSG_MAGIC && h->type == ECHO_MIC_MSG_REPLY &&
	       h->payload_len == sizeof(*r);
}

/* One framed request/reply on a connected socket. -EIO = malformed reply; check rep->status. */
static inline int echo_mic_rpc(int fd, uint16_t type, const void *payload, uint32_t len,
			       echo_mic_reply_t *rep)
{
	echo_mic_msg_hdr_t h;
	int rc = echo_mic_send_msg(fd, type, payload, len);
	if (rc == 0)
		rc = echo_mic_recv_all(fd, &h, sizeof(h));
	if (rc == 0 && !echo_mic_reply_ok(&h, rep))
		rc = -EIO;
	if (rc == 0)
		rc = echo_mic_recv_all(fd, rep, sizeof(*rep));
	return rc;
}

/*
 * Subscribe to a ring. On success the caller owns *ctl_fd (keep it open: hangup means
 * the daemon died), *notify_fd (readable per published block), and *ring_fd (read-only).
 * Received fds are always closed on any failure path.
 */
static inline int echo_mic_sub_ring(const char *run_dir, uint32_t ring_kind,
				    int *ctl_fd, int *notify_fd, int *ring_fd)
{
	int fd = echo_mic_connect(run_dir);
	if (fd < 0)
		return fd;

	echo_mic_sub_ring_req_t req = { .ring_kind = ring_kind, .reserved = 0 };
	int rc = echo_mic_send_msg(fd, ECHO_MIC_MSG_SUB_RING, &req, sizeof(req));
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
		r = recvmsg(fd, &mh, ECHO_MIC_RECVMSG_FLAGS);
	} while (r < 0 && errno == EINTR);
	rc = (r < 0) ? -errno : 0;

	/* Collect received fds FIRST so malformed or truncated replies never leak them. */
	int fds[2] = { -1, -1 };
	if (r > 0) {
#if defined(__clang__) || defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsign-compare"
#endif
		for (struct cmsghdr *cm = CMSG_FIRSTHDR(&mh); cm != NULL; cm = CMSG_NXTHDR(&mh, cm)) {
			if (cm->cmsg_level != SOL_SOCKET || cm->cmsg_type != SCM_RIGHTS)
				continue;
			size_t nfd = (cm->cmsg_len - CMSG_LEN(0)) / sizeof(int);
			int tmp[8];
			if (nfd > 8)
				nfd = 8;
			memcpy(tmp, CMSG_DATA(cm), nfd * sizeof(int));
			for (size_t k = 0; k < nfd; k++) {
				if (k < 2 && fds[k] < 0) {
					fds[k] = tmp[k];
					echo_mic_set_cloexec(tmp[k]);
				} else if (tmp[k] >= 0) {
					close(tmp[k]);
				}
			}
		}
#if defined(__clang__) || defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
	}

	if (rc == 0 && (r != (ssize_t)sizeof(pkt) || (mh.msg_flags & MSG_CTRUNC) ||
			!echo_mic_reply_ok(&pkt.h, &pkt.r) || pkt.r.status != ECHO_MIC_OK ||
			fds[0] < 0 || fds[1] < 0))
		rc = -EIO;
	if (rc < 0) {
		if (fds[0] >= 0)
			close(fds[0]);
		if (fds[1] >= 0)
			close(fds[1]);
		close(fd);
		return rc;
	}

	/* The handshake is done; the control socket is only watched for hangup from here on. */
	echo_mic_set_timeout(fd, 0);
	*ctl_fd = fd;
	*notify_fd = fds[0];
	*ring_fd = fds[1];
	return 0;
}

#endif /* ECHO_MIC_CLIENT_H */
