// SPDX-License-Identifier: GPL-2.0-only
/*
 * test_echo64_init.c — Hermetic unit tests for echo64-init C11 PID 1 helpers.
 */
#define ECHO64_INIT_TEST
#include "echo64-init.c"

#include <assert.h>

static void test_sanitize_hostname(void)
{
	char out[64];

	e64_sanitize_hostname("Echo64--Test_Unit 01!\n", out, sizeof(out));
	assert(strcmp(out, "echo64-test-unit-01") == 0);

	e64_sanitize_hostname("  ---***---  ", out, sizeof(out));
	assert(strcmp(out, "") == 0);

	/* 63-char cap + trailing dash strip if char 63 was a separator */
	const char *long_in =
		"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa_bbbbbb";
	e64_sanitize_hostname(long_in, out, sizeof(out));
	assert(strlen(out) == 62);
	assert(out[61] == 'a');
}

static void test_parse_idme_mac(void)
{
	char mac[18];

	/* Synthetic locally-administered test MAC (02:00:5e:10:00:01) */
	const char raw_nul[] = { '0', '2', '0', '0', '5', 'E', '1', '0', '0', '0', '0', '1', '\0', '\n' };
	assert(e64_parse_idme_mac(raw_nul, sizeof(raw_nul), mac));
	assert(strcmp(mac, "02:00:5e:10:00:01") == 0);

	const char *colon = "02:00:5E:10:00:02\n";
	assert(e64_parse_idme_mac(colon, strlen(colon), mac));
	assert(strcmp(mac, "02:00:5e:10:00:02") == 0);

	assert(!e64_parse_idme_mac("000000000000", 12, mac));
	assert(!e64_parse_idme_mac("FFFFFFFFFFFF", 12, mac));
	assert(!e64_parse_idme_mac("02005e10000g", 12, mac));
	assert(!e64_parse_idme_mac("02005e", 6, mac));
}

static void test_route_parser(void)
{
	const char *no_def =
		"Iface\tDestination\tGateway \tFlags\tRefCnt\tUse\tMetric\tMask\t\tMTU\tWindow\tIRTT\n"
		"wlan0\t0001A8C0\t00000000\t0001\t0\t0\t0\t00FFFFFF\t0\t0\t0\n";
	assert(!e64_route_buf_has_default(no_def));

	const char *down_def =
		"Iface\tDestination\tGateway \tFlags\tRefCnt\tUse\tMetric\tMask\t\tMTU\tWindow\tIRTT\n"
		"wlan0\t00000000\t0101A8C0\t0000\t0\t0\t0\t00000000\t0\t0\t0\n";
	assert(!e64_route_buf_has_default(down_def));

	const char *up_def =
		"Iface\tDestination\tGateway \tFlags\tRefCnt\tUse\tMetric\tMask\t\tMTU\tWindow\tIRTT\n"
		"wlan0\t0001A8C0\t00000000\t0001\t0\t0\t0\t00FFFFFF\t0\t0\t0\n"
		"wlan0\t00000000\t0101A8C0\t0003\t0\t0\t0\t00000000\t0\t0\t0\n";
	assert(e64_route_buf_has_default(up_def));

	char rpath[] = "/tmp/e64-route-XXXXXX";
	int fd = mkstemp(rpath);
	assert(fd >= 0);
	assert(write(fd, up_def, strlen(up_def)) == (ssize_t)strlen(up_def));
	close(fd);
	assert(e64_has_default_route(rpath));
	unlink(rpath);
	assert(!e64_has_default_route("/tmp/e64-nonexistent-route-file"));
}

static void test_service_conf_and_logs(void)
{
	char tmpl[] = "/tmp/e64-init-test-XXXXXX";
	char *dir = mkdtemp(tmpl);
	assert(dir != NULL);

	char conf[PATH_MAX];
	snprintf(conf, sizeof(conf), "%s/30-echod.conf", dir);
	FILE *fp = fopen(conf, "w");
	assert(fp != NULL);
	fputs("# Supervised echod\n"
	      "cmd=/usr/local/bin/echod run\n"
	      "hold=/run/techo5/hold\n"
	      "wait_sock=/run/echo-mic/ctl.sock\n"
	      "wait_net=wlan0\n"
	      "wait_proc=/usr/bin/bluealsad:bluealsad\n"
	      "data_log=/data/techo5-linux/echod.log\n"
	      "log=/var/log/echod.log\n"
	      "respawn_sec=3\n", fp);
	fclose(fp);

	e64_daemon_t d;
	assert(e64_parse_service_conf(conf, &d) == 0);
	assert(strcmp(d.name, "30-echod") == 0);
	assert(d.argc == 2);
	assert(strcmp(d.argv[0], "/usr/local/bin/echod") == 0);
	assert(strcmp(d.argv[1], "run") == 0);
	assert(strcmp(d.hold_path, "/run/techo5/hold") == 0);
	assert(strcmp(d.wait_sock, "/run/echo-mic/ctl.sock") == 0);
	assert(strcmp(d.wait_net, "wlan0") == 0);
	assert(strcmp(d.wait_proc_bin, "/usr/bin/bluealsad") == 0);
	assert(strcmp(d.wait_proc_comm, "bluealsad") == 0);
	assert(d.respawn_sec == 3);
	assert(d.env_file[0] == '\0');

	/* Test env_file parsing + multi-dir service loading and override with pointer rebasing */
	char etc_svc[PATH_MAX], data_svc[PATH_MAX], p1[PATH_MAX], p2[PATH_MAX], p3[PATH_MAX], envp[PATH_MAX];
	assert(snprintf(etc_svc, sizeof(etc_svc), "%s/etc_svc", dir) < (int)sizeof(etc_svc));
	assert(snprintf(data_svc, sizeof(data_svc), "%s/data_svc", dir) < (int)sizeof(data_svc));
	assert(e64_mkdir_p(etc_svc, 0755) == 0);
	assert(e64_mkdir_p(data_svc, 0755) == 0);
	assert(snprintf(p1, sizeof(p1), "%s/20-demo.conf", etc_svc) < (int)sizeof(p1));
	assert(snprintf(p2, sizeof(p2), "%s/20-demo.conf", data_svc) < (int)sizeof(p2));
	assert(snprintf(p3, sizeof(p3), "%s/35-extra.conf", data_svc) < (int)sizeof(p3));
	assert(snprintf(envp, sizeof(envp), "%s/extra.env", dir) < (int)sizeof(envp));

	fp = fopen(p1, "w");
	assert(fp != NULL);
	fputs("cmd=/usr/bin/demo --orig one\n", fp);
	fclose(fp);
	fp = fopen(p2, "w");
	assert(fp != NULL);
	fputs("cmd=/data/demo --override two three\nrespawn_sec=5\n", fp);
	fclose(fp);
	fp = fopen(p3, "w");
	assert(fp != NULL);
	fprintf(fp, "cmd=/data/extra --flag\nenv_file=%s\n", envp);
	fclose(fp);
	fp = fopen(envp, "w");
	assert(fp != NULL);
	fputs("# comment\n"
	      "E64_TEST_A=hello\n"
	      "export E64_TEST_B=\"quoted value\"\n"
	      "  E64_TEST_C = 'single quoted'  \n"
	      "1BAD_KEY=skip\n", fp);
	fclose(fp);

	e64_daemon_t tbl[E64_MAX_DAEMONS];
	int n_tbl = 0;
	e64_load_service_confs(etc_svc, tbl, &n_tbl, E64_MAX_DAEMONS);
	assert(n_tbl == 1);
	assert(tbl[0].argc == 3);
	assert(strcmp(tbl[0].argv[0], "/usr/bin/demo") == 0);
	assert(strcmp(tbl[0].argv[2], "one") == 0);

	e64_load_service_confs(data_svc, tbl, &n_tbl, E64_MAX_DAEMONS);
	assert(n_tbl == 2);
	/* Overridden entry must have rebased pointers inside tbl[0].cmd_buf */
	assert(strcmp(tbl[0].name, "20-demo") == 0);
	assert(tbl[0].argc == 4);
	assert(tbl[0].argv[0] >= tbl[0].cmd_buf && tbl[0].argv[0] < tbl[0].cmd_buf + sizeof(tbl[0].cmd_buf));
	assert(strcmp(tbl[0].argv[0], "/data/demo") == 0);
	assert(strcmp(tbl[0].argv[1], "--override") == 0);
	assert(strcmp(tbl[0].argv[3], "three") == 0);
	assert(tbl[0].respawn_sec == 5);
	/* Appended entry from /data/echo64/services.d */
	assert(strcmp(tbl[1].name, "35-extra") == 0);
	assert(tbl[1].argc == 2);
	assert(strcmp(tbl[1].argv[0], "/data/extra") == 0);
	assert(strcmp(tbl[1].argv[1], "--flag") == 0);
	assert(strcmp(tbl[1].env_file, envp) == 0);

	unsetenv("E64_TEST_A");
	unsetenv("E64_TEST_B");
	unsetenv("E64_TEST_C");
	e64_apply_env_file("/tmp/e64-nonexistent.env");
	e64_apply_env_file(envp);
	assert(getenv("E64_TEST_A") && strcmp(getenv("E64_TEST_A"), "hello") == 0);
	assert(getenv("E64_TEST_B") && strcmp(getenv("E64_TEST_B"), "quoted value") == 0);
	assert(getenv("E64_TEST_C") && strcmp(getenv("E64_TEST_C"), "single quoted") == 0);
	assert(getenv("1BAD_KEY") == NULL);
	unsetenv("E64_TEST_A");
	unsetenv("E64_TEST_B");
	unsetenv("E64_TEST_C");

	/* Bad key must fail closed */
	char bad_conf[PATH_MAX];
	snprintf(bad_conf, sizeof(bad_conf), "%s/bad.conf", dir);
	fp = fopen(bad_conf, "w");
	assert(fp != NULL);
	fputs("cmd=/bin/true\nunknown_key=1\n", fp);
	fclose(fp);
	assert(e64_parse_service_conf(bad_conf, &d) != 0);

	/* Overlong field values must fail closed instead of silently truncating */
	fp = fopen(bad_conf, "w");
	assert(fp != NULL);
	fputs("cmd=/bin/true\nwait_net=0123456789012345678901234567890123456789\n", fp);
	fclose(fp);
	assert(e64_parse_service_conf(bad_conf, &d) != 0);

	/* Test 5 MB log rotation + 0600 permissions + banner (including >buffer svc_name clamp) */
	char data_root[PATH_MAX], dlog[PATH_MAX], flog[PATH_MAX], chosen[PATH_MAX];
	assert(snprintf(data_root, sizeof(data_root), "%s/data", dir) < (int)sizeof(data_root));
	assert(e64_mkdir_p(data_root, 0755) == 0);
	assert(snprintf(dlog, sizeof(dlog), "%s/data/techo5-linux/echod.log", dir) < (int)sizeof(dlog));
	assert(snprintf(flog, sizeof(flog), "%s/fallback.log", dir) < (int)sizeof(flog));

	char long_svc[220];
	memset(long_svc, 'x', sizeof(long_svc) - 1);
	long_svc[sizeof(long_svc) - 1] = '\0';
	int fd = e64_prepare_log_file(data_root, dlog, flog, long_svc, true, chosen);
	assert(fd >= 0);
	close(fd);
	unlink(dlog);

	fd = e64_prepare_log_file(data_root, dlog, flog, "echod", true, chosen);
	assert(fd >= 0);
	assert(strcmp(chosen, dlog) == 0);
	assert(ftruncate(fd, E64_LOG_MAX_BYTES + 128) == 0);
	close(fd);

	fd = e64_prepare_log_file(data_root, dlog, flog, "echod", true, chosen);
	assert(fd >= 0);
	close(fd);

	char rot[PATH_MAX];
	assert(snprintf(rot, sizeof(rot), "%s/data/techo5-linux/echod.log.1", dir) < (int)sizeof(rot));
	struct stat st;
	assert(stat(rot, &st) == 0 && st.st_size > E64_LOG_MAX_BYTES);
	assert((st.st_mode & 0777) == 0600);
	assert(stat(dlog, &st) == 0 && st.st_size > 0 && st.st_size < 512);
	assert((st.st_mode & 0777) == 0600);

	/* Test recursive idme permission lockdown (without following symlinks) */
	char idme[PATH_MAX], sub[PATH_MAX], val[PATH_MAX], outside[PATH_MAX], slink[PATH_MAX];
	snprintf(idme, sizeof(idme), "%s/idme", dir);
	snprintf(sub, sizeof(sub), "%s/idme/mac_addr", dir);
	snprintf(val, sizeof(val), "%s/idme/mac_addr/value", dir);
	snprintf(outside, sizeof(outside), "%s/outside", dir);
	snprintf(slink, sizeof(slink), "%s/idme/escape", dir);
	assert(e64_mkdir_p(sub, 0755) == 0);
	chmod(idme, 0755);
	chmod(sub, 0755);
	fp = fopen(val, "w");
	assert(fp != NULL);
	fputs("02005e100001", fp);
	fclose(fp);
	chmod(val, 0644);
	fp = fopen(outside, "w");
	assert(fp != NULL);
	fputs("keep", fp);
	fclose(fp);
	chmod(outside, 0644);
	assert(symlink(outside, slink) == 0);

	e64_lockdown_tree_perms(idme);
	assert(stat(idme, &st) == 0 && (st.st_mode & 0077) == 0);
	assert(stat(sub, &st) == 0 && (st.st_mode & 0077) == 0);
	assert(stat(val, &st) == 0 && (st.st_mode & 0777) == 0600);
	assert(stat(outside, &st) == 0 && (st.st_mode & 0777) == 0644);

	char rm_cmd[PATH_MAX + 32];
	snprintf(rm_cmd, sizeof(rm_cmd), "rm -rf '%s'", dir);
	assert(system(rm_cmd) == 0);
}

static void test_wpa_paths(void)
{
	char tmpl[] = "/tmp/e64-wpa-test-XXXXXX";
	char *dir = mkdtemp(tmpl);
	assert(dir != NULL);

	char run_dir[PATH_MAX], wpa_dir[PATH_MAX], alias[PATH_MAX];
	char etc_dir[PATH_MAX], etc_conf[PATH_MAX], data_conf[PATH_MAX], link_buf[PATH_MAX];
	assert(snprintf(run_dir, sizeof(run_dir), "%s/run", dir) < (int)sizeof(run_dir));
	assert(snprintf(wpa_dir, sizeof(wpa_dir), "%s/run/wpa", dir) < (int)sizeof(wpa_dir));
	assert(snprintf(alias, sizeof(alias), "%s/run/wpa_supplicant", dir) < (int)sizeof(alias));
	assert(snprintf(etc_dir, sizeof(etc_dir), "%s/etc", dir) < (int)sizeof(etc_dir));
	assert(snprintf(etc_conf, sizeof(etc_conf), "%s/etc/wpa_supplicant.conf", dir) < (int)sizeof(etc_conf));
	assert(snprintf(data_conf, sizeof(data_conf), "%s/data_wpa.conf", dir) < (int)sizeof(data_conf));

	assert(e64_mkdir_p(alias, 0755) == 0);
	assert(e64_mkdir_p(etc_dir, 0755) == 0);

	/* Without data_conf, RAM etc_conf stays intact while /run/wpa_supplicant -> /run/wpa. */
	FILE *fp = fopen(etc_conf, "w");
	assert(fp != NULL);
	fputs("ctrl_interface=/run/wpa\n", fp);
	fclose(fp);

	e64_setup_wpa_paths(run_dir, etc_conf, data_conf);

	struct stat st;
	assert(stat(wpa_dir, &st) == 0 && S_ISDIR(st.st_mode) && (st.st_mode & 0777) == 0700);
	assert(lstat(alias, &st) == 0 && S_ISLNK(st.st_mode));
	ssize_t n = readlink(alias, link_buf, sizeof(link_buf) - 1);
	assert(n > 0);
	link_buf[n] = '\0';
	assert(strcmp(link_buf, wpa_dir) == 0);
	assert(lstat(etc_conf, &st) == 0 && S_ISREG(st.st_mode));

	/* With data_conf present, etc_conf becomes a symlink to data_conf. */
	fp = fopen(data_conf, "w");
	assert(fp != NULL);
	fputs("ctrl_interface=/run/wpa\n", fp);
	fclose(fp);

	e64_setup_wpa_paths(run_dir, etc_conf, data_conf);
	assert(lstat(etc_conf, &st) == 0 && S_ISLNK(st.st_mode));
	n = readlink(etc_conf, link_buf, sizeof(link_buf) - 1);
	assert(n > 0);
	link_buf[n] = '\0';
	assert(strcmp(link_buf, data_conf) == 0);

	char rm_cmd[PATH_MAX + 32];
	snprintf(rm_cmd, sizeof(rm_cmd), "rm -rf '%s'", dir);
	assert(system(rm_cmd) == 0);
}

static void put_le32_test(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xffu);
	p[1] = (uint8_t)((v >> 8) & 0xffu);
	p[2] = (uint8_t)((v >> 16) & 0xffu);
	p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static size_t append_idme_item(uint8_t *buf, size_t off, const char *name,
			       const void *val, uint32_t vlen)
{
	memset(buf + off, 0, 28u);
	size_t nlen = strlen(name);
	if (nlen > 16u)
		nlen = 16u;
	memcpy(buf + off, name, nlen);
	put_le32_test(buf + off + 16u, vlen);
	put_le32_test(buf + off + 20u, 1u);
	put_le32_test(buf + off + 24u, 0644u);
	if (vlen > 0)
		memcpy(buf + off + 28u, val, vlen);
	return off + 28u + vlen;
}

static void test_parse_idme_blob(void)
{
	uint8_t blob[2048];
	char val[64], mac[18];

	/* Direct IDME v2 table at offset 0 */
	memset(blob, 0, sizeof(blob));
	memcpy(blob, "beefdeed", 8);
	memcpy(blob + 8, "2.1", 3);
	put_le32_test(blob + 20, 3u);
	size_t pos = 24u;
	pos = append_idme_item(blob, pos, "board_id", "00000001", 8u);
	pos = append_idme_item(blob, pos, "mac_addr", "02005E1000AA\0\0", 14u);
	pos = append_idme_item(blob, pos, "bt_mac_addr", "02005E1000BB", 12u);

	assert(e64_parse_idme_blob(blob, pos, "mac_addr", val, sizeof(val)));
	assert(strcmp(val, "02005E1000AA") == 0);
	assert(e64_parse_idme_mac(val, strlen(val), mac));
	assert(strcmp(mac, "02:00:5e:10:00:aa") == 0);

	assert(e64_parse_idme_blob(blob, pos, "bt_mac_addr", val, sizeof(val)));
	assert(e64_parse_idme_mac(val, strlen(val), mac));
	assert(strcmp(mac, "02:00:5e:10:00:bb") == 0);

	assert(!e64_parse_idme_blob(blob, pos, "nonexistent", val, sizeof(val)));

	/* Sector-aligned IDME table (offset 512, simulating raw boot0 partition) */
	uint8_t sector_blob[2048];
	memset(sector_blob, 0xff, sizeof(sector_blob));
	memcpy(sector_blob + 512, blob, pos);
	assert(e64_parse_idme_blob(sector_blob, sizeof(sector_blob), "mac_addr", val, sizeof(val)));
	assert(strcmp(val, "02005E1000AA") == 0);

	/* Clamping when output buffer is small */
	char tiny[5];
	assert(e64_parse_idme_blob(blob, pos, "mac_addr", tiny, sizeof(tiny)));
	assert(strcmp(tiny, "0200") == 0);

	/* Corrupt / truncated / overflow bounds checks */
	assert(!e64_parse_idme_blob(blob, 16u, "mac_addr", val, sizeof(val)));
	blob[0] = 'X';
	assert(!e64_parse_idme_blob(blob, pos, "mac_addr", val, sizeof(val)));
	blob[0] = 'b';
	put_le32_test(blob + 20, 0u);
	assert(!e64_parse_idme_blob(blob, pos, "mac_addr", val, sizeof(val)));
	put_le32_test(blob + 20, 999u);
	assert(!e64_parse_idme_blob(blob, pos, "mac_addr", val, sizeof(val)));
	put_le32_test(blob + 20, 3u);
	/* Corrupt first item size to exceed buffer length (overflow guard) */
	put_le32_test(blob + 24 + 16, 0xffffffffu);
	assert(!e64_parse_idme_blob(blob, pos, "mac_addr", val, sizeof(val)));
}

static void test_idme_blkdev_and_ota_commit(void)
{
	/* Build synthetic block device image:
	 * - Sector 0 (offset 0): decoy "beefdeed" header with corrupt item length
	 * - Sector 2 (offset 1024): valid IDME table with invalid mac_addr ("000000000000")
	 *   followed by valid wifi_mac_addr and bt_mac_addr (verifies fallback + rescan). */
	uint8_t img[4096];
	memset(img, 0xff, sizeof(img));
	memcpy(img, "beefdeed", 8);
	put_le32_test(img + 20, 2u);
	put_le32_test(img + 24 + 16, 0x7fffffffu); /* invalid/overflow item */

	size_t base = 1024u;
	memset(img + base, 0, 512u);
	memcpy(img + base, "beefdeed", 8);
	memcpy(img + base + 8, "2.1", 3);
	put_le32_test(img + base + 20, 3u);
	size_t pos = base + 24u;
	pos = append_idme_item(img, pos, "mac_addr", "000000000000", 12u);
	pos = append_idme_item(img, pos, "wifi_mac_addr", "02005E1000CC", 12u);
	pos = append_idme_item(img, pos, "bt_mac_addr", "02005E1000DD", 12u);
	assert(pos <= sizeof(img));

	char bpath[] = "/tmp/e64-idme-blk-XXXXXX";
	int fd = mkstemp(bpath);
	assert(fd >= 0);
	assert(write(fd, img, sizeof(img)) == (ssize_t)sizeof(img));
	close(fd);

	char wmac[18] = "", bmac[18] = "";
	e64_read_idme_from_blkdev(bpath, wmac, bmac);
	unlink(bpath);
	assert(strcmp(wmac, "02:00:5e:10:00:cc") == 0);
	assert(strcmp(bmac, "02:00:5e:10:00:dd") == 0);

	/* OTA commit retry/backoff state machine (independent of boot_ok_stamped / up<=90) */
	bool committed = false;
	int64_t next_sec = 0;
	assert(e64_ota_commit_due(&committed, next_sec, 15, true, true));
	e64_ota_commit_record(&committed, &next_sec, 15, 1);
	assert(!committed && next_sec == 25);
	assert(!e64_ota_commit_due(&committed, next_sec, 20, true, true));
	assert(e64_ota_commit_due(&committed, next_sec, 25, true, true));
	/* Still retries well past 90s uptime until rc == 0 */
	assert(e64_ota_commit_due(&committed, next_sec, 180, true, true));
	e64_ota_commit_record(&committed, &next_sec, 180, 0);
	assert(committed);
	assert(!e64_ota_commit_due(&committed, next_sec, 200, true, true));

	/* Without /store/slot.state (UBI boards), marks committed immediately */
	committed = false;
	next_sec = 0;
	assert(!e64_ota_commit_due(&committed, next_sec, 15, false, true));
	assert(committed);
}

int main(void)
{
	test_sanitize_hostname();
	test_parse_idme_mac();
	test_parse_idme_blob();
	test_idme_blkdev_and_ota_commit();
	test_route_parser();
	test_service_conf_and_logs();
	test_wpa_paths();
	puts("test_echo64_init: ALL TESTS PASSED");
	return 0;
}
