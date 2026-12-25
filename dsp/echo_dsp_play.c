/*
 * echo_dsp_play.c — Board-agnostic ALSA PCM pipe bridge for echo64 (48 kHz and 96 kHz).
 *
 * Reads interleaved S16_LE stereo frames from stdin and writes them to the
 * configured ALSA PCM (default "echo_dsp", routed through the board's ALSA
 * extplug DSP plugin to the hardware DAI). Zero heap allocations in the
 * steady-state playback loop. Scales end-of-stream tail flush automatically
 * (768 frames @ 48 kHz, 1280 frames @ 96 kHz).
 *
 * Usage:
 *   echo-dsp-play [-D echo_dsp] [-r 48000|96000] [-p 768] [-n 4]
 */
#define _POSIX_C_SOURCE 200809L

#include "cannoli_dsp.h"
#include "churro_dsp.h"
#include "crown_dsp.h"

#include <alloca.h>
#include <alsa/asoundlib.h>
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define MAX_PERIOD_FRAMES 4096
#define CHANNELS          2
#define FRAME_BYTES       (CHANNELS * (int)sizeof(int16_t))

/*
 * Zero frames that push the last real sample out of the DSP: framing FIFO
 * (frame - 1) + MBL + FBL look-ahead, rounded up to 256 frames.
 */
#define TAIL_FRAMES(frame, mbl_la, fbl_la) \
	((((frame) - 1 + (mbl_la) + (fbl_la)) + 255) / 256 * 256)
#define TAIL_48K TAIL_FRAMES(CHURRO_DSP_FRAME, CHURRO_DSP_LA, CHURRO_DSP_LA)
#define TAIL_96K TAIL_FRAMES(CANNOLI_DSP_FRAME, CANNOLI_DSP_MBL_LA, CANNOLI_DSP_FBL_LA)
_Static_assert(TAIL_48K == 768, "48 kHz tail flush changed");
_Static_assert(TAIL_FRAMES(CROWN_DSP_FRAME, CROWN_DSP_LA, CROWN_DSP_LA) == TAIL_48K,
               "crown 48 kHz tail flush mismatch");
_Static_assert(TAIL_96K == 1280, "96 kHz tail flush changed");
_Static_assert(TAIL_96K <= MAX_PERIOD_FRAMES, "tail flush exceeds the period buffer");

static int16_t g_buf[MAX_PERIOD_FRAMES * CHANNELS];
static volatile sig_atomic_t g_stop = 0;

static void on_sig(int sig)
{
	(void)sig;
	g_stop = 1;
}

static ssize_t read_full(int fd, uint8_t *dst, size_t n)
{
	size_t got = 0;
	while (got < n) {
		ssize_t r = read(fd, dst + got, n - got);
		if (r < 0) {
			if (errno == EINTR) {
				if (g_stop)
					return (ssize_t)got;
				continue;
			}
			return -1;
		}
		if (r == 0)
			return (ssize_t)got;
		got += (size_t)r;
	}
	return (ssize_t)got;
}

static int write_frames(snd_pcm_t *pcm, const int16_t *p, snd_pcm_uframes_t left)
{
	while (left > 0 && !g_stop) {
		snd_pcm_sframes_t w = snd_pcm_writei(pcm, p, left);
		if (w < 0) {
			if (w == -EINTR)
				continue;
			int rec = snd_pcm_recover(pcm, (int)w, 1);
			if (rec < 0) {
				fprintf(stderr, "echo-dsp-play: writei recover failed: %s\n", snd_strerror(rec));
				return -1;
			}
			continue;
		}
		p += (size_t)w * CHANNELS;
		left -= (snd_pcm_uframes_t)w;
	}
	return 0;
}

static int parse_u32(const char *s, unsigned long *out)
{
	if (!s || *s == '-' || *s == '\0')
		return -1;
	char *end = NULL;
	errno = 0;
	unsigned long v = strtoul(s, &end, 10);
	if (errno != 0 || end == s || *end != '\0')
		return -1;
	*out = v;
	return 0;
}

int main(int argc, char **argv)
{
	const char *dev = "echo_dsp";
	unsigned int want_rate = 48000;
	snd_pcm_uframes_t period = 768;
	unsigned int periods = 4;

	int opt;
	while ((opt = getopt(argc, argv, "D:r:p:n:")) != -1) {
		unsigned long v = 0;
		switch (opt) {
		case 'D': dev = optarg; break;
		case 'r':
			if (parse_u32(optarg, &v) < 0 || v > 192000ul) {
				fprintf(stderr, "echo-dsp-play: invalid rate '%s'\n", optarg);
				return 2;
			}
			want_rate = (unsigned int)v;
			break;
		case 'p':
			if (parse_u32(optarg, &v) < 0 || v > MAX_PERIOD_FRAMES) {
				fprintf(stderr, "echo-dsp-play: invalid period '%s'\n", optarg);
				return 2;
			}
			period = (snd_pcm_uframes_t)v;
			break;
		case 'n':
			if (parse_u32(optarg, &v) < 0 || v > 64ul) {
				fprintf(stderr, "echo-dsp-play: invalid periods '%s'\n", optarg);
				return 2;
			}
			periods = (unsigned int)v;
			break;
		default:
			fprintf(stderr, "usage: echo-dsp-play [-D pcm] [-r rate] [-p period] [-n periods]\n");
			return 2;
		}
	}
	if (period == 0 || period > MAX_PERIOD_FRAMES || periods < 2 || periods > 64 ||
	    want_rate < 8000 || want_rate > 192000) {
		fprintf(stderr, "echo-dsp-play: invalid format rate=%u period=%lu periods=%u\n",
			want_rate, (unsigned long)period, periods);
		return 2;
	}

	/* Install without SA_RESTART so SIGTERM/SIGINT interrupts blocking stdin read(). */
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_sig;
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
	signal(SIGPIPE, SIG_IGN);

	snd_pcm_t *pcm = NULL;
	int err = snd_pcm_open(&pcm, dev, SND_PCM_STREAM_PLAYBACK, 0);
	if (err < 0) {
		fprintf(stderr, "echo-dsp-play: open %s: %s\n", dev, snd_strerror(err));
		return 1;
	}

	snd_pcm_hw_params_t *hw = NULL;
	snd_pcm_hw_params_alloca(&hw);
	snd_pcm_hw_params_any(pcm, hw);

	unsigned int rate = want_rate;
	snd_pcm_uframes_t buf_frames = period * periods;
	if ((err = snd_pcm_hw_params_set_access(pcm, hw, SND_PCM_ACCESS_RW_INTERLEAVED)) < 0 ||
	    (err = snd_pcm_hw_params_set_format(pcm, hw, SND_PCM_FORMAT_S16_LE)) < 0 ||
	    (err = snd_pcm_hw_params_set_channels(pcm, hw, CHANNELS)) < 0 ||
	    (err = snd_pcm_hw_params_set_rate_near(pcm, hw, &rate, NULL)) < 0 ||
	    (err = snd_pcm_hw_params_set_period_size_near(pcm, hw, &period, NULL)) < 0 ||
	    (err = snd_pcm_hw_params_set_buffer_size_near(pcm, hw, &buf_frames)) < 0 ||
	    (err = snd_pcm_hw_params(pcm, hw)) < 0) {
		fprintf(stderr, "echo-dsp-play: hw_params: %s\n", snd_strerror(err));
		snd_pcm_close(pcm);
		return 1;
	}
	if (rate != want_rate) {
		fprintf(stderr, "echo-dsp-play: device negotiated %u Hz, want %u Hz\n", rate, want_rate);
		snd_pcm_close(pcm);
		return 1;
	}

	snd_pcm_sw_params_t *sw = NULL;
	snd_pcm_sw_params_alloca(&sw);
	if (snd_pcm_sw_params_current(pcm, sw) == 0) {
		snd_pcm_sw_params_set_start_threshold(pcm, sw, period);
		snd_pcm_sw_params(pcm, sw);
	}

	if (period > MAX_PERIOD_FRAMES)
		period = MAX_PERIOD_FRAMES;

	if ((err = snd_pcm_prepare(pcm)) < 0) {
		fprintf(stderr, "echo-dsp-play: prepare: %s\n", snd_strerror(err));
		snd_pcm_close(pcm);
		return 1;
	}

	const size_t period_bytes = (size_t)period * FRAME_BYTES;
	int clean_eof = 0;
	int had_audio = 0;
	int rc = 0;
	while (!g_stop) {
		ssize_t n = read_full(STDIN_FILENO, (uint8_t *)g_buf, period_bytes);
		if (n < 0) {
			perror("echo-dsp-play: read");
			rc = 1;
			break;
		}
		if (n == 0) {
			clean_eof = 1;
			break;
		}
		snd_pcm_uframes_t frames = (snd_pcm_uframes_t)(n / FRAME_BYTES);
		if (frames == 0) {
			clean_eof = 1;
			break;
		}
		had_audio = 1;
		if (write_frames(pcm, g_buf, frames) < 0) {
			rc = 1;
			break;
		}
		if ((size_t)n < period_bytes) {
			clean_eof = 1;
			break;
		}
	}

	if (clean_eof && had_audio && !g_stop) {
		/* Flush the DSP framing FIFO and limiter look-ahead before draining ALSA. */
		const snd_pcm_uframes_t flush_frames = (want_rate >= 88200) ? TAIL_96K : TAIL_48K;
		memset(g_buf, 0, (size_t)flush_frames * FRAME_BYTES);
		if (write_frames(pcm, g_buf, flush_frames) == 0)
			snd_pcm_drain(pcm);
		else {
			rc = 1;
			snd_pcm_drop(pcm);
		}
	} else {
		snd_pcm_drop(pcm);
	}
	snd_pcm_close(pcm);
	return rc;
}
