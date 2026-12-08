/* SPDX-License-Identifier: GPL-2.0-only
 *
 * echo64-slot-ctl — power-fail-safe A/B default boot slot switcher for echo64
 * (Echo Dot 5th Gen 'cannoli' and Echo Pop 1st Gen 'churro').
 *
 * Every byte patched in the shadowed 1,032,192-byte 8349 uboot_a FIT image
 * (both branch instructions and /images/kernel-1/hash-1) lies strictly inside
 * UBI LEB 3 (offsets 0xBD000..0xFBFFF with 258,048-byte LEBs). Updating only
 * LEB 3 via UBI_IOCEBCH performs an atomic PEB replacement so a power cut or
 * killed process can never leave uboot_a half-written or unreadable.
 */

#define _XOPEN_SOURCE 700

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef __linux__
#include <mtd/ubi-user.h>
#endif

#define UBOOT_SIZE     1032192U
#define PAYLOAD_OFF    0xCCU
#define TARGET_LEB     3U
#define EXPECTED_LEB   258048U /* 0x3F000 */

struct board_layout {
	const char *name;
	const char *compatible;
	uint32_t payload_len;
	uint32_t hash_off;
	uint32_t i1_off;
	uint32_t i2_off;
};

static const struct board_layout BOARDS[] = {
	{
		.name = "cannoli",
		.compatible = "amazon,cannoli",
		.payload_len = 988520U,
		.hash_off = 0xF16BCU,
		.i1_off = PAYLOAD_OFF + 0xD5634U, /* 0xD5700 */
		.i2_off = PAYLOAD_OFF + 0xD5644U, /* 0xD5710 */
	},
	{
		.name = "churro",
		.compatible = "amazon,churro",
		.payload_len = 982128U,
		.hash_off = 0xEFDC4U,
		.i1_off = PAYLOAD_OFF + 0xD5254U, /* 0xD5320 */
		.i2_off = PAYLOAD_OFF + 0xD5264U, /* 0xD5330 */
	},
};

static const uint8_t SLOT_A_I1[4] = { 0x01, 0x02, 0x00, 0x54 };
static const uint8_t SLOT_A_I2[4] = { 0x81, 0x01, 0x00, 0x54 };
static const uint8_t SLOT_B_I1[4] = { 0xa1, 0x00, 0x00, 0x54 };
static const uint8_t SLOT_B_I2[4] = { 0x80, 0x01, 0x00, 0x54 };

/* --- Self-contained FIPS 180-4 SHA-256 (zero runtime library deps) --- */

struct sha256_ctx {
	uint32_t state[8];
	uint64_t bitlen;
	uint8_t buf[64];
	size_t buflen;
};

static const uint32_t SHA256_K[64] = {
	0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U,
	0x3956c25bU, 0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U,
	0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U,
	0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U, 0xc19bf174U,
	0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU,
	0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU,
	0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U,
	0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U,
	0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU, 0x53380d13U,
	0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
	0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U,
	0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U,
	0x19a4c116U, 0x1e376c08U, 0x2748774cU, 0x34b0bcb5U,
	0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
	0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U,
	0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U,
};

static inline uint32_t ror32(uint32_t x, unsigned n)
{
	return (x >> n) | (x << (32U - n));
}

static void sha256_transform(struct sha256_ctx *ctx, const uint8_t b[64])
{
	uint32_t w[64];
	for (int i = 0; i < 16; i++) {
		w[i] = ((uint32_t)b[i * 4] << 24) |
		       ((uint32_t)b[i * 4 + 1] << 16) |
		       ((uint32_t)b[i * 4 + 2] << 8) |
		       ((uint32_t)b[i * 4 + 3]);
	}
	for (int i = 16; i < 64; i++) {
		uint32_t s0 = ror32(w[i - 15], 7) ^ ror32(w[i - 15], 18) ^ (w[i - 15] >> 3);
		uint32_t s1 = ror32(w[i - 2], 17) ^ ror32(w[i - 2], 19) ^ (w[i - 2] >> 10);
		w[i] = w[i - 16] + s0 + w[i - 7] + s1;
	}

	uint32_t a = ctx->state[0], b0 = ctx->state[1], c = ctx->state[2], d = ctx->state[3];
	uint32_t e = ctx->state[4], f = ctx->state[5], g = ctx->state[6], h = ctx->state[7];
	for (int i = 0; i < 64; i++) {
		uint32_t S1 = ror32(e, 6) ^ ror32(e, 11) ^ ror32(e, 25);
		uint32_t ch = (e & f) ^ ((~e) & g);
		uint32_t t1 = h + S1 + ch + SHA256_K[i] + w[i];
		uint32_t S0 = ror32(a, 2) ^ ror32(a, 13) ^ ror32(a, 22);
		uint32_t maj = (a & b0) ^ (a & c) ^ (b0 & c);
		uint32_t t2 = S0 + maj;
		h = g; g = f; f = e; e = d + t1;
		d = c; c = b0; b0 = a; a = t1 + t2;
	}
	ctx->state[0] += a; ctx->state[1] += b0; ctx->state[2] += c; ctx->state[3] += d;
	ctx->state[4] += e; ctx->state[5] += f; ctx->state[6] += g; ctx->state[7] += h;
}

static void sha256_bytes(const uint8_t *data, size_t len, uint8_t out[32])
{
	struct sha256_ctx ctx = {
		.state = {
			0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U, 0xa54ff53aU,
			0x510e527fU, 0x9b05688cU, 0x1f83d9abU, 0x5be0cd19U,
		},
		.bitlen = 0,
		.buflen = 0,
	};

	for (size_t i = 0; i < len; i++) {
		ctx.buf[ctx.buflen++] = data[i];
		if (ctx.buflen == 64) {
			sha256_transform(&ctx, ctx.buf);
			ctx.bitlen += 512;
			ctx.buflen = 0;
		}
	}
	ctx.bitlen += (uint64_t)ctx.buflen * 8U;
	ctx.buf[ctx.buflen++] = 0x80;
	if (ctx.buflen > 56) {
		while (ctx.buflen < 64)
			ctx.buf[ctx.buflen++] = 0;
		sha256_transform(&ctx, ctx.buf);
		ctx.buflen = 0;
	}
	while (ctx.buflen < 56)
		ctx.buf[ctx.buflen++] = 0;
	for (int i = 0; i < 8; i++)
		ctx.buf[56 + i] = (uint8_t)(ctx.bitlen >> (56 - i * 8));
	sha256_transform(&ctx, ctx.buf);

	for (int i = 0; i < 8; i++) {
		out[i * 4]     = (uint8_t)(ctx.state[i] >> 24);
		out[i * 4 + 1] = (uint8_t)(ctx.state[i] >> 16);
		out[i * 4 + 2] = (uint8_t)(ctx.state[i] >> 8);
		out[i * 4 + 3] = (uint8_t)(ctx.state[i]);
	}
}

static void format_hex(const uint8_t *buf, size_t len, char *out)
{
	static const char HEX[] = "0123456789abcdef";
	for (size_t i = 0; i < len; i++) {
		out[i * 2]     = HEX[buf[i] >> 4];
		out[i * 2 + 1] = HEX[buf[i] & 0x0f];
	}
	out[len * 2] = '\0';
}

static bool read_full(int fd, uint8_t *buf, size_t len)
{
	size_t off = 0;
	while (off < len) {
		ssize_t n = read(fd, buf + off, len - off);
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

static bool write_full(int fd, const uint8_t *buf, size_t len)
{
	size_t off = 0;
	while (off < len) {
		ssize_t n = write(fd, buf + off, len - off);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return false;
		}
		off += (size_t)n;
	}
	return true;
}

static bool read_text_file(const char *path, char *buf, size_t cap)
{
	int fd = open(path, O_RDONLY);
	if (fd < 0)
		return false;
	ssize_t n = read(fd, buf, cap - 1);
	close(fd);
	if (n < 0)
		return false;
	buf[n] = '\0';
	while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' '))
		buf[--n] = '\0';
	return true;
}

static const struct board_layout *find_board_by_name(const char *name)
{
	for (size_t i = 0; i < sizeof(BOARDS) / sizeof(BOARDS[0]); i++) {
		if (strcmp(BOARDS[i].name, name) == 0)
			return &BOARDS[i];
	}
	return NULL;
}

static const struct board_layout *detect_board(void)
{
	char buf[256];
	if (read_text_file("/etc/echo64-board", buf, sizeof(buf))) {
		const struct board_layout *b = find_board_by_name(buf);
		if (b)
			return b;
	}

	int fd = open("/proc/device-tree/compatible", O_RDONLY);
	if (fd < 0)
		return NULL;
	ssize_t n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0)
		return NULL;
	buf[n] = '\0';

	for (ssize_t off = 0; off < n; ) {
		const char *s = buf + off;
		size_t slen = strlen(s);
		for (size_t i = 0; i < sizeof(BOARDS) / sizeof(BOARDS[0]); i++) {
			if (strcmp(s, BOARDS[i].compatible) == 0)
				return &BOARDS[i];
		}
		off += (ssize_t)slen + 1;
	}
	return NULL;
}

static bool find_ubi_volume(const char *vol_name, char *dev_out, size_t dev_cap,
			    uint32_t *data_bytes_out, uint32_t *leb_size_out,
			    char *vol_type_out, size_t vol_type_cap)
{
	DIR *dir = opendir("/sys/class/ubi/ubi0");
	if (!dir)
		return false;

	bool found = false;
	struct dirent *de;
	while ((de = readdir(dir)) != NULL) {
		if (strncmp(de->d_name, "ubi0_", 5) != 0)
			continue;
		char path[512], val[64];
		snprintf(path, sizeof(path), "/sys/class/ubi/ubi0/%.255s/name", de->d_name);
		if (!read_text_file(path, val, sizeof(val)) || strcmp(val, vol_name) != 0)
			continue;

		snprintf(path, sizeof(path), "/sys/class/ubi/ubi0/%.255s/data_bytes", de->d_name);
		if (!read_text_file(path, val, sizeof(val)))
			break;
		*data_bytes_out = (uint32_t)strtoul(val, NULL, 10);

		snprintf(path, sizeof(path), "/sys/class/ubi/ubi0/%.255s/usable_eb_size", de->d_name);
		if (!read_text_file(path, val, sizeof(val)))
			break;
		*leb_size_out = (uint32_t)strtoul(val, NULL, 10);

		snprintf(path, sizeof(path), "/sys/class/ubi/ubi0/%.255s/type", de->d_name);
		if (!read_text_file(path, vol_type_out, vol_type_cap) || vol_type_out[0] == '\0')
			snprintf(vol_type_out, vol_type_cap, "unknown");

		snprintf(dev_out, dev_cap, "/dev/%.120s", de->d_name);
		found = true;
		break;
	}
	closedir(dir);
	return found;
}

static char classify_slot(const uint8_t *img, const struct board_layout *b)
{
	if (memcmp(img + b->i1_off, SLOT_A_I1, 4) == 0 &&
	    memcmp(img + b->i2_off, SLOT_A_I2, 4) == 0)
		return 'a';
	if (memcmp(img + b->i1_off, SLOT_B_I1, 4) == 0 &&
	    memcmp(img + b->i2_off, SLOT_B_I2, 4) == 0)
		return 'b';
	return '?';
}

static bool verify_fit_hash(const uint8_t *img, const struct board_layout *b)
{
	uint8_t calc[32];
	sha256_bytes(img + PAYLOAD_OFF, b->payload_len, calc);
	return memcmp(calc, img + b->hash_off, 32) == 0;
}

static bool range_inside_leb(uint32_t off, uint32_t len, uint32_t leb_idx, uint32_t leb_size)
{
	uint32_t lo = leb_idx * leb_size;
	uint32_t hi = lo + leb_size;
	return off >= lo && off + len <= hi;
}

static bool save_backup_if_writable(const uint8_t *img)
{
	if (access("/data", W_OK) != 0)
		return false;
	int fd = open("/data/uboot_a.bak.tmp", O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd < 0)
		return false;
	bool ok = write_full(fd, img, UBOOT_SIZE) && fsync(fd) == 0;
	close(fd);
	if (ok && rename("/data/uboot_a.bak.tmp", "/data/uboot_a.bak") == 0)
		return true;
	unlink("/data/uboot_a.bak.tmp");
	return false;
}

static void mask_termination_signals(void)
{
	signal(SIGHUP, SIG_IGN);
	signal(SIGINT, SIG_IGN);
	signal(SIGTERM, SIG_IGN);
	signal(SIGPIPE, SIG_IGN);
}

static void usage(void)
{
	fprintf(stderr,
		"Usage:\n"
		"  echo64-slot-ctl status [--volume NAME] [--file IMAGE --board cannoli|churro]\n"
		"  echo64-slot-ctl check [--volume NAME] [--file IMAGE --board cannoli|churro] [--allow-nonatomic]\n"
		"  echo64-slot-ctl set <a|b> [--volume NAME] [--file IMAGE --board cannoli|churro] [--allow-nonatomic]\n");
}

int main(int argc, char **argv)
{
	if (argc < 2) {
		usage();
		return 1;
	}

	const char *cmd = argv[1];
	char target = '\0';
	int argi = 2;
	if (strcmp(cmd, "set") == 0) {
		if (argc < 3 || (strcmp(argv[2], "a") != 0 && strcmp(argv[2], "b") != 0)) {
			usage();
			return 1;
		}
		target = argv[2][0];
		argi = 3;
	} else if (strcmp(cmd, "status") != 0 && strcmp(cmd, "check") != 0) {
		usage();
		return 1;
	}

	const char *test_file = NULL;
	const char *board_arg = NULL;
	const char *vol_name = "uboot_a";
	bool allow_nonatomic = false;
	while (argi < argc) {
		if (strcmp(argv[argi], "--file") == 0 && argi + 1 < argc) {
			test_file = argv[++argi];
		} else if (strcmp(argv[argi], "--board") == 0 && argi + 1 < argc) {
			board_arg = argv[++argi];
		} else if (strcmp(argv[argi], "--volume") == 0 && argi + 1 < argc) {
			vol_name = argv[++argi];
		} else if (strcmp(argv[argi], "--allow-nonatomic") == 0) {
			allow_nonatomic = true;
		} else {
			usage();
			return 1;
		}
		argi++;
	}

	if (!vol_name[0] || strchr(vol_name, '/') != NULL) {
		fprintf(stderr, "ERROR: invalid UBI volume name '%s'\n", vol_name);
		return 1;
	}

	const struct board_layout *board = board_arg ? find_board_by_name(board_arg) : detect_board();
	if (!board) {
		fprintf(stderr, "ERROR: unsupported or unknown echo64 board\n");
		return 1;
	}

	char dev_path[128];
	uint32_t data_bytes = UBOOT_SIZE;
	uint32_t leb_size = EXPECTED_LEB;
	char vol_type[32] = "dynamic";

	if (test_file) {
		snprintf(dev_path, sizeof(dev_path), "%s", test_file);
	} else {
		if (!find_ubi_volume(vol_name, dev_path, sizeof(dev_path),
				     &data_bytes, &leb_size, vol_type, sizeof(vol_type))) {
			fprintf(stderr, "ERROR: UBI volume '%s' not found on ubi0\n", vol_name);
			return 1;
		}
		if (data_bytes != UBOOT_SIZE) {
			fprintf(stderr, "ERROR: unexpected %s size %" PRIu32 " (expected %u)\n",
				vol_name, data_bytes, UBOOT_SIZE);
			return 1;
		}
		if (leb_size != EXPECTED_LEB) {
			fprintf(stderr, "ERROR: unexpected UBI LEB size %" PRIu32 " (expected %u)\n",
				leb_size, EXPECTED_LEB);
			return 1;
		}
	}

	bool is_dynamic = (strcmp(vol_type, "dynamic") == 0);

	uint8_t *orig = malloc(UBOOT_SIZE);
	uint8_t *patched = malloc(UBOOT_SIZE);
	uint8_t *verify = malloc(UBOOT_SIZE);
	if (!orig || !patched || !verify) {
		fprintf(stderr, "ERROR: out of memory\n");
		free(orig); free(patched); free(verify);
		return 1;
	}

	int rfd = open(dev_path, O_RDONLY);
	if (rfd < 0 || !read_full(rfd, orig, UBOOT_SIZE)) {
		fprintf(stderr, "ERROR: failed to read %s: %s\n", dev_path, strerror(errno));
		if (rfd >= 0) close(rfd);
		free(orig); free(patched); free(verify);
		return 1;
	}
	close(rfd);

	char cur = classify_slot(orig, board);
	if (strcmp(cmd, "status") == 0) {
		if (cur == 'a')
			printf("a (boot_a default, Vol+ = boot_b)\n");
		else if (cur == 'b')
			printf("b (boot_b default, Vol+ = boot_a)\n");
		else
			printf("custom (%02x%02x%02x%02x:%02x%02x%02x%02x)\n",
			       orig[board->i1_off], orig[board->i1_off + 1],
			       orig[board->i1_off + 2], orig[board->i1_off + 3],
			       orig[board->i2_off], orig[board->i2_off + 1],
			       orig[board->i2_off + 2], orig[board->i2_off + 3]);
		free(orig); free(patched); free(verify);
		return 0;
	}

	if (!test_file) {
		char ro_val[16];
		if (!read_text_file("/sys/class/ubi/ubi0/ro_mode", ro_val, sizeof(ro_val)) ||
		    strcmp(ro_val, "0") != 0) {
			fprintf(stderr, "ERROR: ubi0 is read-only\n");
			free(orig); free(patched); free(verify);
			return 1;
		}
		if (!is_dynamic && !allow_nonatomic) {
			fprintf(stderr,
				"ERROR: %s has UBI volume type '%s' (not dynamic); atomic UBI_IOCEBCH is unavailable.\n"
				"Refusing non-atomic UBI_IOCVOLUP by default (pass --allow-nonatomic to override).\n",
				vol_name, vol_type);
			free(orig); free(patched); free(verify);
			return 1;
		}
	}

	if (!verify_fit_hash(orig, board)) {
		fprintf(stderr, "ERROR: %s FIT hash-1 at 0x%x does not match payload; refusing to touch %s\n",
			vol_name, board->hash_off, vol_name);
		free(orig); free(patched); free(verify);
		return 1;
	}

	if (cur != 'a' && cur != 'b') {
		fprintf(stderr, "ERROR: unrecognized %s branch pair; refusing to touch %s\n",
			vol_name, vol_name);
		free(orig); free(patched); free(verify);
		return 1;
	}

	if (!range_inside_leb(board->i1_off, 4, TARGET_LEB, leb_size) ||
	    !range_inside_leb(board->i2_off, 4, TARGET_LEB, leb_size) ||
	    !range_inside_leb(board->hash_off, 32, TARGET_LEB, leb_size)) {
		fprintf(stderr, "ERROR: patch offsets fall outside LEB %u; refusing atomic change\n",
			TARGET_LEB);
		free(orig); free(patched); free(verify);
		return 1;
	}

	if (strcmp(cmd, "check") == 0) {
		printf("[ota] Preflight OK: %s default=slot %c (board=%s, type=%s)\n",
		       test_file ? test_file : vol_name, cur, board->name,
		       test_file ? "file" : vol_type);
		free(orig); free(patched); free(verify);
		return 0;
	}

	if (cur == target) {
		printf("[ota] %s already defaults to slot %c\n",
		       test_file ? test_file : vol_name, target);
		free(orig); free(patched); free(verify);
		return 0;
	}

	memcpy(patched, orig, UBOOT_SIZE);
	if (target == 'a') {
		memcpy(patched + board->i1_off, SLOT_A_I1, 4);
		memcpy(patched + board->i2_off, SLOT_A_I2, 4);
	} else {
		memcpy(patched + board->i1_off, SLOT_B_I1, 4);
		memcpy(patched + board->i2_off, SLOT_B_I2, 4);
	}

	uint8_t new_hash[32];
	sha256_bytes(patched + PAYLOAD_OFF, board->payload_len, new_hash);
	memcpy(patched + board->hash_off, new_hash, 32);

	/* Pre-write validation: every changed byte must lie inside LEB 3 and <= 40 bytes total */
	size_t diffs = 0;
	uint32_t leb_lo = TARGET_LEB * leb_size;
	uint32_t leb_hi = leb_lo + leb_size;
	for (uint32_t i = 0; i < UBOOT_SIZE; i++) {
		if (orig[i] != patched[i]) {
			if (i < leb_lo || i >= leb_hi) {
				fprintf(stderr, "ERROR: unexpected diff at 0x%x outside LEB %u\n", i, TARGET_LEB);
				free(orig); free(patched); free(verify);
				return 1;
			}
			diffs++;
		}
	}
	if (diffs == 0 || diffs > 40 || !verify_fit_hash(patched, board) || classify_slot(patched, board) != target) {
		fprintf(stderr, "ERROR: pre-write validation failed (diffs=%zu)\n", diffs);
		free(orig); free(patched); free(verify);
		return 1;
	}

	uint8_t exp_full[32], got_full[32];
	char exp_hex[65], got_hex[65];
	sha256_bytes(patched, UBOOT_SIZE, exp_full);
	format_hex(exp_full, 32, exp_hex);

	bool backup_saved = false;
	if (!test_file && strcmp(vol_name, "uboot_a") == 0)
		backup_saved = save_backup_if_writable(orig);

	mask_termination_signals();
	bool used_volup = false;
	bool write_ok = false;

	int wfd = open(dev_path, O_RDWR);
	if (wfd < 0) {
		fprintf(stderr, "ERROR: failed to open %s for write: %s\n", dev_path, strerror(errno));
		free(orig); free(patched); free(verify);
		return 1;
	}

	if (test_file) {
		printf("[ota] Test LEB %u update on %s -> slot %c (board=%s, diff=%zuB, sha256=%s)...\n",
		       TARGET_LEB, dev_path, target, board->name, diffs, exp_hex);
		write_ok = (lseek(wfd, (off_t)leb_lo, SEEK_SET) == (off_t)leb_lo) &&
			   write_full(wfd, patched + leb_lo, leb_size) &&
			   fsync(wfd) == 0;
	} else {
#ifdef __linux__
		if (is_dynamic) {
			printf("[ota] Atomic LEB %u update on %s -> slot %c (board=%s, diff=%zuB, sha256=%s)...\n",
			       TARGET_LEB, vol_name, target, board->name, diffs, exp_hex);
			struct ubi_leb_change_req req = {
				.lnum = (int32_t)TARGET_LEB,
				.bytes = (int32_t)leb_size,
			};
			if (ioctl(wfd, UBI_IOCEBCH, &req) == 0) {
				write_ok = write_full(wfd, patched + leb_lo, leb_size);
			} else if (errno == EROFS && allow_nonatomic) {
				is_dynamic = false;
			} else if (errno == EROFS) {
				fprintf(stderr,
					"ERROR: ioctl(UBI_IOCEBCH) returned EROFS (static volume); "
					"pass --allow-nonatomic to permit non-atomic UBI_IOCVOLUP\n");
			} else {
				fprintf(stderr, "ERROR: ioctl(UBI_IOCEBCH, leb=%u) failed: %s\n",
					TARGET_LEB, strerror(errno));
			}
		}
		if (!is_dynamic && allow_nonatomic) {
			/* Explicit opt-in for static UBI volumes: signal-masked UBI_IOCVOLUP */
			used_volup = true;
			printf("[ota] Non-atomic UBI_IOCVOLUP update on %s -> slot %c (board=%s, diff=%zuB, sha256=%s)...\n",
			       vol_name, target, board->name, diffs, exp_hex);
			int64_t vol_bytes = (int64_t)UBOOT_SIZE;
			if (ioctl(wfd, UBI_IOCVOLUP, &vol_bytes) == 0) {
				write_ok = write_full(wfd, patched, UBOOT_SIZE);
			} else {
				fprintf(stderr, "ERROR: ioctl(UBI_IOCVOLUP) failed: %s\n", strerror(errno));
			}
		}
#else
		fprintf(stderr, "ERROR: UBI ioctls require Linux\n");
#endif
	}
	close(wfd);
	sync();

	/* Full readback verification */
	bool verified = false;
	if (write_ok) {
		rfd = open(dev_path, O_RDONLY);
		if (rfd >= 0 && read_full(rfd, verify, UBOOT_SIZE)) {
			sha256_bytes(verify, UBOOT_SIZE, got_full);
			format_hex(got_full, 32, got_hex);
			verified = (memcmp(exp_full, got_full, 32) == 0);
			if (!verified) {
				fprintf(stderr, "ERROR: %s readback mismatch (exp=%s got=%s)\n",
					vol_name, exp_hex, got_hex);
			}
		} else {
			fprintf(stderr, "ERROR: failed to read back %s after write: %s\n",
				dev_path, strerror(errno));
		}
		if (rfd >= 0)
			close(rfd);
	}

	if (!verified) {
#ifdef __linux__
		if (used_volup && !test_file) {
			fprintf(stderr, "ERROR: rolling back static %s from in-RAM copy...\n", vol_name);
			int rbfd = open(dev_path, O_RDWR);
			if (rbfd >= 0) {
				int64_t vol_bytes = (int64_t)UBOOT_SIZE;
				if (ioctl(rbfd, UBI_IOCVOLUP, &vol_bytes) == 0 &&
				    write_full(rbfd, orig, UBOOT_SIZE)) {
					close(rbfd);
					sync();
					fprintf(stderr, "ERROR: rollback complete; original %s restored.\n", vol_name);
				} else {
					close(rbfd);
					if (backup_saved)
						fprintf(stderr, "CRITICAL: rollback failed! Backup at /data/uboot_a.bak\n");
					else
						fprintf(stderr, "CRITICAL: rollback failed and no /data backup was written! Do NOT reboot!\n");
				}
			}
		} else {
			fprintf(stderr, "ERROR: atomic LEB %u write failed; UBI retains prior valid LEB\n", TARGET_LEB);
		}
#endif
		free(orig); free(patched); free(verify);
		return 1;
	}

	printf("[ota] %s updated and verified (%s)! Default boot is now: slot %c\n",
	       test_file ? test_file : vol_name,
	       used_volup ? "UBI_IOCVOLUP" : "atomic UBI_IOCEBCH", target);
	free(orig); free(patched); free(verify);
	return 0;
}
