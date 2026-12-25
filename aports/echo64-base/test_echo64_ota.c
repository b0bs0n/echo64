/* SPDX-License-Identifier: GPL-2.0-only
 *
 * Unit, slot-switcher, flock concurrency, and fake-sysfs guard tests for echo64-ota.c.
 */

#define E64_OTA_NO_MAIN
#include "echo64-ota.c"

#define ASSERT_TRUE(c)                                                                             \
    do {                                                                                           \
        if (!(c)) {                                                                                \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                           \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

static void make_test_uboot(const ota_board_t *b, char slot, uint8_t *buf) {
    memset(buf, 0x5a, E64_UBOOT_SIZE);
    memcpy(buf, FIT_MAGIC, 4);
    for (uint32_t i = 0; i < E64_UBOOT_SIZE; i += 4096)
        buf[i] = (uint8_t)(i >> 12);
    memcpy(buf, FIT_MAGIC, 4);
    if (slot == 'a') {
        memcpy(buf + b->i1_off, SA0, 4);
        memcpy(buf + b->i2_off, SA1, 4);
    } else if (slot == 'b') {
        memcpy(buf + b->i1_off, SB0, 4);
        memcpy(buf + b->i2_off, SB1, 4);
    } else {
        memset(buf + b->i1_off, 0x1f, 4);
        memset(buf + b->i2_off, 0x20, 4);
    }
    sha256_bytes(buf + E64_PAYLOAD_OFF, b->payload_len, buf + b->hash_off);
}

static void write_bin(const char *path, const void *data, size_t len) {
    ensure_parent_dir(path, 0755);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    ASSERT_TRUE(fd >= 0);
    ASSERT_TRUE(write_full(fd, (const uint8_t *)data, len));
    close(fd);
}

static void make_fit(uint32_t total, size_t file_len, uint8_t *out) {
    memset(out, 0, file_len);
    memcpy(out, FIT_MAGIC, 4);
    out[4] = (uint8_t)(total >> 24);
    out[5] = (uint8_t)(total >> 16);
    out[6] = (uint8_t)(total >> 8);
    out[7] = (uint8_t)total;
}

static void put_le32_ota(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static void put_be32_ota(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static size_t make_min_dtb(const char *compat, uint8_t *out) {
    uint8_t sb[128] = {0}, stb[32] = "compatible";
    size_t sl = 0, stl = 11u;
    put_be32_ota(sb + sl, 1u);
    sl += 4u;
    sl += 4u; /* empty root node name "" + pad */
    size_t cl = strlen(compat) + 1u;
    put_be32_ota(sb + sl, 3u);
    put_be32_ota(sb + sl + 4u, (uint32_t)cl);
    put_be32_ota(sb + sl + 8u, 0u);
    sl += 12u;
    memcpy(sb + sl, compat, cl);
    sl = (sl + cl + 3u) & ~3u;
    put_be32_ota(sb + sl, 2u);
    sl += 4u;
    put_be32_ota(sb + sl, 9u);
    sl += 4u;

    size_t off_rsv = 40u, off_s = 56u, off_str = off_s + sl, total = off_str + stl;
    memset(out, 0, total);
    memcpy(out, FIT_MAGIC, 4u);
    put_be32_ota(out + 4u, (uint32_t)total);
    put_be32_ota(out + 8u, (uint32_t)off_s);
    put_be32_ota(out + 12u, (uint32_t)off_str);
    put_be32_ota(out + 16u, (uint32_t)off_rsv);
    put_be32_ota(out + 20u, 17u);
    put_be32_ota(out + 24u, 16u);
    put_be32_ota(out + 28u, 0u);
    put_be32_ota(out + 32u, (uint32_t)stl);
    put_be32_ota(out + 36u, (uint32_t)sl);
    memcpy(out + off_s, sb, sl);
    memcpy(out + off_str, stb, stl);
    return total;
}

static void make_android_boot_compat(uint8_t *out, size_t buf_len, uint32_t ps, uint32_t ksz,
                                     uint32_t rsz, uint32_t raddr, uint32_t hver,
                                     const char *cmdline, const char *compat) {
    memset(out, 0, buf_len);
    memcpy(out, ANDROID_BOOT_MAGIC, 8);
    put_le32_ota(out + 0x08u, ksz);
    put_le32_ota(out + 0x0cu, 0x40080000u);
    put_le32_ota(out + 0x10u, rsz);
    put_le32_ota(out + 0x14u, raddr);
    put_le32_ota(out + 0x18u, 0u);
    put_le32_ota(out + 0x1cu, 0x40f78000u);
    put_le32_ota(out + 0x20u, 0x48000000u);
    put_le32_ota(out + 0x24u, ps);
    put_le32_ota(out + 0x28u, hver);
    if (cmdline) {
        size_t cl = strlen(cmdline);
        if (cl > 511u)
            cl = 511u;
        memcpy(out + 0x40u, cmdline, cl);
    }
    if (compat && (size_t)ps + 256u <= buf_len && ksz >= 256u) {
        uint8_t dtb[256];
        size_t dlen = make_min_dtb(compat, dtb);
        memcpy(out + ps + 64u, dtb, dlen);
    }
}

static void make_android_boot(uint8_t *out, size_t buf_len, uint32_t ps, uint32_t ksz, uint32_t rsz,
                              uint32_t raddr, uint32_t hver, const char *cmdline) {
    make_android_boot_compat(out, buf_len, ps, ksz, rsz, raddr, hver, cmdline, "amazon,crown");
}

static void add_fake_vol(const char *td, int id, const char *name, const char *type, uint64_t ebs,
                         uint64_t eb_sz, uint64_t data_bytes, int upd, const void *content,
                         size_t clen) {
    char vdir[512], p[600], num[64];
    ASSERT_TRUE(fmt_str(vdir, sizeof(vdir), "%s/sys/ubi0/ubi0_%d", td, id));
    ASSERT_TRUE(mkdir_p(vdir, 0755) == 0);
    ASSERT_TRUE(fmt_str(p, sizeof(p), "%s/name", vdir));
    ASSERT_TRUE(write_text_atomic(p, name, 0644));
    ASSERT_TRUE(fmt_str(p, sizeof(p), "%s/type", vdir));
    ASSERT_TRUE(write_text_atomic(p, type, 0644));
    ASSERT_TRUE(fmt_str(p, sizeof(p), "%s/reserved_ebs", vdir));
    snprintf(num, sizeof(num), "%" PRIu64 "\n", ebs);
    ASSERT_TRUE(write_text_atomic(p, num, 0644));
    ASSERT_TRUE(fmt_str(p, sizeof(p), "%s/usable_eb_size", vdir));
    snprintf(num, sizeof(num), "%" PRIu64 "\n", eb_sz);
    ASSERT_TRUE(write_text_atomic(p, num, 0644));
    ASSERT_TRUE(fmt_str(p, sizeof(p), "%s/data_bytes", vdir));
    snprintf(num, sizeof(num), "%" PRIu64 "\n", data_bytes);
    ASSERT_TRUE(write_text_atomic(p, num, 0644));
    ASSERT_TRUE(fmt_str(p, sizeof(p), "%s/upd_marker", vdir));
    snprintf(num, sizeof(num), "%d\n", upd);
    ASSERT_TRUE(write_text_atomic(p, num, 0644));
    ASSERT_TRUE(fmt_str(p, sizeof(p), "%s/dev/ubi0_%d", td, id));
    write_bin(p, content, clen);
}

int main(void) {
    const char *bin = getenv("ECHO64_OTA_BIN");
    ASSERT_TRUE(bin && *bin);

    /* 1. Direct C unit tests: APK DB parser, simulate parser, package token guards */
    char td[256], p[600], cmd[2048];
    snprintf(td, sizeof(td), "/tmp/e64-ota-ut-%d", (int)getpid());
    ASSERT_TRUE(mkdir_p(td, 0755) == 0);

    ASSERT_TRUE(fmt_str(p, sizeof(p), "%s/installed", td));
    ASSERT_TRUE(write_text_atomic(p,
                                  "C:Q1abc\nP:echo64-base\nV:0.1.0-r2\nI:81920\n\n"
                                  "P:alpine-baselayout\nV:3.6.8-r0\nI:12288\n\n",
                                  0644));
    strvec_t db_pkgs = {0}, sim_pkgs = {0};
    int unp_mib = 0;
    ASSERT_TRUE(parse_installed_db(p, &db_pkgs) && db_pkgs.n == 2);
    ASSERT_TRUE(strcmp(db_pkgs.items[0], "alpine-baselayout-3.6.8-r0") == 0);
    ASSERT_TRUE(strcmp(db_pkgs.items[1], "echo64-base-0.1.0-r2") == 0);

    parse_apk_simulate("( 1/2) Installing echo64-base (0.1.0-r2)\n"
                       "( 2/2) Installing alpine-baselayout (3.6.8-r0)\n"
                       "OK: 94 MiB in 2 packages\n",
                       &sim_pkgs, &unp_mib);
    ASSERT_TRUE(sim_pkgs.n == 2 && unp_mib == 94);
    ASSERT_TRUE(strcmp(sim_pkgs.items[0], db_pkgs.items[0]) == 0 &&
                strcmp(sim_pkgs.items[1], db_pkgs.items[1]) == 0);
    sv_free(&db_pkgs);
    sv_free(&sim_pkgs);

    parse_apk_simulate("OK: 1.5 GiB in 100 packages\n", &sim_pkgs, &unp_mib);
    ASSERT_TRUE(unp_mib == 1536);
    sv_free(&sim_pkgs);
    parse_apk_simulate("OK: 512 KiB in 1 packages\n", &sim_pkgs, &unp_mib);
    ASSERT_TRUE(unp_mib == 1);
    sv_free(&sim_pkgs);

    ASSERT_TRUE(validate_pkg_token("techo5-echod") && validate_pkg_token("!echo64-debug") &&
                validate_pkg_token("so:libasound.so.2") && !validate_pkg_token("--root=/tmp") &&
                !validate_pkg_token("bad;rm"));
    ASSERT_TRUE(is_protected_core_pkg("echo64-base") && is_protected_core_pkg("echo64-board-crown") &&
                !is_protected_core_pkg("echo64-debug"));

    /* 2. Multi-call symlinks: echo64-slot-ctl and lsubi */
    char bindir[384], ota_ln[512], sc_ln[512], ls_ln[512];
    ASSERT_TRUE(fmt_str(bindir, sizeof(bindir), "%s/bin", td));
    ASSERT_TRUE(mkdir_p(bindir, 0755) == 0);
    char abs_bin[PATH_MAX];
    ASSERT_TRUE(realpath(bin, abs_bin) != NULL);
    ASSERT_TRUE(fmt_str(ota_ln, sizeof(ota_ln), "%s/echo64-ota", bindir));
    ASSERT_TRUE(fmt_str(sc_ln, sizeof(sc_ln), "%s/echo64-slot-ctl", bindir));
    ASSERT_TRUE(fmt_str(ls_ln, sizeof(ls_ln), "%s/lsubi", bindir));
    ASSERT_TRUE(symlink(abs_bin, ota_ln) == 0 && symlink(abs_bin, sc_ln) == 0 &&
                symlink(abs_bin, ls_ln) == 0);

    /* 3. echo64-slot-ctl --file roundtrips & LEB-3 isolation on cannoli and churro */
    uint8_t *ub_orig = malloc(E64_UBOOT_SIZE), *ub_cur = malloc(E64_UBOOT_SIZE);
    ASSERT_TRUE(ub_orig && ub_cur);
    for (int bi = 0; bi < 2; bi++) {
        const ota_board_t *b = &OTA_BOARDS[bi];
        make_test_uboot(b, 'a', ub_orig);
        snprintf(p, sizeof(p), "%s/ub-%s.img", td, b->name);
        write_bin(p, ub_orig, E64_UBOOT_SIZE);

        snprintf(cmd, sizeof(cmd), "'%s' check --file '%s' --board %s >/dev/null", sc_ln, p,
                 b->name);
        ASSERT_TRUE(system(cmd) == 0);
        snprintf(cmd, sizeof(cmd), "'%s' set b --file '%s' --board %s >/dev/null", sc_ln, p,
                 b->name);
        ASSERT_TRUE(system(cmd) == 0);

        int fd = open(p, O_RDONLY);
        ASSERT_TRUE(fd >= 0 && read_full(fd, ub_cur, E64_UBOOT_SIZE));
        close(fd);
        ASSERT_TRUE(classify_uboot_slot(ub_cur, b) == 'b' && verify_uboot_fit_hash(ub_cur, b));
        uint32_t lo = E64_UBOOT_SLOT_LEB * E64_UBOOT_LEB_SIZE, hi = lo + E64_UBOOT_LEB_SIZE;
        for (uint32_t i = 0; i < E64_UBOOT_SIZE; i++)
            if (i < lo || i >= hi)
                ASSERT_TRUE(ub_cur[i] == ub_orig[i]);

        /* Round-trip b -> a restores original image byte-for-byte */
        snprintf(cmd, sizeof(cmd), "'%s' set a --file '%s' --board %s >/dev/null", sc_ln, p,
                 b->name);
        ASSERT_TRUE(system(cmd) == 0);
        fd = open(p, O_RDONLY);
        ASSERT_TRUE(fd >= 0 && read_full(fd, ub_cur, E64_UBOOT_SIZE));
        close(fd);
        ASSERT_TRUE(memcmp(ub_cur, ub_orig, E64_UBOOT_SIZE) == 0);

        /* Corrupt hash-1 -> set must fail closed without modifying file */
        ub_cur[b->hash_off] ^= 0xff;
        write_bin(p, ub_cur, E64_UBOOT_SIZE);
        snprintf(cmd, sizeof(cmd), "'%s' set b --file '%s' --board %s >/dev/null 2>&1", sc_ln, p,
                 b->name);
        ASSERT_TRUE(system(cmd) != 0);
    }

    /* 4. Fake UBI sysfs tests for status, lsubi, flash-slot, set-default, and flock */
    char sys_d[384], dev_d[384], data_d[384], slot_f[384], board_f[384],
         lock_f[384], log_f[384];
    ASSERT_TRUE(fmt_str(sys_d, sizeof(sys_d), "%s/sys", td));
    ASSERT_TRUE(fmt_str(dev_d, sizeof(dev_d), "%s/dev", td));
    ASSERT_TRUE(fmt_str(data_d, sizeof(data_d), "%s/data", td));
    ASSERT_TRUE(fmt_str(slot_f, sizeof(slot_f), "%s/echo64-slot", td));
    ASSERT_TRUE(fmt_str(board_f, sizeof(board_f), "%s/echo64-board", td));
    ASSERT_TRUE(fmt_str(lock_f, sizeof(lock_f), "%s/ota.lock", td));
    ASSERT_TRUE(fmt_str(log_f, sizeof(log_f), "%s/ota.log", td));
    ASSERT_TRUE(mkdir_p(data_d, 0755) == 0);
    ASSERT_TRUE(fmt_str(p, sizeof(p), "%s/ubi0/ro_mode", sys_d));
    ASSERT_TRUE(write_text_atomic(p, "0\n", 0644));
    ASSERT_TRUE(write_text_atomic(board_f, "cannoli\n", 0644));
    ASSERT_TRUE(write_text_atomic(slot_f, "_a\n", 0644));

    setenv("ECHO64_OTA_SYS_UBI", sys_d, 1);
    setenv("ECHO64_OTA_DEV_DIR", dev_d, 1);
    setenv("ECHO64_OTA_DATA_DIR", data_d, 1);
    setenv("ECHO64_OTA_SLOT_FILE", slot_f, 1);
    setenv("ECHO64_OTA_BOARD_FILE", board_f, 1);
    setenv("ECHO64_OTA_LOCK", lock_f, 1);
    setenv("ECHO64_OTA_LOG", log_f, 1);
    setenv("ECHO64_OTA_FAKE_UBI", "1", 1);

    uint8_t fit_buf[16384], sqfs_buf[16384];
    make_fit(12288, 12288, fit_buf);
    memset(sqfs_buf, 0, sizeof(sqfs_buf));
    memcpy(sqfs_buf, SQFS_MAGIC, 4);
    make_test_uboot(&OTA_BOARDS[0], 'a', ub_orig);

    add_fake_vol(td, 0, "uboot_a", "dynamic", 4, E64_UBOOT_LEB_SIZE, E64_UBOOT_SIZE, 0, ub_orig,
                 E64_UBOOT_SIZE);
    add_fake_vol(td, 1, "boot_a", "dynamic", 8, 4096, 12288, 0, fit_buf, 12288);
    add_fake_vol(td, 2, "system_a", "dynamic", 8, 4096, 8192, 0, sqfs_buf, 8192);
    add_fake_vol(td, 3, "boot_b", "dynamic", 8, 4096, 12288, 0, fit_buf, 12288);
    add_fake_vol(td, 4, "system_b", "dynamic", 8, 4096, 8192, 0, sqfs_buf, 8192);

    snprintf(cmd, sizeof(cmd), "'%s' status >/dev/null && '%s' >/dev/null", ota_ln, ls_ln);
    ASSERT_TRUE(system(cmd) == 0);

    char new_fit_p[512], new_sqfs_p[512];
    ASSERT_TRUE(fmt_str(new_fit_p, sizeof(new_fit_p), "%s/new.itb", td));
    ASSERT_TRUE(fmt_str(new_sqfs_p, sizeof(new_sqfs_p), "%s/new.sqfs", td));
    fit_buf[100] = 0x77;
    sqfs_buf[100] = 0x88;
    write_bin(new_fit_p, fit_buf, 12288);
    write_bin(new_sqfs_p, sqfs_buf, 12288);

    /* Guard: refuse overwriting active slot _a */
    snprintf(cmd, sizeof(cmd), "'%s' flash-slot a '%s' >/dev/null 2>&1", ota_ln, new_fit_p);
    ASSERT_TRUE(system(cmd) != 0);

    /* Guard: Vol+ boot (active=_a, uboot_a default=b) refuses flash-slot b without --force */
    make_test_uboot(&OTA_BOARDS[0], 'b', ub_cur);
    snprintf(p, sizeof(p), "%s/dev/ubi0_0", td);
    write_bin(p, ub_cur, E64_UBOOT_SIZE);
    snprintf(cmd, sizeof(cmd), "'%s' flash-slot b '%s' >/dev/null 2>&1", ota_ln, new_fit_p);
    ASSERT_TRUE(system(cmd) != 0);
    /* Restore default=a */
    write_bin(p, ub_orig, E64_UBOOT_SIZE);

    /* Happy-path flash-slot b writes boot_b + system_b, clears boot-ok-_b, logs critical phase */
    snprintf(p, sizeof(p), "%s/echo64/boot-ok-_b", data_d);
    ASSERT_TRUE(write_text_atomic(p, "ok\n", 0644));
    snprintf(cmd, sizeof(cmd), "'%s' flash-slot b '%s' '%s' >/dev/null", ota_ln, new_fit_p,
             new_sqfs_p);
    ASSERT_TRUE(system(cmd) == 0);
    ASSERT_TRUE(access(p, F_OK) != 0);
    ASSERT_TRUE(access(log_f, R_OK) == 0);

    uint8_t rb[12288];
    snprintf(p, sizeof(p), "%s/dev/ubi0_3", td);
    int fd = open(p, O_RDONLY);
    ASSERT_TRUE(fd >= 0 && read_full(fd, rb, 12288) && rb[100] == 0x77);
    close(fd);
    snprintf(p, sizeof(p), "%s/dev/ubi0_4", td);
    fd = open(p, O_RDONLY);
    ASSERT_TRUE(fd >= 0 && read_full(fd, rb, 12288) && rb[100] == 0x88);
    close(fd);

    /* set-default guards: upd_marker=1, static data_bytes < totalsize, bad SquashFS magic */
    snprintf(p, sizeof(p), "%s/sys/ubi0/ubi0_3/upd_marker", td);
    ASSERT_TRUE(write_text_atomic(p, "1\n", 0644));
    snprintf(cmd, sizeof(cmd), "'%s' set-default b >/dev/null 2>&1", ota_ln);
    ASSERT_TRUE(system(cmd) != 0);
    ASSERT_TRUE(write_text_atomic(p, "0\n", 0644));

    snprintf(p, sizeof(p), "%s/sys/ubi0/ubi0_3/data_bytes", td);
    ASSERT_TRUE(write_text_atomic(p, "8192\n", 0644));
    ASSERT_TRUE(system(cmd) != 0);
    ASSERT_TRUE(write_text_atomic(p, "12288\n", 0644));

    uint8_t bad_sq[8192] = {0};
    snprintf(p, sizeof(p), "%s/dev/ubi0_4", td);
    write_bin(p, bad_sq, sizeof(bad_sq));
    ASSERT_TRUE(system(cmd) != 0);
    write_bin(p, sqfs_buf, 12288);

    /* Static uboot_a refused without --allow-nonatomic, accepted with --allow-nonatomic */
    snprintf(p, sizeof(p), "%s/sys/ubi0/ubi0_0/type", td);
    ASSERT_TRUE(write_text_atomic(p, "static\n", 0644));
    ASSERT_TRUE(system(cmd) != 0);
    snprintf(cmd, sizeof(cmd), "'%s' set-default b --allow-nonatomic >/dev/null", ota_ln);
    ASSERT_TRUE(system(cmd) == 0);
    snprintf(p, sizeof(p), "%s/sys/ubi0/ubi0_0/type", td);
    ASSERT_TRUE(write_text_atomic(p, "dynamic\n", 0644));

    /* Verify /data/uboot_a.bak was created and uboot_a now defaults to slot b */
    snprintf(p, sizeof(p), "%s/uboot_a.bak", data_d);
    struct stat st;
    ASSERT_TRUE(stat(p, &st) == 0 && st.st_size == E64_UBOOT_SIZE);
    snprintf(p, sizeof(p), "%s/dev/ubi0_0", td);
    fd = open(p, O_RDONLY);
    ASSERT_TRUE(fd >= 0 && read_full(fd, ub_cur, E64_UBOOT_SIZE));
    close(fd);
    ASSERT_TRUE(classify_uboot_slot(ub_cur, &OTA_BOARDS[0]) == 'b' &&
                verify_uboot_fit_hash(ub_cur, &OTA_BOARDS[0]));

    /* 5. Exclusive flock contention guard: concurrent mutating OTA must fail immediately */
    int lfd = open(lock_f, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    ASSERT_TRUE(lfd >= 0 && flock(lfd, LOCK_EX | LOCK_NB) == 0);
    snprintf(cmd, sizeof(cmd), "'%s' set-default a >/dev/null 2>&1", ota_ln);
    ASSERT_TRUE(system(cmd) != 0);
    close(lfd);
    snprintf(cmd, sizeof(cmd), "'%s' set-default a >/dev/null", ota_ln);
    ASSERT_TRUE(system(cmd) == 0);

    /* 6. Hermetic eMMC (crown) tests: Android boot validation, flash-slot, set-default, commit, status */
    const ota_board_t *crown = find_board_by_name("crown");
    ASSERT_TRUE(crown != NULL && crown->storage == E64_STORAGE_EMMC &&
                crown->boot_fmt == E64_BOOT_ANDROID);

    char store_d[384], boot_dev_p[384], aboot_p[512], aboot_bad_p[512], emmc_sq_p[512];
    ASSERT_TRUE(fmt_str(store_d, sizeof(store_d), "%s/store", td));
    ASSERT_TRUE(fmt_str(boot_dev_p, sizeof(boot_dev_p), "%s/mmcblk0p9", td));
    ASSERT_TRUE(fmt_str(aboot_p, sizeof(aboot_p), "%s/crown-boot.img", td));
    ASSERT_TRUE(fmt_str(aboot_bad_p, sizeof(aboot_bad_p), "%s/crown-bad.img", td));
    ASSERT_TRUE(fmt_str(emmc_sq_p, sizeof(emmc_sq_p), "%s/crown-sys.sqfs", td));
    ASSERT_TRUE(mkdir_p(store_d, 0755) == 0);

    ASSERT_TRUE(write_text_atomic(board_f, "crown\n", 0644));
    ASSERT_TRUE(write_text_atomic(slot_f, "_a\n", 0644));
    setenv("ECHO64_OTA_STORE_DIR", store_d, 1);
    setenv("ECHO64_OTA_BOOT_DEV", boot_dev_p, 1);

    uint8_t aboot[8192];
    make_android_boot(aboot, sizeof(aboot), 2048u, 2048u, 2048u, 0x44000000u, 0u,
                      "bootopt=64S3,32N2,64N2 cpuidle.off=1");
    aboot[2048] = 0x1f;
    aboot[2049] = 0x8b;
    write_bin(aboot_p, aboot, 6144u);
    write_bin(boot_dev_p, aboot, 6144u);
    write_bin(emmc_sq_p, sqfs_buf, 12288u);

    /* Direct Android boot.img v0 parser checks */
    e64_aboot_info_t abi;
    ASSERT_TRUE(e64_aboot_parse_hdr(aboot, 6144u, E64_CROWN_BOOT_LIMIT, &abi));
    ASSERT_TRUE(abi.page_size == 2048u && abi.total_size == 6144u);
    /* Bad header version */
    make_android_boot(aboot, sizeof(aboot), 2048u, 2048u, 0u, 0x44000000u, 1u, "ok");
    ASSERT_TRUE(!e64_aboot_parse_hdr(aboot, 4096u, E64_CROWN_BOOT_LIMIT, &abi));
    /* Bad page size (non-power-of-2) */
    make_android_boot(aboot, sizeof(aboot), 3000u, 2048u, 0u, 0x44000000u, 0u, "ok");
    ASSERT_TRUE(!e64_aboot_parse_hdr(aboot, 8192u, E64_CROWN_BOOT_LIMIT, &abi));
    /* Ramdisk colliding with ramoops [0x44400000, 0x44500000) and BL31 [0x43000000, 0x43030000) */
    make_android_boot(aboot, sizeof(aboot), 2048u, 2048u, 0x401000u, 0x44000000u, 0u, "ok");
    ASSERT_TRUE(!e64_aboot_parse_hdr(aboot, 0x500000u, E64_CROWN_BOOT_LIMIT, &abi));
    make_android_boot(aboot, sizeof(aboot), 2048u, 2048u, 0x20000u, 0x42ff0000u, 0u, "ok");
    ASSERT_TRUE(!e64_aboot_parse_hdr(aboot, 0x100000u, E64_CROWN_BOOT_LIMIT, &abi));
    /* Non-zero extra_cmdline and non-NUL cmdline end rejected */
    make_android_boot(aboot, sizeof(aboot), 2048u, 2048u, 2048u, 0x44000000u, 0u, "ok");
    aboot[0x260u] = 'x';
    ASSERT_TRUE(!e64_aboot_parse_hdr(aboot, 6144u, E64_CROWN_BOOT_LIMIT, &abi));
    aboot[0x260u] = 0u;
    aboot[0x23fu] = 'y';
    ASSERT_TRUE(!e64_aboot_parse_hdr(aboot, 6144u, E64_CROWN_BOOT_LIMIT, &abi));
    /* Missing or mismatched appended DTB /compatible rejected by validate_android_boot_file */
    make_android_boot_compat(aboot, sizeof(aboot), 2048u, 2048u, 2048u, 0x44000000u, 0u, "ok",
                             "amazon,cannoli");
    write_bin(aboot_bad_p, aboot, 6144u);
    ASSERT_TRUE(!validate_android_boot_file(crown, aboot_bad_p, NULL));
    make_android_boot_compat(aboot, sizeof(aboot), 2048u, 2048u, 2048u, 0x44000000u, 0u, "ok",
                             NULL);
    write_bin(aboot_bad_p, aboot, 6144u);
    ASSERT_TRUE(!validate_android_boot_file(crown, aboot_bad_p, NULL));
    /* Cmdline > 150 chars rejected on crown */
    char long_cmd[160];
    memset(long_cmd, 'x', 151);
    long_cmd[151] = '\0';
    make_android_boot(aboot, sizeof(aboot), 2048u, 2048u, 2048u, 0x44000000u, 0u, long_cmd);
    write_bin(aboot_bad_p, aboot, 6144u);
    ASSERT_TRUE(!validate_android_boot_file(crown, aboot_bad_p, NULL));
    /* Installer cmdline rejected on flash */
    make_android_boot(aboot, sizeof(aboot), 2048u, 2048u, 2048u, 0x44000000u, 0u,
                      "cpuidle.off=1 echo64.install=1");
    write_bin(aboot_bad_p, aboot, 6144u);
    ASSERT_TRUE(!validate_android_boot_file(crown, aboot_bad_p, NULL));

    /* emmc_boot_dev_path resolves PARTNAME=boot from sysfs block uevent and fails closed if absent */
    {
        char blk_d[384], resolved[PATH_MAX], boot_p_dev[448], uev_p[448];
        ASSERT_TRUE(fmt_str(blk_d, sizeof(blk_d), "%s/sysblock", td));
        ASSERT_TRUE(mkdir_p(blk_d, 0755) == 0);
        unsetenv("ECHO64_OTA_BOOT_DEV");
        setenv("ECHO64_OTA_SYS_BLOCK", blk_d, 1);
        ASSERT_TRUE(!emmc_boot_dev_path(crown, resolved));
        ASSERT_TRUE(fmt_str(uev_p, sizeof(uev_p), "%s/mmcblk0p9/uevent", blk_d));
        ASSERT_TRUE(write_text_atomic(uev_p, "DEVNAME=mmcblk0p9\nPARTNAME=boot\n", 0644));
        ASSERT_TRUE(fmt_str(boot_p_dev, sizeof(boot_p_dev), "%s/mmcblk0p9", dev_d));
        write_bin(boot_p_dev, aboot, 6144u);
        ASSERT_TRUE(emmc_boot_dev_path(crown, resolved) && strcmp(resolved, boot_p_dev) == 0);
        setenv("ECHO64_OTA_BOOT_DEV", boot_dev_p, 1);
    }

    /* Seed initial slot A & guard: flash-slot b fails closed when slot.state is missing */
    ASSERT_TRUE(emmc_stage_slot(crown, 'a', aboot_p, emmc_sq_p));
    snprintf(cmd, sizeof(cmd), "'%s' flash-slot b '%s' '%s' >/dev/null 2>&1", ota_ln, aboot_p,
             emmc_sq_p);
    ASSERT_TRUE(system(cmd) != 0);

    emmc_slot_state_t sst;
    memset(&sst, 0, sizeof(sst));
    sst.active = 'a';
    sst.prev = 'a';
    sst.trial = 0;
    sst.tries = 0;
    ASSERT_TRUE(emmc_write_slot_state(&sst));

    /* Status succeeds on eMMC crown */
    snprintf(cmd, sizeof(cmd), "'%s' status >/dev/null", ota_ln);
    ASSERT_TRUE(system(cmd) == 0);

    /* Guard: refuse overwriting active slot a */
    snprintf(cmd, sizeof(cmd), "'%s' flash-slot a '%s' '%s' >/dev/null 2>&1", ota_ln, aboot_p,
             emmc_sq_p);
    ASSERT_TRUE(system(cmd) != 0);

    /* Guard: refuse bad Android boot.img (cmdline > 150 or installer flag) */
    snprintf(cmd, sizeof(cmd), "'%s' flash-slot b '%s' '%s' >/dev/null 2>&1", ota_ln, aboot_bad_p,
             emmc_sq_p);
    ASSERT_TRUE(system(cmd) != 0);

    /* Stage new distinct boot.img + system.sqfs into slot b */
    make_android_boot(aboot, sizeof(aboot), 2048u, 2048u, 2048u, 0x44000000u, 0u,
                      "bootopt=64S3,32N2,64N2 cpuidle.off=1 panic=5");
    aboot[2050] = 0xab;
    write_bin(aboot_p, aboot, 6144u);
    snprintf(cmd, sizeof(cmd), "'%s' flash-slot b '%s' '%s' >/dev/null", ota_ln, aboot_p,
             emmc_sq_p);
    ASSERT_TRUE(system(cmd) == 0);

    /* emmc_stage_slot refuses to sign a corrupt untouched sibling system.sqfs */
    snprintf(p, sizeof(p), "%s/slots/b/system.sqfs", store_d);
    write_bin(p, bad_sq, sizeof(bad_sq));
    ASSERT_TRUE(!emmc_stage_slot(crown, 'b', aboot_p, NULL));
    ASSERT_TRUE(emmc_stage_slot(crown, 'b', aboot_p, emmc_sq_p));

    /* Activate slot b: writes boot dev, verifies readback, writes slot.state with trial=1 tries=2 */
    snprintf(cmd, sizeof(cmd), "'%s' set-default b >/dev/null", ota_ln);
    ASSERT_TRUE(system(cmd) == 0);
    ASSERT_TRUE(emmc_read_slot_state(&sst));
    ASSERT_TRUE(sst.active == 'b' && sst.prev == 'a' && sst.trial == 1 && sst.tries == 2);
    uint8_t rb_aboot[6144];
    fd = open(boot_dev_p, O_RDONLY);
    ASSERT_TRUE(fd >= 0 && read_full(fd, rb_aboot, sizeof(rb_aboot)) && rb_aboot[2050] == 0xab);
    close(fd);

    /* Guard: while trial=1 (active=b, prev=a), refuse overwriting rollback slot a even when running _b */
    ASSERT_TRUE(write_text_atomic(slot_f, "_b\n", 0644));
    snprintf(cmd, sizeof(cmd), "'%s' flash-slot a '%s' '%s' >/dev/null 2>&1", ota_ln, aboot_p,
             emmc_sq_p);
    ASSERT_TRUE(system(cmd) != 0);
    ASSERT_TRUE(write_text_atomic(slot_f, "_a\n", 0644));

    /* commit must refuse while running slot (_a) != slot.state active (b) */
    snprintf(cmd, sizeof(cmd), "'%s' commit >/dev/null 2>&1", ota_ln);
    ASSERT_TRUE(system(cmd) != 0);

    /* Simulate reboot into slot _b -> commit clears trial=0, tries=0 */
    ASSERT_TRUE(write_text_atomic(slot_f, "_b\n", 0644));
    snprintf(cmd, sizeof(cmd), "'%s' commit >/dev/null", ota_ln);
    ASSERT_TRUE(system(cmd) == 0);
    ASSERT_TRUE(emmc_read_slot_state(&sst));
    ASSERT_TRUE(sst.active == 'b' && sst.trial == 0 && sst.tries == 0);

    /* Corrupt slot b rollback boot.img -> set-default a must fail closed before touching boot_dev */
    snprintf(p, sizeof(p), "%s/slots/b/boot.img", store_d);
    uint8_t corrupt_b[6144];
    memcpy(corrupt_b, aboot, sizeof(corrupt_b));
    corrupt_b[2051] ^= 0xff;
    write_bin(p, corrupt_b, sizeof(corrupt_b));
    snprintf(cmd, sizeof(cmd), "'%s' set-default a >/dev/null 2>&1", ota_ln);
    ASSERT_TRUE(system(cmd) != 0);
    /* Restore slot b, corrupt slot a manifest -> set-default a fails closed */
    write_bin(p, aboot, sizeof(aboot));
    snprintf(p, sizeof(p), "%s/slots/a/boot.img", store_d);
    write_bin(p, corrupt_b, sizeof(corrupt_b));
    ASSERT_TRUE(system(cmd) != 0);
    /* Even under --force, missing ANDROID! magic on target boot.img must fail closed */
    memset(corrupt_b, 0x00, 16u);
    write_bin(p, corrupt_b, sizeof(corrupt_b));
    snprintf(cmd, sizeof(cmd), "'%s' set-default a --force >/dev/null 2>&1", ota_ln);
    ASSERT_TRUE(system(cmd) != 0);

    free(ub_orig);
    free(ub_cur);
    (void)rm_rf(td);
    puts("ALL echo64-ota C11 unit & guard tests passed.");
    return 0;
}
