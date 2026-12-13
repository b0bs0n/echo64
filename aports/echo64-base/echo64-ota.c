/* SPDX-License-Identifier: GPL-2.0-only
 *
 * echo64-ota — unified static C11 A/B OTA manager, atomic LEB-3 slot switcher
 * (echo64-slot-ctl), UBI overview tool (lsubi), first-boot package converger,
 * and reproducible Alpine apk SquashFS builder for echo64 (MT8519).
 */

#define _XOPEN_SOURCE 700
#define _DEFAULT_SOURCE
#define _DARWIN_C_SOURCE

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifdef __linux__
#include <mtd/ubi-user.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#endif

#include "echo64_boards.h"

typedef struct {
    const char *name;
    const char *compatible;
    uint32_t payload_len;
    uint32_t hash_off;
    uint32_t i1_off;
    uint32_t i2_off;
} ota_board_t;

static const ota_board_t OTA_BOARDS[2] = {
    {"cannoli", "amazon,cannoli", E64_CANNOLI_PAYLOAD_LEN, E64_CANNOLI_HASH_OFF, E64_CANNOLI_B0,
     E64_CANNOLI_B1},
    {"churro", "amazon,churro", E64_CHURRO_PAYLOAD_LEN, E64_CHURRO_HASH_OFF, E64_CHURRO_B0,
     E64_CHURRO_B1},
};

/* --- Streaming FIPS 180-4 SHA-256 --- */

typedef struct {
    uint32_t s[8];
    uint64_t bits;
    uint8_t buf[64];
    size_t n;
} sha256_t;

static const uint32_t SHA_K[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u,
    0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu,
    0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu,
    0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau, 0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu,
    0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu,
    0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u, 0x19a4c116u,
    0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u,
    0xc67178f2u};

static inline uint32_t ror32(uint32_t x, unsigned n) { return (x >> n) | (x << (32u - n)); }

static inline uint32_t be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static void sha256_blk(sha256_t *c, const uint8_t b[64]) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++)
        w[i] = be32(b + i * 4);
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ror32(w[i - 15], 7) ^ ror32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = ror32(w[i - 2], 17) ^ ror32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = c->s[0], b0 = c->s[1], c0 = c->s[2], d = c->s[3];
    uint32_t e = c->s[4], f = c->s[5], g = c->s[6], h = c->s[7];
    for (int i = 0; i < 64; i++) {
        uint32_t S1 = ror32(e, 6) ^ ror32(e, 11) ^ ror32(e, 25);
        uint32_t t1 = h + S1 + ((e & f) ^ ((~e) & g)) + SHA_K[i] + w[i];
        uint32_t S0 = ror32(a, 2) ^ ror32(a, 13) ^ ror32(a, 22);
        uint32_t t2 = S0 + ((a & b0) ^ (a & c0) ^ (b0 & c0));
        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c0;
        c0 = b0;
        b0 = a;
        a = t1 + t2;
    }
    c->s[0] += a;
    c->s[1] += b0;
    c->s[2] += c0;
    c->s[3] += d;
    c->s[4] += e;
    c->s[5] += f;
    c->s[6] += g;
    c->s[7] += h;
}

static void sha256_init(sha256_t *c) {
    static const uint32_t IV[8] = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
                                   0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
    memcpy(c->s, IV, sizeof(IV));
    c->bits = 0;
    c->n = 0;
}

static void sha256_update(sha256_t *c, const uint8_t *p, size_t len) {
    for (size_t i = 0; i < len; i++) {
        c->buf[c->n++] = p[i];
        if (c->n == 64) {
            sha256_blk(c, c->buf);
            c->bits += 512;
            c->n = 0;
        }
    }
}

static void sha256_final(sha256_t *c, uint8_t out[32]) {
    c->bits += (uint64_t)c->n * 8u;
    c->buf[c->n++] = 0x80;
    if (c->n > 56) {
        while (c->n < 64)
            c->buf[c->n++] = 0;
        sha256_blk(c, c->buf);
        c->n = 0;
    }
    while (c->n < 56)
        c->buf[c->n++] = 0;
    for (int i = 0; i < 8; i++)
        c->buf[56 + i] = (uint8_t)(c->bits >> (56 - i * 8));
    sha256_blk(c, c->buf);
    for (int i = 0; i < 8; i++) {
        out[i * 4] = (uint8_t)(c->s[i] >> 24);
        out[i * 4 + 1] = (uint8_t)(c->s[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(c->s[i] >> 8);
        out[i * 4 + 3] = (uint8_t)(c->s[i]);
    }
}

static void sha256_bytes(const uint8_t *p, size_t len, uint8_t out[32]) {
    sha256_t c;
    sha256_init(&c);
    sha256_update(&c, p, len);
    sha256_final(&c, out);
}

static void hex_fmt(const uint8_t *b, size_t len, char *out) {
    static const char H[] = "0123456789abcdef";
    for (size_t i = 0; i < len; i++) {
        out[i * 2] = H[b[i] >> 4];
        out[i * 2 + 1] = H[b[i] & 0x0f];
    }
    out[len * 2] = '\0';
}

/* --- Environment Overrides (for hermetic host/CI guard tests) & Logging --- */

static const char *env_or(const char *k, const char *def) {
    const char *v = getenv(k);
    return (v && *v) ? v : def;
}

static const char *sys_ubi_dir(void) { return env_or("ECHO64_OTA_SYS_UBI", "/sys/class/ubi"); }
static const char *dev_dir(void) { return env_or("ECHO64_OTA_DEV_DIR", "/dev"); }
static const char *slot_file_path(void) { return env_or("ECHO64_OTA_SLOT_FILE", "/etc/echo64-slot"); }
static const char *board_file_path(void) { return env_or("ECHO64_OTA_BOARD_FILE", "/etc/echo64-board"); }
static const char *data_dir_path(void) { return env_or("ECHO64_OTA_DATA_DIR", "/data"); }
static const char *crit_log_path(void) { return env_or("ECHO64_OTA_LOG", "/run/echo64-ota.log"); }
static const char *lock_file_path(void) { return env_or("ECHO64_OTA_LOCK", "/run/echo64-ota.lock"); }
static bool is_fake_ubi(void) { return strcmp(env_or("ECHO64_OTA_FAKE_UBI", "0"), "1") == 0; }

#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 3, 4)))
#endif
static bool fmt_str(char *dst, size_t cap, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(dst, cap, fmt, ap);
    va_end(ap);
    return n >= 0 && (size_t)n < cap;
}

static int g_crit_fd = -1;
static int g_lock_fd = -1;

static void ota_vprint(FILE *fp, const char *fmt, va_list ap) {
    char buf[2048];
    int n = vsnprintf(buf, sizeof(buf) - 2, fmt, ap);
    if (n < 0)
        return;
    if ((size_t)n >= sizeof(buf) - 2)
        n = (int)(sizeof(buf) - 2);
    buf[n++] = '\n';
    buf[n] = '\0';
    (void)fwrite(buf, 1, (size_t)n, fp);
    fflush(fp);
    if (g_crit_fd >= 0) {
        ssize_t w = write(g_crit_fd, buf, (size_t)n);
        (void)w;
    }
}

static void ota_log(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    ota_vprint(stdout, fmt, ap);
    va_end(ap);
}

static void ota_err(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    ota_vprint(stderr, fmt, ap);
    va_end(ap);
}

static int mkdir_p(const char *dir, mode_t mode) {
    char tmp[PATH_MAX];
    size_t len = strlen(dir);
    if (!len || len >= sizeof(tmp))
        return -1;
    memcpy(tmp, dir, len + 1);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            (void)mkdir(tmp, mode);
            *p = '/';
        }
    }
    if (mkdir(tmp, mode) < 0 && errno != EEXIST)
        return -1;
    return 0;
}

static void ensure_parent_dir(const char *path, mode_t mode) {
    char tmp[PATH_MAX];
    const char *sl = strrchr(path, '/');
    if (!sl || sl == path || (size_t)(sl - path) >= sizeof(tmp))
        return;
    memcpy(tmp, path, (size_t)(sl - path));
    tmp[sl - path] = '\0';
    (void)mkdir_p(tmp, mode);
}

static bool acquire_ota_lock(void) {
    if (g_lock_fd >= 0)
        return true;
    const char *lp = lock_file_path();
    ensure_parent_dir(lp, 0755);
    int fd = open(lp, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0) {
        ota_err("ERROR: cannot open lock file %s: %s", lp, strerror(errno));
        return false;
    }
    if (flock(fd, LOCK_EX | LOCK_NB) < 0) {
        ota_err("ERROR: another echo64-ota operation is already running (lock: %s)", lp);
        close(fd);
        return false;
    }
    g_lock_fd = fd;
    return true;
}

static void mask_termination_signals(void) {
    signal(SIGHUP, SIG_IGN);
    signal(SIGINT, SIG_IGN);
    signal(SIGTERM, SIG_IGN);
    signal(SIGPIPE, SIG_IGN);
}

static void enter_critical_phase(void) {
    if (g_crit_fd >= 0)
        return;
    const char *lp = crit_log_path();
    ensure_parent_dir(lp, 0755);
    g_crit_fd = open(lp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    mask_termination_signals();
    (void)setsid();
    ota_log("[ota] Entering critical flash phase (log: %s; safe against SSH disconnect)...", lp);
}

/* --- Low-Level File & Sysfs I/O --- */

static bool read_full(int fd, uint8_t *buf, size_t len) {
    for (size_t off = 0; off < len;) {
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

static bool write_full(int fd, const uint8_t *buf, size_t len) {
    for (size_t off = 0; off < len;) {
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

static bool read_text(const char *path, char *buf, size_t cap) {
    if (!cap)
        return false;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return false;
    size_t off = 0;
    while (off + 1 < cap) {
        ssize_t n = read(fd, buf + off, cap - 1 - off);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            close(fd);
            return false;
        }
        if (n == 0)
            break;
        off += (size_t)n;
    }
    close(fd);
    buf[off] = '\0';
    while (off > 0 && (buf[off - 1] == '\n' || buf[off - 1] == '\r' || buf[off - 1] == ' ' ||
                       buf[off - 1] == '\t'))
        buf[--off] = '\0';
    return true;
}

static bool write_text_atomic(const char *path, const char *txt, mode_t mode) {
    char tmp[PATH_MAX];
    if (snprintf(tmp, sizeof(tmp), "%s.tmp.%d", path, (int)getpid()) >= (int)sizeof(tmp))
        return false;
    ensure_parent_dir(path, 0755);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
    if (fd < 0)
        return false;
    bool ok = write_full(fd, (const uint8_t *)txt, strlen(txt)) && fsync(fd) == 0;
    close(fd);
    if (ok && rename(tmp, path) == 0)
        return true;
    unlink(tmp);
    return false;
}

static bool sha256_path_prefix(const char *path, uint64_t limit, uint8_t out[32],
                               uint64_t *bytes_out) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return false;
    uint8_t *buf = malloc(65536);
    if (!buf) {
        close(fd);
        return false;
    }
    sha256_t ctx;
    sha256_init(&ctx);
    uint64_t rem = limit, tot = 0;
    bool ok = true;
    while (rem > 0) {
        size_t want = rem > 65536 ? 65536 : (size_t)rem;
        ssize_t n = read(fd, buf, want);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            ok = false;
            break;
        }
        if (n == 0)
            break;
        sha256_update(&ctx, buf, (size_t)n);
        tot += (uint64_t)n;
        rem -= (uint64_t)n;
    }
    free(buf);
    close(fd);
    if (!ok || (limit != UINT64_MAX && tot != limit))
        return false;
    sha256_final(&ctx, out);
    if (bytes_out)
        *bytes_out = tot;
    return true;
}

/* --- Board, Active Slot, and UBI Discovery --- */

static const ota_board_t *find_board_by_name(const char *name) {
    for (size_t i = 0; i < 2; i++)
        if (strcmp(OTA_BOARDS[i].name, name) == 0)
            return &OTA_BOARDS[i];
    return NULL;
}

static const ota_board_t *detect_board(void) {
    char buf[256];
    if (read_text(board_file_path(), buf, sizeof(buf))) {
        const ota_board_t *b = find_board_by_name(buf);
        if (b)
            return b;
    }
    const char *dtp = env_or("ECHO64_OTA_COMPAT_FILE", "/proc/device-tree/compatible");
    int fd = open(dtp, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return NULL;
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0)
        return NULL;
    buf[n] = '\0';
    for (ssize_t off = 0; off < n;) {
        const char *s = buf + off;
        size_t sl = strlen(s);
        for (size_t i = 0; i < 2; i++)
            if (strcmp(s, OTA_BOARDS[i].compatible) == 0)
                return &OTA_BOARDS[i];
        off += (ssize_t)sl + 1;
    }
    return NULL;
}

static char detect_active_slot(void) {
    char buf[512];
    const char *files[2] = {slot_file_path(), "/etc/cannoli-slot"};
    for (int i = 0; i < 2; i++) {
        if (i == 1 && getenv("ECHO64_OTA_SLOT_FILE"))
            break;
        if (read_text(files[i], buf, sizeof(buf))) {
            if (strcmp(buf, "_a") == 0)
                return 'a';
            if (strcmp(buf, "_b") == 0)
                return 'b';
        }
    }
    int fd = open("/sys/firmware/devicetree/base/chosen/bootargs", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        ssize_t n = read(fd, buf, sizeof(buf) - 1);
        close(fd);
        if (n > 0) {
            for (ssize_t i = 0; i < n; i++)
                if (buf[i] == '\0')
                    buf[i] = ' ';
            buf[n] = '\0';
            const char *p = strstr(buf, "androidboot.slot_suffix=_");
            if (p && (p[25] == 'a' || p[25] == 'b') &&
                (p[26] == '\0' || isspace((unsigned char)p[26])))
                return p[25];
        }
    }
    return '?';
}

typedef struct {
    int id;
    char node[32];
    char name[64];
    char dev[256];
    char type[32];
    uint64_t reserved_ebs;
    uint64_t usable_eb_size;
    uint64_t data_bytes;
    int upd_marker;
} ubi_vol_info_t;

static int cmp_vol_id(const void *a, const void *b) {
    int ia = ((const ubi_vol_info_t *)a)->id, ib = ((const ubi_vol_info_t *)b)->id;
    return (ia > ib) - (ia < ib);
}

static bool read_u64_attr(const char *dir, const char *leaf, uint64_t *out) {
    char p[PATH_MAX], v[64], *end = NULL;
    snprintf(p, sizeof(p), "%s/%s", dir, leaf);
    if (!read_text(p, v, sizeof(v)) || !isdigit((unsigned char)v[0]))
        return false;
    errno = 0;
    unsigned long long val = strtoull(v, &end, 10);
    if (errno || !end || *end)
        return false;
    *out = (uint64_t)val;
    return true;
}

static int scan_ubi_dev(const char *udev, ubi_vol_info_t *vols, int max_vols) {
    char udir[PATH_MAX];
    snprintf(udir, sizeof(udir), "%s/%s", sys_ubi_dir(), udev);
    DIR *d = opendir(udir);
    if (!d)
        return -1;
    size_t pfx_len = strlen(udev);
    int n = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL && n < max_vols) {
        if (strncmp(de->d_name, udev, pfx_len) != 0 || de->d_name[pfx_len] != '_' ||
            !isdigit((unsigned char)de->d_name[pfx_len + 1]))
            continue;
        char vdir[PATH_MAX], val[64];
        if (!fmt_str(vdir, sizeof(vdir), "%s/%s", udir, de->d_name))
            continue;
        ubi_vol_info_t *v = &vols[n];
        memset(v, 0, sizeof(*v));
        v->id = atoi(de->d_name + pfx_len + 1);
        (void)fmt_str(v->node, sizeof(v->node), "%s", de->d_name);
        (void)fmt_str(v->dev, sizeof(v->dev), "%s/%s", dev_dir(), de->d_name);
        char np[PATH_MAX];
        if (!fmt_str(np, sizeof(np), "%s/name", vdir))
            continue;
        if (!read_text(np, v->name, sizeof(v->name)))
            continue;
        if (!read_u64_attr(vdir, "reserved_ebs", &v->reserved_ebs) ||
            !read_u64_attr(vdir, "usable_eb_size", &v->usable_eb_size))
            continue;
        if (!read_u64_attr(vdir, "data_bytes", &v->data_bytes))
            v->data_bytes = UINT64_MAX;
        uint64_t upd = 1;
        v->upd_marker = read_u64_attr(vdir, "upd_marker", &upd) ? (int)upd : 1;
        if (!fmt_str(np, sizeof(np), "%s/type", vdir) || !read_text(np, val, sizeof(val)) || !val[0])
            snprintf(v->type, sizeof(v->type), "dynamic");
        else
            (void)fmt_str(v->type, sizeof(v->type), "%s", val);
        n++;
    }
    closedir(d);
    qsort(vols, (size_t)n, sizeof(vols[0]), cmp_vol_id);
    return n;
}

static bool find_ubi0_vol(const char *name, ubi_vol_info_t *out) {
    ubi_vol_info_t vols[32];
    int n = scan_ubi_dev("ubi0", vols, 32);
    for (int i = 0; i < n; i++) {
        if (strcmp(vols[i].name, name) == 0) {
            *out = vols[i];
            return true;
        }
    }
    return false;
}

static bool ubi0_is_writable(void) {
    char p[PATH_MAX], v[16];
    snprintf(p, sizeof(p), "%s/ubi0/ro_mode", sys_ubi_dir());
    return read_text(p, v, sizeof(v)) && strcmp(v, "0") == 0;
}

/* --- Multi-call Tool 1: lsubi --- */

static int cmd_lsubi(void) {
    DIR *d = opendir(sys_ubi_dir());
    int found = 0;
    char mounts[8192] = "";
    (void)read_text("/proc/mounts", mounts, sizeof(mounts));
    bool has_overlay = strstr(mounts, " / overlay ") != NULL;
    if (d) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            if (strncmp(de->d_name, "ubi", 3) != 0 || !isdigit((unsigned char)de->d_name[3]) ||
                strchr(de->d_name, '_'))
                continue;
            found = 1;
            char udir[PATH_MAX], mtd[32] = "?", ro[16] = "1", bad[32] = "0", tot[32] = "0", p[PATH_MAX];
            if (!fmt_str(udir, sizeof(udir), "%s/%s", sys_ubi_dir(), de->d_name))
                continue;
            if (fmt_str(p, sizeof(p), "%s/mtd_num", udir))
                (void)read_text(p, mtd, sizeof(mtd));
            if (fmt_str(p, sizeof(p), "%s/ro_mode", udir))
                (void)read_text(p, ro, sizeof(ro));
            if (fmt_str(p, sizeof(p), "%s/bad_peb_count", udir))
                (void)read_text(p, bad, sizeof(bad));
            if (fmt_str(p, sizeof(p), "%s/total_eraseblocks", udir))
                (void)read_text(p, tot, sizeof(tot));
            const char *mode = strcmp(ro, "1") == 0 ? "ro" : "rw";
            printf("%s (mtd%s, %s PEBs, %s bad, %s)\n", de->d_name, mtd, tot, bad, mode);
            printf("%-8s %-12s %10s  %-4s  %s\n", "VOL", "NAME", "SIZE", "UBI", "MOUNT");

            ubi_vol_info_t vols[32];
            int nv = scan_ubi_dev(de->d_name, vols, 32);
            for (int i = 0; i < nv; i++) {
                char sz[32], blk[64], ucolon[96], mnt[160] = "-";
                if (vols[i].data_bytes == UINT64_MAX)
                    snprintf(sz, sizeof(sz), "?");
                else
                    snprintf(sz, sizeof(sz), "%.2f MiB", (double)vols[i].data_bytes / 1048576.0);
                (void)fmt_str(blk, sizeof(blk), "%s/ubiblock%s", dev_dir(), vols[i].node + 3);
                (void)fmt_str(ucolon, sizeof(ucolon), "%s:%s", de->d_name, vols[i].name);

                char mcopy[sizeof(mounts)], *sv = NULL;
                memcpy(mcopy, mounts, sizeof(mounts));
                for (char *ln = strtok_r(mcopy, "\n", &sv); ln; ln = strtok_r(NULL, "\n", &sv)) {
                    char d0[128], mp[128], fs[64], opts[128];
                    if (sscanf(ln, "%127s %127s %63s %127s", d0, mp, fs, opts) == 4 &&
                        (!strcmp(d0, blk) || !strcmp(d0, ucolon) || !strcmp(d0, vols[i].dev))) {
                        char *cm = strchr(opts, ',');
                        if (cm)
                            *cm = '\0';
                        (void)fmt_str(mnt, sizeof(mnt), "%s (%s,%s)", mp, fs, opts);
                        break;
                    }
                }
                struct stat st;
                if (!strcmp(mnt, "-") && stat(blk, &st) == 0 && S_ISBLK(st.st_mode)) {
                    if (has_overlay)
                        snprintf(mnt, sizeof(mnt), "ubiblock -> / (overlay,rw-tmpfs)");
                    else
                        snprintf(mnt, sizeof(mnt), "%s (unmounted)", blk);
                }
                printf("%-8s %-12s %10s  %-4s  %s\n", vols[i].node, vols[i].name, sz, mode, mnt);
            }
        }
        closedir(d);
    }
    if (!found) {
        puts("No attached UBI devices. Raw MTD partitions:");
        char mtd_txt[4096] = "";
        if (read_text("/proc/mtd", mtd_txt, sizeof(mtd_txt)))
            puts(mtd_txt);
    }
    return 0;
}

/* --- Multi-call Tool 2: echo64-slot-ctl (Atomic LEB 3 UBI_IOCEBCH Switcher) --- */

static char classify_uboot_slot(const uint8_t *img, const ota_board_t *b) {
    if (!memcmp(img + b->i1_off, SA0, 4) && !memcmp(img + b->i2_off, SA1, 4))
        return 'a';
    if (!memcmp(img + b->i1_off, SB0, 4) && !memcmp(img + b->i2_off, SB1, 4))
        return 'b';
    return '?';
}

static bool verify_uboot_fit_hash(const uint8_t *img, const ota_board_t *b) {
    uint8_t calc[32];
    sha256_bytes(img + E64_PAYLOAD_OFF, b->payload_len, calc);
    return memcmp(calc, img + b->hash_off, 32) == 0;
}

static bool range_inside_leb(uint32_t off, uint32_t len, uint32_t leb_idx, uint32_t leb_sz) {
    uint32_t lo = leb_idx * leb_sz, hi = lo + leb_sz;
    return off >= lo && off <= hi && len <= hi - off;
}

static bool save_uboot_backup_if_writable(const uint8_t *img) {
    char ddir[PATH_MAX], tmp[PATH_MAX], dst[PATH_MAX];
    if (!fmt_str(ddir, sizeof(ddir), "%s", data_dir_path()) || access(ddir, W_OK) != 0)
        return false;
    if (!fmt_str(tmp, sizeof(tmp), "%s/uboot_a.bak.tmp", ddir) ||
        !fmt_str(dst, sizeof(dst), "%s/uboot_a.bak", ddir))
        return false;
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0)
        return false;
    bool ok = write_full(fd, img, E64_UBOOT_SIZE) && fsync(fd) == 0;
    close(fd);
    if (ok && rename(tmp, dst) == 0)
        return true;
    unlink(tmp);
    return false;
}

static int slot_ctl_run(const char *cmd, char target, const char *vol_name, const char *test_file,
                        const char *board_arg, bool allow_nonatomic, char *slot_out, bool quiet) {
    if (!vol_name[0] || strchr(vol_name, '/')) {
        ota_err("ERROR: invalid UBI volume name '%s'", vol_name);
        return 1;
    }
    const ota_board_t *board = board_arg ? find_board_by_name(board_arg) : detect_board();
    if (!board) {
        if (!quiet)
            ota_err("ERROR: unsupported or unknown echo64 board");
        return 1;
    }
    char dev_path[PATH_MAX];
    uint32_t leb_size = E64_UBOOT_LEB_SIZE;
    bool is_dynamic = true;
    bool file_mode = (test_file != NULL) || is_fake_ubi();

    if (test_file) {
        snprintf(dev_path, sizeof(dev_path), "%s", test_file);
    } else {
        ubi_vol_info_t v;
        if (!find_ubi0_vol(vol_name, &v)) {
            if (!quiet)
                ota_err("ERROR: UBI volume '%s' not found on ubi0", vol_name);
            return 1;
        }
        if (v.data_bytes != E64_UBOOT_SIZE) {
            if (!quiet)
                ota_err("ERROR: unexpected %s size %" PRIu64 " (expected %u)", vol_name,
                        v.data_bytes, E64_UBOOT_SIZE);
            return 1;
        }
        if (v.usable_eb_size != E64_UBOOT_LEB_SIZE) {
            if (!quiet)
                ota_err("ERROR: unexpected UBI LEB size %" PRIu64 " (expected %u)", v.usable_eb_size,
                        E64_UBOOT_LEB_SIZE);
            return 1;
        }
        snprintf(dev_path, sizeof(dev_path), "%s", v.dev);
        is_dynamic = (strcmp(v.type, "dynamic") == 0);
    }

    int rc = 1;
    uint8_t *orig = malloc(E64_UBOOT_SIZE);
    uint8_t *patched = malloc(E64_UBOOT_SIZE);
    uint8_t *verify = malloc(E64_UBOOT_SIZE);
    if (!orig || !patched || !verify) {
        ota_err("ERROR: out of memory");
        goto out;
    }
    int rfd = open(dev_path, O_RDONLY | O_CLOEXEC);
    if (rfd < 0 || !read_full(rfd, orig, E64_UBOOT_SIZE)) {
        if (!quiet)
            ota_err("ERROR: failed to read %s: %s", dev_path, strerror(errno));
        if (rfd >= 0)
            close(rfd);
        goto out;
    }
    close(rfd);

    char cur = classify_uboot_slot(orig, board);
    if (slot_out)
        *slot_out = cur;
    if (strcmp(cmd, "status") == 0) {
        if (!quiet) {
            if (cur == 'a')
                printf("a (boot_a default, Vol+ = boot_b)\n");
            else if (cur == 'b')
                printf("b (boot_b default, Vol+ = boot_a)\n");
            else
                printf("custom (%02x%02x%02x%02x:%02x%02x%02x%02x)\n", orig[board->i1_off],
                       orig[board->i1_off + 1], orig[board->i1_off + 2], orig[board->i1_off + 3],
                       orig[board->i2_off], orig[board->i2_off + 1], orig[board->i2_off + 2],
                       orig[board->i2_off + 3]);
        }
        rc = 0;
        goto out;
    }

    if (!test_file) {
        if (!ubi0_is_writable()) {
            ota_err("ERROR: ubi0 is read-only");
            goto out;
        }
        if (!is_dynamic && !allow_nonatomic) {
            ota_err("ERROR: %s has UBI volume type 'static' (not dynamic); atomic UBI_IOCEBCH is "
                    "unavailable (pass --allow-nonatomic to override)",
                    vol_name);
            goto out;
        }
    }
    if (!verify_uboot_fit_hash(orig, board)) {
        ota_err("ERROR: %s FIT hash-1 at 0x%x does not match payload; refusing to touch %s",
                vol_name, board->hash_off, vol_name);
        goto out;
    }
    if (cur != 'a' && cur != 'b') {
        ota_err("ERROR: unrecognized %s branch pair; refusing to touch %s", vol_name, vol_name);
        goto out;
    }
    if (!range_inside_leb(board->i1_off, 4, E64_UBOOT_SLOT_LEB, leb_size) ||
        !range_inside_leb(board->i2_off, 4, E64_UBOOT_SLOT_LEB, leb_size) ||
        !range_inside_leb(board->hash_off, 32, E64_UBOOT_SLOT_LEB, leb_size)) {
        ota_err("ERROR: patch offsets fall outside LEB %u; refusing atomic change",
                E64_UBOOT_SLOT_LEB);
        goto out;
    }
    if (strcmp(cmd, "check") == 0) {
        ota_log("[ota] Preflight OK: %s default=slot %c (board=%s, type=%s)",
                test_file ? test_file : vol_name, cur, board->name,
                test_file ? "file" : (is_dynamic ? "dynamic" : "static"));
        rc = 0;
        goto out;
    }
    if (cur == target) {
        ota_log("[ota] %s already defaults to slot %c", test_file ? test_file : vol_name, target);
        rc = 0;
        goto out;
    }

    memcpy(patched, orig, E64_UBOOT_SIZE);
    memcpy(patched + board->i1_off, target == 'a' ? SA0 : SB0, 4);
    memcpy(patched + board->i2_off, target == 'a' ? SA1 : SB1, 4);
    sha256_bytes(patched + E64_PAYLOAD_OFF, board->payload_len, patched + board->hash_off);

    size_t diffs = 0;
    uint32_t leb_lo = E64_UBOOT_SLOT_LEB * leb_size, leb_hi = leb_lo + leb_size;
    for (uint32_t i = 0; i < E64_UBOOT_SIZE; i++) {
        if (orig[i] != patched[i]) {
            if (i < leb_lo || i >= leb_hi) {
                ota_err("ERROR: unexpected diff at 0x%x outside LEB %u", i, E64_UBOOT_SLOT_LEB);
                goto out;
            }
            diffs++;
        }
    }
    if (!diffs || diffs > 40 || !verify_uboot_fit_hash(patched, board) ||
        classify_uboot_slot(patched, board) != target) {
        ota_err("ERROR: pre-write validation failed (diffs=%zu)", diffs);
        goto out;
    }

    uint8_t exp_full[32], got_full[32];
    char exp_hex[65], got_hex[65];
    sha256_bytes(patched, E64_UBOOT_SIZE, exp_full);
    hex_fmt(exp_full, 32, exp_hex);

    bool backup_saved = false;
    if (!test_file && strcmp(vol_name, "uboot_a") == 0)
        backup_saved = save_uboot_backup_if_writable(orig);

    mask_termination_signals();
    bool used_volup = false, write_ok = false;
    int wfd = open(dev_path, O_RDWR | O_CLOEXEC);
    if (wfd < 0) {
        ota_err("ERROR: failed to open %s for write: %s", dev_path, strerror(errno));
        goto out;
    }

    if (file_mode) {
        ota_log("[ota] LEB %u update on %s -> slot %c (board=%s, diff=%zuB, sha256=%s)...",
                E64_UBOOT_SLOT_LEB, test_file ? dev_path : vol_name, target, board->name, diffs,
                exp_hex);
        write_ok = lseek(wfd, (off_t)leb_lo, SEEK_SET) == (off_t)leb_lo &&
                   write_full(wfd, patched + leb_lo, leb_size) && fsync(wfd) == 0;
    } else {
#ifdef __linux__
        if (is_dynamic) {
            ota_log("[ota] Atomic LEB %u update on %s -> slot %c (board=%s, diff=%zuB, sha256=%s)...",
                    E64_UBOOT_SLOT_LEB, vol_name, target, board->name, diffs, exp_hex);
            struct ubi_leb_change_req req = {.lnum = (int32_t)E64_UBOOT_SLOT_LEB,
                                             .bytes = (int32_t)leb_size};
            if (ioctl(wfd, UBI_IOCEBCH, &req) == 0)
                write_ok = write_full(wfd, patched + leb_lo, leb_size);
            else if (errno == EROFS && allow_nonatomic)
                is_dynamic = false;
            else if (errno == EROFS)
                ota_err("ERROR: ioctl(UBI_IOCEBCH) returned EROFS (static volume); pass "
                        "--allow-nonatomic to permit UBI_IOCVOLUP");
            else
                ota_err("ERROR: ioctl(UBI_IOCEBCH, leb=%u) failed: %s", E64_UBOOT_SLOT_LEB,
                        strerror(errno));
        }
        if (!is_dynamic && allow_nonatomic) {
            used_volup = true;
            ota_log("[ota] Non-atomic UBI_IOCVOLUP update on %s -> slot %c (board=%s, diff=%zuB)...",
                    vol_name, target, board->name, diffs);
            int64_t vb = (int64_t)E64_UBOOT_SIZE;
            if (ioctl(wfd, UBI_IOCVOLUP, &vb) == 0)
                write_ok = write_full(wfd, patched, E64_UBOOT_SIZE);
            else
                ota_err("ERROR: ioctl(UBI_IOCVOLUP) failed: %s", strerror(errno));
        }
#else
        ota_err("ERROR: UBI ioctls require Linux");
#endif
    }
    close(wfd);
    sync();

    bool verified = false;
    if (write_ok) {
        rfd = open(dev_path, O_RDONLY | O_CLOEXEC);
        if (rfd >= 0 && read_full(rfd, verify, E64_UBOOT_SIZE)) {
            sha256_bytes(verify, E64_UBOOT_SIZE, got_full);
            hex_fmt(got_full, 32, got_hex);
            verified = (memcmp(exp_full, got_full, 32) == 0);
            if (!verified)
                ota_err("ERROR: %s readback mismatch (exp=%s got=%s)", vol_name, exp_hex, got_hex);
        } else {
            ota_err("ERROR: failed to read back %s after write: %s", dev_path, strerror(errno));
        }
        if (rfd >= 0)
            close(rfd);
    }

    if (!verified) {
#ifdef __linux__
        if (used_volup && !file_mode) {
            ota_err("ERROR: rolling back static %s from in-RAM copy...", vol_name);
            int rbfd = open(dev_path, O_RDWR | O_CLOEXEC);
            int64_t vb = (int64_t)E64_UBOOT_SIZE;
            if (rbfd >= 0 && ioctl(rbfd, UBI_IOCVOLUP, &vb) == 0 &&
                write_full(rbfd, orig, E64_UBOOT_SIZE)) {
                close(rbfd);
                sync();
                ota_err("ERROR: rollback complete; original %s restored.", vol_name);
            } else {
                if (rbfd >= 0)
                    close(rbfd);
                ota_err(backup_saved ? "CRITICAL: rollback failed! Backup at /data/uboot_a.bak"
                                     : "CRITICAL: rollback failed! Do NOT reboot!");
            }
        } else if (!file_mode) {
            ota_err("ERROR: atomic LEB %u write failed; UBI retains prior valid LEB",
                    E64_UBOOT_SLOT_LEB);
        }
#else
        (void)backup_saved;
        (void)used_volup;
#endif
        goto out;
    }

    ota_log("[ota] %s updated and verified (%s)! Default boot is now: slot %c",
            test_file ? test_file : vol_name,
            used_volup ? "UBI_IOCVOLUP" : "atomic UBI_IOCEBCH", target);
    rc = 0;

out:
    free(orig);
    free(patched);
    free(verify);
    return rc;
}

static void slot_ctl_usage(void) {
    fprintf(stderr,
            "Usage:\n"
            "  echo64-slot-ctl status [--volume NAME] [--file IMAGE --board cannoli|churro]\n"
            "  echo64-slot-ctl check [--volume NAME] [--file IMAGE --board cannoli|churro] [--allow-nonatomic]\n"
            "  echo64-slot-ctl set <a|b> [--volume NAME] [--file IMAGE --board cannoli|churro] [--allow-nonatomic]\n");
}

static int cmd_slot_ctl(int argc, char **argv) {
    if (argc < 2) {
        slot_ctl_usage();
        return 1;
    }
    const char *cmd = argv[1];
    char target = '\0';
    int i = 2;
    if (strcmp(cmd, "set") == 0) {
        if (argc < 3 || (strcmp(argv[2], "a") != 0 && strcmp(argv[2], "b") != 0)) {
            slot_ctl_usage();
            return 1;
        }
        target = argv[2][0];
        i = 3;
    } else if (strcmp(cmd, "status") != 0 && strcmp(cmd, "check") != 0) {
        slot_ctl_usage();
        return 1;
    }
    const char *tf = NULL, *ba = NULL, *vn = "uboot_a";
    bool allow_na = false;
    for (; i < argc; i++) {
        if (strcmp(argv[i], "--file") == 0 && i + 1 < argc)
            tf = argv[++i];
        else if (strcmp(argv[i], "--board") == 0 && i + 1 < argc)
            ba = argv[++i];
        else if (strcmp(argv[i], "--volume") == 0 && i + 1 < argc)
            vn = argv[++i];
        else if (strcmp(argv[i], "--allow-nonatomic") == 0)
            allow_na = true;
        else {
            slot_ctl_usage();
            return 1;
        }
    }
    if (strcmp(cmd, "set") == 0 && !tf && !acquire_ota_lock())
        return 1;
    return slot_ctl_run(cmd, target, vn, tf, ba, allow_na, NULL, false);
}

/* --- Image Validation & Direct UBI Volume Flashing --- */

static bool read_fdt_totalsize(const char *path, uint32_t *total_out) {
    uint8_t hdr[8];
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return false;
    bool ok = read_full(fd, hdr, sizeof(hdr));
    close(fd);
    if (!ok || memcmp(hdr, FIT_MAGIC, 4) != 0)
        return false;
    *total_out = be32(hdr + 4);
    return true;
}

static bool read_magic4(const char *path, uint8_t out[4]) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return false;
    bool ok = read_full(fd, out, 4);
    close(fd);
    return ok;
}

static bool verify_slot_images(char slot) {
    const char *kinds[2] = {"boot", "system"};
    for (int i = 0; i < 2; i++) {
        char vname[32];
        snprintf(vname, sizeof(vname), "%s_%c", kinds[i], slot);
        ubi_vol_info_t v;
        if (!find_ubi0_vol(vname, &v)) {
            ota_err("ERROR: UBI volume '%s' not found", vname);
            return false;
        }
        if (v.upd_marker != 0) {
            ota_err("ERROR: %s has an interrupted update (upd_marker=%d)", vname, v.upd_marker);
            return false;
        }
        if (v.data_bytes == UINT64_MAX) {
            ota_err("ERROR: cannot read %s data_bytes", vname);
            return false;
        }
        if (i == 0) {
            uint32_t fit_sz = 0;
            if (!read_fdt_totalsize(v.dev, &fit_sz)) {
                ota_err("ERROR: %s does not start with FIT magic 0xd00dfeed", vname);
                return false;
            }
            if (fit_sz < 40 || (uint64_t)fit_sz > v.data_bytes) {
                ota_err("ERROR: %s FIT totalsize %u B is outside 40..%" PRIu64 " B", vname, fit_sz,
                        v.data_bytes);
                return false;
            }
        } else {
            uint8_t m[4];
            if (!read_magic4(v.dev, m) || memcmp(m, SQFS_MAGIC, 4) != 0) {
                ota_err("ERROR: %s does not start with SquashFS magic 0x68737173", vname);
                return false;
            }
        }
    }
    return true;
}

static bool flash_vol_verified(const char *vname, const char *img_path, const uint8_t exp_magic[4]) {
    struct stat st;
    if (stat(img_path, &st) < 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) {
        ota_err("ERROR: image not found or empty: %s", img_path);
        return false;
    }
    uint64_t sz = (uint64_t)st.st_size;
    uint8_t m[4];
    if (!read_magic4(img_path, m) || memcmp(m, exp_magic, 4) != 0) {
        ota_err("ERROR: %s has unexpected magic for %s", img_path, vname);
        return false;
    }
    if (memcmp(exp_magic, FIT_MAGIC, 4) == 0) {
        uint32_t fsz = 0;
        if (!read_fdt_totalsize(img_path, &fsz) || fsz < 40 || (uint64_t)fsz > sz) {
            ota_err("ERROR: %s has invalid FIT totalsize (%u B vs file %" PRIu64 " B)", img_path,
                    fsz, sz);
            return false;
        }
    }
    ubi_vol_info_t v;
    if (!find_ubi0_vol(vname, &v)) {
        ota_err("ERROR: UBI volume '%s' not found", vname);
        return false;
    }
    uint64_t maxb = v.reserved_ebs * v.usable_eb_size;
    if (sz > maxb) {
        ota_err("ERROR: %s (%" PRIu64 " B) exceeds %s capacity (%" PRIu64 " B)", img_path, sz,
                vname, maxb);
        return false;
    }
    if (!ubi0_is_writable()) {
        ota_err("ERROR: ubi0 is read-only");
        return false;
    }

    uint8_t exp_sha[32], got_sha[32];
    char exp_hex[65], got_hex[65];
    if (!sha256_path_prefix(img_path, sz, exp_sha, NULL)) {
        ota_err("ERROR: failed hashing %s", img_path);
        return false;
    }
    hex_fmt(exp_sha, 32, exp_hex);
    ota_log("[ota] Writing %s (%" PRIu64 " B) -> %s (%s)...", img_path, sz, v.dev, vname);
    mask_termination_signals();

    int sfd = open(img_path, O_RDONLY | O_CLOEXEC);
    int dfd = open(v.dev, (is_fake_ubi() ? (O_WRONLY | O_TRUNC) : O_RDWR) | O_CLOEXEC);
    uint8_t *buf = malloc(65536);
    bool ok = (sfd >= 0 && dfd >= 0 && buf != NULL);
    if (!ok)
        ota_err("ERROR: cannot prepare flash stream (%s -> %s): %s", img_path, v.dev,
                strerror(errno));
    if (ok && !is_fake_ubi()) {
#ifdef __linux__
        int64_t vb = (int64_t)sz;
        if (ioctl(dfd, UBI_IOCVOLUP, &vb) < 0) {
            ota_err("ERROR: ioctl(UBI_IOCVOLUP) failed on %s: %s", vname, strerror(errno));
            ok = false;
        }
#else
        ota_err("ERROR: UBI_IOCVOLUP requires Linux");
        ok = false;
#endif
    }
    uint64_t rem = sz;
    while (ok && rem > 0) {
        size_t chunk = rem > 65536 ? 65536 : (size_t)rem;
        if (!read_full(sfd, buf, chunk) || !write_full(dfd, buf, chunk)) {
            ota_err("ERROR: streaming write failed on %s: %s", vname, strerror(errno));
            ok = false;
            break;
        }
        rem -= chunk;
    }
    free(buf);
    if (sfd >= 0)
        close(sfd);
    if (dfd >= 0)
        close(dfd);
    if (!ok)
        return false;

    if (is_fake_ubi()) {
        char dbp[PATH_MAX], dbv[32];
        snprintf(dbp, sizeof(dbp), "%s/ubi0/%s/data_bytes", sys_ubi_dir(), v.node);
        snprintf(dbv, sizeof(dbv), "%" PRIu64 "\n", sz);
        (void)write_text_atomic(dbp, dbv, 0644);
    }
    sync();

    if (!sha256_path_prefix(v.dev, sz, got_sha, NULL)) {
        ota_err("ERROR: failed reading back %s", v.dev);
        return false;
    }
    hex_fmt(got_sha, 32, got_hex);
    if (memcmp(exp_sha, got_sha, 32) != 0) {
        ota_err("ERROR: SHA-256 readback mismatch on %s! exp=%s got=%s", vname, exp_hex, got_hex);
        return false;
    }
    ota_log("[ota] Verified %s (%s): sha256=%s", vname, v.node, got_hex);
    return true;
}

static void clear_boot_ok_stamp(char slot) {
    char p[PATH_MAX];
    snprintf(p, sizeof(p), "%s/echo64/boot-ok-_%c", data_dir_path(), slot);
    (void)unlink(p);
}

/* --- Subprocess, APK DB, and Rootfs Staging Engine --- */

static int run_argv(char *const argv[], char *out, size_t out_cap) {
    int pfd[2] = {-1, -1};
    if (out && out_cap > 0) {
        out[0] = '\0';
        if (pipe(pfd) < 0)
            return -1;
    }
    pid_t pid = fork();
    if (pid < 0) {
        if (pfd[0] >= 0) {
            close(pfd[0]);
            close(pfd[1]);
        }
        return -1;
    }
    if (pid == 0) {
        signal(SIGPIPE, SIG_DFL);
        if (pfd[1] >= 0) {
            close(pfd[0]);
            dup2(pfd[1], STDOUT_FILENO);
            dup2(pfd[1], STDERR_FILENO);
            if (pfd[1] > 2)
                close(pfd[1]);
        }
        unsetenv("SOURCE_DATE_EPOCH");
        execvp(argv[0], argv);
        _exit(127);
    }
    if (pfd[1] >= 0) {
        close(pfd[1]);
        size_t used = 0;
        for (;;) {
            char tmp[1024];
            ssize_t n = read(pfd[0], tmp, sizeof(tmp));
            if (n < 0) {
                if (errno == EINTR)
                    continue;
                break;
            }
            if (n == 0)
                break;
            if (used + 1 < out_cap) {
                size_t cp = (size_t)n < (out_cap - 1 - used) ? (size_t)n : (out_cap - 1 - used);
                memcpy(out + used, tmp, cp);
                used += cp;
                out[used] = '\0';
            }
        }
        close(pfd[0]);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR)
            return -1;
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static int rm_rf(const char *path) {
    struct stat st;
    if (lstat(path, &st) < 0)
        return errno == ENOENT ? 0 : -1;
    if (!S_ISDIR(st.st_mode))
        return unlink(path);
    DIR *d = opendir(path);
    if (!d)
        return -1;
    struct dirent *de;
    int rc = 0;
    while ((de = readdir(d)) != NULL) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
            continue;
        char ch[PATH_MAX];
        if (!fmt_str(ch, sizeof(ch), "%s/%s", path, de->d_name)) {
            rc = -1;
            continue;
        }
        if (rm_rf(ch) < 0)
            rc = -1;
    }
    closedir(d);
    if (rmdir(path) < 0)
        rc = -1;
    return rc;
}

static bool copy_file_simple(const char *src, const char *dst, mode_t mode) {
    int sfd = open(src, O_RDONLY | O_CLOEXEC);
    if (sfd < 0)
        return false;
    ensure_parent_dir(dst, 0755);
    int dfd = open(dst, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
    if (dfd < 0) {
        close(sfd);
        return false;
    }
    uint8_t buf[16384];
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
        if (!write_full(dfd, buf, (size_t)n)) {
            ok = false;
            break;
        }
    }
    close(sfd);
    close(dfd);
    return ok;
}

static int cmp_cstr(const void *a, const void *b) {
    return strcmp(*(char *const *)a, *(char *const *)b);
}

typedef struct {
    char **items;
    size_t n, cap;
} strvec_t;

static void sv_free(strvec_t *v) {
    for (size_t i = 0; i < v->n; i++)
        free(v->items[i]);
    free(v->items);
    v->items = NULL;
    v->n = v->cap = 0;
}

static bool sv_push(strvec_t *v, const char *s) {
    if (v->n == v->cap) {
        size_t nc = v->cap ? v->cap * 2 : 64;
        char **ni = realloc(v->items, nc * sizeof(*ni));
        if (!ni)
            return false;
        v->items = ni;
        v->cap = nc;
    }
    v->items[v->n] = strdup(s);
    if (!v->items[v->n])
        return false;
    v->n++;
    return true;
}

static bool sv_has(const strvec_t *v, const char *s) {
    for (size_t i = 0; i < v->n; i++)
        if (strcmp(v->items[i], s) == 0)
            return true;
    return false;
}

/* Parse /lib/apk/db/installed P:/V: stanzas into sorted "<pkg>-<ver>" strings. */
static bool parse_installed_db(const char *db_path, strvec_t *out) {
    FILE *f = fopen(db_path, "r");
    if (!f)
        return false;
    char line[1024], pkg[256] = "", ver[128] = "";
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = '\0';
        if (!line[0]) {
            if (pkg[0] && ver[0]) {
                char pv[400];
                snprintf(pv, sizeof(pv), "%s-%s", pkg, ver);
                if (!sv_push(out, pv)) {
                    fclose(f);
                    return false;
                }
            }
            pkg[0] = ver[0] = '\0';
        } else if (line[0] == 'P' && line[1] == ':') {
            (void)fmt_str(pkg, sizeof(pkg), "%s", line + 2);
        } else if (line[0] == 'V' && line[1] == ':') {
            (void)fmt_str(ver, sizeof(ver), "%s", line + 2);
        }
    }
    if (pkg[0] && ver[0]) {
        char pv[400];
        snprintf(pv, sizeof(pv), "%s-%s", pkg, ver);
        (void)sv_push(out, pv);
    }
    fclose(f);
    if (out->n > 1)
        qsort(out->items, out->n, sizeof(out->items[0]), cmp_cstr);
    return true;
}

/* Parse `apk --simulate add` stdout into sorted "<pkg>-<ver>" + unpacked MiB estimate. */
static void parse_apk_simulate(const char *sim_out, strvec_t *pkgs_out, int *unpacked_mib_out) {
    *unpacked_mib_out = 0;
    const char *p = sim_out;
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        char ln[512];
        size_t cp = len < sizeof(ln) - 1 ? len : sizeof(ln) - 1;
        memcpy(ln, p, cp);
        ln[cp] = '\0';
        if (cp && ln[cp - 1] == '\r')
            ln[--cp] = '\0';

        if (ln[0] == '(') {
            const char *inst = strstr(ln, ") Installing ");
            if (inst) {
                inst += 13;
                const char *sp = strchr(inst, ' ');
                if (sp && sp[1] == '(') {
                    const char *rp = strchr(sp + 2, ')');
                    if (rp && rp[1] == '\0') {
                        char pv[400];
                        snprintf(pv, sizeof(pv), "%.*s-%.*s", (int)(sp - inst), inst,
                                 (int)(rp - (sp + 2)), sp + 2);
                        (void)sv_push(pkgs_out, pv);
                    }
                }
            }
        } else if (strncmp(ln, "OK: ", 4) == 0) {
            double val = 0.0;
            char unit[16] = "";
            if (sscanf(ln + 4, "%lf %15s", &val, unit) == 2 && val >= 0.0) {
                if (strcmp(unit, "GiB") == 0 || strcmp(unit, "GB") == 0)
                    *unpacked_mib_out = (int)(val * 1024.0 + 0.999);
                else if (strcmp(unit, "MiB") == 0 || strcmp(unit, "MB") == 0)
                    *unpacked_mib_out = (int)(val + 0.999);
                else if (strcmp(unit, "KiB") == 0 || strcmp(unit, "KB") == 0)
                    *unpacked_mib_out = (int)(val / 1024.0 + 0.999);
            }
        }
        p = nl ? nl + 1 : p + len;
    }
    if (pkgs_out->n > 1)
        qsort(pkgs_out->items, pkgs_out->n, sizeof(pkgs_out->items[0]), cmp_cstr);
}

static bool validate_pkg_token(const char *tok) {
    const char *p = tok;
    if (*p == '!')
        p++;
    if (!isalnum((unsigned char)*p))
        return false;
    for (p++; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (!isalnum(c) && !strchr("._+:@~<>=-", c))
            return false;
    }
    return true;
}

static bool is_protected_core_pkg(const char *p) {
    static const char *CORE[] = {"alpine-baselayout",   "busybox",
                                 "echo64-base",         "echo64-keys",
                                 "echo64-board",        "echo64-board-cannoli",
                                 "echo64-board-churro", NULL};
    for (int i = 0; CORE[i]; i++)
        if (strcmp(p, CORE[i]) == 0)
            return true;
    return false;
}

/* Pre-populate busybox applet symlinks into the read-only SquashFS rootfs so
 * PID 1 never has to dirty hundreds of tmpfs overlay inodes on every boot. */
static void populate_busybox_applets(const char *rootfs) {
    char bb[PATH_MAX], *list = malloc(32768);
    if (!list)
        return;
    snprintf(bb, sizeof(bb), "%s/bin/busybox", rootfs);
    if (access(bb, X_OK) != 0) {
        free(list);
        return;
    }
    char *av[] = {bb, "--list-full", NULL};
    if (run_argv(av, list, 32768) == 0) {
        char *sv = NULL;
        for (char *ln = strtok_r(list, "\r\n", &sv); ln; ln = strtok_r(NULL, "\r\n", &sv)) {
            if (!ln[0] || strstr(ln, ".."))
                continue;
            char dst[PATH_MAX];
            snprintf(dst, sizeof(dst), "%s/%s", rootfs, ln[0] == '/' ? ln + 1 : ln);
            struct stat st;
            if (lstat(dst, &st) == 0)
                continue;
            ensure_parent_dir(dst, 0755);
            if (symlink("/bin/busybox", dst) != 0)
                (void)0;
        }
    }
    free(list);
}

static bool finalize_and_pack_rootfs(const char *rootfs, const char *board, const char *profile,
                                     time_t build_epoch, int zstd_lvl, int mem_mib,
                                     bool reproducible, const char *sqfs_out) {
    char p[PATH_MAX];
    snprintf(p, sizeof(p), "%s/sbin/echo64-init", rootfs);
    if (access(p, X_OK) != 0) {
        ota_err("ERROR: /sbin/echo64-init missing from staged rootfs!");
        return false;
    }
    snprintf(p, sizeof(p), "%s/usr/bin/dbus-daemon", rootfs);
    if (access(p, X_OK) == 0) {
        char pw[8192] = "";
        snprintf(p, sizeof(p), "%s/etc/passwd", rootfs);
        if (!read_text(p, pw, sizeof(pw)) ||
            (strncmp(pw, "messagebus:", 11) != 0 && !strstr(pw, "\nmessagebus:"))) {
            ota_err("ERROR: messagebus user missing from /etc/passwd despite dbus-daemon!");
            return false;
        }
    }
    snprintf(p, sizeof(p), "%s/etc/apk/keys", rootfs);
    DIR *kd = opendir(p);
    bool has_e64_key = false;
    if (kd) {
        struct dirent *de;
        while ((de = readdir(kd)) != NULL)
            if (strncmp(de->d_name, "echo64-", 7) == 0 && strstr(de->d_name, ".pub"))
                has_e64_key = true;
        closedir(kd);
    }
    if (!has_e64_key) {
        ota_err("ERROR: echo64-keys did not install /etc/apk/keys/echo64-*.pub into rootfs!");
        return false;
    }

    populate_busybox_applets(rootfs);

    struct tm tmu;
    gmtime_r(&build_epoch, &tmu);
    char ts[32], rel[256];
    strftime(ts, sizeof(ts), "%Y-%m-%dT%H:%M:%SZ", &tmu);
    if (profile && *profile)
        snprintf(rel, sizeof(rel), "board=%s\nprofile=%s\nbuilt=%s\n", board, profile, ts);
    else
        snprintf(rel, sizeof(rel), "board=%s\nbuilt=%s\n", board, ts);
    snprintf(p, sizeof(p), "%s/etc/echo64-release", rootfs);
    if (!write_text_atomic(p, rel, 0644))
        return false;

    static const char *SCRUB_FILES[] = {
        "root/.ssh/authorized_keys",
        "etc/wpa_supplicant/wpa_supplicant.conf",
        "etc/dropbear/dropbear_ed25519_host_key",
        "etc/dropbear/dropbear_rsa_host_key",
        "etc/dropbear/dropbear_ecdsa_host_key",
        NULL,
    };
    for (int i = 0; SCRUB_FILES[i]; i++) {
        snprintf(p, sizeof(p), "%s/%s", rootfs, SCRUB_FILES[i]);
        (void)unlink(p);
    }
    static const char *SCRUB_DIRS[] = {"usr/share/doc", "usr/share/man", "usr/share/info",
                                       "usr/share/gtk-doc", NULL};
    for (int i = 0; SCRUB_DIRS[i]; i++) {
        snprintf(p, sizeof(p), "%s/%s", rootfs, SCRUB_DIRS[i]);
        (void)rm_rf(p);
    }

    ensure_parent_dir(sqfs_out, 0755);
    (void)unlink(sqfs_out);
    char lvl_s[16], mem_s[32], ep_s[32];
    snprintf(lvl_s, sizeof(lvl_s), "%d", zstd_lvl);
    snprintf(mem_s, sizeof(mem_s), "%dM", mem_mib);
    snprintf(ep_s, sizeof(ep_s), "%lld", (long long)build_epoch);

    char *av[24];
    int k = 0;
    av[k++] = "mksquashfs";
    av[k++] = (char *)rootfs;
    av[k++] = (char *)sqfs_out;
    av[k++] = "-comp";
    av[k++] = "zstd";
    av[k++] = "-Xcompression-level";
    av[k++] = lvl_s;
    av[k++] = "-b";
    av[k++] = "262144";
    if (mem_mib > 0) {
        av[k++] = "-mem";
        av[k++] = mem_s;
    }
    av[k++] = "-no-exports";
    av[k++] = "-noappend";
    if (reproducible) {
        av[k++] = "-reproducible";
        av[k++] = "-mkfs-time";
        av[k++] = ep_s;
    }
    av[k] = NULL;
    if (run_argv(av, NULL, 0) != 0) {
        ota_err("ERROR: mksquashfs failed");
        return false;
    }

    struct stat st = {0};
    if (stat(sqfs_out, &st) < 0 || (uint64_t)st.st_size > E64_SYSTEM_MAX) {
        ota_err("ERROR: %s (%lld B) missing or exceeds system_a limit (%u B)", sqfs_out,
                (long long)st.st_size, E64_SYSTEM_MAX);
        return false;
    }
    return true;
}

static bool install_apk_world(const char *rootfs, const char *keys_dir, const char *repos_file,
                              const strvec_t *pkgs) {
    char devp[PATH_MAX], procp[PATH_MAX];
    snprintf(devp, sizeof(devp), "%s/dev", rootfs);
    snprintf(procp, sizeof(procp), "%s/proc", rootfs);
    (void)mkdir_p(devp, 0755);
    (void)mkdir_p(procp, 0555);
#ifdef __linux__
    bool m_dev = (mount("/dev", devp, NULL, MS_BIND, NULL) == 0);
    bool m_proc = (mount("/proc", procp, NULL, MS_BIND, NULL) == 0);
#endif
    char *init_av[] = {"apk", "--root", (char *)rootfs, "--initdb", "--no-network", "add", NULL};
    bool ok = (run_argv(init_av, NULL, 0) == 0);

    if (ok) {
        char *boot_av[] = {"apk",
                           "--root",
                           (char *)rootfs,
                           "--no-cache",
                           "--keys-dir",
                           (char *)keys_dir,
                           "--repositories-file",
                           (char *)repos_file,
                           "add",
                           "--",
                           "alpine-baselayout",
                           "busybox",
                           NULL};
        ok = (run_argv(boot_av, NULL, 0) == 0);
    }
    if (ok) {
        char **add_av = calloc(pkgs->n + 12, sizeof(*add_av));
        if (!add_av)
            ok = false;
        else {
            int k = 0;
            add_av[k++] = "apk";
            add_av[k++] = "--root";
            add_av[k++] = (char *)rootfs;
            add_av[k++] = "--no-cache";
            add_av[k++] = "--keys-dir";
            add_av[k++] = (char *)keys_dir;
            add_av[k++] = "--repositories-file";
            add_av[k++] = (char *)repos_file;
            add_av[k++] = "add";
            add_av[k++] = "--";
            for (size_t i = 0; i < pkgs->n; i++)
                add_av[k++] = pkgs->items[i];
            add_av[k] = NULL;
            ok = (run_argv(add_av, NULL, 0) == 0);
            free(add_av);
        }
    }
#ifdef __linux__
    if (m_dev)
        (void)umount2(devp, MNT_DETACH);
    if (m_proc)
        (void)umount2(procp, MNT_DETACH);
#endif
    return ok;
}

/* --- Daemon Pause/Resume & On-Device RAM Rebuild --- */

static bool g_paused_echod = false;
static bool g_paused_micd = false;
static char g_work_dir[PATH_MAX] = "";

static bool proc_scan_comm(const char *comm, int sig) {
    DIR *d = opendir("/proc");
    if (!d)
        return false;
    bool hit = false;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (!isdigit((unsigned char)de->d_name[0]))
            continue;
        char cp[128], cv[64];
        snprintf(cp, sizeof(cp), "/proc/%.32s/comm", de->d_name);
        if (read_text(cp, cv, sizeof(cv)) && strcmp(cv, comm) == 0) {
            hit = true;
            if (sig > 0) {
                pid_t pid = (pid_t)atoi(de->d_name);
                if (pid > 1)
                    (void)kill(pid, sig);
            } else {
                break;
            }
        }
    }
    closedir(d);
    return hit;
}

static void pause_daemons(void) {
    if (access("/run/techo5/hold", F_OK) != 0 && proc_scan_comm("echod", 0)) {
        if (write_text_atomic("/run/techo5/hold", "", 0644)) {
            (void)proc_scan_comm("echod", SIGTERM);
            g_paused_echod = true;
        }
    }
    if (access("/run/echo-mic/hold", F_OK) != 0 && proc_scan_comm("echo-micd", 0)) {
        if (write_text_atomic("/run/echo-mic/hold", "", 0644)) {
            (void)proc_scan_comm("echo-micd", SIGTERM);
            g_paused_micd = true;
        }
    }
    if (g_paused_echod || g_paused_micd)
        sleep(2);
}

static void resume_daemons(void) {
    if (g_paused_micd) {
        (void)unlink("/run/echo-mic/hold");
        g_paused_micd = false;
    }
    if (g_paused_echod) {
        (void)unlink("/run/techo5/hold");
        g_paused_echod = false;
    }
}

static void cleanup_ota_work(void) {
    if (g_work_dir[0]) {
#ifdef __linux__
        char p[PATH_MAX];
        if (fmt_str(p, sizeof(p), "%s/root/dev", g_work_dir))
            (void)umount2(p, MNT_DETACH);
        if (fmt_str(p, sizeof(p), "%s/root/proc", g_work_dir))
            (void)umount2(p, MNT_DETACH);
        (void)umount2(g_work_dir, MNT_DETACH);
#endif
        (void)rmdir(g_work_dir);
        g_work_dir[0] = '\0';
    }
    resume_daemons();
}

static int read_mem_available_mib(void) {
    FILE *f = fopen("/proc/meminfo", "r");
    if (!f)
        return 0;
    char ln[256];
    unsigned long long kb = 0;
    while (fgets(ln, sizeof(ln), f)) {
        if (sscanf(ln, "MemAvailable: %llu", &kb) == 1)
            break;
    }
    fclose(f);
    return (int)(kb / 1024ULL);
}

static bool stage_host_apk_cfg(const char *cfg_dir) {
    char kdir[PATH_MAX], rfile[PATH_MAX];
    if (!fmt_str(kdir, sizeof(kdir), "%s/keys", cfg_dir) ||
        !fmt_str(rfile, sizeof(rfile), "%s/repositories", cfg_dir))
        return false;
    if (mkdir_p(kdir, 0755) < 0)
        return false;
    DIR *d = opendir("/etc/apk/keys");
    if (d) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            if (de->d_name[0] == '.')
                continue;
            char s[PATH_MAX], t[PATH_MAX];
            if (fmt_str(s, sizeof(s), "/etc/apk/keys/%s", de->d_name) &&
                fmt_str(t, sizeof(t), "%s/%s", kdir, de->d_name))
                (void)copy_file_simple(s, t, 0644);
        }
        closedir(d);
    }
    FILE *out = fopen(rfile, "w");
    if (!out)
        return false;
    FILE *in = fopen("/etc/apk/repositories", "r");
    char ln[512];
    if (in) {
        while (fgets(ln, sizeof(ln), in))
            fputs(ln, out);
        fclose(in);
    }
    DIR *rd = opendir("/etc/apk/repositories.d");
    if (rd) {
        struct dirent *de;
        while ((de = readdir(rd)) != NULL) {
            size_t l = strlen(de->d_name);
            if (l < 6 || strcmp(de->d_name + l - 5, ".list") != 0)
                continue;
            char p[PATH_MAX];
            snprintf(p, sizeof(p), "/etc/apk/repositories.d/%s", de->d_name);
            in = fopen(p, "r");
            if (in) {
                while (fgets(ln, sizeof(ln), in))
                    fputs(ln, out);
                fclose(in);
            }
        }
        closedir(rd);
    }
    fclose(out);
    return true;
}

static bool load_world_tokens(const char *path, strvec_t *out) {
    FILE *f = fopen(path, "r");
    if (!f)
        return false;
    char ln[1024];
    while (fgets(ln, sizeof(ln), f)) {
        char *c = strchr(ln, '#');
        if (c)
            *c = '\0';
        char *sv = NULL;
        for (char *t = strtok_r(ln, " \t\r\n", &sv); t; t = strtok_r(NULL, " \t\r\n", &sv))
            if (!sv_push(out, t)) {
                fclose(f);
                return false;
            }
    }
    fclose(f);
    return true;
}

static void trigger_system_reboot(void) {
    sync();
    /* Allow PID 1's SIGTERM shutdown wave to terminate us promptly so it can unmount /data cleanly. */
    signal(SIGTERM, SIG_DFL);
    if (kill(1, SIGTERM) == 0) {
        sleep(15);
    }
#ifdef __linux__
    (void)reboot(RB_AUTOBOOT);
#endif
}

static int rebuild_slot(const char *world_file, const strvec_t *add_pkgs, const strvec_t *del_pkgs,
                        bool dry_run, bool with_boot, bool force, bool allow_nonatomic,
                        bool do_reboot) {
    if (!acquire_ota_lock())
        return 1;
    const ota_board_t *board = detect_board();
    if (!board) {
        ota_err("ERROR: cannot detect echo64 board");
        return 1;
    }
    char cur = detect_active_slot();
    if (cur != 'a' && cur != 'b') {
        ota_err("ERROR: could not determine active slot");
        return 1;
    }
    char target = (cur == 'a') ? 'b' : 'a';
    ota_log("[ota] Board=%s, active=_%c, target inactive slot=_%c", board->name, cur, target);

    /* Trial-boot guard: refuse to flip default again if current slot has not stamped boot-ok */
    if (!dry_run && !force) {
        char ok_dir[PATH_MAX], cur_ok[PATH_MAX];
        (void)fmt_str(ok_dir, sizeof(ok_dir), "%s/echo64", data_dir_path());
        (void)fmt_str(cur_ok, sizeof(cur_ok), "%s/boot-ok-_%c", ok_dir, cur);
        if (access(cur_ok, F_OK) != 0) {
            DIR *d = opendir(ok_dir);
            bool any_ok = false;
            if (d) {
                struct dirent *de;
                while ((de = readdir(d)) != NULL)
                    if (strncmp(de->d_name, "boot-ok-", 8) == 0)
                        any_ok = true;
                closedir(d);
            }
            if (any_ok) {
                ota_err("ERROR: current slot _%c has not written %s yet; wait for health check or "
                        "pass --force",
                        cur, cur_ok);
                return 1;
            }
        }
    }

    if (!dry_run && slot_ctl_run("check", '\0', "uboot_a", NULL, board->name, allow_nonatomic, NULL,
                                 false) != 0)
        return 1;

    strvec_t base = {0}, desired = {0};
    const char *wf = (world_file && *world_file) ? world_file : "/etc/apk/world";
    if (!load_world_tokens(wf, &base)) {
        ota_err("ERROR: world file not readable: %s", wf);
        return 1;
    }
    for (size_t i = 0; i < base.n; i++)
        if (!validate_pkg_token(base.items[i])) {
            ota_err("ERROR: invalid package token '%s'", base.items[i]);
            sv_free(&base);
            return 1;
        }
    for (size_t i = 0; i < add_pkgs->n; i++)
        if (!validate_pkg_token(add_pkgs->items[i])) {
            ota_err("ERROR: invalid package token '%s'", add_pkgs->items[i]);
            sv_free(&base);
            return 1;
        }
    for (size_t i = 0; i < del_pkgs->n; i++) {
        if (!validate_pkg_token(del_pkgs->items[i])) {
            ota_err("ERROR: invalid package token '%s'", del_pkgs->items[i]);
            sv_free(&base);
            return 1;
        }
        if (is_protected_core_pkg(del_pkgs->items[i])) {
            ota_err("ERROR: refusing to remove core package '%s'", del_pkgs->items[i]);
            sv_free(&base);
            return 1;
        }
    }

    char board_pkg[64];
    snprintf(board_pkg, sizeof(board_pkg), "echo64-board-%s", board->name);
    (void)sv_push(&desired, board_pkg);
    for (size_t i = 0; i < base.n; i++)
        if (!sv_has(del_pkgs, base.items[i]) && !sv_has(&desired, base.items[i]))
            (void)sv_push(&desired, base.items[i]);
    for (size_t i = 0; i < add_pkgs->n; i++)
        if (!sv_has(del_pkgs, add_pkgs->items[i]) && !sv_has(&desired, add_pkgs->items[i]))
            (void)sv_push(&desired, add_pkgs->items[i]);
    sv_free(&base);

    atexit(cleanup_ota_work);
    if (!dry_run)
        pause_daemons();

    int zstd_lvl = atoi(env_or("ECHO64_OTA_ZSTD_LEVEL", "3"));
    int sqfs_mem = atoi(env_or("ECHO64_OTA_MKSQUASHFS_MEM_MIB", "64"));
    int ram_margin = atoi(env_or("ECHO64_OTA_RAM_MARGIN_MIB", "48"));
    if (zstd_lvl < 1)
        zstd_lvl = 1;
    else if (zstd_lvl > 19)
        zstd_lvl = 19;
    if (sqfs_mem < 0)
        sqfs_mem = 0;
    if (ram_margin < 0)
        ram_margin = 0;
    int avail_mib = read_mem_available_mib();
    int tmpfs_cap = avail_mib - sqfs_mem - ram_margin;
    if (tmpfs_cap < 156) {
        ota_err("ERROR: insufficient MemAvailable (%d MiB; need >= %d MiB)", avail_mib,
                156 + sqfs_mem + ram_margin);
        sv_free(&desired);
        return 1;
    }

    snprintf(g_work_dir, sizeof(g_work_dir), "/tmp/echo64-ota-build.%d", (int)getpid());
    if (mkdir_p(g_work_dir, 0755) < 0) {
        ota_err("ERROR: mkdir %s failed", g_work_dir);
        sv_free(&desired);
        return 1;
    }
#ifdef __linux__
    char mopt[64];
    snprintf(mopt, sizeof(mopt), "size=%dM,mode=0755", tmpfs_cap);
    if (mount("tmpfs", g_work_dir, "tmpfs", 0, mopt) < 0) {
        ota_err("ERROR: tmpfs mount on %s failed: %s", g_work_dir, strerror(errno));
        sv_free(&desired);
        return 1;
    }
#endif
    ota_log("[ota] Mounted RAM staging tmpfs capped at %d MiB (MemAvailable=%d MiB)", tmpfs_cap,
            avail_mib);

    char cfg_dir[PATH_MAX], keys_dir[PATH_MAX], repos_file[PATH_MAX], root_dir[PATH_MAX],
         p[PATH_MAX];
    if (!fmt_str(cfg_dir, sizeof(cfg_dir), "%s/apk-cfg", g_work_dir) ||
        !fmt_str(keys_dir, sizeof(keys_dir), "%s/keys", cfg_dir) ||
        !fmt_str(repos_file, sizeof(repos_file), "%s/repositories", cfg_dir) ||
        !fmt_str(root_dir, sizeof(root_dir), "%s/root", g_work_dir) ||
        !fmt_str(p, sizeof(p), "%s/etc/apk/repositories", root_dir)) {
        ota_err("ERROR: staging path exceeds PATH_MAX");
        sv_free(&desired);
        return 1;
    }
    if (!stage_host_apk_cfg(cfg_dir) || !copy_file_simple("/etc/apk/repositories", p, 0644)) {
        ota_err("ERROR: failed staging apk configuration");
        sv_free(&desired);
        return 1;
    }

    char *init_av[] = {"apk", "--root", root_dir, "--initdb", "--no-network", "add", NULL};
    if (run_argv(init_av, NULL, 0) != 0) {
        ota_err("ERROR: apk --initdb failed");
        sv_free(&desired);
        return 1;
    }

    char *sim_buf = malloc(131072);
    char **sim_av = calloc(desired.n + 14, sizeof(*sim_av));
    if (!sim_buf || !sim_av) {
        free(sim_buf);
        free(sim_av);
        sv_free(&desired);
        return 1;
    }
    int k = 0;
    sim_av[k++] = "apk";
    sim_av[k++] = "--root";
    sim_av[k++] = root_dir;
    sim_av[k++] = "--no-cache";
    sim_av[k++] = "--keys-dir";
    sim_av[k++] = keys_dir;
    sim_av[k++] = "--repositories-file";
    sim_av[k++] = repos_file;
    sim_av[k++] = "--simulate";
    sim_av[k++] = "add";
    sim_av[k++] = "--";
    for (size_t i = 0; i < desired.n; i++)
        sim_av[k++] = desired.items[i];
    sim_av[k] = NULL;

    ota_log("[ota] Simulating apk dependency resolution...");
    int sim_rc = run_argv(sim_av, sim_buf, 131072);
    free(sim_av);
    if (sim_rc != 0) {
        ota_err("%s\nERROR: apk simulation failed", sim_buf);
        free(sim_buf);
        sv_free(&desired);
        return 1;
    }

    strvec_t sim_pkgs = {0}, live_pkgs = {0};
    int unpacked_mib = 0;
    parse_apk_simulate(sim_buf, &sim_pkgs, &unpacked_mib);
    free(sim_buf);
    if (unpacked_mib > 0 && unpacked_mib + 32 > tmpfs_cap && !force) {
        ota_err("ERROR: unpacked world (%d MiB + 32 MiB SquashFS headroom) exceeds RAM tmpfs cap "
                "(%d MiB)",
                unpacked_mib, tmpfs_cap);
        sv_free(&sim_pkgs);
        sv_free(&desired);
        return 1;
    }

    /* Optional signed echo64-boot-<board> FIT staging & comparison */
    char boot_pkg[64], staged_boot[PATH_MAX] = "";
    snprintf(boot_pkg, sizeof(boot_pkg), "echo64-boot-%s", board->name);
    uint64_t staged_boot_sz = 0;
    uint8_t staged_boot_sha[32] = {0};
    bool boot_is_newer = false, boot_target_matched = false;

    if (with_boot) {
        char broot[PATH_MAX];
        (void)fmt_str(broot, sizeof(broot), "%s/boot", g_work_dir);
        (void)mkdir_p(broot, 0755);
        char *bi_av[] = {"apk", "--root", broot, "--initdb", "--no-network", "add", NULL};
        char *bs_av[] = {"apk",      "--root",          broot,      "--no-cache",
                         "--keys-dir", keys_dir,        "--repositories-file",
                         repos_file, "--simulate",      "add",      "--",
                         boot_pkg,   NULL};
        if (run_argv(bi_av, NULL, 0) == 0 && run_argv(bs_av, NULL, 0) == 0) {
            ota_log("[ota] Staging signed %s for boot FIT comparison...", boot_pkg);
            char *ba_av[] = {"apk",         "--root",              broot,      "--no-cache",
                             "--keys-dir",  keys_dir,              "--repositories-file",
                             repos_file,    "add",                 "--no-scripts",
                             "--",          boot_pkg,              NULL};
            uint32_t fsz = 0;
            struct stat bst;
            (void)fmt_str(staged_boot, sizeof(staged_boot), "%s/usr/share/echo64/boot.itb", broot);
            if (run_argv(ba_av, NULL, 0) != 0 || stat(staged_boot, &bst) < 0 || bst.st_size <= 0 ||
                !read_fdt_totalsize(staged_boot, &fsz) || fsz < 40 ||
                (uint64_t)fsz > (uint64_t)bst.st_size ||
                !sha256_path_prefix(staged_boot, (uint64_t)bst.st_size, staged_boot_sha, NULL)) {
                ota_err("ERROR: %s did not contain a valid /usr/share/echo64/boot.itb", boot_pkg);
                sv_free(&sim_pkgs);
                sv_free(&desired);
                return 1;
            }
            staged_boot_sz = (uint64_t)bst.st_size;

            char cvn[32], tvn[32];
            snprintf(cvn, sizeof(cvn), "boot_%c", cur);
            snprintf(tvn, sizeof(tvn), "boot_%c", target);
            ubi_vol_info_t cv, tv;
            uint8_t csha[32], tsha[32];
            if (!find_ubi0_vol(cvn, &cv) ||
                !sha256_path_prefix(cv.dev, staged_boot_sz, csha, NULL) ||
                memcmp(csha, staged_boot_sha, 32) != 0)
                boot_is_newer = true;
            if (find_ubi0_vol(tvn, &tv) &&
                sha256_path_prefix(tv.dev, staged_boot_sz, tsha, NULL) &&
                memcmp(tsha, staged_boot_sha, 32) == 0) {
                (void)rm_rf(broot);
                staged_boot[0] = '\0';
                boot_target_matched = true;
            }
        }
    }

    if (!force && !boot_is_newer && sim_pkgs.n > 0 &&
        parse_installed_db("/lib/apk/db/installed", &live_pkgs) && live_pkgs.n == sim_pkgs.n) {
        bool same = true;
        for (size_t i = 0; i < sim_pkgs.n; i++)
            if (strcmp(sim_pkgs.items[i], live_pkgs.items[i]) != 0) {
                same = false;
                break;
            }
        if (same) {
            ota_log("[ota] Already up to date (%zu packages match); no flash writes performed.",
                    live_pkgs.n);
            sv_free(&live_pkgs);
            sv_free(&sim_pkgs);
            sv_free(&desired);
            return 0;
        }
    }
    sv_free(&live_pkgs);
    sv_free(&sim_pkgs);

    if (dry_run) {
        const char *boot_desc = boot_target_matched ? "up-to-date"
                                                    : (staged_boot[0] ? boot_pkg : "sync-from-active");
        ota_log("[ota] Dry-run passed (tmpfs_cap=%d MiB, unpacked=%d MiB, boot=%s, target=_%c).",
                tmpfs_cap, unpacked_mib, boot_desc, target);
        sv_free(&desired);
        return 0;
    }

    ota_log("[ota] Installing %zu desired root packages into RAM staging root...", desired.n);
    if (!install_apk_world(root_dir, keys_dir, repos_file, &desired)) {
        ota_err("ERROR: apk installation into RAM staging root failed");
        sv_free(&desired);
        return 1;
    }
    sv_free(&desired);

    char sqfs_path[PATH_MAX];
    (void)fmt_str(sqfs_path, sizeof(sqfs_path), "%s/system.sqfs", g_work_dir);
    ota_log("[ota] Packing SquashFS (zstd level %d, -mem %dM)...", zstd_lvl, sqfs_mem);
    if (!finalize_and_pack_rootfs(root_dir, board->name, NULL, time(NULL), zstd_lvl, sqfs_mem,
                                  false, sqfs_path))
        return 1;
    (void)rm_rf(root_dir);

    /* Determine whether boot_<target> needs updating */
    char tvn[32], cvn[32], boot_to_flash[PATH_MAX] = "";
    snprintf(tvn, sizeof(tvn), "boot_%c", target);
    snprintf(cvn, sizeof(cvn), "boot_%c", cur);
    ubi_vol_info_t tv, cv;
    if (!find_ubi0_vol(tvn, &tv)) {
        ota_err("ERROR: UBI volume '%s' not found", tvn);
        return 1;
    }
    if (boot_target_matched) {
        ota_log("[ota] %s already matches staged %s; skipping boot write.", tvn, boot_pkg);
    } else if (staged_boot[0]) {
        snprintf(boot_to_flash, sizeof(boot_to_flash), "%s", staged_boot);
    } else {
        uint32_t cur_fsz = 0;
        if (!find_ubi0_vol(cvn, &cv) || !read_fdt_totalsize(cv.dev, &cur_fsz) || cur_fsz <= 64 ||
            (uint64_t)cur_fsz > cv.reserved_ebs * cv.usable_eb_size) {
            ota_err("ERROR: active %s has invalid FIT header", cvn);
            return 1;
        }
        uint8_t csha[32], tsha[32];
        if (!sha256_path_prefix(cv.dev, cur_fsz, csha, NULL)) {
            ota_err("ERROR: failed reading %s", cv.dev);
            return 1;
        }
        if (!sha256_path_prefix(tv.dev, cur_fsz, tsha, NULL) || memcmp(csha, tsha, 32) != 0) {
            (void)fmt_str(boot_to_flash, sizeof(boot_to_flash), "%s/boot-sync.itb", g_work_dir);
            ota_log("[ota] Syncing active %s (%u B) -> %s...", cvn, cur_fsz, tvn);
            int sfd = open(cv.dev, O_RDONLY | O_CLOEXEC);
            int dfd = open(boot_to_flash, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
            uint8_t *cpb = malloc(65536);
            uint32_t rem = cur_fsz;
            bool cpok = (sfd >= 0 && dfd >= 0 && cpb != NULL);
            while (cpok && rem > 0) {
                size_t ch = rem > 65536 ? 65536 : rem;
                if (!read_full(sfd, cpb, ch) || !write_full(dfd, cpb, ch))
                    cpok = false;
                rem -= (uint32_t)ch;
            }
            free(cpb);
            if (sfd >= 0)
                close(sfd);
            if (dfd >= 0)
                close(dfd);
            uint8_t ssha[32];
            if (!cpok || !sha256_path_prefix(boot_to_flash, cur_fsz, ssha, NULL) ||
                memcmp(ssha, csha, 32) != 0) {
                ota_err("ERROR: failed staging %s copy", cvn);
                return 1;
            }
        }
    }

    enter_critical_phase();

    char def_slot = '?';
    (void)slot_ctl_run("status", '\0', "uboot_a", NULL, board->name, allow_nonatomic, &def_slot,
                       true);
    if (def_slot == target) {
        ota_log("[ota] Vol+ boot detected (default=_%c); switching default to active _%c first...",
                target, cur);
        if (slot_ctl_run("set", cur, "uboot_a", NULL, board->name, allow_nonatomic, NULL, false) !=
            0)
            return 1;
    }

    char sys_vname[32];
    snprintf(sys_vname, sizeof(sys_vname), "system_%c", target);
    if (!flash_vol_verified(sys_vname, sqfs_path, SQFS_MAGIC))
        return 1;
    if (boot_to_flash[0] && !flash_vol_verified(tvn, boot_to_flash, FIT_MAGIC))
        return 1;

    clear_boot_ok_stamp(target);
    if (slot_ctl_run("set", target, "uboot_a", NULL, board->name, allow_nonatomic, NULL, false) !=
        0)
        return 1;

    ota_log("[ota] Slot _%c rebuilt, verified, and selected as default!", target);
    if (do_reboot) {
        ota_log("[ota] Rebooting into slot _%c...", target);
        g_paused_echod = false;
        g_paused_micd = false;
        cleanup_ota_work();
        trigger_system_reboot();
    } else {
        ota_log("[ota] Run 'reboot' when ready (hold Vol+ at power-on to fall back to _%c).", cur);
    }
    return 0;
}

/* --- First-Boot Custom Package Converger (`echo64-ota firstboot`) --- */

static bool has_ipv4_default_route(void) {
    FILE *f = fopen("/proc/net/route", "r");
    if (!f)
        return false;
    char ln[256];
    bool ok = false;
    while (fgets(ln, sizeof(ln), f)) {
        char ifn[32];
        unsigned dest = 1, flags = 0;
        if (sscanf(ln, "%31s %x %*x %x", ifn, &dest, &flags) == 3 && dest == 0 && (flags & 1u)) {
            ok = true;
            break;
        }
    }
    fclose(f);
    return ok;
}

static int cmd_firstboot(void) {
    char marker[PATH_MAX], att_file[PATH_MAX], log_file[PATH_MAX];
    snprintf(marker, sizeof(marker), "%s/techo5-linux/firstboot-world", data_dir_path());
    snprintf(att_file, sizeof(att_file), "%s/techo5-linux/firstboot-attempts", data_dir_path());
    snprintf(log_file, sizeof(log_file), "%s/techo5-linux/firstboot-ota.log", data_dir_path());
    if (access(marker, R_OK) != 0)
        return 0;

    struct stat st;
    if (stat(log_file, &st) == 0 && st.st_size > 262144) {
        char rot[PATH_MAX];
        if (fmt_str(rot, sizeof(rot), "%s.1", log_file))
            (void)rename(log_file, rot);
    }
    ensure_parent_dir(log_file, 0700);
    int lfd = open(log_file, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (lfd >= 0) {
        dup2(lfd, STDOUT_FILENO);
        dup2(lfd, STDERR_FILENO);
        if (lfd > 2)
            close(lfd);
    }

    char abuf[32] = "0";
    int attempts = read_text(att_file, abuf, sizeof(abuf)) ? atoi(abuf) : 0;
    if (attempts < 0)
        attempts = 0;
    if (attempts >= 3) {
        char fail_p[PATH_MAX];
        if (fmt_str(fail_p, sizeof(fail_p), "%s.failed", marker)) {
            ota_log("[firstboot-ota] Exceeded 3 attempts; moving %s -> %s.", marker, fail_p);
            (void)rename(marker, fail_p);
        }
        sync();
        return 0;
    }

    ota_log("[firstboot-ota] Attempt %d/3: waiting up to 120s for default route...", attempts + 1);
    for (int i = 0; i < 120 && !has_ipv4_default_route(); i++)
        sleep(1);
    if (!has_ipv4_default_route()) {
        ota_log("[firstboot-ota] No network after 120s; will retry on next boot.");
        return 0;
    }
    for (int i = 0; i < 30 && time(NULL) < 1767225600; i++)
        sleep(1);

    snprintf(abuf, sizeof(abuf), "%d\n", attempts + 1);
    (void)write_text_atomic(att_file, abuf, 0644);
    sync();

    strvec_t empty = {0};
    if (rebuild_slot(marker, &empty, &empty, false, false, true, false, false) == 0) {
        char done_p[PATH_MAX];
        if (!fmt_str(done_p, sizeof(done_p), "%s.done", marker) || rename(marker, done_p) != 0)
            (void)unlink(marker);
        (void)unlink(att_file);
        sync();
        if (access(marker, F_OK) == 0) {
            ota_err("[firstboot-ota] ERROR: could not clear %s; refusing reboot loop.", marker);
            return 1;
        }
        ota_log("[firstboot-ota] Success! Rebooting into customized slot.");
        trigger_system_reboot();
        return 0;
    }

    ota_err("[firstboot-ota] Rebuild failed (attempt %d/3); keeping current slot active.",
            attempts + 1);
    if (attempts + 1 >= 3) {
        char fail_p[PATH_MAX];
        if (fmt_str(fail_p, sizeof(fail_p), "%s.failed", marker))
            (void)rename(marker, fail_p);
        sync();
    }
    return 1;
}

/* --- Offline Reproducible SquashFS Builder (`echo64-ota build-rootfs`) --- */

static int cmd_build_rootfs(int argc, char **argv) {
    const char *board = "cannoli", *profile = "base", *repo = NULL, *keys_in = NULL, *out = NULL;
    const char *mirror = "https://dl-cdn.alpinelinux.org/alpine", *branch = "v3.25", *extra = "";
    time_t epoch = 0;
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--board") && i + 1 < argc)
            board = argv[++i];
        else if (!strcmp(argv[i], "--profile") && i + 1 < argc)
            profile = argv[++i];
        else if (!strcmp(argv[i], "--repo") && i + 1 < argc)
            repo = argv[++i];
        else if (!strcmp(argv[i], "--keys-dir") && i + 1 < argc)
            keys_in = argv[++i];
        else if (!strcmp(argv[i], "--out") && i + 1 < argc)
            out = argv[++i];
        else if (!strcmp(argv[i], "--mirror") && i + 1 < argc)
            mirror = argv[++i];
        else if (!strcmp(argv[i], "--branch") && i + 1 < argc)
            branch = argv[++i];
        else if (!strcmp(argv[i], "--extra") && i + 1 < argc)
            extra = argv[++i];
        else if (!strcmp(argv[i], "--epoch") && i + 1 < argc)
            epoch = (time_t)strtoll(argv[++i], NULL, 10);
        else {
            ota_err("ERROR: unknown build-rootfs argument '%s'", argv[i]);
            return 1;
        }
    }
    if (!find_board_by_name(board) || !repo || !keys_in || !out) {
        ota_err("Usage: echo64-ota build-rootfs --board cannoli|churro --profile base|techo5|full "
                "--repo <dir> --keys-dir <dir> --out <sqfs> [--mirror URL] [--branch v3.25] "
                "[--extra 'pkg...'] [--epoch SEC]");
        return 1;
    }

    strvec_t pkgs = {0};
    char bpkg[64];
    snprintf(bpkg, sizeof(bpkg), "echo64-board-%s", board);
    (void)sv_push(&pkgs, bpkg);
    if (!strcmp(profile, "techo5")) {
        static const char *T5[] = {"echo64-bluetooth", "techo5-airplay2", "techo5-librespot",
                                   "techo5-echod", NULL};
        for (int i = 0; T5[i]; i++)
            (void)sv_push(&pkgs, T5[i]);
    } else if (!strcmp(profile, "full")) {
        static const char *FL[] = {"echo64-bluetooth", "echo64-debug",     "techo5-airplay2",
                                   "techo5-librespot", "techo5-aec",       "techo5-tailscale",
                                   "techo5-echod",     NULL};
        for (int i = 0; FL[i]; i++)
            (void)sv_push(&pkgs, FL[i]);
    } else if (strcmp(profile, "base") != 0) {
        ota_err("ERROR: unknown profile '%s'", profile);
        sv_free(&pkgs);
        return 1;
    }
    if (extra[0]) {
        char *ec = strdup(extra), *sv = NULL;
        if (!ec) {
            ota_err("ERROR: out of memory");
            sv_free(&pkgs);
            return 1;
        }
        for (char *t = strtok_r(ec, " \t\r\n", &sv); t; t = strtok_r(NULL, " \t\r\n", &sv)) {
            if (!validate_pkg_token(t)) {
                ota_err("ERROR: invalid extra package '%s'", t);
                free(ec);
                sv_free(&pkgs);
                return 1;
            }
            (void)sv_push(&pkgs, t);
        }
        free(ec);
    }

    char rootfs[PATH_MAX], bkeys[PATH_MAX], brepos[PATH_MAX], rrepos[PATH_MAX];
    snprintf(rootfs, sizeof(rootfs), "/tmp/apk-rootfs-%s-%s.%d", board, profile, (int)getpid());
    snprintf(bkeys, sizeof(bkeys), "/tmp/apk-keys.%d", (int)getpid());
    snprintf(brepos, sizeof(brepos), "/tmp/apk-repos.%d", (int)getpid());
    (void)rm_rf(rootfs);
    (void)rm_rf(bkeys);
    (void)mkdir_p(rootfs, 0755);
    (void)mkdir_p(bkeys, 0755);

    const char *ksrcs[2] = {"/etc/apk/keys", keys_in};
    int pub_cnt = 0;
    for (int s = 0; s < 2; s++) {
        DIR *d = opendir(ksrcs[s]);
        if (!d)
            continue;
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            if (de->d_name[0] == '.')
                continue;
            if (s == 1 && !strstr(de->d_name, ".pub"))
                continue;
            char sp[PATH_MAX], dp[PATH_MAX];
            if (fmt_str(sp, sizeof(sp), "%s/%s", ksrcs[s], de->d_name) &&
                fmt_str(dp, sizeof(dp), "%s/%s", bkeys, de->d_name) &&
                copy_file_simple(sp, dp, 0644) && s == 1)
                pub_cnt++;
        }
        closedir(d);
    }
    if (!pub_cnt) {
        ota_err("ERROR: no *.pub signing keys found in %s", keys_in);
        (void)rm_rf(rootfs);
        (void)rm_rf(bkeys);
        sv_free(&pkgs);
        return 1;
    }

    char runtime_txt[512], build_txt[1024];
    snprintf(runtime_txt, sizeof(runtime_txt), "%s/%s/main\n%s/%s/community\n", mirror, branch,
             mirror, branch);
    snprintf(build_txt, sizeof(build_txt), "%s%s\n", runtime_txt, repo);
    (void)fmt_str(rrepos, sizeof(rrepos), "%s/etc/apk/repositories", rootfs);
    bool ok = write_text_atomic(rrepos, runtime_txt, 0644) &&
              write_text_atomic(brepos, build_txt, 0644) &&
              install_apk_world(rootfs, bkeys, brepos, &pkgs) &&
              finalize_and_pack_rootfs(rootfs, board, profile, epoch, 19, 0, true, out);

    (void)rm_rf(rootfs);
    (void)rm_rf(bkeys);
    (void)unlink(brepos);
    sv_free(&pkgs);
    return ok ? 0 : 1;
}

/* --- Main CLI Dispatch --- */

static void ota_usage(void) {
    fprintf(stderr,
            "Usage:\n"
            "  echo64-ota status\n"
            "  echo64-ota flash-slot <a|b> <boot.itb> [system.sqfs] [--force]\n"
            "  echo64-ota set-default <a|b> [--allow-nonatomic] [--force]\n"
            "  echo64-ota rebuild [--add PKG]... [--del PKG]... [--world-file FILE]\n"
            "                     [--with-boot] [--no-boot] [--dry-run] [--force]\n"
            "                     [--allow-nonatomic] [--reboot]\n"
            "  echo64-ota upgrade [--dry-run] [--no-boot] [--force] [--allow-nonatomic] [--reboot]\n"
            "  echo64-ota add <pkg...> [--dry-run] [--force] [--allow-nonatomic] [--reboot]\n"
            "  echo64-ota del <pkg...> [--dry-run] [--force] [--allow-nonatomic] [--reboot]\n"
            "  echo64-ota firstboot\n"
            "  echo64-ota build-rootfs --board <cannoli|churro> --profile <base|techo5|full> ...\n");
}

#ifndef E64_OTA_NO_MAIN
int main(int argc, char **argv) {
    const char *prog = strrchr(argv[0], '/');
    prog = prog ? prog + 1 : argv[0];
    if (strcmp(prog, "lsubi") == 0)
        return cmd_lsubi();
    if (strcmp(prog, "echo64-slot-ctl") == 0)
        return cmd_slot_ctl(argc, argv);

    if (argc < 2) {
        ota_usage();
        return 1;
    }
    const char *cmd = argv[1];
    if (strcmp(cmd, "status") == 0) {
        const ota_board_t *b = detect_board();
        char cur = detect_active_slot();
        printf("Board:         %s\n", b ? b->name : "unknown");
        if (cur == 'a' || cur == 'b')
            printf("Active slot:   _%c\n", cur);
        else
            printf("Active slot:   unknown\n");
        printf("Default boot:  ");
        fflush(stdout);
        if (slot_ctl_run("status", '\0', "uboot_a", NULL, b ? b->name : NULL, false, NULL, false) !=
            0)
            printf("unknown\n");
        printf("\n");
        return cmd_lsubi();
    }
    if (strcmp(cmd, "flash-slot") == 0) {
        if (argc < 4) {
            ota_usage();
            return 1;
        }
        const char *slot_s = argv[2], *boot_img = argv[3], *sys_img = NULL;
        bool force = false;
        for (int i = 4; i < argc; i++) {
            if (!strcmp(argv[i], "--force"))
                force = true;
            else if (!sys_img)
                sys_img = argv[i];
            else {
                ota_usage();
                return 1;
            }
        }
        if (strcmp(slot_s, "a") != 0 && strcmp(slot_s, "b") != 0) {
            ota_err("ERROR: slot must be 'a' or 'b'");
            return 1;
        }
        char slot = slot_s[0];
        if (!acquire_ota_lock())
            return 1;
        char cur = detect_active_slot();
        if (cur == '?' && !force) {
            ota_err("ERROR: could not determine active slot (pass --force to override)");
            return 1;
        }
        if (cur == slot && !force) {
            ota_err("ERROR: refusing to overwrite active slot _%c (pass --force to override)",
                    slot);
            return 1;
        }
        char def = '?';
        (void)slot_ctl_run("status", '\0', "uboot_a", NULL, NULL, false, &def, true);
        if ((def != 'a' && def != 'b') && !force) {
            ota_err("ERROR: could not determine default boot slot in uboot_a (pass --force to "
                    "override)");
            return 1;
        }
        if (def == slot && !force) {
            ota_err("ERROR: refusing to overwrite slot _%c: it is the uboot_a default boot slot",
                    slot);
            return 1;
        }
        enter_critical_phase();
        if (sys_img && !flash_vol_verified(slot == 'a' ? "system_a" : "system_b", sys_img,
                                           SQFS_MAGIC))
            return 1;
        if (!flash_vol_verified(slot == 'a' ? "boot_a" : "boot_b", boot_img, FIT_MAGIC))
            return 1;
        clear_boot_ok_stamp(slot);
        ota_log("[ota] Slot _%c update complete!", slot);
        return 0;
    }
    if (strcmp(cmd, "set-default") == 0) {
        if (argc < 3) {
            ota_usage();
            return 1;
        }
        const char *slot_s = argv[2];
        bool allow_na = false, force = false;
        for (int i = 3; i < argc; i++) {
            if (!strcmp(argv[i], "--allow-nonatomic"))
                allow_na = true;
            else if (!strcmp(argv[i], "--force"))
                force = true;
            else {
                ota_usage();
                return 1;
            }
        }
        if (strcmp(slot_s, "a") != 0 && strcmp(slot_s, "b") != 0) {
            ota_err("ERROR: slot must be 'a' or 'b'");
            return 1;
        }
        if (!acquire_ota_lock())
            return 1;
        if (!force && !verify_slot_images(slot_s[0])) {
            ota_err("ERROR: refusing to make slot _%c the default boot slot (pass --force to "
                    "override)",
                    slot_s[0]);
            return 1;
        }
        mask_termination_signals();
        return slot_ctl_run("set", slot_s[0], "uboot_a", NULL, NULL, allow_na, NULL, false);
    }
    if (!strcmp(cmd, "rebuild") || !strcmp(cmd, "upgrade") || !strcmp(cmd, "add") ||
        !strcmp(cmd, "del")) {
        const char *wf = NULL;
        strvec_t addp = {0}, delp = {0};
        bool dry = false, wb = !strcmp(cmd, "upgrade"), force = false, ana = false, reb = false;
        for (int i = 2; i < argc; i++) {
            if (!strcmp(argv[i], "--dry-run"))
                dry = true;
            else if (!strcmp(argv[i], "--with-boot"))
                wb = true;
            else if (!strcmp(argv[i], "--no-boot"))
                wb = false;
            else if (!strcmp(argv[i], "--force"))
                force = true;
            else if (!strcmp(argv[i], "--allow-nonatomic"))
                ana = true;
            else if (!strcmp(argv[i], "--reboot"))
                reb = true;
            else if (!strcmp(argv[i], "--add") && i + 1 < argc)
                (void)sv_push(&addp, argv[++i]);
            else if (!strcmp(argv[i], "--del") && i + 1 < argc)
                (void)sv_push(&delp, argv[++i]);
            else if (!strcmp(argv[i], "--world-file") && i + 1 < argc)
                wf = argv[++i];
            else if (argv[i][0] != '-' && !strcmp(cmd, "add"))
                (void)sv_push(&addp, argv[i]);
            else if (argv[i][0] != '-' && !strcmp(cmd, "del"))
                (void)sv_push(&delp, argv[i]);
            else {
                sv_free(&addp);
                sv_free(&delp);
                ota_usage();
                return 1;
            }
        }
        if ((!strcmp(cmd, "add") && !addp.n) || (!strcmp(cmd, "del") && !delp.n)) {
            sv_free(&addp);
            sv_free(&delp);
            ota_usage();
            return 1;
        }
        int rc = rebuild_slot(wf, &addp, &delp, dry, wb, force, ana, reb);
        sv_free(&addp);
        sv_free(&delp);
        return rc;
    }
    if (!strcmp(cmd, "firstboot"))
        return cmd_firstboot();
    if (!strcmp(cmd, "build-rootfs"))
        return cmd_build_rootfs(argc, argv);

    ota_usage();
    return 1;
}
#endif
