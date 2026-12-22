// SPDX-License-Identifier: GPL-2.0-only
// Unit, golden-vector, RSA-4096, XZ/LZMA2, and end-to-end target-agent mock tests for echo64.c.
#define E64_NO_MAIN
#include "echo64.c"

#define ASSERT_TRUE(c)                                                                             \
    do {                                                                                           \
        if (!(c)) {                                                                                \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                           \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)
#define ASSERT_STREQ(a, b)                                                                         \
    do {                                                                                           \
        if (strcmp((a), (b)) != 0) {                                                               \
            fprintf(stderr, "FAIL %s:%d: '%s' != '%s'\n", __FILE__, __LINE__, (a), (b));           \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

static const char *FIT_HEX[2] = {
    "d00dfeed000001880000003800000178000000280000001100000010000000000000001000000140"
    "00000000000000000000000000000000000000010000000000000001696d61676573000000000001"
    "6664742d31000000"
    "00000003000000b300000000d00dfeed000000b30000003800000094000000280000001100000010"
    "000000000000001f0000005c00000000000000000000000000000000000000010000000000000003"
    "0000001f00000000"
    "616d617a6f6e2c63616e6e6f6c69006d6564696174656b2c6d743835313900000000000163686f73"
    "656e000000000003000000040000000b00000000000000020000000200000009636f6d7061746962"
    "6c65006563686f36"
    "342c696e7374616c6c2d6d6f6465000000000001686173682d310000000000030000000700000005"
    "736861323536000000000003000000200000000a5b858efd24add1499975440088a7d5e80a9e4884"
    "019ca1df9fd43957"
    "7157352300000002000000020000000200000002000000096461746100616c676f0076616c756500",
    "d00dfeed000001880000003800000178000000280000001100000010000000000000001000000140"
    "00000000000000000000000000000000000000010000000000000001696d61676573000000000001"
    "6664742d31000000"
    "00000003000000b300000000d00dfeed000000b30000003800000094000000280000001100000010"
    "000000000000001f0000005c00000000000000000000000000000000000000010000000000000003"
    "0000001e00000000"
    "616d617a6f6e2c63687572726f006d6564696174656b2c6d74383531390000000000000163686f73"
    "656e000000000003000000040000000b00000000000000020000000200000009636f6d7061746962"
    "6c65006563686f36"
    "342c696e7374616c6c2d6d6f6465000000000001686173682d310000000000030000000700000005"
    "736861323536000000000003000000200000000a8912997249396f3d856968047ae59e0beae969bb"
    "f802a7dffb4b15cc"
    "019e503d00000002000000020000000200000002000000096461746100616c676f0076616c756500"};

static void make_synth_uboot(const e64_board_t *b, int var, uint8_t *buf) {
    memset(buf, 0, E64_UBOOT_SIZE);
    memcpy(buf, FIT_MAGIC, 4);
    memcpy(buf + E64_UBOOT_SIZE - 1024, "/images/archive/kernel-1", 25);
    memcpy(buf + E64_PAYLOAD_OFF + b->bootdelay_poff, BD_OLD, 13);
    memcpy(buf + E64_PAYLOAD_OFF + b->mtk_boot_poff, MB_OLD, 60);
    static const struct {
        uint32_t off;
        uint8_t o4[4], n4[4];
    } REV[6] = {{874132, {0x00, 0x04, 0x00, 0x35}, {0x60, 0x05, 0x00, 0x35}},
                {874140, {0xc0, 0x03, 0x00, 0xb4}, {0x20, 0x05, 0x00, 0xb4}},
                {874160, {0x20, 0x03, 0x00, 0x35}, {0x80, 0x04, 0x00, 0x35}},
                {874208, {0xa0, 0x01, 0x00, 0x35}, {0x00, 0x03, 0x00, 0x35}},
                {874240, {0xa1, 0x00, 0x00, 0x54}, {0x01, 0x02, 0x00, 0x54}},
                {874256, {0x1f, 0x20, 0x03, 0xd5}, {0x81, 0x01, 0x00, 0x54}}};
    if (!strcmp(b->name, "cannoli"))
        for (int i = 0; i < 6; i++)
            memcpy(buf + REV[i].off, REV[i].n4, 4);
    if (var == 0 || var == 3) {
        memcpy(buf + b->branch_offs[0], SA0, 4);
        memcpy(buf + b->branch_offs[1], SA1, 4);
    } else if (var == 1) {
        memcpy(buf + b->branch_offs[0], SB0, 4);
        memcpy(buf + b->branch_offs[1], SB1, 4);
    } else if (var == 2) {
        for (int i = 0; i < 6; i++)
            memcpy(buf + REV[i].off, REV[i].o4, 4);
    }
    memcpy(buf + E64_PAYLOAD_OFF + E64_UNLOCK_POFF, var == 3 ? UNLOCK_NEW : b->unlock_old, 8);
    e64_sha256(buf + E64_PAYLOAD_OFF, b->payload_len, buf + b->hash_off);
}

int main(void) {
    char h[65], b64[45], nh[65], rh[65], err[256] = "", wpa[1024], hn[64], psk[45];
    uint8_t dec[128], rnd[32];
    e64_sha256_hex((const uint8_t *)"", 0, h);
    ASSERT_STREQ(h, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    e64_sha256_hex((const uint8_t *)"abc", 3, h);
    ASSERT_STREQ(h, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    ASSERT_TRUE(e64_os_random(rnd, 32) == 0);
    e64_b64_encode32(rnd, b64);
    ASSERT_TRUE(e64_b64_decode(b64, dec, sizeof(dec)) == 32 && !memcmp(rnd, dec, 32));
    ASSERT_TRUE(e64_bl2_checksum16((const uint8_t *)"\x12\x34\x56\x78\x9a", 5) ==
                (0x3412u ^ 0x7856u ^ 0x009au));

    size_t plen = 0, bl = 0;
    char *pem = (char *)e64_read_file("../keys/echo64-2026.rsa.pub", &plen), b64_der[2048] = "";
    if (!pem)
        pem = (char *)e64_read_file("keys/echo64-2026.rsa.pub", &plen);
    ASSERT_TRUE(pem != NULL);
    for (char *p = pem; *p; p++) {
        if (*p == '-') {
            while (*p && *p != '\n')
                p++;
            continue;
        }
        if (!isspace((unsigned char)*p) && bl + 1 < sizeof(b64_der))
            b64_der[bl++] = *p;
    }
    free(pem);
    uint8_t der[1024], ff_sig[512];
    memset(ff_sig, 0xff, 512);
    int dlen = e64_b64_decode(b64_der, der, sizeof(der));
    ASSERT_TRUE(dlen > 530 && mem_find(der, (size_t)dlen, E64_RSA4096_MOD, 512) != NULL &&
                !memcmp(der + dlen - 3, "\x01\x00\x01", 3));
    ASSERT_TRUE(!e64_rsa4096_verify_sha256((const uint8_t *)"msg", 3, ff_sig, 512));

    uint8_t xzb[128], xzo[128] = {0};
    size_t xzl = 0;
    int xzn = e64_hex_decode(
        "fd377a585a000000ff12d9410200210100000000372797d6e0004900245d003298c94f8bef80a896"
        "32deec25ceee1c24776eb55cd146ad4a72a358dc8b16344f50e000000001384a5ea110a106729e7a"
        "010000000000595a",
        xzb, sizeof(xzb));
    ASSERT_TRUE(
        xzn == 88 && e64_xz_decompress(xzb, (size_t)xzn, xzo, sizeof(xzo), &xzl) == 0 &&
        xzl == 74 &&
        !memcmp(xzo, "echo64-xz-test! echo64-xz-test! echo64-xz-test! 1234567890 echo64-xz-test!",
                74));
    xzb[30] ^= 0x55;
    ASSERT_TRUE(e64_xz_decompress(xzb, (size_t)xzn, xzo, sizeof(xzo), &xzl) < 0);

    uint8_t *raw = (uint8_t *)malloc(E64_UBOOT_SIZE), *nand = (uint8_t *)malloc(E64_UBOOT_SIZE),
            *ram = (uint8_t *)malloc(E64_UBOOT_SIZE);
    for (int v = 0; v < 4; v++) {
        make_synth_uboot(&E64_BOARDS[0], v, raw);
        ASSERT_TRUE(e64_canonicalize_uboot(raw, E64_UBOOT_SIZE, &E64_BOARDS[0], nand, ram, err,
                                           sizeof(err)) == 0);
        e64_sha256_hex(nand, E64_UBOOT_SIZE, nh);
        e64_sha256_hex(ram, E64_UBOOT_SIZE, rh);
        ASSERT_STREQ(nh, "5476ad2950458ab8bcd94a109fa2206cf8f8bd3a6d92c7028a47848227300e5c");
        ASSERT_STREQ(rh, "b53db2f9ad0b8a40ceba0abb9ccdd56e3a099400166ab37ec004514796f9ee07");
    }
    for (int v = 0; v < 4; v += 3) {
        make_synth_uboot(&E64_BOARDS[1], v, raw);
        ASSERT_TRUE(e64_canonicalize_uboot(raw, E64_UBOOT_SIZE, &E64_BOARDS[1], nand, ram, err,
                                           sizeof(err)) == 0);
        e64_sha256_hex(nand, E64_UBOOT_SIZE, nh);
        e64_sha256_hex(ram, E64_UBOOT_SIZE, rh);
        ASSERT_STREQ(nh, "252260ef3516429d86d767708504a09b0ded9b99b0c6e592564524d9996d46b5");
        ASSERT_STREQ(rh, "a07e842242a2f6556bff0215d9dd9ad709f485994784d62c2eb29df16ee5fc72");
        memcpy(ram + E64_PAYLOAD_OFF + 0x16e54u, "\x06\xc0\x3e\xd5", 4);
        ASSERT_TRUE(
            e64_arm_bl2_el3_handoff(ram, E64_UBOOT_SIZE, &E64_BOARDS[1], err, sizeof(err)) == 0 &&
            e64_check_uboot(ram, E64_UBOOT_SIZE, &E64_BOARDS[1], NULL, NULL, err, sizeof(err)) ==
                0);
    }
    free(raw);
    free(nand);
    free(ram);

    static const char *EXP_RAM[2] = {
        "6b3d1edbebd1c194a1e26995875e159e0e7299e69e3bd41281c7da0aae358384",
        "866ed186b11e7c254d359a767b3a98861a646a72b7d2ff67bdcbdbe268341271"};
    for (int i = 0; i < 2; i++) {
        uint8_t fit[512], rfit[512];
        ASSERT_TRUE(e64_hex_decode(FIT_HEX[i], fit, sizeof(fit)) == 392);
        ASSERT_TRUE(e64_validate_boot_fit(fit, 392, &E64_BOARDS[i], true, rfit, err, sizeof(err)) ==
                    0);
        e64_sha256_hex(rfit, 392, rh);
        ASSERT_STREQ(rh, EXP_RAM[i]);
        ASSERT_TRUE(
            e64_validate_boot_fit(rfit, 392, &E64_BOARDS[i], false, NULL, err, sizeof(err)) < 0 &&
            e64_validate_boot_fit(fit, 392, &E64_BOARDS[1 - i], false, NULL, err, sizeof(err)) < 0);
    }
    ASSERT_TRUE(build_wpa("My\"Net", "secret123", "de", wpa, sizeof(wpa)) == 0 &&
                strstr(wpa, "country=DE") && strstr(wpa, "ssid=\"My\\\"Net\"") &&
                strstr(wpa, "freq_list=5180 ") && strstr(wpa, "priority=10") &&
                strstr(wpa, "priority=1\n"));
    ASSERT_TRUE(build_wpa("Net", "short", "US", wpa, sizeof(wpa)) < 0 &&
                build_wpa("Net", "secret123", "USA", wpa, sizeof(wpa)) < 0);
    derive_host("  Kitchen Echo (Dot 5)! ", hn);
    ASSERT_STREQ(hn, "kitchen-echo-dot-5");
    ASSERT_TRUE(check_host("kitchen-echo-5") == 0 && check_host("-bad") < 0 &&
                check_host("BadCaps") < 0);
    char world[128], sfn[64], cc_ok[8] = "de", cc_bad[8] = "D1";
    ASSERT_TRUE(build_world_packages("cannoli", "echo64-bluetooth,echo64-debug", world,
                                     sizeof(world)) == 0);
    ASSERT_STREQ(world, "echo64-board-cannoli\necho64-bluetooth\necho64-debug\n");
    ASSERT_TRUE(build_world_packages("cannoli", "-badpkg", world, sizeof(world)) < 0);
    ASSERT_TRUE(build_world_packages("cannoli", "a,b,c", world, 24) < 0);
    ASSERT_TRUE(resolve_profile_image("cannoli", "", "", false, sfn, sizeof(sfn), world,
                                      sizeof(world), err, sizeof(err)) == 0);
    ASSERT_STREQ(sfn, "system-cannoli-base.sqfs");
    ASSERT_STREQ(world, "");
    ASSERT_TRUE(resolve_profile_image("churro", "full", "", false, sfn, sizeof(sfn), world,
                                      sizeof(world), err, sizeof(err)) == 0);
    ASSERT_STREQ(sfn, "system-churro-base.sqfs");
    ASSERT_STREQ(world, "echo64-board-churro\necho64-bluetooth\necho64-debug\n");
    ASSERT_TRUE(resolve_profile_image("cannoli", "techo5", "", false, sfn, sizeof(sfn), world,
                                      sizeof(world), err, sizeof(err)) < 0);
    ASSERT_TRUE(check_country_code(cc_ok) == 0 && strcmp(cc_ok, "DE") == 0);
    ASSERT_TRUE(check_country_code(cc_bad) < 0);
    ASSERT_TRUE(parse_psk("gen", psk) == 0 && strlen(psk) == 44 &&
                parse_psk("AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA=", psk) < 0);
    ASSERT_TRUE(csv_has("uboot_a", "uboot_a") && !csv_has("uboot_a", "boot_a"));
    ASSERT_TRUE(
        check_ssh_keys(
            "ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAILM+rvN+ot98qgEN796jTiQfZfG1KaT0PtFDJ/XFSqti u@h\n") ==
            1 &&
        check_ssh_keys("-----BEGIN OPENSSH PRIVATE KEY-----\n") < 0);

#ifndef _WIN32
    char td[256], cmd[2048], fitp[320], sqfsp[320], mdir[320], ws[320], p[400];
    snprintf(td, sizeof(td), "/tmp/e64-ut-%d", (int)getpid());
    snprintf(ws, sizeof(ws), "%s/ws", td);
    snprintf(mdir, sizeof(mdir), "%s/mock", td);
    snprintf(fitp, sizeof(fitp), "%s/boot.itb", td);
    snprintf(sqfsp, sizeof(sqfsp), "%s/sys.sqfs", td);
    e64_mkdirs(ws);
    if (system("command -v openssl >/dev/null 2>&1") == 0) {
        snprintf(
            cmd, sizeof(cmd),
            "openssl genrsa -out '%s/k.pem' 4096 2>/dev/null && openssl rsa -in '%s/k.pem' -modulus -noout | sed 's/^Modulus=//' > '%s/mod.hex' && printf 'hello-echo64\\n' > '%s/msg' && openssl dgst -sha256 -sign '%s/k.pem' -out '%s/sig' '%s/msg'",
            td, td, td, td, td, td, td);
        ASSERT_TRUE(system(cmd) == 0);
        size_t ml = 0, sl = 0, hl = 0;
        uint8_t *msg, *sig, *mhex, mod[512];
        snprintf(p, sizeof(p), "%s/msg", td);
        msg = e64_read_file(p, &ml);
        snprintf(p, sizeof(p), "%s/sig", td);
        sig = e64_read_file(p, &sl);
        snprintf(p, sizeof(p), "%s/mod.hex", td);
        mhex = e64_read_file(p, &hl);
        ASSERT_TRUE(msg && sig && mhex && sl == 512);
        while (hl && isspace(mhex[hl - 1]))
            mhex[--hl] = '\0';
        ASSERT_TRUE(e64_hex_decode((char *)mhex, mod, 512) == 512 &&
                    rsa4096_verify_mod(mod, msg, ml, sig, sl));
        msg[0] ^= 1;
        ASSERT_TRUE(!rsa4096_verify_mod(mod, msg, ml, sig, sl));
        msg[0] ^= 1;
        sig[99] ^= 1;
        ASSERT_TRUE(!rsa4096_verify_mod(mod, msg, ml, sig, sl));
        free(msg);
        free(sig);
        free(mhex);
    }
    uint8_t fit[512], sqfs[4096] = {'h', 's', 'q', 's', 1, 2, 3, 4}, *rb;
    size_t rl = 0;
    struct stat st;
    ASSERT_TRUE(e64_hex_decode(FIT_HEX[0], fit, sizeof(fit)) == 392 &&
                !e64_atomic_write(fitp, fit, 392, NULL, 0) &&
                !e64_atomic_write(sqfsp, sqfs, sizeof(sqfs), NULL, 0));
    snprintf(
        cmd, sizeof(cmd),
        "E64_MOCK_DIR='%s' ./echo64 --dir '%s' --mock install --board cannoli --boot '%s' --system '%s' --wifi-reuse --ssh-gen --name 'Desk Dot' --esphome-key gen --packages 'echo64-bluetooth,echo64-debug' --yes >/dev/null 2>&1",
        mdir, ws, fitp, sqfsp);
    ASSERT_TRUE(system(cmd) == 0);
    snprintf(p, sizeof(p), "%s/mnt/data/techo5-linux/hostname", mdir);
    rb = e64_read_file(p, &rl);
    ASSERT_TRUE(rb != NULL);
    ASSERT_STREQ((char *)rb, "desk-dot\n");
    free(rb);
    snprintf(p, sizeof(p), "%s/mnt/data/misc/echolocal/name", mdir);
    rb = e64_read_file(p, &rl);
    ASSERT_TRUE(rb != NULL);
    ASSERT_STREQ((char *)rb, "Desk Dot\n");
    free(rb);
    snprintf(p, sizeof(p), "%s/mnt/data/misc/echolocal/psk", mdir);
    ASSERT_TRUE(stat(p, &st) == 0 && (st.st_mode & 0777) == 0600 && st.st_size == 45);
    snprintf(p, sizeof(p), "%s/mnt/data/techo5-linux/firstboot-world", mdir);
    rb = e64_read_file(p, &rl);
    ASSERT_TRUE(rb && strstr((char *)rb, "echo64-debug\n"));
    free(rb);
    snprintf(p, sizeof(p), "%s/dev/ubi0_0", mdir);
    rb = e64_read_file(p, &rl);
    ASSERT_TRUE(rb && rl == E64_UBOOT_SIZE && !memcmp(rb + 4, "MOCKNAND", 8));
    free(rb);

    snprintf(
        cmd, sizeof(cmd),
        "E64_MOCK_DIR='%s' ./echo64 --dir '%s' --mock --mock-fault uboot install --board cannoli --boot '%s' --system '%s' --yes >/dev/null 2>&1",
        mdir, ws, fitp, sqfsp);
    ASSERT_TRUE(system(cmd) != 0);
    snprintf(p, sizeof(p), "%s/dev/ubi0_0", mdir);
    rb = e64_read_file(p, &rl);
    ASSERT_TRUE(rb && rl == E64_UBOOT_SIZE && !memcmp(rb, "\xd0\x0d\xfe\xedORIG", 8));
    free(rb);
    snprintf(
        cmd, sizeof(cmd),
        "E64_MOCK_DIR='%s' ./echo64 --dir '%s' --mock --mock-fault corrupt-uboot install --board cannoli --boot '%s' --system '%s' --yes >/dev/null 2>&1",
        mdir, ws, fitp, sqfsp);
    ASSERT_TRUE(system(cmd) == 0);
    snprintf(p, sizeof(p), "%s/dev/ubi0_0", mdir);
    rb = e64_read_file(p, &rl);
    ASSERT_TRUE(rb && rl == E64_UBOOT_SIZE && !memcmp(rb + 4, "MOCKNAND", 8));
    free(rb);
    snprintf(p, sizeof(p), "%s/ag.sh", td);
    ASSERT_TRUE(
        !e64_atomic_write(p, (const uint8_t *)TARGET_AGENT_SH, strlen(TARGET_AGENT_SH), NULL, 0));
    snprintf(
        cmd, sizeof(cmd),
        "M='%s'; mkdir -p \"$M/mnt/data/misc/wifi\" && rm -f \"$M/mnt/data/techo5-linux/wpa_supplicant.conf\" && printf 'ctrl_interface=/data/misc/wifi/sockets\\nwowlan_triggers=any\\nnetwork={\\n\\tssid=486f6d65486578\\n\\tpsk=\"secret123\"\\n\\tmax_oper_chwidth=255\\n}\\n' > \"$M/mnt/data/misc/wifi/wpa_supplicant.conf\" && E64_ROOT=\"$M\" sh '%s/ag.sh' seed reuse \"$M/mnt/data/misc/wifi/wpa_supplicant.conf\" DE none '' >/dev/null",
        mdir, td);
    ASSERT_TRUE(system(cmd) == 0);
    snprintf(p, sizeof(p), "%s/mnt/data/techo5-linux/wpa_supplicant.conf", mdir);
    rb = e64_read_file(p, &rl);
    ASSERT_TRUE(rb && strstr((char *)rb, "ctrl_interface=/run/wpa") &&
                strstr((char *)rb, "ssid=486f6d65486578") &&
                !strstr((char *)rb, "max_oper_chwidth"));
    free(rb);

    snprintf(cmd, sizeof(cmd),
             "ls -1d '%s'/devices/MOCK12345678/backups/* | head -n1 > '%s/bkp.path'", ws, td);
    ASSERT_TRUE(system(cmd) == 0);
    snprintf(p, sizeof(p), "%s/bkp.path", td);
    char *bp = (char *)e64_read_file(p, &rl);
    ASSERT_TRUE(bp != NULL);
    bp[strcspn(bp, "\r\n")] = '\0';
    snprintf(
        cmd, sizeof(cmd),
        "./echo64 --dir '%s' --mock restore --board cannoli --boot '%s' --backup '%s' --volumes boot_a,uboot_a --yes >/dev/null 2>&1",
        ws, fitp, bp);
    ASSERT_TRUE(system(cmd) == 0);
    snprintf(
        cmd, sizeof(cmd),
        "./echo64 --dir '%s' --mock --mock-fault ser restore --board cannoli --boot '%s' --backup '%s' --yes >/dev/null 2>&1",
        ws, fitp, bp);
    ASSERT_TRUE(system(cmd) != 0);
    snprintf(
        cmd, sizeof(cmd),
        "./echo64 --dir '%s' --mock restore --board cannoli --boot '%s' --backup '%s' --volumes tee1 --yes >/dev/null 2>&1",
        ws, fitp, bp);
    ASSERT_TRUE(system(cmd) != 0);
    snprintf(
        cmd, sizeof(cmd),
        "./echo64 --dir '%s' --mock restore --board cannoli --boot '%s' --backup '%s' --volumes tee1 --allow-firmware --yes >/dev/null 2>&1",
        ws, fitp, bp);
    ASSERT_TRUE(system(cmd) == 0);
    uint8_t cfit[512];
    ASSERT_TRUE(e64_hex_decode(FIT_HEX[1], cfit, sizeof(cfit)) == 392);
    snprintf(p, sizeof(p), "%s/churro.itb", td);
    ASSERT_TRUE(!e64_atomic_write(p, cfit, 392, NULL, 0));
    snprintf(
        cmd, sizeof(cmd),
        "BIN=\"$PWD/echo64\"; cd '%s' && printf '\\n2\\n5\\n%s\\n' | E64_MOCK_DIR='%s' \"$BIN\" --mock >/dev/null 2>&1",
        ws, p, mdir);
    ASSERT_TRUE(system(cmd) == 0);
    free(bp);

    char migd[320], mbkp[320], privk[320];
    snprintf(migd, sizeof(migd), "%s/mig", td);
    snprintf(mbkp, sizeof(mbkp), "%s/mig-bkp", td);
    snprintf(privk, sizeof(privk), "%s/priv.key", td);
    ASSERT_TRUE(!e64_atomic_write(privk, (const uint8_t *)"-----BEGIN OPENSSH PRIVATE KEY-----\nx\n",
                                  38, NULL, 0));
    snprintf(
        cmd, sizeof(cmd),
        "R='%s'; mkdir -p \"$R/bin\" \"$R/dev\" \"$R/etc\" \"$R/proc/device-tree\" "
        "\"$R/data/techo5-linux/ssh\" \"$R/sys/class/ubi/ubi0\" \"$R/sys/class/block\" && "
        "printf 'amazon,cannoli\\0mediatek,mt8519\\0' > \"$R/proc/device-tree/compatible\" && "
        "printf 'MIG12345678' > \"$R/proc/device-tree/serial-number\" && "
        "printf '_b\\n' > \"$R/etc/cannoli-slot\" && echo 0 > \"$R/sys/class/ubi/ubi0/ro_mode\" && "
        "printf 'MemAvailable: 262144 kB\\n' > \"$R/proc/meminfo\" && "
        "touch \"$R/sys/class/block/ubiblock0_9\" && "
        "printf 'ssid=\"MigNet\"\\npsk=\"secret123\"\\n' > \"$R/data/techo5-linux/wifi.conf\" && "
        "printf 'ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAILM+rvN+ot98qgEN796jTiQfZfG1KaT0PtFDJ/XFSqti mig@h\\n' > \"$R/data/techo5-linux/ssh/authorized_keys\" && "
        "for spec in '0:uboot_a:4:1032192' '3:tee1:5:647168' '4:tee2:5:647168' '7:boot_a:53:4096' '9:system_a:508:4096'; do "
        "IFS=: read id nm eb us <<EOF\n$spec\nEOF\n"
        "vd=\"$R/sys/class/ubi/ubi0/ubi0_$id\"; mkdir -p \"$vd\"; printf '%%s' \"$nm\" > \"$vd/name\"; "
        "echo \"$eb\" > \"$vd/reserved_ebs\"; echo 258048 > \"$vd/usable_eb_size\"; "
        "echo \"$us\" > \"$vd/data_bytes\"; echo 0 > \"$vd/upd_marker\"; "
        "dd if=/dev/zero of=\"$R/dev/ubi0_$id\" bs=\"$us\" count=1 2>/dev/null; done && "
        "cat > \"$R/bin/ubiblock\" <<'EOS'\n#!/bin/sh\n"
        "case \"${1:-}\" in\n"
        "  update) cp \"$3\" \"$2\"; if [ -n \"${MIG_FAIL_UB:-}\" ] && echo \"$2\" | grep -q 'ubi0_0$' && [ ! -f \"$2.f1\" ]; then touch \"$2.f1\"; printf Z | dd of=\"$2\" bs=1 count=1 conv=notrunc 2>/dev/null; fi ;;\n"
        "  remove) rm -f \"$E64_ROOT/sys/class/block/ubiblock${2##*/ubi}\" ;;\n"
        "  *) echo 'usage: ubiblock update|create|remove <dev>' >&2; exit 1 ;;\n"
        "esac\nEOS\nchmod 755 \"$R/bin/ubiblock\"",
        migd);
    ASSERT_TRUE(system(cmd) == 0);
    uint8_t *mub = (uint8_t *)malloc(E64_UBOOT_SIZE);
    char orig_ub_sha[65];
    make_synth_uboot(&E64_BOARDS[0], 2, mub);
    e64_sha256_hex(mub, E64_UBOOT_SIZE, orig_ub_sha);
    snprintf(p, sizeof(p), "%s/dev/ubi0_0", migd);
    ASSERT_TRUE(!e64_atomic_write(p, mub, E64_UBOOT_SIZE, NULL, 0));
    free(mub);

    /* Guard checks: churro, private --ssh-key, aarch64, slot _a, mounted system_a, old tee1 */
    snprintf(cmd, sizeof(cmd),
             "./echo64 --dir '%s' --mock migrate root@192.0.2.10 --board churro --boot '%s' --system '%s' --yes >/dev/null 2>&1",
             ws, fitp, sqfsp);
    ASSERT_TRUE(system(cmd) != 0);
    snprintf(cmd, sizeof(cmd),
             "./echo64 --dir '%s' --mock migrate root@192.0.2.10 --ssh-key '%s' --boot '%s' --system '%s' --yes >/dev/null 2>&1",
             ws, privk, fitp, sqfsp);
    ASSERT_TRUE(system(cmd) != 0);
    snprintf(cmd, sizeof(cmd),
             "E64_MOCK_DIR='%s' E64_MOCK_PRESET=1 E64_MOCK_ARCH=aarch64 ./echo64 --dir '%s' --mock migrate root@192.0.2.10 --boot '%s' --system '%s' --allow-old-tee --yes >/dev/null 2>&1",
             migd, ws, fitp, sqfsp);
    ASSERT_TRUE(system(cmd) != 0);
    snprintf(p, sizeof(p), "%s/etc/cannoli-slot", migd);
    ASSERT_TRUE(!e64_atomic_write(p, (const uint8_t *)"_a\n", 3, NULL, 0));
    snprintf(cmd, sizeof(cmd),
             "E64_MOCK_DIR='%s' E64_MOCK_PRESET=1 E64_MOCK_ARCH=armv7l ./echo64 --dir '%s' --mock migrate root@192.0.2.10 --boot '%s' --system '%s' --allow-old-tee --yes >/dev/null 2>&1",
             migd, ws, fitp, sqfsp);
    ASSERT_TRUE(system(cmd) != 0);
    ASSERT_TRUE(!e64_atomic_write(p, (const uint8_t *)"_b\n", 3, NULL, 0));
    snprintf(p, sizeof(p), "%s/proc/mounts", migd);
    ASSERT_TRUE(!e64_atomic_write(p, (const uint8_t *)"/dev/ubiblock0_9 / squashfs ro 0 0\n", 35,
                                  NULL, 0));
    ASSERT_TRUE(system(cmd) != 0);
    remove(p);
    snprintf(cmd, sizeof(cmd),
             "E64_MOCK_DIR='%s' E64_MOCK_PRESET=1 E64_MOCK_ARCH=armv7l ./echo64 --dir '%s' --mock migrate root@192.0.2.10 --boot '%s' --system '%s' --yes >/dev/null 2>&1",
             migd, ws, fitp, sqfsp);
    ASSERT_TRUE(system(cmd) != 0);

    /* Dry-run: backs up and prepares uboot_a without touching flash or ubiblock0_9 */
    snprintf(cmd, sizeof(cmd),
             "E64_MOCK_DIR='%s' E64_MOCK_PRESET=1 E64_MOCK_ARCH=armv7l ./echo64 --dir '%s' --mock migrate root@192.0.2.10 --boot '%s' --system '%s' --backup '%s' --allow-old-tee --dry-run >/dev/null 2>&1",
             migd, ws, fitp, sqfsp, mbkp);
    ASSERT_TRUE(system(cmd) == 0);
    snprintf(p, sizeof(p), "%s/sys/class/block/ubiblock0_9", migd);
    ASSERT_TRUE(stat(p, &st) == 0);
    snprintf(p, sizeof(p), "%s/dev/ubi0_0", migd);
    rb = e64_read_file(p, &rl);
    ASSERT_TRUE(rb && rl == E64_UBOOT_SIZE);
    e64_sha256_hex(rb, rl, h);
    free(rb);
    ASSERT_STREQ(h, orig_ub_sha);

    /* Autonomous uboot_a rollback on write corruption */
    snprintf(cmd, sizeof(cmd),
             "MIG_FAIL_UB=1 E64_MOCK_DIR='%s' E64_MOCK_PRESET=1 E64_MOCK_ARCH=armv7l ./echo64 --dir '%s' --mock migrate root@192.0.2.10 --boot '%s' --system '%s' --backup '%s' --allow-old-tee --yes >/dev/null 2>&1",
             migd, ws, fitp, sqfsp, mbkp);
    ASSERT_TRUE(system(cmd) != 0);
    snprintf(p, sizeof(p), "%s/dev/ubi0_0", migd);
    rb = e64_read_file(p, &rl);
    ASSERT_TRUE(rb && rl == E64_UBOOT_SIZE);
    e64_sha256_hex(rb, rl, h);
    free(rb);
    ASSERT_STREQ(h, orig_ub_sha);

    /* Full happy-path SSH migration using Go `ubiblock update` (no ubiupdatevol) */
    snprintf(p, sizeof(p), "%s/sys/class/block/ubiblock0_9", migd);
    ASSERT_TRUE(!e64_atomic_write(p, (const uint8_t *)"", 0, NULL, 0));
    snprintf(cmd, sizeof(cmd),
             "E64_MOCK_DIR='%s' E64_MOCK_PRESET=1 E64_MOCK_ARCH=armv7l ./echo64 --dir '%s' --mock migrate root@192.0.2.10 --boot '%s' --system '%s' --backup '%s' --packages 'techo5-echod,techo5-airplay2' --allow-old-tee --yes >/dev/null 2>&1",
             migd, ws, fitp, sqfsp, mbkp);
    ASSERT_TRUE(system(cmd) == 0);
    snprintf(p, sizeof(p), "%s/sys/class/block/ubiblock0_9", migd);
    ASSERT_TRUE(stat(p, &st) != 0);
    snprintf(p, sizeof(p), "%s/dev/ubi0_0", migd);
    rb = e64_read_file(p, &rl);
    ASSERT_TRUE(rb && rl == E64_UBOOT_SIZE);
    e64_sha256_hex(rb, rl, h);
    free(rb);
    ASSERT_STREQ(h, "5476ad2950458ab8bcd94a109fa2206cf8f8bd3a6d92c7028a47848227300e5c");
    snprintf(p, sizeof(p), "%s/data/uboot_a.bak", migd);
    rb = e64_read_file(p, &rl);
    ASSERT_TRUE(rb && rl == E64_UBOOT_SIZE);
    e64_sha256_hex(rb, rl, h);
    free(rb);
    ASSERT_STREQ(h, orig_ub_sha);
    snprintf(p, sizeof(p), "%s/data/techo5-linux/wpa_supplicant.conf", migd);
    rb = e64_read_file(p, &rl);
    ASSERT_TRUE(rb && strstr((char *)rb, "ssid=\"MigNet\"") &&
                strstr((char *)rb, "freq_list=5180 ") && strstr((char *)rb, "priority=10") &&
                strstr((char *)rb, "priority=1\n"));
    free(rb);
    snprintf(p, sizeof(p), "%s/data/techo5-linux/authorized_keys", migd);
    rb = e64_read_file(p, &rl);
    ASSERT_TRUE(rb && strstr((char *)rb, "mig@h"));
    free(rb);
    snprintf(p, sizeof(p), "%s/data/techo5-linux/firstboot-world", migd);
    rb = e64_read_file(p, &rl);
    ASSERT_TRUE(rb && strstr((char *)rb, "echo64-board-cannoli\ntecho5-echod\ntecho5-airplay2\n"));
    free(rb);

    /* Unknown command must fail immediately without attempting release fetch or boot */
    ASSERT_TRUE(system("./echo64 nonexistent-cmd --board cannoli >/dev/null 2>&1") != 0);
    snprintf(
        cmd, sizeof(cmd),
        "E64_MOCK_DIR='%s' ./echo64 --dir '%s' --mock install --board cannoli --boot '%s' --system '%s' --wifi-reuse --wifi-country \"US';bad\" --yes >/dev/null 2>&1",
        mdir, ws, fitp, sqfsp);
    ASSERT_TRUE(system(cmd) != 0);

    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", td);
    if (system(cmd)) {
    }
#endif
#ifdef __linux__
    /* Verify Fastboot USB descriptor parsing and sysfs binary reads (st_size=65553 > EOF). */
    static const uint8_t fb_desc[] = {
        18,   1,    0x00, 0x02, 0x00, 0x00, 0x00, 64,   0x49, 0x19, 0x60, 0x06,
        0x00, 0x01, 1,    2,    3,    1,    9,    2,    32,   0,    1,    1,
        0,    0xc0, 50,   9,    4,    0,    0,    2,    0xff, 0x42, 0x03, 0,
        7,    5,    0x81, 0x02, 0x00, 0x02, 0,    7,    5,    0x01, 0x02, 0x00,
        0x02, 0};
    int lifn = -1, lei = -1, leo = -1;
    ASSERT_TRUE(fb_parse_desc(fb_desc, sizeof(fb_desc), &lifn, &lei, &leo));
    ASSERT_TRUE(lifn == 0 && lei == 0x81 && leo == 0x01);
    ASSERT_TRUE(!fb_parse_desc(fb_desc, 18, &lifn, &lei, &leo));
    DIR *ud = opendir("/sys/bus/usb/devices");
    if (ud) {
        struct dirent *ude;
        while ((ude = readdir(ud)) != NULL) {
            char dp[512];
            uint8_t dbin[4096];
            snprintf(dp, sizeof(dp), "/sys/bus/usb/devices/%s/descriptors", ude->d_name);
            if (access(dp, R_OK) != 0)
                continue;
            size_t dn = sys_read_bin(dp, dbin, sizeof(dbin));
            ASSERT_TRUE(dn >= 18 && dbin[0] == 18 && dbin[1] == 1);
            break;
        }
        closedir(ud);
    }
#endif
    static const struct {
        const char *env, *pfx;
        uint32_t code_off;
    } HK[2] = {{"ECHO64_HOOK_CANNOLI_BIN", "fdt: help omitted in Cannoli button-test build", 0xD5580u},
               {"ECHO64_HOOK_CHURRO_BIN", "fdt: help omitted in Churro button-test build", 0xD51A0u}};
    for (int i = 0; i < 2; i++) {
        const char *hp = getenv(HK[i].env);
        if (!hp || !*hp)
            continue;
        const e64_board_t *b = &E64_BOARDS[i];
        size_t cl = 0, pad = HK[i].code_off - b->hook_off;
        uint8_t *code = e64_read_file(hp, &cl), blob[2048] = {0}, emb[2048] = {0}, bl4[4];
        ASSERT_TRUE(code && pad + cl <= b->hook_slot_len);
        memcpy(blob, HK[i].pfx, strlen(HK[i].pfx));
        memcpy(blob + pad, code, cl);
        free(code);
        int el = e64_hex_decode(b->hook_blob_hex, emb, sizeof(emb));
        ASSERT_TRUE(el == (int)(pad + cl) && !memcmp(blob, emb, (size_t)el));
        ASSERT_TRUE(!memcmp(blob + (b->branch_offs[0] - E64_PAYLOAD_OFF - b->hook_off), SA0, 4) &&
                    !memcmp(blob + (b->branch_offs[1] - E64_PAYLOAD_OFF - b->hook_off), SA1, 4));
        put_le32(bl4, 0x94000000u | (((HK[i].code_off - b->hook_call_off) >> 2) & 0x03ffffffu));
        ASSERT_TRUE(!memcmp(bl4, b->hook_call_new, 4));
    }
    const char *el3p = getenv("ECHO64_HOOK_EL3_BIN");
    if (el3p && *el3p) {
        size_t el = 0;
        uint8_t *eb = e64_read_file(el3p, &el), exp[sizeof(E64_EL3_HANDOFF)];
        for (size_t i = 0; i < 65; i++)
            put_le32(exp + i * 4u, E64_EL3_HANDOFF[i]);
        ASSERT_TRUE(eb && el == sizeof(exp) && !memcmp(eb, exp, el));
        free(eb);
    }
    const char *ota = getenv("ECHO64_TEST_CHURRO_OTA");
    if (ota && *ota) {
        uint8_t *ub = NULL, *te = NULL, *n = (uint8_t *)malloc(E64_UBOOT_SIZE),
                *r = (uint8_t *)malloc(E64_UBOOT_SIZE);
        size_t ul = 0, tl = 0;
        ASSERT_TRUE(
            !e64_extract_8349_file(ota, &E64_BOARDS[1], &ub, &ul, &te, &tl, err, sizeof(err)) &&
            !e64_prepare_uboot_from_stock(ub, ul, &E64_BOARDS[1], n, r, err, sizeof(err)) &&
            !e64_arm_bl2_el3_handoff(r, E64_UBOOT_SIZE, &E64_BOARDS[1], err, sizeof(err)));
        free(ub);
        free(te);
        free(n);
        free(r);
    }
    puts("ALL echo64 C11 tests passed.");
    return 0;
}
