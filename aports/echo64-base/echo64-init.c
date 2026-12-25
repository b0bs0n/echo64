// SPDX-License-Identifier: GPL-2.0-only
/*
 * echo64-init.c — Stage-2 static C11 PID 1 supervisor for echo64 Alpine Linux.
 *
 * Replaces the shell PID 1 and per-package respawn loops with a single static
 * binary: early pseudo-FS mounts, in-process /dev/watchdog keepalive, idme MAC
 * extraction + permission lockdown, non-blocking Wi-Fi/DHCP/NTP bring-up,
 * uniform daemon supervision (/etc/echo64/services.d/ and /data/echo64/services.d/
 * .conf) with env_file, hold-file pause and 5 MB log rotation,
 * /data/echo64/boot-ok-_<slot> health stamping, first-boot OTA convergence,
 * and clean /data unmount on reboot/halt/poweroff.
 */
#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif
#ifdef __linux__
#define _GNU_SOURCE
#endif

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#ifdef __linux__
#include <linux/watchdog.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#endif

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

#define E64_MAX_DAEMONS   16
#define E64_MAX_ARGS      14
#define E64_LOG_MAX_BYTES 5000000L

typedef struct {
	char name[48];
	char cmd_buf[384];
	char *argv[E64_MAX_ARGS];
	int argc;
	char cond_exec[128];
	char cond_arg[64];
	char hold_path[128];
	char require_file[128];
	char wait_sock[128];
	char wait_net[32];
	char wait_proc_bin[128];
	char wait_proc_comm[48];
	char wait_file[128];
	int wait_file_sec;
	char data_log[160];
	char log_path[160];
	char env_file[160];
	char tty_dev[64];
	int respawn_sec;
	bool enabled;
	pid_t pid;
	int64_t eligible_since;
	int64_t next_spawn_sec;
} e64_daemon_t;

/* Lowercase, collapse non-[a-z0-9] runs to '-', trim edge '-', cap at 63 chars. */
static void e64_sanitize_hostname(const char *raw, char *out, size_t cap)
{
	if (!out || cap == 0)
		return;
	out[0] = '\0';
	if (!raw)
		return;

	size_t limit = cap - 1 < 63 ? cap - 1 : 63;
	size_t n = 0;
	bool prev_dash = true; /* suppresses leading '-' */

	for (const unsigned char *p = (const unsigned char *)raw; *p && *p != '\n' && *p != '\r'; p++) {
		unsigned char c = *p;
		if (c >= 'A' && c <= 'Z')
			c = (unsigned char)(c - 'A' + 'a');
		if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
			if (n >= limit)
				break;
			out[n++] = (char)c;
			prev_dash = false;
		} else if (!prev_dash) {
			if (n >= limit)
				break;
			out[n++] = '-';
			prev_dash = true;
		}
	}
	while (n > 0 && out[n - 1] == '-')
		n--;
	out[n] = '\0';
}

static bool is_hex_ch(unsigned char c)
{
	return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

/* Format and validate a 12-hex or colon-separated MAC from DT idme properties. */
static bool e64_parse_idme_mac(const char *buf, size_t len, char out[18])
{
	char clean[24];
	size_t n = 0;

	out[0] = '\0';
	if (!buf)
		return false;

	for (size_t i = 0; i < len; i++) {
		unsigned char c = (unsigned char)buf[i];
		if (c == '\0' || c == '\r' || c == '\n' || c == ' ' || c == '\t')
			continue;
		if (n + 1 >= sizeof(clean))
			return false;
		if (c >= 'A' && c <= 'Z')
			c = (unsigned char)(c - 'A' + 'a');
		clean[n++] = (char)c;
	}
	clean[n] = '\0';

	if (n == 12) {
		for (size_t i = 0; i < 12; i++) {
			if (!is_hex_ch((unsigned char)clean[i]))
				return false;
		}
		snprintf(out, 18, "%c%c:%c%c:%c%c:%c%c:%c%c:%c%c",
			 clean[0], clean[1], clean[2], clean[3],
			 clean[4], clean[5], clean[6], clean[7],
			 clean[8], clean[9], clean[10], clean[11]);
	} else if (n == 17) {
		for (size_t i = 0; i < 17; i++) {
			if ((i % 3) == 2) {
				if (clean[i] != ':')
					return false;
			} else if (!is_hex_ch((unsigned char)clean[i])) {
				return false;
			}
		}
		memcpy(out, clean, 18);
	} else {
		return false;
	}

	if (strcmp(out, "00:00:00:00:00:00") == 0 ||
	    strcmp(out, "ff:ff:ff:ff:ff:ff") == 0) {
		out[0] = '\0';
		return false;
	}
	return true;
}

static uint32_t e64_idme_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static bool e64_idme_table_valid(const uint8_t *buf, size_t len)
{
	if (!buf || len < 24u || memcmp(buf, "beefdeed", 8u) != 0)
		return false;
	uint32_t item_num = e64_idme_le32(buf + 20u);
	if (item_num == 0u || item_num > 256u)
		return false;
	size_t pos = 24u;
	for (uint32_t i = 0; i < item_num; i++) {
		if (pos > len || len - pos < 28u)
			return false;
		uint32_t isize = e64_idme_le32(buf + pos + 16u);
		pos += 28u;
		if (isize > len - pos)
			return false;
		pos += isize;
	}
	return true;
}

/*
 * Parse a binary IDME v2 ("beefdeed") table for a named item.
 * Layout: header = magic[8] + version[12] + u32 item_num (24 B),
 * followed by item_num entries of name[16] + u32 size + u32 exportable +
 * u32 permission (28 B) + data[size].
 */
static bool e64_parse_idme_blob(const uint8_t *buf, size_t len, const char *name,
				char *out, size_t cap)
{
	if (out && cap > 0)
		out[0] = '\0';
	if (!buf || !name || !name[0] || !out || cap == 0 || len < 24u)
		return false;
	size_t nlen = strlen(name);
	if (nlen > 16u)
		return false;

	size_t base = len;
	for (size_t off = 0; off + 24u <= len; off += 512u) {
		if (e64_idme_table_valid(buf + off, len - off)) {
			base = off;
			break;
		}
	}
	if (base == len)
		return false;

	uint32_t item_num = e64_idme_le32(buf + base + 20u);
	size_t pos = base + 24u;
	for (uint32_t i = 0; i < item_num; i++) {
		if (pos > len || len - pos < 28u)
			return false;
		const char *iname = (const char *)(buf + pos);
		uint32_t isize = e64_idme_le32(buf + pos + 16u);
		pos += 28u;
		if (isize > len - pos)
			return false;

		size_t inlen = 0;
		while (inlen < 16u && iname[inlen] != '\0')
			inlen++;
		if (inlen == nlen && memcmp(iname, name, nlen) == 0) {
			size_t cp = isize;
			while (cp > 0 && buf[pos + cp - 1u] == '\0')
				cp--;
			if (cp >= cap)
				cp = cap - 1u;
			if (cp > 0)
				memcpy(out, buf + pos, cp);
			out[cp] = '\0';
			return cp > 0;
		}
		pos += isize;
	}
	return false;
}

static ssize_t e64_pread_full(int fd, uint8_t *buf, size_t len, off_t off)
{
	size_t got = 0;
	while (got < len) {
		ssize_t n = pread(fd, buf + got, len - got, off + (off_t)got);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return got > 0 ? (ssize_t)got : -1;
		}
		if (n == 0)
			break;
		got += (size_t)n;
	}
	return (ssize_t)got;
}

static void e64_read_idme_from_blkdev(const char *path, char wifi_mac[18], char bt_mac[18])
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return;

	uint8_t *buf = malloc(65536u);
	uint8_t *cand = malloc(65536u);
	if (!buf || !cand) {
		free(buf);
		free(cand);
		close(fd);
		return;
	}

	/* Scan up to 4 MiB on 512-byte sector boundaries for a valid IDME v2 table. */
	bool found = false;
	for (off_t off = 0; off < 4 * 1024 * 1024 && !found; off += 65536) {
		ssize_t n = e64_pread_full(fd, buf, 65536u, off);
		if (n < 24)
			break;
		for (size_t i = 0; i + 24u <= (size_t)n; i += 512u) {
			if (memcmp(buf + i, "beefdeed", 8u) != 0)
				continue;
			uint32_t cnt = e64_idme_le32(buf + i + 20u);
			if (cnt == 0u || cnt > 256u)
				continue;
			ssize_t cn = e64_pread_full(fd, cand, 65536u, off + (off_t)i);
			if (cn < 24 || !e64_idme_table_valid(cand, (size_t)cn))
				continue;

			char val[64];
			if (!wifi_mac[0]) {
				static const char * const wkeys[] = {
					"mac_addr", "wifi_mac_addr", "wifi_mac"
				};
				for (size_t k = 0; k < sizeof(wkeys) / sizeof(wkeys[0]); k++) {
					if (e64_parse_idme_blob(cand, (size_t)cn, wkeys[k], val,
								sizeof(val)) &&
					    e64_parse_idme_mac(val, strlen(val), wifi_mac))
						break;
				}
			}
			if (!bt_mac[0] &&
			    e64_parse_idme_blob(cand, (size_t)cn, "bt_mac_addr", val,
						sizeof(val))) {
				(void)e64_parse_idme_mac(val, strlen(val), bt_mac);
			}
			found = true;
			break;
		}
	}

	free(cand);
	free(buf);
	close(fd);
}

static bool e64_ota_commit_due(bool *ota_committed, int64_t next_commit_sec, int64_t now,
			       bool has_slot_state, bool has_ota_bin)
{
	if (*ota_committed)
		return false;
	if (!has_slot_state || !has_ota_bin) {
		*ota_committed = true;
		return false;
	}
	return now >= next_commit_sec;
}

static void e64_ota_commit_record(bool *ota_committed, int64_t *next_commit_sec, int64_t now,
				  int rc)
{
	if (rc == 0)
		*ota_committed = true;
	else
		*next_commit_sec = now + 10;
}

static bool e64_route_buf_has_default(const char *buf)
{
	if (!buf)
		return false;
	const char *line = strchr(buf, '\n');
	if (!line)
		return false;
	line++;

	while (*line) {
		const char *eol = strchr(line, '\n');
		char row[256];
		size_t rlen = eol ? (size_t)(eol - line) : strlen(line);
		if (rlen >= sizeof(row))
			rlen = sizeof(row) - 1;
		memcpy(row, line, rlen);
		row[rlen] = '\0';

		char iface[32];
		unsigned long dest = 1, gw = 0, flags = 0;
		if (sscanf(row, "%31s %lx %lx %lx", iface, &dest, &gw, &flags) == 4) {
			if (dest == 0 && (flags & 0x1UL))
				return true;
		}
		if (!eol)
			break;
		line = eol + 1;
	}
	return false;
}

static bool e64_has_default_route(const char *route_path)
{
	int fd = open(route_path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return false;
	char buf[4096];
	ssize_t n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0)
		return false;
	buf[n] = '\0';
	return e64_route_buf_has_default(buf);
}

static int e64_split_cmd(e64_daemon_t *d)
{
	d->argc = 0;
	char *p = d->cmd_buf;
	while (*p) {
		while (*p == ' ' || *p == '\t')
			*p++ = '\0';
		if (!*p)
			break;
		if (d->argc + 2 >= E64_MAX_ARGS)
			return -1;
		d->argv[d->argc++] = p;
		while (*p && *p != ' ' && *p != '\t')
			p++;
	}
	d->argv[d->argc] = NULL;
	return d->argc > 0 ? 0 : -1;
}

static void trim_ws(char *s)
{
	size_t n = strlen(s);
	while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' ' || s[n - 1] == '\t'))
		s[--n] = '\0';
}

static bool e64_write_all(int fd, const void *buf, size_t len)
{
	const unsigned char *p = (const unsigned char *)buf;
	for (size_t off = 0; off < len;) {
		ssize_t n = write(fd, p + off, len - off);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return false;
		}
		if (n == 0)
			return false;
		off += (size_t)n;
	}
	return true;
}

static void e64_symlink_ignore(const char *target, const char *linkpath)
{
	if (symlink(target, linkpath) != 0)
		(void)0;
}

static bool e64_copy_str(char *dst, size_t cap, const char *src)
{
	return snprintf(dst, cap, "%s", src) < (int)cap;
}

static int e64_parse_service_conf(const char *path, e64_daemon_t *d)
{
	FILE *fp = fopen(path, "r");
	if (!fp)
		return -1;

	memset(d, 0, sizeof(*d));
	d->respawn_sec = 2;
	d->enabled = true;

	const char *base = strrchr(path, '/');
	base = base ? base + 1 : path;
	snprintf(d->name, sizeof(d->name), "%s", base);
	char *dot = strrchr(d->name, '.');
	if (dot)
		*dot = '\0';

	char line[512];
	while (fgets(line, sizeof(line), fp)) {
		trim_ws(line);
		char *s = line;
		while (*s == ' ' || *s == '\t')
			s++;
		if (*s == '\0' || *s == '#')
			continue;
		char *eq = strchr(s, '=');
		if (!eq) {
			fclose(fp);
			return -1;
		}
		*eq = '\0';
		const char *k = s;
		const char *v = eq + 1;

		if (strcmp(k, "cmd") == 0) {
			if (!e64_copy_str(d->cmd_buf, sizeof(d->cmd_buf), v)) {
				fclose(fp);
				return -1;
			}
		} else if (strcmp(k, "arg_if_exec") == 0) {
			const char *col = strchr(v, ':');
			if (!col || (size_t)(col - v) >= sizeof(d->cond_exec) ||
			    !e64_copy_str(d->cond_arg, sizeof(d->cond_arg), col + 1)) {
				fclose(fp);
				return -1;
			}
			memcpy(d->cond_exec, v, (size_t)(col - v));
			d->cond_exec[col - v] = '\0';
		} else if (strcmp(k, "hold") == 0) {
			if (!e64_copy_str(d->hold_path, sizeof(d->hold_path), v)) {
				fclose(fp);
				return -1;
			}
		} else if (strcmp(k, "require_file") == 0) {
			if (!e64_copy_str(d->require_file, sizeof(d->require_file), v)) {
				fclose(fp);
				return -1;
			}
		} else if (strcmp(k, "wait_sock") == 0) {
			if (!e64_copy_str(d->wait_sock, sizeof(d->wait_sock), v)) {
				fclose(fp);
				return -1;
			}
		} else if (strcmp(k, "wait_net") == 0) {
			if (!e64_copy_str(d->wait_net, sizeof(d->wait_net), v)) {
				fclose(fp);
				return -1;
			}
		} else if (strcmp(k, "wait_proc") == 0) {
			const char *col = strchr(v, ':');
			if (!col || (size_t)(col - v) >= sizeof(d->wait_proc_bin) ||
			    !e64_copy_str(d->wait_proc_comm, sizeof(d->wait_proc_comm), col + 1)) {
				fclose(fp);
				return -1;
			}
			memcpy(d->wait_proc_bin, v, (size_t)(col - v));
			d->wait_proc_bin[col - v] = '\0';
		} else if (strcmp(k, "wait_file") == 0) {
			const char *col = strchr(v, ':');
			if (col) {
				size_t plen = (size_t)(col - v);
				if (plen >= sizeof(d->wait_file)) {
					fclose(fp);
					return -1;
				}
				memcpy(d->wait_file, v, plen);
				d->wait_file[plen] = '\0';
				d->wait_file_sec = atoi(col + 1);
				if (d->wait_file_sec < 0)
					d->wait_file_sec = 0;
			} else {
				if (!e64_copy_str(d->wait_file, sizeof(d->wait_file), v)) {
					fclose(fp);
					return -1;
				}
				d->wait_file_sec = 10;
			}
		} else if (strcmp(k, "data_log") == 0) {
			if (!e64_copy_str(d->data_log, sizeof(d->data_log), v)) {
				fclose(fp);
				return -1;
			}
		} else if (strcmp(k, "log") == 0) {
			if (!e64_copy_str(d->log_path, sizeof(d->log_path), v)) {
				fclose(fp);
				return -1;
			}
		} else if (strcmp(k, "env_file") == 0) {
			if (!e64_copy_str(d->env_file, sizeof(d->env_file), v)) {
				fclose(fp);
				return -1;
			}
		} else if (strcmp(k, "respawn_sec") == 0) {
			d->respawn_sec = atoi(v);
			if (d->respawn_sec < 1)
				d->respawn_sec = 1;
		} else {
			fclose(fp);
			return -1;
		}
	}
	fclose(fp);
	return e64_split_cmd(d);
}

static int e64_mkdir_p(const char *dir, mode_t mode)
{
	char tmp[PATH_MAX];
	if (snprintf(tmp, sizeof(tmp), "%s", dir) >= (int)sizeof(tmp))
		return -1;
	for (char *p = tmp + 1; *p; p++) {
		if (*p == '/') {
			*p = '\0';
			if (mkdir(tmp, mode) != 0 && errno != EEXIST)
				return -1;
			*p = '/';
		}
	}
	if (mkdir(tmp, mode) != 0 && errno != EEXIST)
		return -1;
	return 0;
}

static void e64_utc_iso8601(char out[32])
{
	time_t now = time(NULL);
	struct tm tm_utc;
	gmtime_r(&now, &tm_utc);
	strftime(out, 32, "%Y-%m-%dT%H:%M:%SZ", &tm_utc);
}

static int e64_prepare_log_file(const char *data_root, const char *data_log,
				const char *fallback_log, const char *svc_name,
				bool stamp_banner, char chosen_out[PATH_MAX])
{
	const char *target = fallback_log;
	if (data_log && data_log[0] && data_root && access(data_root, W_OK) == 0) {
		char parent[PATH_MAX];
		snprintf(parent, sizeof(parent), "%s", data_log);
		char *slash = strrchr(parent, '/');
		if (slash && slash != parent) {
			*slash = '\0';
			if (e64_mkdir_p(parent, 0755) == 0)
				target = data_log;
		}
	}
	if (!target || !target[0]) {
		if (chosen_out)
			chosen_out[0] = '\0';
		return -1;
	}
	if (chosen_out)
		snprintf(chosen_out, PATH_MAX, "%s", target);

	struct stat st;
	if (stat(target, &st) == 0 && st.st_size > E64_LOG_MAX_BYTES) {
		char rot[PATH_MAX];
		if (snprintf(rot, sizeof(rot), "%s.1", target) < (int)sizeof(rot) &&
		    rename(target, rot) == 0)
			(void)chmod(rot, 0600);
	}

	int fd = open(target, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
	if (fd < 0)
		return -1;
	(void)fchmod(fd, 0600);

	if (stamp_banner && svc_name && svc_name[0]) {
		char ts[32], msg[160];
		e64_utc_iso8601(ts);
		int len = snprintf(msg, sizeof(msg), "echo64-init: starting %s at %s\n", svc_name, ts);
		if (len > 0) {
			size_t wlen = (size_t)len < sizeof(msg) ? (size_t)len : sizeof(msg) - 1;
			(void)e64_write_all(fd, msg, wlen);
		}
	}
	return fd;
}

static void e64_lockdown_tree_perms(const char *path)
{
	struct stat st;
	if (lstat(path, &st) != 0 || S_ISLNK(st.st_mode))
		return;

	(void)chmod(path, st.st_mode & (mode_t)~0077);
	if (!S_ISDIR(st.st_mode))
		return;

	DIR *dp = opendir(path);
	if (!dp)
		return;
	struct dirent *de;
	while ((de = readdir(dp)) != NULL) {
		if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
			continue;
		char child[PATH_MAX];
		if (snprintf(child, sizeof(child), "%s/%s", path, de->d_name) < (int)sizeof(child))
			e64_lockdown_tree_perms(child);
	}
	closedir(dp);
}

static void e64_setup_wpa_paths(const char *run_dir, const char *etc_conf, const char *data_conf)
{
	char wpa_dir[PATH_MAX], wpa_alias[PATH_MAX];
	if (run_dir && run_dir[0] &&
	    snprintf(wpa_dir, sizeof(wpa_dir), "%s/wpa", run_dir) < (int)sizeof(wpa_dir) &&
	    snprintf(wpa_alias, sizeof(wpa_alias), "%s/wpa_supplicant", run_dir) < (int)sizeof(wpa_alias)) {
		(void)e64_mkdir_p(wpa_dir, 0700);
		(void)chmod(wpa_dir, 0700);
		(void)rmdir(wpa_alias);
		(void)unlink(wpa_alias);
		e64_symlink_ignore(wpa_dir, wpa_alias);
	}

	/* Point /etc/wpa_supplicant/wpa_supplicant.conf at persistent userdata so
	 * echod's wifi.Join/Forget + `wpa_cli reconfigure` reload and persist live. */
	if (etc_conf && etc_conf[0] && data_conf && data_conf[0] && access(data_conf, R_OK) == 0) {
		(void)unlink(etc_conf);
		e64_symlink_ignore(data_conf, etc_conf);
	}
}

static int cmp_str(const void *a, const void *b)
{
	const char * const *sa = a;
	const char * const *sb = b;
	return strcmp(*sa, *sb);
}

static int list_dir_sorted(const char *dir, const char *suffix, char *out[], int max_items)
{
	DIR *dp = opendir(dir);
	if (!dp)
		return 0;
	size_t slen = strlen(suffix);
	int n = 0;
	struct dirent *de;
	while ((de = readdir(dp)) != NULL && n < max_items) {
		size_t len = strlen(de->d_name);
		if (len <= slen || strcmp(de->d_name + len - slen, suffix) != 0)
			continue;
		char full[PATH_MAX];
		if (snprintf(full, sizeof(full), "%s/%s", dir, de->d_name) < (int)sizeof(full)) {
			char *dup = strdup(full);
			if (dup)
				out[n++] = dup;
		}
	}
	closedir(dp);
	if (n > 1)
		qsort(out, (size_t)n, sizeof(out[0]), cmp_str);
	return n;
}

static bool e64_is_valid_env_key(const char *k)
{
	if (!k || !k[0])
		return false;
	unsigned char c0 = (unsigned char)k[0];
	if (!((c0 >= 'A' && c0 <= 'Z') || (c0 >= 'a' && c0 <= 'z') || c0 == '_'))
		return false;
	for (const unsigned char *p = (const unsigned char *)k + 1; *p; p++) {
		if (!((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') ||
		      (*p >= '0' && *p <= '9') || *p == '_'))
			return false;
	}
	return true;
}

static void e64_apply_env_file(const char *path)
{
	if (!path || !path[0])
		return;
	FILE *fp = fopen(path, "r");
	if (!fp)
		return;
	char line[1024];
	while (fgets(line, sizeof(line), fp)) {
		trim_ws(line);
		char *s = line;
		while (*s == ' ' || *s == '\t')
			s++;
		if (*s == '\0' || *s == '#')
			continue;
		if (strncmp(s, "export", 6) == 0 && (s[6] == ' ' || s[6] == '\t')) {
			s += 6;
			while (*s == ' ' || *s == '\t')
				s++;
		}
		char *eq = strchr(s, '=');
		if (!eq)
			continue;
		*eq = '\0';
		trim_ws(s);
		if (!e64_is_valid_env_key(s))
			continue;
		char *v = eq + 1;
		while (*v == ' ' || *v == '\t')
			v++;
		size_t vlen = strlen(v);
		if (vlen >= 2 && ((v[0] == '"' && v[vlen - 1] == '"') ||
				  (v[0] == '\'' && v[vlen - 1] == '\''))) {
			v[vlen - 1] = '\0';
			v++;
		}
		(void)setenv(s, v, 1);
	}
	fclose(fp);
}

static void e64_load_service_confs(const char *dir, e64_daemon_t daemons[],
				   int *n_daemons, int max_daemons)
{
	char *confs[E64_MAX_DAEMONS];
	int nc = list_dir_sorted(dir, ".conf", confs, E64_MAX_DAEMONS);
	for (int i = 0; i < nc; i++) {
		e64_daemon_t parsed;
		if (e64_parse_service_conf(confs[i], &parsed) == 0) {
			int slot = -1;
			for (int j = 0; j < *n_daemons; j++) {
				if (strcmp(daemons[j].name, parsed.name) == 0) {
					slot = j;
					break;
				}
			}
			if (slot < 0 && *n_daemons < max_daemons) {
				slot = (*n_daemons)++;
			}
			if (slot >= 0) {
				daemons[slot] = parsed;
				/* Rebase argv pointers so they reference daemons[slot].cmd_buf. */
				for (int k = 0; k < parsed.argc; k++) {
					daemons[slot].argv[k] =
						daemons[slot].cmd_buf + (parsed.argv[k] - parsed.cmd_buf);
				}
				daemons[slot].argv[parsed.argc] = NULL;
			}
		}
		free(confs[i]);
	}
}

#ifndef ECHO64_INIT_TEST

static volatile sig_atomic_t g_shutdown_sig = 0;

static void on_shutdown_sig(int sig)
{
	if (!g_shutdown_sig)
		g_shutdown_sig = sig;
}

static void on_sigchld(int sig)
{
	(void)sig;
}

static int64_t mono_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + (int64_t)(ts.tv_nsec / 1000000L);
}

static int64_t mono_sec(void)
{
	return mono_ms() / 1000;
}

static void reset_child_signals(void)
{
	sigset_t empty;
	sigemptyset(&empty);
	sigprocmask(SIG_SETMASK, &empty, NULL);
	signal(SIGTERM, SIG_DFL);
	signal(SIGINT, SIG_DFL);
	signal(SIGUSR1, SIG_DFL);
	signal(SIGUSR2, SIG_DFL);
	signal(SIGCHLD, SIG_DFL);
	signal(SIGPIPE, SIG_DFL);
}

static bool is_chardev(const char *path)
{
	struct stat st;
	return stat(path, &st) == 0 && S_ISCHR(st.st_mode);
}

static bool is_sock(const char *path)
{
	struct stat st;
	return stat(path, &st) == 0 && S_ISSOCK(st.st_mode);
}

static ssize_t read_small_file(const char *path, char *buf, size_t cap)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	ssize_t n = read(fd, buf, cap - 1);
	close(fd);
	if (n < 0)
		return -1;
	buf[n] = '\0';
	return n;
}

#ifdef __linux__
static void write_sysctl(const char *path, const char *val)
{
	int fd = open(path, O_WRONLY | O_CLOEXEC);
	if (fd < 0)
		return;
	(void)e64_write_all(fd, val, strlen(val));
	close(fd);
}
#endif

static int write_small_file(const char *path, const char *data, mode_t mode, bool do_sync)
{
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
	if (fd < 0)
		return -1;
	bool ok = e64_write_all(fd, data, strlen(data));
	if (ok && do_sync)
		ok = (fsync(fd) == 0);
	close(fd);
	return ok ? 0 : -1;
}

static void copy_file_0600(const char *src, const char *dst)
{
	char buf[4096];
	int sfd = open(src, O_RDONLY | O_CLOEXEC);
	if (sfd < 0)
		return;
	char tmp[PATH_MAX];
	if (snprintf(tmp, sizeof(tmp), "%s.tmp", dst) >= (int)sizeof(tmp)) {
		close(sfd);
		return;
	}
	int dfd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (dfd < 0) {
		close(sfd);
		return;
	}
	(void)fchmod(dfd, 0600);
	bool ok = true;
	for (;;) {
		ssize_t n = read(sfd, buf, sizeof(buf));
		if (n < 0) {
			if (errno == EINTR)
				continue;
			ok = false;
			break;
		}
		if (n == 0)
			break;
		if (!e64_write_all(dfd, buf, (size_t)n)) {
			ok = false;
			break;
		}
	}
	if (ok)
		ok = (fsync(dfd) == 0);
	close(dfd);
	close(sfd);
	if (ok)
		(void)rename(tmp, dst);
	else
		(void)unlink(tmp);
}

static bool find_in_path(const char *prog, char out[PATH_MAX])
{
	if (strchr(prog, '/')) {
		if (access(prog, X_OK) == 0) {
			snprintf(out, PATH_MAX, "%s", prog);
			return true;
		}
		return false;
	}
	static const char * const dirs[] = {
		"/usr/local/sbin", "/usr/local/bin",
		"/usr/sbin", "/usr/bin", "/sbin", "/bin"
	};
	for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
		if (snprintf(out, PATH_MAX, "%s/%s", dirs[i], prog) < PATH_MAX &&
		    access(out, X_OK) == 0)
			return true;
	}
	return false;
}

static void feed_watchdog(int fd);

static int run_cmd_sync(char *const argv[], const char *log_file, int timeout_ms, int wdt_fd)
{
	char resolved[PATH_MAX];
	if (!find_in_path(argv[0], resolved))
		return -1;

	pid_t pid = fork();
	if (pid < 0)
		return -1;
	if (pid == 0) {
		reset_child_signals();
		int fd = -1;
		if (log_file)
			fd = open(log_file, O_WRONLY | O_CREAT | O_APPEND, 0600);
		if (fd < 0)
			fd = open("/dev/null", O_RDWR);
		if (fd >= 0) {
			dup2(fd, STDOUT_FILENO);
			dup2(fd, STDERR_FILENO);
			if (fd > STDERR_FILENO)
				close(fd);
		}
		execv(resolved, argv);
		_exit(127);
	}

	int64_t deadline = timeout_ms > 0 ? mono_ms() + timeout_ms : 0;
	int64_t next_wdt = mono_ms() + 1000;
	feed_watchdog(wdt_fd);
	for (;;) {
		int st = 0;
		pid_t r = waitpid(pid, &st, WNOHANG);
		if (r == pid)
			return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
		if (r < 0 && errno != EINTR)
			return -1;
		int64_t now = mono_ms();
		if (now >= next_wdt) {
			feed_watchdog(wdt_fd);
			next_wdt = now + 1000;
		}
		if (timeout_ms > 0 && now >= deadline) {
			kill(pid, SIGKILL);
			/*
			 * Reap briefly without blocking indefinitely: a child
			 * stuck in uninterruptible sleep (D state, e.g. on an
			 * SDIO/MCU timeout) ignores SIGKILL until the kernel
			 * returns. Returning lets PID 1 keep petting the
			 * watchdog and bring up /dev/ttyGS0; the main loop's
			 * waitpid(-1, WNOHANG) reaps it once it unwinds.
			 */
			for (int i = 0; i < 10; i++) {
				if (waitpid(pid, NULL, WNOHANG) != 0)
					break;
				struct timespec ts = { .tv_sec = 0, .tv_nsec = 20000000L };
				nanosleep(&ts, NULL);
			}
			feed_watchdog(wdt_fd);
			return -1;
		}
		struct timespec ts = { .tv_sec = 0, .tv_nsec = 20000000L };
		nanosleep(&ts, NULL);
	}
}

static void spawn_detached(char *const argv[])
{
	char resolved[PATH_MAX];
	if (!find_in_path(argv[0], resolved))
		return;
	pid_t pid = fork();
	if (pid == 0) {
		reset_child_signals();
		int fd = open("/dev/null", O_RDWR);
		if (fd >= 0) {
			dup2(fd, STDIN_FILENO);
			dup2(fd, STDOUT_FILENO);
			dup2(fd, STDERR_FILENO);
			if (fd > STDERR_FILENO)
				close(fd);
		}
		execv(resolved, argv);
		_exit(127);
	}
}

static bool proc_comm_running(const char *comm, int sig_to_send)
{
	DIR *dp = opendir("/proc");
	if (!dp)
		return false;
	bool found = false;
	pid_t self = getpid();
	struct dirent *de;

	while ((de = readdir(dp)) != NULL) {
		if (!isdigit((unsigned char)de->d_name[0]))
			continue;
		pid_t pid = (pid_t)atoi(de->d_name);
		if (pid <= 1 || pid == self)
			continue;
		char p[64], buf[64];
		snprintf(p, sizeof(p), "/proc/%d/comm", (int)pid);
		if (read_small_file(p, buf, sizeof(buf)) <= 0)
			continue;
		trim_ws(buf);
		if (strcmp(buf, comm) == 0) {
			found = true;
			if (sig_to_send > 0)
				(void)kill(pid, sig_to_send);
		}
	}
	closedir(dp);
	return found;
}

#ifdef __linux__
static bool is_mounted(const char *target)
{
	FILE *fp = fopen("/proc/mounts", "r");
	if (!fp)
		return false;
	char dev[128], mnt[256];
	bool found = false;
	char line[512];
	while (fgets(line, sizeof(line), fp)) {
		if (sscanf(line, "%127s %255s", dev, mnt) == 2 && strcmp(mnt, target) == 0) {
			found = true;
			break;
		}
	}
	fclose(fp);
	return found;
}

static void ensure_mount(const char *src, const char *target, const char *fstype,
			 unsigned long flags, const char *data)
{
	(void)e64_mkdir_p(target, 0755);
	if (!is_mounted(target))
		(void)mount(src, target, fstype, flags, data);
}

static void bring_up_lo(void)
{
	int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (s < 0)
		return;
	struct ifreq ifr;
	memset(&ifr, 0, sizeof(ifr));
	snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "lo");
	if (ioctl(s, SIOCGIFFLAGS, &ifr) == 0) {
		ifr.ifr_flags |= (short)(IFF_UP | IFF_RUNNING);
		(void)ioctl(s, SIOCSIFFLAGS, &ifr);
	}
	close(s);
}

static bool iface_has_ipv4(const char *ifname)
{
	int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (s < 0)
		return false;
	struct ifreq ifr;
	memset(&ifr, 0, sizeof(ifr));
	snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", ifname);
	bool ok = false;
	if (ioctl(s, SIOCGIFADDR, &ifr) == 0) {
		struct sockaddr_in *sin = (struct sockaddr_in *)&ifr.ifr_addr;
		ok = sin->sin_addr.s_addr != 0;
	}
	close(s);
	return ok;
}

static int open_watchdog(void)
{
	/* Hand over cleanly from stage-1 initramfs BusyBox watchdog if running. */
	if (proc_comm_running("watchdog", SIGTERM)) {
		for (int i = 0; i < 15; i++) {
			struct timespec ts = { .tv_sec = 0, .tv_nsec = 20000000L };
			nanosleep(&ts, NULL);
			while (waitpid(-1, NULL, WNOHANG) > 0) {}
			if (!proc_comm_running("watchdog", 0))
				break;
		}
	}
	int fd = open("/dev/watchdog", O_WRONLY | O_CLOEXEC);
	if (fd >= 0) {
		int timeout = 30;
		(void)ioctl(fd, WDIOC_SETTIMEOUT, &timeout);
		(void)ioctl(fd, WDIOC_KEEPALIVE, 0);
	}
	return fd;
}

static void feed_watchdog(int fd)
{
	if (fd >= 0 && ioctl(fd, WDIOC_KEEPALIVE, 0) != 0)
		(void)e64_write_all(fd, "\0", 1);
}
#else
static void feed_watchdog(int fd)
{
	(void)fd;
}
#endif

static void ensure_busybox_applets(void)
{
	/* Fast path: echo64-ota populates all BusyBox symlinks into SquashFS at build time. */
	if (access("/bin/grep", X_OK) == 0 && access("/usr/bin/env", X_OK) == 0)
		return;
	if (access("/bin/busybox", X_OK) != 0)
		return;

	int pfd[2];
	if (pipe(pfd) != 0)
		return;
	pid_t pid = fork();
	if (pid < 0) {
		close(pfd[0]);
		close(pfd[1]);
		return;
	}
	if (pid == 0) {
		reset_child_signals();
		close(pfd[0]);
		dup2(pfd[1], STDOUT_FILENO);
		close(pfd[1]);
		execl("/bin/busybox", "busybox", "--list-full", (char *)NULL);
		_exit(127);
	}
	close(pfd[1]);
	FILE *fp = fdopen(pfd[0], "r");
	if (fp) {
		char line[128], dst[160];
		struct stat st;
		while (fgets(line, sizeof(line), fp)) {
			trim_ws(line);
			if (!line[0])
				continue;
			snprintf(dst, sizeof(dst), "/%s", line);
			if (lstat(dst, &st) != 0)
				e64_symlink_ignore("/bin/busybox", dst);
		}
		fclose(fp);
	} else {
		close(pfd[0]);
	}
	while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
}

static void strip_avahi_static_services(void)
{
	DIR *dp = opendir("/etc/avahi/services");
	if (!dp)
		return;
	struct dirent *de;
	while ((de = readdir(dp)) != NULL) {
		size_t n = strlen(de->d_name);
		if (n > 8 && strcmp(de->d_name + n - 8, ".service") == 0) {
			char p[PATH_MAX];
			if (snprintf(p, sizeof(p), "/etc/avahi/services/%s", de->d_name) < (int)sizeof(p))
				(void)unlink(p);
		}
	}
	closedir(dp);
}

static void setup_hostname(char hn[64])
{
	static const char * const files[] = {
		"/data/techo5-linux/hostname",
		"/data/misc/echolocal/name",
		"/etc/hostname"
	};
	hn[0] = '\0';
	for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
		char raw[128];
		if (read_small_file(files[i], raw, sizeof(raw)) > 0) {
			e64_sanitize_hostname(raw, hn, 64);
			if (hn[0])
				break;
		}
	}
	if (!hn[0])
		snprintf(hn, 64, "echo64");

	char line[80];
	snprintf(line, sizeof(line), "%s\n", hn);
	(void)write_small_file("/etc/hostname", line, 0644, false);
	if (sethostname(hn, strlen(hn)) != 0)
		(void)0;

	if (access("/run/hosts", F_OK) != 0) {
		char hosts[320];
		snprintf(hosts, sizeof(hosts),
			 "127.0.0.1\tlocalhost localhost.localdomain %s\n"
			 "::1\t\tlocalhost localhost.localdomain %s\n",
			 hn, hn);
		(void)write_small_file("/run/hosts", hosts, 0644, false);
	}
	(void)unlink("/etc/hosts");
	e64_symlink_ignore("/run/hosts", "/etc/hosts");
	(void)unlink("/etc/localtime");
	e64_symlink_ignore("/data/misc/echolocal/localtime", "/etc/localtime");
	(void)unlink("/etc/timezone");
	e64_symlink_ignore("/data/misc/echolocal/timezone", "/etc/timezone");
}

static void setup_idme_macs(char wifi_mac[18], char bt_mac[18])
{
	wifi_mac[0] = '\0';
	bt_mac[0] = '\0';

	static const char * const wifi_paths[] = {
		"/sys/firmware/devicetree/base/idme/mac_addr/value",
		"/sys/firmware/devicetree/base/idme/wifi_mac_addr/value",
		"/sys/firmware/devicetree/base/idme/wifi_mac/value",
		"/proc/idme/mac_addr",
		"/proc/idme/wifi_mac_addr"
	};
	static const char * const bt_paths[] = {
		"/sys/firmware/devicetree/base/idme/bt_mac_addr/value",
		"/proc/idme/bt_mac_addr"
	};
	char raw[64];
	ssize_t n;
	for (size_t i = 0; i < sizeof(wifi_paths) / sizeof(wifi_paths[0]); i++) {
		n = read_small_file(wifi_paths[i], raw, sizeof(raw));
		if (n > 0 && e64_parse_idme_mac(raw, (size_t)n, wifi_mac))
			break;
	}
	for (size_t i = 0; i < sizeof(bt_paths) / sizeof(bt_paths[0]); i++) {
		n = read_small_file(bt_paths[i], raw, sizeof(raw));
		if (n > 0 && e64_parse_idme_mac(raw, (size_t)n, bt_mac))
			break;
	}
	if (!wifi_mac[0] || !bt_mac[0])
		e64_read_idme_from_blkdev("/dev/mmcblk0boot0", wifi_mac, bt_mac);

	e64_lockdown_tree_perms("/sys/firmware/devicetree/base/idme");
	e64_lockdown_tree_perms("/sys/firmware/devicetree/base/chosen/bootargs");

	setenv("WIFI_MAC", wifi_mac, 1);
	setenv("BT_MAC", bt_mac, 1);
}

static bool file_has_prefix_line(const char *path, const char *prefix)
{
	FILE *fp = fopen(path, "r");
	if (!fp)
		return false;
	char line[256];
	size_t plen = strlen(prefix);
	bool ok = false;
	while (fgets(line, sizeof(line), fp)) {
		if (strncmp(line, prefix, plen) == 0) {
			ok = true;
			break;
		}
	}
	fclose(fp);
	return ok;
}

static void start_system_dbus(int wdt_fd)
{
	if (access("/usr/bin/dbus-daemon", X_OK) != 0)
		return;
	(void)e64_mkdir_p("/run/dbus", 0755);
	(void)unlink("/run/dbus/dbus.pid");

	if (!file_has_prefix_line("/etc/group", "messagebus:")) {
		char *argv[] = { "addgroup", "-S", "messagebus", NULL };
		(void)run_cmd_sync(argv, NULL, 3000, wdt_fd);
	}
	if (!file_has_prefix_line("/etc/passwd", "messagebus:")) {
		char *argv[] = {
			"adduser", "-S", "-D", "-H", "-h", "/dev/null",
			"-s", "/sbin/nologin", "-G", "messagebus",
			"-g", "messagebus", "messagebus", NULL
		};
		(void)run_cmd_sync(argv, NULL, 3000, wdt_fd);
	}
	{
		char *argv[] = { "dbus-uuidgen", "--ensure=/etc/machine-id", NULL };
		(void)run_cmd_sync(argv, NULL, 3000, wdt_fd);
	}
	{
		char *argv[] = { "/usr/bin/dbus-daemon", "--system", "--fork", NULL };
		(void)run_cmd_sync(argv, "/var/log/dbus.log", 5000, wdt_fd);
	}
}

static void ensure_dropbear_key(int wdt_fd)
{
	const char *key = "/etc/dropbear/dropbear_ed25519_host_key";
	const char *persist = "/data/techo5-linux/dropbear/dropbear_ed25519_host_key";

	if (access(key, R_OK) != 0) {
		char *argv[] = { "dropbearkey", "-t", "ed25519", "-f", (char *)key, NULL };
		(void)run_cmd_sync(argv, NULL, 5000, wdt_fd);
	}
	if (access(key, R_OK) == 0 && access("/data", W_OK) == 0 && access(persist, R_OK) != 0) {
		if (e64_mkdir_p("/data/techo5-linux/dropbear", 0700) == 0)
			copy_file_0600(key, persist);
	}
}

static int add_builtin_daemon(e64_daemon_t tbl[], int *cnt, const char *name,
			      const char *cmd, const char *log_path,
			      const char *tty_dev, bool enabled, int respawn_sec)
{
	if (*cnt >= E64_MAX_DAEMONS)
		return -1;
	int idx = *cnt;
	e64_daemon_t *d = &tbl[idx];
	memset(d, 0, sizeof(*d));
	snprintf(d->name, sizeof(d->name), "%s", name);
	if (!e64_copy_str(d->cmd_buf, sizeof(d->cmd_buf), cmd))
		return -1;
	if (log_path)
		snprintf(d->log_path, sizeof(d->log_path), "%s", log_path);
	if (tty_dev)
		snprintf(d->tty_dev, sizeof(d->tty_dev), "%s", tty_dev);
	d->enabled = enabled;
	d->respawn_sec = respawn_sec;
	if (e64_split_cmd(d) != 0)
		return -1;
	(*cnt)++;
	return idx;
}

static bool daemon_ready_to_spawn(e64_daemon_t *d, int64_t now)
{
	if (!d->enabled || d->pid > 0 || now < d->next_spawn_sec)
		return false;
	if (d->hold_path[0] && access(d->hold_path, F_OK) == 0)
		return false;
	if (d->require_file[0] && access(d->require_file, F_OK) != 0)
		return false;

	char resolved[PATH_MAX];
	if (!find_in_path(d->argv[0], resolved))
		return false;

	if (d->eligible_since == 0)
		d->eligible_since = now;
	int64_t waited = now - d->eligible_since;

	if (d->wait_file[0] && waited < d->wait_file_sec && access(d->wait_file, F_OK) != 0)
		return false;
	if (d->wait_sock[0] && waited < 3 &&
	    access("/usr/bin/echo-micd", X_OK) == 0 &&
	    access("/run/echo-mic/hold", F_OK) != 0 &&
	    !is_sock(d->wait_sock))
		return false;
#ifdef __linux__
	if (d->wait_net[0] && waited < 30 &&
	    access("/etc/wpa_supplicant/wpa_supplicant.conf", R_OK) == 0 &&
	    !iface_has_ipv4(d->wait_net) &&
	    !e64_has_default_route("/proc/net/route"))
		return false;
#endif
	if (d->wait_proc_comm[0] && waited < 7 &&
	    access(d->wait_proc_bin, X_OK) == 0 &&
	    !proc_comm_running(d->wait_proc_comm, 0))
		return false;

	return true;
}

static void spawn_daemon(e64_daemon_t *d)
{
	char resolved[PATH_MAX];
	if (!find_in_path(d->argv[0], resolved))
		return;

	char *exec_argv[E64_MAX_ARGS];
	int n = 0;
	for (int i = 0; i < d->argc && n + 2 < E64_MAX_ARGS; i++)
		exec_argv[n++] = d->argv[i];
	if (d->cond_exec[0] && d->cond_arg[0] && access(d->cond_exec, X_OK) == 0)
		exec_argv[n++] = d->cond_arg;
	exec_argv[n] = NULL;

	int log_fd = -1;
	if (!d->tty_dev[0] && (d->data_log[0] || d->log_path[0])) {
		log_fd = e64_prepare_log_file("/data", d->data_log, d->log_path,
					      d->name, d->data_log[0] != '\0', NULL);
	}

	pid_t pid = fork();
	if (pid < 0) {
		if (log_fd >= 0)
			close(log_fd);
		return;
	}
	if (pid == 0) {
		reset_child_signals();

		if (d->tty_dev[0]) {
			(void)setsid();
			if (strcmp(d->tty_dev, "-") != 0) {
				int tfd = open(d->tty_dev, O_RDWR);
				if (tfd >= 0) {
					(void)ioctl(tfd, TIOCSCTTY, 1);
					dup2(tfd, STDIN_FILENO);
					dup2(tfd, STDOUT_FILENO);
					dup2(tfd, STDERR_FILENO);
					if (tfd > STDERR_FILENO)
						close(tfd);
				}
			}
		} else {
			int null_fd = open("/dev/null", O_RDONLY);
			if (null_fd >= 0) {
				dup2(null_fd, STDIN_FILENO);
				if (null_fd > STDERR_FILENO)
					close(null_fd);
			}
			int out_fd = log_fd >= 0 ? log_fd : open("/dev/null", O_WRONLY);
			if (out_fd >= 0) {
				dup2(out_fd, STDOUT_FILENO);
				dup2(out_fd, STDERR_FILENO);
				if (out_fd > STDERR_FILENO)
					close(out_fd);
			}
		}
		if (d->env_file[0])
			e64_apply_env_file(d->env_file);
		execv(resolved, exec_argv);
		_exit(127);
	}

	if (log_fd >= 0)
		close(log_fd);
	d->pid = pid;
}

static void maybe_stamp_boot_ok(bool *boot_ok_stamped, bool *ota_committed,
				int64_t *next_commit_sec, int64_t now, int wdt_fd)
{
	if (*boot_ok_stamped && *ota_committed)
		return;
	if (access("/etc/wpa_supplicant/wpa_supplicant.conf", R_OK) == 0 &&
	    !e64_has_default_route("/proc/net/route"))
		return;
	if ((access("/usr/local/bin/echod", X_OK) == 0 || access("/usr/bin/echod", X_OK) == 0) &&
	    access("/run/techo5/hold", F_OK) != 0 &&
	    !proc_comm_running("echod", 0))
		return;

	char slot[16];
	if (read_small_file("/etc/echo64-slot", slot, sizeof(slot)) <= 0 &&
	    read_small_file("/etc/cannoli-slot", slot, sizeof(slot)) <= 0)
		return;
	trim_ws(slot);
	if (strcmp(slot, "_a") != 0 && strcmp(slot, "_b") != 0)
		return;

	if (!*boot_ok_stamped && access("/data", W_OK) == 0 &&
	    e64_mkdir_p("/data/echo64", 0755) == 0) {
		char path[96], ts[32], content[40];
		e64_utc_iso8601(ts);
		snprintf(path, sizeof(path), "/data/echo64/boot-ok-%s", slot);
		snprintf(content, sizeof(content), "%s\n", ts);
		if (write_small_file(path, content, 0644, true) == 0) {
			sync();
			*boot_ok_stamped = true;
		}
	}

	bool has_state = (access("/store/slot.state", R_OK) == 0);
	bool has_ota = (access("/usr/bin/echo64-ota", X_OK) == 0);
	if (e64_ota_commit_due(ota_committed, *next_commit_sec, now, has_state, has_ota)) {
		char *ota_argv[] = { "/usr/bin/echo64-ota", "commit", NULL };
		int rc = run_cmd_sync(ota_argv, "/var/log/ota-commit.log", 5000, wdt_fd);
		e64_ota_commit_record(ota_committed, next_commit_sec, now, rc);
	}
}

#ifdef __linux__
static void perform_shutdown(int sig, int wdt_fd, e64_daemon_t daemons[], int n_daemons)
{
	feed_watchdog(wdt_fd);
	signal(SIGTERM, SIG_IGN);
	signal(SIGINT, SIG_IGN);

	const char *shut_dirs[2] = { "/data/echo64/shutdown.d", "/etc/echo64/shutdown.d" };
	for (int d_idx = 0; d_idx < 2; d_idx++) {
		char *hooks[64];
		int nh = list_dir_sorted(shut_dirs[d_idx], ".sh", hooks, 64);
		for (int i = nh - 1; i >= 0; i--) {
			feed_watchdog(wdt_fd);
			if (access(hooks[i], X_OK) == 0) {
				char *argv[] = { hooks[i], NULL };
				(void)run_cmd_sync(argv, NULL, 5000, wdt_fd);
			}
			free(hooks[i]);
		}
	}

	for (int i = n_daemons - 1; i >= 0; i--) {
		if (daemons[i].pid > 0)
			(void)kill(daemons[i].pid, SIGTERM);
	}
	(void)kill(-1, SIGTERM);

	for (int step = 0; step < 40; step++) {
		while (waitpid(-1, NULL, WNOHANG) > 0) {}
		if (kill(-1, 0) < 0 && errno == ESRCH)
			break;
		struct timespec ts = { .tv_sec = 0, .tv_nsec = 50000000L };
		nanosleep(&ts, NULL);
	}
	feed_watchdog(wdt_fd);

	(void)kill(-1, SIGKILL);
	for (int step = 0; step < 10; step++) {
		pid_t r;
		do {
			r = waitpid(-1, NULL, WNOHANG);
		} while (r > 0);
		if (r < 0 && errno == ECHILD)
			break;
		struct timespec ts = { .tv_sec = 0, .tv_nsec = 20000000L };
		nanosleep(&ts, NULL);
	}

	sync();
	if (umount2("/data", 0) != 0) {
		(void)mount(NULL, "/data", NULL, MS_REMOUNT | MS_RDONLY, NULL);
		(void)umount2("/data", MNT_DETACH);
	}
	if (is_mounted("/store")) {
		if (umount2("/store", 0) != 0) {
			(void)mount(NULL, "/store", NULL, MS_REMOUNT | MS_RDONLY, NULL);
			(void)umount2("/store", MNT_DETACH);
		}
	}
	sync();

	int cmd = RB_AUTOBOOT;
	if (sig == SIGUSR1)
		cmd = RB_HALT_SYSTEM;
	else if (sig == SIGUSR2)
		cmd = RB_POWER_OFF;

	if (wdt_fd >= 0 && cmd != RB_AUTOBOOT) {
		(void)e64_write_all(wdt_fd, "V", 1);
		close(wdt_fd);
	}
	(void)reboot(cmd);
	for (;;)
		pause();
}
#endif

int main(int argc, char **argv)
{
	(void)argc;
	(void)argv;
	if (getpid() != 1) {
		fprintf(stderr, "echo64-init: must run as PID 1\n");
		return 1;
	}

	setenv("PATH", "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin", 1);
	setenv("HOME", "/root", 1);
	setenv("TERM", "xterm-256color", 1);
	umask(022);

	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_shutdown_sig;
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGUSR1, &sa, NULL);
	sigaction(SIGUSR2, &sa, NULL);

	struct sigaction sa_chld;
	memset(&sa_chld, 0, sizeof(sa_chld));
	sa_chld.sa_handler = on_sigchld;
	sa_chld.sa_flags = SA_NOCLDSTOP;
	sigaction(SIGCHLD, &sa_chld, NULL);
	signal(SIGPIPE, SIG_IGN);

#ifdef __linux__
	(void)reboot(RB_DISABLE_CAD);
	ensure_mount("proc", "/proc", "proc", MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL);
	ensure_mount("sysfs", "/sys", "sysfs", MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL);
	ensure_mount("devtmpfs", "/dev", "devtmpfs", MS_NOSUID, "mode=0755");
	ensure_mount("tmpfs", "/run", "tmpfs", MS_NOSUID | MS_NODEV, "mode=0755");
#endif
	(void)e64_mkdir_p("/var/log", 0755);
	(void)e64_mkdir_p("/etc/dropbear", 0755);
	(void)e64_mkdir_p("/etc/wpa_supplicant", 0755);
	(void)e64_mkdir_p("/root/.ssh", 0700);
	(void)e64_mkdir_p("/usr/local/bin", 0755);
	(void)e64_mkdir_p("/dev/pts", 0755);
	(void)e64_mkdir_p("/dev/shm", 01777);
	(void)e64_mkdir_p("/run/dbus", 0755);
	(void)e64_mkdir_p("/run/techo5", 0755);
	(void)e64_mkdir_p("/run/echo-mic", 0755);
	e64_setup_wpa_paths("/run", "/etc/wpa_supplicant/wpa_supplicant.conf",
			    "/data/techo5-linux/wpa_supplicant.conf");
	struct stat vr_st;
	if (lstat("/var/run", &vr_st) != 0)
		e64_symlink_ignore("/run", "/var/run");

#ifdef __linux__
	ensure_mount("devpts", "/dev/pts", "devpts", MS_NOSUID | MS_NOEXEC, NULL);
	ensure_mount("tmpfs", "/dev/shm", "tmpfs", MS_NOSUID | MS_NODEV, "mode=1777");
	ensure_mount("debugfs", "/sys/kernel/debug", "debugfs", 0, NULL);
	/* Let schedutil size RT tasks (mt76-sdio, nqptp) by PELT util instead of slamming max OPP. */
	write_sysctl("/proc/sys/kernel/sched_util_clamp_min_rt_default", "0\n");
#endif

	ensure_busybox_applets();
	strip_avahi_static_services();

	char hn[64], wifi_mac[18], bt_mac[18];
	setup_hostname(hn);
	int wdt_fd = -1;
#ifdef __linux__
	bring_up_lo();
	wdt_fd = open_watchdog();
#endif
	setup_idme_macs(wifi_mac, bt_mac);
	start_system_dbus(wdt_fd);

	e64_daemon_t daemons[E64_MAX_DAEMONS];
	int n_daemons = 0;

	if (access("/usr/sbin/dropbear", X_OK) == 0) {
		ensure_dropbear_key(wdt_fd);
		add_builtin_daemon(daemons, &n_daemons, "dropbear",
				   "/usr/sbin/dropbear -F -E -s -g -R -p 22 -P /run/dropbear.pid",
				   "/var/log/dropbear.log", NULL, true, 2);
	}

	char udhcpc_cmd[256];
	snprintf(udhcpc_cmd, sizeof(udhcpc_cmd),
		 "udhcpc -f -i wlan0 -x hostname:%s -s /usr/share/echo64/udhcpc.script -t 10 -p /run/udhcpc.pid",
		 hn);
	int idx_wpa = add_builtin_daemon(daemons, &n_daemons, "wpa_supplicant",
					 "wpa_supplicant -i wlan0 -D nl80211 -c /etc/wpa_supplicant/wpa_supplicant.conf",
					 "/var/log/wpa.log", NULL, false, 2);
	int idx_dhcp = add_builtin_daemon(daemons, &n_daemons, "udhcpc",
					  udhcpc_cmd, "/var/log/udhcpc.log", NULL, false, 2);

	const char *shell_cmd = access("/bin/bash", X_OK) == 0 ? "/bin/bash -l" : "/bin/sh -l";
	int idx_console = add_builtin_daemon(daemons, &n_daemons, "console", shell_cmd, NULL, "-", false, 1);

	/* Run one-shot setup hooks (*.sh) and load supervised services (*.conf)
	 * from the immutable rootfs first, then persistent /data/echo64/services.d. */
	const char *svc_dirs[2] = { "/etc/echo64/services.d", "/data/echo64/services.d" };
	for (int d_idx = 0; d_idx < 2; d_idx++) {
		char *scripts[32];
		int ns = list_dir_sorted(svc_dirs[d_idx], ".sh", scripts, 32);
		for (int i = 0; i < ns; i++) {
			feed_watchdog(wdt_fd);
			if (access(scripts[i], X_OK) == 0) {
				char *sargv[] = { scripts[i], NULL };
				(void)run_cmd_sync(sargv, "/var/log/init-hooks.log", 20000, wdt_fd);
			}
			free(scripts[i]);
		}
	}

	for (int d_idx = 0; d_idx < 2; d_idx++) {
		e64_load_service_confs(svc_dirs[d_idx], daemons, &n_daemons, E64_MAX_DAEMONS);
	}

	const int64_t boot_t0 = mono_sec();
	bool wlan_init_done = false;
	bool console_init_done = false;
	bool ntp_started = false;
	bool firstboot_started = false;
	bool boot_ok_stamped = false;
	bool ota_committed = false;
	int64_t next_commit_sec = 0;

	while (!g_shutdown_sig) {
#ifdef __linux__
		feed_watchdog(wdt_fd);
#endif
		int64_t now = mono_sec();
		int64_t up = now - boot_t0;

		/* Reap exited children and schedule respawns. */
		for (;;) {
			int st = 0;
			pid_t dead = waitpid(-1, &st, WNOHANG);
			if (dead <= 0)
				break;
			for (int i = 0; i < n_daemons; i++) {
				if (daemons[i].pid == dead) {
					daemons[i].pid = 0;
					daemons[i].next_spawn_sec = now + daemons[i].respawn_sec;
					break;
				}
			}
		}

		/*
		 * Activate console login shell before wlan0 bring-up so a
		 * wedged wireless driver never blocks USB serial recovery.
		 */
		if (!console_init_done && (is_chardev("/dev/ttyGS0") || up >= 2)) {
			if (idx_console >= 0) {
				if (is_chardev("/dev/ttyGS0")) {
					char ver[32] = "3.25", kmsg[160];
					if (read_small_file("/etc/alpine-release", ver, sizeof(ver)) > 0)
						trim_ws(ver);
					snprintf(kmsg, sizeof(kmsg),
						 "[echo64] Alpine %s aarch64 (%s) ready on /dev/ttyGS0!\n",
						 ver, hn);
					(void)write_small_file("/dev/kmsg", kmsg, 0600, false);
					snprintf(daemons[idx_console].tty_dev,
						 sizeof(daemons[idx_console].tty_dev), "/dev/ttyGS0");
				}
				daemons[idx_console].enabled = true;
				if (daemon_ready_to_spawn(&daemons[idx_console], now))
					spawn_daemon(&daemons[idx_console]);
			}
			console_init_done = true;
		}

		/* Non-blocking wlan0 initialization once wireless driver registers the netdev. */
		if (!wlan_init_done && access("/sys/class/net/wlan0", F_OK) == 0) {
			if (wifi_mac[0]) {
				char *down[] = { "ip", "link", "set", "wlan0", "down", NULL };
				char *addr[] = { "ip", "link", "set", "dev", "wlan0", "address", wifi_mac, NULL };
				(void)run_cmd_sync(down, NULL, 2000, wdt_fd);
				(void)run_cmd_sync(addr, NULL, 2000, wdt_fd);
			}
			{
				char *up_cmd[] = { "ip", "link", "set", "wlan0", "up", NULL };
				char *ps_cmd[] = { "iw", "dev", "wlan0", "set", "power_save", "off", NULL };
				if (run_cmd_sync(up_cmd, NULL, 2000, wdt_fd) == 0)
					(void)run_cmd_sync(ps_cmd, NULL, 2000, wdt_fd);
			}
			if (access("/etc/wpa_supplicant/wpa_supplicant.conf", R_OK) == 0) {
				if (idx_wpa >= 0)
					daemons[idx_wpa].enabled = true;
				if (idx_dhcp >= 0)
					daemons[idx_dhcp].enabled = true;
			}
			wlan_init_done = true;
		} else if (!wlan_init_done && up > 15) {
			wlan_init_done = true;
		}

		/* Trigger NTP sync and first-boot OTA convergence once default route is live. */
		if ((!ntp_started || !firstboot_started) && e64_has_default_route("/proc/net/route")) {
			if (!ntp_started) {
				char *ntp[] = { "ntpd", "-q", "-n", "-p", "pool.ntp.org", NULL };
				spawn_detached(ntp);
				ntp_started = true;
			}
			if (!firstboot_started) {
				if (access("/data/techo5-linux/firstboot-world", R_OK) == 0 &&
				    access("/usr/bin/echo64-ota", X_OK) == 0) {
					char *ota[] = { "/usr/bin/echo64-ota", "firstboot", NULL };
					spawn_detached(ota);
				}
				firstboot_started = true;
			}
		}

		if (up >= 15 && (!boot_ok_stamped || !ota_committed))
			maybe_stamp_boot_ok(&boot_ok_stamped, &ota_committed, &next_commit_sec,
					    now, wdt_fd);

		for (int i = 0; i < n_daemons; i++) {
			if (daemon_ready_to_spawn(&daemons[i], now))
				spawn_daemon(&daemons[i]);
		}

		struct timespec nap = { .tv_sec = 0, .tv_nsec = 500000000L };
		nanosleep(&nap, NULL);
	}

#ifdef __linux__
	perform_shutdown((int)g_shutdown_sig, wdt_fd, daemons, n_daemons);
#endif
	return 0;
}

#endif /* !ECHO64_INIT_TEST */
