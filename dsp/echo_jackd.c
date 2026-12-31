/*
 * echo_jackd.c — Low-overhead 3.5 mm headphone jack hotplug daemon for crown.
 *
 * Watches SW_HEADPHONE_INSERT via Linux evdev (0% idle CPU via poll()) and
 * switches RT5616 speaker/headphone routing + /run/echo-dsp/state headphone
 * mode atomically on plug/unplug.
 */
#define _POSIX_C_SOURCE 200809L

#include "echo_dsp_ctl.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/i2c-dev.h>
#include <linux/i2c.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t g_stop = 0;

static void on_signal(int sig)
{
	(void)sig;
	g_stop = 1;
}

static void sleep_ms(int ms)
{
	struct timespec ts;
	ts.tv_sec  = ms / 1000;
	ts.tv_nsec = (long)(ms % 1000) * 1000000L;
	while (nanosleep(&ts, &ts) < 0 && errno == EINTR && !g_stop) {}
}

static void run_amixer(const char *ctl, const char *val)
{
	char spec[128];
	snprintf(spec, sizeof(spec), "name=%s", ctl);
	pid_t pid = fork();
	if (pid == 0) {
		int devnull = open("/dev/null", O_WRONLY);
		if (devnull >= 0) {
			dup2(devnull, STDOUT_FILENO);
			dup2(devnull, STDERR_FILENO);
			close(devnull);
		}
		execlp("amixer", "amixer", "-c", "0", "-q", "cset", spec, val, (char *)NULL);
		_exit(127);
	}
	if (pid > 0) {
		int st = 0;
		while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
	}
}

static void set_dsp_headphone(bool plugged)
{
	if (mkdir(ECHO_DSP_STATE_DIR, 0755) < 0 && errno != EEXIST)
		return;
	int fd = open(ECHO_DSP_STATE_PATH, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
	if (fd < 0)
		return;
	while (flock(fd, LOCK_EX) < 0) {
		if (errno != EINTR) {
			close(fd);
			return;
		}
	}
	struct stat st;
	if (fstat(fd, &st) < 0) {
		close(fd);
		return;
	}
	if (st.st_size < (off_t)sizeof(echo_dsp_state_t)) {
		if (ftruncate(fd, (off_t)sizeof(echo_dsp_state_t)) < 0) {
			close(fd);
			return;
		}
	}
	void *p = mmap(NULL, sizeof(echo_dsp_state_t), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (p == MAP_FAILED) {
		close(fd);
		return;
	}
	echo_dsp_state_t *s = (echo_dsp_state_t *)p;
	uint32_t magic = __atomic_load_n(&s->magic, __ATOMIC_RELAXED);
	uint32_t ver   = __atomic_load_n(&s->version, __ATOMIC_RELAXED);
	uint32_t seq   = __atomic_load_n(&s->seq, __ATOMIC_RELAXED);
	if (seq & 1u)
		seq++;

	if (magic != ECHO_DSP_MAGIC || ver != ECHO_DSP_VERSION) {
		echo_dsp_state_t def;
		echo_dsp_state_defaults(&def);
		if (plugged)
			def.flags |= ECHO_DSP_FLAG_HEADPHONE;
		__atomic_store_n(&s->seq, seq + 1u, __ATOMIC_RELAXED);
		__atomic_thread_fence(__ATOMIC_RELEASE);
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
		__atomic_store_n(&s->seq, seq + 2u, __ATOMIC_RELEASE);
	} else {
		uint32_t flags = __atomic_load_n(&s->flags, __ATOMIC_RELAXED);
		uint32_t next  = plugged ? (flags | ECHO_DSP_FLAG_HEADPHONE)
		                         : (flags & ~ECHO_DSP_FLAG_HEADPHONE);
		if (next != flags) {
			__atomic_store_n(&s->seq, seq + 1u, __ATOMIC_RELAXED);
			__atomic_thread_fence(__ATOMIC_RELEASE);
			__atomic_store_n(&s->flags, next, __ATOMIC_RELAXED);
			__atomic_store_n(&s->seq, seq + 2u, __ATOMIC_RELEASE);
		}
	}

	munmap(p, sizeof(echo_dsp_state_t));
	close(fd);
}

/*
 * On crown, the external stereo Class-D amplifier's shutdown/enable pin is
 * wired to RT5616 GPIO1 (RT5616_GPIO_CTRL2, reg 0xc1):
 *   bit 2 (0x0004): GP1_DR_OUT  (1 = output)
 *   bit 1 (0x0002): GP1_OUT_HI  (1 = amp enabled, 0 = shutdown)
 *   bit 0 (0x0001): GP1_P_NOR   (0 = normal polarity)
 * Configure via /dev/i2c-2 so playback works even on kernels whose rt5616
 * codec driver leaves reg 0xc1 at its 0x0000 POR default.
 */
static bool kernel_manages_rt5616_amp(void)
{
	return access("/sys/bus/i2c/devices/2-001b/of_node/realtek,amp-control", F_OK) == 0;
}

static void set_rt5616_amp_gpio1(bool enable)
{
	/* Skip direct I2C writes when the codec driver manages GPIO1 via DAPM (patch 0138). */
	if (kernel_manages_rt5616_amp())
		return;

	int fd = open("/dev/i2c-2", O_RDWR | O_CLOEXEC);
	if (fd < 0)
		return;

	uint8_t reg = 0xc1;
	uint8_t rd[2] = { 0, 0 };
	struct i2c_msg rmsgs[2] = {
		{ .addr = 0x1b, .flags = 0,        .len = 1, .buf = &reg },
		{ .addr = 0x1b, .flags = I2C_M_RD, .len = 2, .buf = rd   },
	};
	struct i2c_rdwr_ioctl_data rdata = { .msgs = rmsgs, .nmsgs = 2 };
	uint16_t val = 0;
	if (ioctl(fd, I2C_RDWR, &rdata) >= 0)
		val = ((uint16_t)rd[0] << 8) | rd[1];

	val = (uint16_t)((val & ~0x0007u) | (enable ? 0x0006u : 0x0004u));

	uint8_t wr[3] = { reg, (uint8_t)(val >> 8), (uint8_t)(val & 0xffu) };
	struct i2c_msg wmsg = { .addr = 0x1b, .flags = 0, .len = 3, .buf = wr };
	struct i2c_rdwr_ioctl_data wdata = { .msgs = &wmsg, .nmsgs = 1 };
	if (ioctl(fd, I2C_RDWR, &wdata) < 0) {
		fprintf(stderr, "echo-jackd: RT5616 GPIO1 write failed: %s\n", strerror(errno));
	}
	close(fd);
}

static void apply_route(bool plugged)
{
	if (plugged) {
		run_amixer("Ext_Speaker_Amp_Switch", "On");
		set_rt5616_amp_gpio1(false);
		run_amixer("LOUT MIX OUTVOL L Switch", "off");
		run_amixer("LOUT MIX OUTVOL R Switch", "off");
		set_dsp_headphone(true);
		run_amixer("HPVOL Playback Switch", "on,on");
		run_amixer("HP Playback Switch", "on,on");
		fprintf(stderr, "echo-jackd: headphones plugged -> speaker muted, HP enabled, DSP headphone mode\n");
	} else {
		run_amixer("HPVOL Playback Switch", "off,off");
		run_amixer("HP Playback Switch", "off,off");
		set_dsp_headphone(false);
		run_amixer("LOUT MIX OUTVOL L Switch", "on");
		run_amixer("LOUT MIX OUTVOL R Switch", "on");
		sleep_ms(250);
		set_rt5616_amp_gpio1(true);
		run_amixer("Ext_Speaker_Amp_Switch", "Off");
		fprintf(stderr, "echo-jackd: headphones unplugged -> HP muted, speaker unmuted, DSP speaker mode\n");
	}
}

static bool test_bit(const unsigned char *bits, int bit)
{
	return (bits[bit / 8] & (1u << (bit % 8))) != 0;
}

static int open_jack_evdev(bool *initial_plugged)
{
	DIR *d = opendir("/dev/input");
	if (!d)
		return -1;
	struct dirent *ent;
	int found_fd = -1;
	while ((ent = readdir(d)) != NULL) {
		if (strncmp(ent->d_name, "event", 5) != 0)
			continue;
		char path[280];
		snprintf(path, sizeof(path), "/dev/input/%s", ent->d_name);
		int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
		if (fd < 0)
			continue;
		unsigned char sw_caps[(SW_MAX / 8) + 1];
		memset(sw_caps, 0, sizeof(sw_caps));
		if (ioctl(fd, EVIOCGBIT(EV_SW, sizeof(sw_caps)), sw_caps) >= 0 &&
		    test_bit(sw_caps, SW_HEADPHONE_INSERT)) {
			unsigned char sw_state[(SW_MAX / 8) + 1];
			memset(sw_state, 0, sizeof(sw_state));
			bool plugged = false;
			if (ioctl(fd, EVIOCGSW(sizeof(sw_state)), sw_state) >= 0)
				plugged = test_bit(sw_state, SW_HEADPHONE_INSERT);
			*initial_plugged = plugged;
			found_fd = fd;
			char name[128] = {0};
			(void)ioctl(fd, EVIOCGNAME(sizeof(name)), name);
			fprintf(stderr, "echo-jackd: watching %s (%s), initial=%d\n",
			        path, name, plugged ? 1 : 0);
			break;
		}
		close(fd);
	}
	closedir(d);
	return found_fd;
}

int main(void)
{
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_signal;
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);

	while (!g_stop) {
		bool plugged = false;
		int fd = open_jack_evdev(&plugged);
		if (fd < 0) {
			sleep_ms(1000);
			continue;
		}

		apply_route(plugged);

		while (!g_stop) {
			struct pollfd pfd = { .fd = fd, .events = POLLIN, .revents = 0 };
			int pr = poll(&pfd, 1, -1);
			if (pr < 0) {
				if (errno == EINTR)
					continue;
				break;
			}
			if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))
				break;

			struct input_event ev[16];
			ssize_t n;
			bool changed = false;
			bool next = plugged;
			while ((n = read(fd, ev, sizeof(ev))) > 0) {
				size_t count = (size_t)n / sizeof(ev[0]);
				for (size_t i = 0; i < count; i++) {
					if (ev[i].type == EV_SW && ev[i].code == SW_HEADPHONE_INSERT) {
						next = (ev[i].value != 0);
						changed = true;
					}
				}
			}
			if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR))
				break;
			if (changed && next != plugged) {
				plugged = next;
				apply_route(plugged);
			}
		}
		close(fd);
		if (!g_stop)
			sleep_ms(500);
	}
	return 0;
}
