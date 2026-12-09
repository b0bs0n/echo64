// SPDX-License-Identifier: GPL-2.0-only
//! Core integration tests: Python golden-vector parity, SquashFS + APK solver,
//! Wi-Fi/SSH seed & redaction, atomic checkpoints, mock Install/Rollback/Degraded/Restore,
//! and opt-in real-OTA / `colima unsquashfs` / live HTTP Range checks.

use std::collections::HashSet;
use std::path::PathBuf;
use std::sync::atomic::AtomicBool;
use std::time::Duration;

use echo64_core::apk::{
    apply_rootfs_hooks_and_validate, compare_apk_versions, solve_apk_dependencies, ApkIndexEntry,
    RootfsProfile,
};
use echo64_core::boards::{BoardName, FIT_MAGIC, SQUASHFS_MAGIC, UBOOT_SIZE};
use echo64_core::fdt::{enable_fit_install_mode, validate_nand_boot_fit};
use echo64_core::runner::{
    boot_and_probe, build_install_plan, execute_install_plan, execute_restore, resolve_device_id,
    run_backup, BootEntryMode, FlashInputs, SshSeedPlan, WifiSeedPlan, WorkflowMode,
};
use echo64_core::seed::{
    build_wpa_supplicant_conf, decode_wpa_ssid, generate_ed25519_keypair, generate_esphome_key,
    sanitize_hostname, validate_authorized_keys, validate_esphome_key, validate_hostname,
    validate_techo5_name, SecretRedactor, SshSeedMode, SshSourceKind, WifiSeedMode, WifiSourceKind,
};
use echo64_core::sha256_hex;
use echo64_core::sqfs::{SqfsBuilder, SQFS_MAGIC};
use echo64_core::transport::bl2::bl2_checksum16;
use echo64_core::transport::mock::{MockFault, MockTransport};
use echo64_core::transport::LogLevel;
use echo64_core::ubi::{DEFAULT_BACKUP_VOLUMES, FIRMWARE_OPT_IN_VOLUMES};
use echo64_core::uboot::{canonicalize_uboot, check_uboot, CanonicalizeOptions};
use echo64_core::workspace::{CheckpointStatus, DeviceConfig, Workspace};
use serde::Deserialize;
use sha2::{Digest, Sha256};

#[derive(Deserialize)]
#[serde(rename_all = "camelCase")]
struct GoldenFile {
    uboot_cases: Vec<UbootGoldenCase>,
    fit_cases: Vec<FitGoldenCase>,
}

#[derive(Deserialize)]
#[serde(rename_all = "camelCase")]
struct UbootGoldenCase {
    board: String,
    variant: String,
    input_sha256: String,
    nand_sha256: String,
    ram_sha256: String,
}

fn make_synthetic_uboot(board: BoardName, variant: &str) -> Vec<u8> {
    use echo64_core::boards::{
        boards_data, ENV_BOOTDELAY_OLD, ENV_MTK_BOOT_OLD, PAYLOAD_OFF, SHADOW_MARKER, UNLOCK_NEW,
        UNLOCK_POFF,
    };
    let spec = board.spec();
    let bdata = boards_data();
    let mut buf = vec![0u8; UBOOT_SIZE];
    buf[..4].copy_from_slice(&FIT_MAGIC);
    let mut marker = SHADOW_MARKER.to_vec();
    marker.push(0);
    let m_off = UBOOT_SIZE - 1024;
    buf[m_off..m_off + marker.len()].copy_from_slice(&marker);

    let bd_at = PAYLOAD_OFF + spec.bootdelay_poff;
    buf[bd_at..bd_at + ENV_BOOTDELAY_OLD.len()].copy_from_slice(ENV_BOOTDELAY_OLD);
    let mb_at = PAYLOAD_OFF + spec.mtk_boot_poff;
    buf[mb_at..mb_at + ENV_MTK_BOOT_OLD.len()].copy_from_slice(ENV_MTK_BOOT_OLD);

    if board == BoardName::Cannoli {
        for p in &bdata.cannoli_revert_only {
            buf[p.off..p.off + p.new.len()].copy_from_slice(&p.new);
        }
    }

    let unlock: [u8; 8] = match variant {
        "slot_a_locked" => {
            buf[spec.branch_offs[0]..spec.branch_offs[0] + 4]
                .copy_from_slice(&bdata.slot_a_branches[0]);
            buf[spec.branch_offs[1]..spec.branch_offs[1] + 4]
                .copy_from_slice(&bdata.slot_a_branches[1]);
            spec.unlock_old
        }
        "slot_b_locked" => {
            buf[spec.branch_offs[0]..spec.branch_offs[0] + 4]
                .copy_from_slice(&bdata.slot_b_branches[0]);
            buf[spec.branch_offs[1]..spec.branch_offs[1] + 4]
                .copy_from_slice(&bdata.slot_b_branches[1]);
            spec.unlock_old
        }
        "techo5_only_locked" => {
            for p in &bdata.cannoli_revert_only {
                buf[p.off..p.off + p.old.len()].copy_from_slice(&p.old);
            }
            spec.unlock_old
        }
        "slot_a_unlocked" => {
            buf[spec.branch_offs[0]..spec.branch_offs[0] + 4]
                .copy_from_slice(&bdata.slot_a_branches[0]);
            buf[spec.branch_offs[1]..spec.branch_offs[1] + 4]
                .copy_from_slice(&bdata.slot_a_branches[1]);
            UNLOCK_NEW
        }
        other => panic!("unknown variant {other}"),
    };

    let u_at = PAYLOAD_OFF + UNLOCK_POFF;
    buf[u_at..u_at + 8].copy_from_slice(&unlock);
    let payload_digest = Sha256::digest(&buf[PAYLOAD_OFF..PAYLOAD_OFF + spec.payload_len]);
    buf[spec.hash_off..spec.hash_off + 32].copy_from_slice(payload_digest.as_slice());
    buf
}

#[derive(Deserialize)]
#[serde(rename_all = "camelCase")]
struct FitGoldenCase {
    board: String,
    input_hex: String,
    ram_fit_sha256: String,
    ram_fit_hex: String,
}

fn temp_ws(label: &str) -> (PathBuf, Workspace) {
    let dir = std::env::temp_dir().join(format!(
        "echo64-test-{label}-{}-{}",
        std::process::id(),
        std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .unwrap()
            .as_nanos()
    ));
    let ws = Workspace::init(dir.clone()).expect("init temp workspace");
    (dir, ws)
}

#[test]
fn golden_vectors_match_python_echo64lib_byte_for_byte() {
    let raw = std::fs::read_to_string(concat!(
        env!("CARGO_MANIFEST_DIR"),
        "/tests/fixtures/golden-vectors.json"
    ))
    .expect("read golden-vectors.json");
    let golden: GoldenFile = serde_json::from_str(&raw).expect("parse golden-vectors.json");

    // 1. U-Boot canonicalizer golden parity
    assert!(!golden.uboot_cases.is_empty());
    for case in &golden.uboot_cases {
        let board: BoardName = case.board.parse().unwrap();
        let input = make_synthetic_uboot(board, &case.variant);
        assert_eq!(sha256_hex(&input), case.input_sha256);

        let res = canonicalize_uboot(
            &input,
            board.spec(),
            CanonicalizeOptions {
                allow_unknown_sha_for_ram: true,
                allow_unknown_sha_for_nand: true,
            },
        )
        .unwrap_or_else(|e| panic!("canonicalize failed for {} {}: {e}", case.board, case.variant));

        assert_eq!(res.nand_sha256, case.nand_sha256, "nand sha mismatch for {} {}", case.board, case.variant);
        assert_eq!(res.ram_sha256, case.ram_sha256, "ram sha mismatch for {} {}", case.board, case.variant);
        check_uboot(&res.nand_image, board.spec()).unwrap();
        check_uboot(&res.ram_image, board.spec()).unwrap();
    }

    // 2. FIT install-mode golden parity
    assert!(!golden.fit_cases.is_empty());
    for case in &golden.fit_cases {
        let board: BoardName = case.board.parse().unwrap();
        let input = hex::decode(&case.input_hex).unwrap();
        validate_nand_boot_fit(&input, board.spec()).unwrap();
        let ram = enable_fit_install_mode(&input, board.spec()).unwrap();
        assert_eq!(sha256_hex(&ram), case.ram_fit_sha256);
        assert_eq!(hex::encode(&ram), case.ram_fit_hex);
    }
}

#[test]
fn seed_wifi_ssh_keygen_and_redactor() {
    let conf = build_wpa_supplicant_conf("MyNet", "super-secret-pass", "de").unwrap();
    assert!(conf.contains("country=DE"));
    assert!(conf.contains("ssid=\"MyNet\""));
    assert!(conf.contains("psk=\"super-secret-pass\""));

    let hex_psk = "a".repeat(64);
    let conf_hex = build_wpa_supplicant_conf("MyNet", &hex_psk, "US").unwrap();
    assert!(conf_hex.contains(&format!("psk={hex_psk}")));

    assert!(build_wpa_supplicant_conf("MyNet", "short", "US").is_err());
    assert!(build_wpa_supplicant_conf("MyNet", "super-secret-pass", "USA").is_err());

    let (dir, ws) = temp_ws("keygen");
    let kp = generate_ed25519_keypair(&ws.keys_dir(), BoardName::Cannoli).unwrap();
    assert!(kp.private_key_path.is_file());
    assert!(kp.public_key_path.is_file());
    assert!(kp.fingerprint_sha256.starts_with("SHA256:"));
    assert_eq!(validate_authorized_keys(&kp.public_key_line).unwrap(), 1);
    assert!(validate_authorized_keys("-----BEGIN OPENSSH PRIVATE KEY-----").is_err());

    let mut red = SecretRedactor::default();
    red.register("super-secret-pass");
    assert!(!format!("{red:?}").contains("super-secret-pass"));
    assert_eq!(
        red.redact("connecting with super-secret-pass ok"),
        "connecting with [REDACTED] ok"
    );
    assert_eq!(
        red.redact("-----BEGIN OPENSSH PRIVATE KEY-----\nabc"),
        "[REDACTED PRIVATE KEY]"
    );
    assert_eq!(
        red.redact("ssid=\"Home\" psk=\"topsecret\" country=US"),
        "ssid=\"Home\" psk=[REDACTED] country=US"
    );
    assert_eq!(
        red.redact("psk=deadbeef; status=ok"),
        "psk=[REDACTED]; status=ok"
    );

    // Workspace ensure_device must reject board mismatches
    ws.ensure_device("living-room", BoardName::Cannoli).unwrap();
    assert!(ws.ensure_device("living-room", BoardName::Churro).is_err());

    let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn apk_version_solver_and_sqfs_builder_hooks() {
    use std::cmp::Ordering;
    assert_eq!(compare_apk_versions("1.0_alpha1-r0", "1.0_beta1-r0"), Ordering::Less);
    assert_eq!(compare_apk_versions("1.0_rc1-r0", "1.0-r0"), Ordering::Less);
    assert_eq!(compare_apk_versions("1.0-r0", "1.0_p1-r0"), Ordering::Less);

    let make_entry = |name: &str, deps: &[&str], prov: &[&str], iif: &[&str]| ApkIndexEntry {
        repo_base_url: "https://example.invalid".to_string(),
        repo_tag: "echo64".to_string(),
        checksum: "Q1AAAAAAAAAAAAAAAAAAAAAAAAAAA=".to_string(),
        name: name.to_string(),
        version: "1.0-r0".to_string(),
        arch: "aarch64".to_string(),
        file_size: 1000,
        installed_size: 2000,
        description: String::new(),
        depends: deps.iter().map(|s| s.to_string()).collect(),
        provides: prov.iter().map(|s| s.to_string()).collect(),
        install_if: iif.iter().map(|s| s.to_string()).collect(),
        provider_priority: 0,
        raw_stanza: format!("P:{name}\nV:1.0-r0"),
    };
    let catalog = vec![
        make_entry("echo64-board-cannoli", &["echo64-base"], &[], &[]),
        make_entry("echo64-base", &["/bin/sh"], &[], &[]),
        make_entry("busybox", &[], &["/bin/sh=1.0"], &[]),
        make_entry("bonus-helper", &[], &[], &["echo64-base", "busybox"]),
    ];
    let solved = solve_apk_dependencies(&catalog, &["echo64-board-cannoli".to_string()]).unwrap();
    let names: HashSet<_> = solved.packages.iter().map(|p| p.name.as_str()).collect();
    assert!(names.contains("echo64-board-cannoli"));
    assert!(names.contains("echo64-base"));
    assert!(names.contains("busybox"));
    assert!(names.contains("bonus-helper"));

    // SquashFS builder + hooks + symlink parent + credential scrubbing
    let mut b = SqfsBuilder::new(1_700_000_000, 6);
    b.add_file_simple("sbin/echo64-init", b"#!/bin/sh\n".to_vec(), 0o755, 0, 0).unwrap();
    b.add_file_simple("etc/apk/keys/echo64-2026.rsa.pub", b"KEY".to_vec(), 0o644, 0, 0).unwrap();
    b.add_file_simple("root/.ssh/authorized_keys", b"SHOULD_BE_SCRUBBED".to_vec(), 0o600, 0, 0).unwrap();
    b.add_dir_simple("run", 0o755, 0, 0).unwrap();
    b.add_symlink_simple("var/run", "/run", 0, 0).unwrap();
    b.add_file_simple("var/run/test.pid", b"123\n".to_vec(), 0o644, 0, 0).unwrap();
    assert_eq!(b.read_file("run/test.pid"), Some(b"123\n".as_slice()));

    let installed = HashSet::from([
        "busybox".to_string(),
        "echo64-base".to_string(),
        "echo64-board-cannoli".to_string(),
        "techo5-librespot".to_string(),
    ]);
    apply_rootfs_hooks_and_validate(
        &mut b,
        BoardName::Cannoli,
        RootfsProfile::Base,
        "v3.25",
        &["echo64-board-cannoli".to_string(), "techo5-librespot".to_string()],
        &installed,
        "",
        1_700_000_000,
    )
    .unwrap();
    assert!(!b.has_reachable_path("root/.ssh/authorized_keys"));
    let passwd = String::from_utf8(b.read_file("etc/passwd").unwrap().to_vec()).unwrap();
    let group = String::from_utf8(b.read_file("etc/group").unwrap().to_vec()).unwrap();
    assert!(passwd.contains("streaming:x:88:88:"));
    assert!(group.contains("inet:x:3003:avahi,streaming"));

    let sqfs = b.build().unwrap();
    assert_eq!(sqfs.len() % 4096, 0);
    assert_eq!(u32::from_le_bytes([sqfs[0], sqfs[1], sqfs[2], sqfs[3]]), SQFS_MAGIC);

    // Optional real Linux unsquashfs verification via colima
    if std::env::var("ECHO64_TEST_COLIMA_UNSQUASHFS").as_deref() == Ok("1") {
        let ws_copy = PathBuf::from(env!("CARGO_MANIFEST_DIR")).join(".tmp-rust-sqfs.sqfs");
        std::fs::write(&ws_copy, &sqfs).unwrap();
        let out = std::process::Command::new("colima")
            .args(["ssh", "--", "unsquashfs", "-s"])
            .arg(&ws_copy)
            .output()
            .expect("run colima unsquashfs");
        let _ = std::fs::remove_file(&ws_copy);
        let stdout = String::from_utf8_lossy(&out.stdout);
        assert!(out.status.success(), "unsquashfs failed: {}", String::from_utf8_lossy(&out.stderr));
        assert!(stdout.contains("Found a valid SQUASHFS 4:0 superblock"));
        assert!(stdout.contains("Compression zstd"));
    }
}

#[test]
fn bl2_xor16_checksum() {
    assert_eq!(bl2_checksum16(&[0x34, 0x12, 0x78, 0x56]), [0x44, 0x4c]);
    assert_eq!(bl2_checksum16(&[0x01, 0x02, 0x03]), [0x02, 0x02]);
}

fn mock_probe(
    tr: &mut MockTransport,
    board: BoardName,
    entry: BootEntryMode,
    workflow: WorkflowMode,
    uboot: Option<&[u8]>,
    boot_fit: Option<&[u8]>,
) -> echo64_core::runner::ConnectedDevice {
    let cancel = AtomicBool::new(false);
    let mut log = |_l: LogLevel, _s: &str, _m: &str| {};
    let mut prog = |_d: u64, _t: u64, _s: &str| {};
    boot_and_probe(tr, board, entry, workflow, uboot, boot_fit, None, &cancel, &mut log, &mut prog)
        .unwrap()
        .1
        .unwrap()
}

#[test]
fn end_to_end_mock_install_rollback_degraded_and_restore_safety() {
    let raw = std::fs::read_to_string(concat!(
        env!("CARGO_MANIFEST_DIR"),
        "/tests/fixtures/golden-vectors.json"
    ))
    .unwrap();
    let golden: GoldenFile = serde_json::from_str(&raw).unwrap();
    let fit_case = golden.fit_cases.iter().find(|c| c.board == "cannoli").unwrap();
    let boot_fit = hex::decode(&fit_case.input_hex).unwrap();

    let mut sqfs = vec![0x22u8; 32 * 1024];
    sqfs[..4].copy_from_slice(&SQUASHFS_MAGIC);
    let mut uboot = vec![0xeeu8; UBOOT_SIZE];
    uboot[..4].copy_from_slice(&FIT_MAGIC);
    let cancel = AtomicBool::new(false);
    let mut log = |_l: LogLevel, _s: &str, _m: &str| {};
    let mut prog = |_d: u64, _t: u64, _s: &str| {};

    // 1. Happy path Install + Restore opt-in guard
    {
        let (dir, ws) = temp_ws("mock-install");
        let mut tr = MockTransport::new(BoardName::Cannoli, MockFault::None);
        let mut conn = mock_probe(&mut tr, BoardName::Cannoli, BootEntryMode::Full, WorkflowMode::Install, Some(&uboot), Some(&boot_fit));
        let vols: Vec<String> = DEFAULT_BACKUP_VOLUMES.iter().map(|s| (*s).to_string()).collect();
        let bkp = run_backup(&ws, "kitchen-dot", BoardName::Cannoli, WorkflowMode::Install, &mut conn, &vols, &cancel, &mut log, &mut prog).unwrap();
        assert!(bkp.rollback_uboot_path.is_some());

        let wpa = build_wpa_supplicant_conf("HomeNet", "secret1234", "US").unwrap();
        let inputs = FlashInputs {
            board: BoardName::Cannoli,
            device_name: "kitchen-dot",
            mode: WorkflowMode::Install,
            boot_fit: &boot_fit,
            boot_label: "cannoli-612-boot-a.itb",
            system_sqfs: &sqfs,
            system_label: "system-cannoli-techo5.sqfs",
            nand_uboot: &uboot,
            uboot_label: "uboot_a.img",
            tee_img: None,
            allow_old_tee: false,
            wifi: WifiSeedPlan::ConfigureNew(&wpa),
            ssh: SshSeedPlan::ConfigureNew(
                "ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIAICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgIC test\n",
            ),
            techo5_name: Some("Kitchen Dot"),
            hostname: None,
            esphome_key: None,
            rollback_uboot_path: bkp.rollback_uboot_path.as_deref(),
            rollback_uboot_sha256: bkp.rollback_uboot_sha256.as_deref(),
        };
        let plan = build_install_plan(&conn, &inputs).unwrap();
        assert_eq!(plan.items.last().unwrap().volume, "uboot_a");
        execute_install_plan(&ws, &mut conn, &plan, &inputs, Duration::from_secs(10), &cancel, &mut log, &mut prog).unwrap();
        assert!(ws.load_checkpoint("kitchen-dot").is_none());
        {
            let st = tr.state.lock().unwrap();
            assert!(st.seed_files.contains_key("/mnt/data/techo5-linux/wpa_supplicant.conf"));
            assert!(st.seed_files.contains_key("/mnt/data/techo5-linux/authorized_keys"));
            assert_eq!(
                String::from_utf8(st.userdata_files["misc/echolocal/name"].clone()).unwrap(),
                "Kitchen Dot\n"
            );
            assert_eq!(
                String::from_utf8(st.userdata_files["techo5-linux/hostname"].clone()).unwrap(),
                "kitchen-dot\n"
            );
        }

        let fw_vols: Vec<String> = FIRMWARE_OPT_IN_VOLUMES.iter().map(|s| (*s).to_string()).collect();
        assert!(execute_restore(&ws, "kitchen-dot", &mut conn, &bkp.backup_dir, &bkp.manifest, &fw_vols, false, Duration::from_secs(10), &cancel, &mut log, &mut prog).is_err());
        execute_restore(&ws, "kitchen-dot", &mut conn, &bkp.backup_dir, &bkp.manifest, &["boot_a".to_string()], false, Duration::from_secs(10), &cancel, &mut log, &mut prog).unwrap();
        let _ = std::fs::remove_dir_all(&dir);
    }

    // 2. Automatic uboot_a rollback on readback mismatch
    {
        let (dir, ws) = temp_ws("mock-rollback");
        let mut tr = MockTransport::new(BoardName::Cannoli, MockFault::UbootReadbackFail);
        let mut conn = mock_probe(&mut tr, BoardName::Cannoli, BootEntryMode::AttachConsole, WorkflowMode::Install, None, None);
        let orig_uboot = tr.state.lock().unwrap().volumes["uboot_a"].clone();
        let bkp = run_backup(&ws, "rb-unit", BoardName::Cannoli, WorkflowMode::Install, &mut conn, &["uboot_a".to_string()], &cancel, &mut log, &mut prog).unwrap();
        let inputs = FlashInputs {
            board: BoardName::Cannoli,
            device_name: "rb-unit",
            mode: WorkflowMode::Install,
            boot_fit: &boot_fit,
            boot_label: "boot.itb",
            system_sqfs: &sqfs,
            system_label: "sys.sqfs",
            nand_uboot: &uboot,
            uboot_label: "uboot_a.img",
            tee_img: None,
            allow_old_tee: false,
            wifi: WifiSeedPlan::None,
            ssh: SshSeedPlan::None,
            techo5_name: None,
            hostname: None,
            esphome_key: None,
            rollback_uboot_path: bkp.rollback_uboot_path.as_deref(),
            rollback_uboot_sha256: bkp.rollback_uboot_sha256.as_deref(),
        };
        let plan = build_install_plan(&conn, &inputs).unwrap();
        let err = execute_install_plan(&ws, &mut conn, &plan, &inputs, Duration::from_secs(10), &cancel, &mut log, &mut prog).unwrap_err();
        assert!(err.contains("Automatic rollback restored original uboot_a"));
        assert_eq!(tr.state.lock().unwrap().volumes["uboot_a"], orig_uboot);
        assert_eq!(ws.load_checkpoint("rb-unit").unwrap().status, CheckpointStatus::RolledBack);
        let _ = std::fs::remove_dir_all(&dir);
    }

    // 3. Degraded checkpoint on write timeout (records done_path + log_path)
    {
        let (dir, ws) = temp_ws("mock-degraded");
        let mut tr = MockTransport::new(BoardName::Cannoli, MockFault::WriteTimeout);
        let mut conn = mock_probe(&mut tr, BoardName::Cannoli, BootEntryMode::AttachConsole, WorkflowMode::Install, None, None);
        let bkp = run_backup(&ws, "deg-unit", BoardName::Cannoli, WorkflowMode::Install, &mut conn, &["uboot_a".to_string()], &cancel, &mut log, &mut prog).unwrap();
        let inputs = FlashInputs {
            board: BoardName::Cannoli,
            device_name: "deg-unit",
            mode: WorkflowMode::Install,
            boot_fit: &boot_fit,
            boot_label: "boot.itb",
            system_sqfs: &sqfs,
            system_label: "sys.sqfs",
            nand_uboot: &uboot,
            uboot_label: "uboot_a.img",
            tee_img: None,
            allow_old_tee: false,
            wifi: WifiSeedPlan::None,
            ssh: SshSeedPlan::None,
            techo5_name: None,
            hostname: None,
            esphome_key: None,
            rollback_uboot_path: bkp.rollback_uboot_path.as_deref(),
            rollback_uboot_sha256: bkp.rollback_uboot_sha256.as_deref(),
        };
        let plan = build_install_plan(&conn, &inputs).unwrap();
        let err = execute_install_plan(&ws, &mut conn, &plan, &inputs, Duration::from_secs(10), &cancel, &mut log, &mut prog).unwrap_err();
        assert!(err.contains("DEGRADED"));
        let cp = ws.load_checkpoint("deg-unit").unwrap();
        assert_eq!(cp.status, CheckpointStatus::Degraded);
        assert!(cp.done_path.as_deref().unwrap().ends_with(".rc"));
        assert!(cp.log_path.as_deref().unwrap().ends_with(".log"));
        let _ = std::fs::remove_dir_all(&dir);
    }
}

#[test]
fn multi_device_per_serial_configs_backups_and_restore_isolation() {
    let (dir, ws) = temp_ws("multi-serial");
    let cancel = AtomicBool::new(false);
    let mut log = |_l: LogLevel, _s: &str, _m: &str| {};
    let mut prog = |_d: u64, _t: u64, _s: &str| {};

    let mut tr_a = MockTransport::with_serial(BoardName::Cannoli, MockFault::None, "SYNTHSERA001");
    let mut conn_a = mock_probe(&mut tr_a, BoardName::Cannoli, BootEntryMode::AttachConsole, WorkflowMode::Backup, None, None);
    assert_eq!(resolve_device_id(&conn_a, None).unwrap(), "SYNTHSERA001");
    let bkp_a = run_backup(&ws, "SYNTHSERA001", BoardName::Cannoli, WorkflowMode::Backup, &mut conn_a, &["boot_a".to_string(), "uboot_a".to_string()], &cancel, &mut log, &mut prog).unwrap();
    assert_eq!(bkp_a.manifest.serial.as_deref(), Some("SYNTHSERA001"));
    assert!(ws.device_config_path("SYNTHSERA001").is_file());

    let mut cfg_a = ws.load_device_config("SYNTHSERA001").unwrap();
    cfg_a.profile = RootfsProfile::Full;
    cfg_a.wifi_ssid = Some("NetAlpha".to_string());
    cfg_a.label = Some("unit-a".to_string());
    ws.save_device_config("SYNTHSERA001", &cfg_a).unwrap();

    let mut tr_b = MockTransport::with_serial(BoardName::Churro, MockFault::None, "SYNTHSERB002");
    let mut conn_b = mock_probe(&mut tr_b, BoardName::Churro, BootEntryMode::AttachConsole, WorkflowMode::Backup, None, None);
    assert_eq!(resolve_device_id(&conn_b, None).unwrap(), "SYNTHSERB002");
    let bkp_b = run_backup(&ws, "SYNTHSERB002", BoardName::Churro, WorkflowMode::Backup, &mut conn_b, &["boot_a".to_string()], &cancel, &mut log, &mut prog).unwrap();
    assert_eq!(bkp_b.manifest.serial.as_deref(), Some("SYNTHSERB002"));
    ws.save_device_config(
        "SYNTHSERB002",
        &DeviceConfig {
            board: BoardName::Churro,
            profile: RootfsProfile::Base,
            optional_packages: vec![],
            wifi_mode: WifiSeedMode::ConfigureNew,
            ssh_mode: SshSeedMode::ConfigureNew,
            wifi_ssid: Some("NetBeta".to_string()),
            wifi_country: Some("DE".to_string()),
            ssh_pubkey_path: None,
            label: Some("unit-b".to_string()),
            techo5_name: None,
            hostname: None,
        },
    )
    .unwrap();

    assert_eq!(ws.list_devices().len(), 2);
    assert_eq!(ws.list_backups("SYNTHSERA001").len(), 1);
    assert_eq!(ws.list_backups("SYNTHSERB002").len(), 1);
    assert_eq!(ws.load_device_config("SYNTHSERA001").unwrap().wifi_ssid.as_deref(), Some("NetAlpha"));
    assert_eq!(ws.load_device_config("SYNTHSERB002").unwrap().wifi_ssid.as_deref(), Some("NetBeta"));

    // Cross-serial restore MUST be refused so unit A's backup can never overwrite unit B
    let err = execute_restore(&ws, "SYNTHSERB002", &mut conn_b, &bkp_a.backup_dir, &bkp_a.manifest, &["boot_a".to_string()], false, Duration::from_secs(10), &cancel, &mut log, &mut prog).unwrap_err();
    assert!(err.contains("refusing to restore backup from serial 'SYNTHSERA001'"));
    let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn reuse_credentials_from_previous_techo5_and_stock_os() {
    assert_eq!(decode_wpa_ssid("\"My \\\"Net\\\"\""), "My \"Net\"");
    assert_eq!(decode_wpa_ssid("486f6d654e6574"), "HomeNet");

    let raw = std::fs::read_to_string(concat!(
        env!("CARGO_MANIFEST_DIR"),
        "/tests/fixtures/golden-vectors.json"
    ))
    .unwrap();
    let golden: GoldenFile = serde_json::from_str(&raw).unwrap();
    let fit_case = golden.fit_cases.iter().find(|c| c.board == "cannoli").unwrap();
    let boot_fit = hex::decode(&fit_case.input_hex).unwrap();

    let mut sqfs = vec![0x22u8; 32 * 1024];
    sqfs[..4].copy_from_slice(&SQUASHFS_MAGIC);
    let mut uboot = vec![0xeeu8; UBOOT_SIZE];
    uboot[..4].copy_from_slice(&FIT_MAGIC);
    let cancel = AtomicBool::new(false);
    let mut log = |_l: LogLevel, _s: &str, _m: &str| {};
    let mut prog = |_d: u64, _t: u64, _s: &str| {};

    const TEST_PUBKEY: &str =
        "ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIAICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgIC synth@host\n";

    // 1. Previous TECHO5 install: hex-SSID wpa_supplicant.conf + echolocal SSH key + dropbear host key
    {
        let (dir, ws) = temp_ws("reuse-techo5");
        let mut tr = MockTransport::with_serial(BoardName::Cannoli, MockFault::None, "T5REUSE01");
        {
            let mut st = tr.state.lock().unwrap();
            st.userdata_files.clear();
            st.userdata_files.insert(
                "techo5-linux/wpa_supplicant.conf".to_string(),
                b"ctrl_interface=/run/wpa\nupdate_config=0\nnetwork={\n\tssid=486f6d654e6574\n\tscan_ssid=1\n\tpsk=aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\n}\n".to_vec(),
            );
            st.userdata_files.insert(
                "misc/echolocal/ssh/authorized_keys".to_string(),
                TEST_PUBKEY.as_bytes().to_vec(),
            );
            st.userdata_files.insert(
                "techo5-linux/dropbear/dropbear_ed25519_host_key".to_string(),
                b"synthetic-hostkey".to_vec(),
            );
        }
        let mut conn = mock_probe(&mut tr, BoardName::Cannoli, BootEntryMode::AttachConsole, WorkflowMode::Install, None, None);
        assert!(conn.existing_creds.userdata_mounted);
        assert!(conn.existing_creds.has_dropbear_host_key);
        let wifi = conn.existing_creds.wifi.as_ref().expect("expected TECHO5 wifi");
        assert_eq!(wifi.source, WifiSourceKind::Techo5WpaSupplicant);
        #[cfg(unix)]
        assert_eq!(wifi.ssids, vec!["HomeNet".to_string()]);
        let ssh = conn.existing_creds.ssh.as_ref().expect("expected TECHO5 ssh");
        assert_eq!(ssh.source, SshSourceKind::Techo5Echolocal);
        assert_eq!(ssh.key_count, 1);

        let bkp = run_backup(&ws, "T5REUSE01", BoardName::Cannoli, WorkflowMode::Install, &mut conn, &["uboot_a".to_string()], &cancel, &mut log, &mut prog).unwrap();
        let inputs = FlashInputs {
            board: BoardName::Cannoli,
            device_name: "T5REUSE01",
            mode: WorkflowMode::Install,
            boot_fit: &boot_fit,
            boot_label: "boot.itb",
            system_sqfs: &sqfs,
            system_label: "sys.sqfs",
            nand_uboot: &uboot,
            uboot_label: "uboot_a.img",
            tee_img: None,
            allow_old_tee: false,
            wifi: WifiSeedPlan::ReuseExisting { country: Some("DE") },
            ssh: SshSeedPlan::ReuseExisting,
            techo5_name: None,
            hostname: None,
            esphome_key: None,
            rollback_uboot_path: bkp.rollback_uboot_path.as_deref(),
            rollback_uboot_sha256: bkp.rollback_uboot_sha256.as_deref(),
        };
        let plan = build_install_plan(&conn, &inputs).unwrap();
        assert!(plan.seed_names.iter().any(|s| s.contains("keep existing")));
        assert!(plan.seed_names.iter().any(|s| s.contains("SSH: reuse")));
        execute_install_plan(&ws, &mut conn, &plan, &inputs, Duration::from_secs(10), &cancel, &mut log, &mut prog).unwrap();

        let st = tr.state.lock().unwrap();
        let auth = String::from_utf8(st.userdata_files["techo5-linux/authorized_keys"].clone()).unwrap();
        assert_eq!(auth, TEST_PUBKEY);
        assert!(st.userdata_files.contains_key("misc/echolocal/ssh/authorized_keys"));
        let _ = std::fs::remove_dir_all(&dir);
    }

    // 2. Stock OS WifiConfigStore.xml (open network before secured network, XML entities, skip EAP)
    #[cfg(unix)]
    {
        let (dir, ws) = temp_ws("reuse-stock-xml");
        let mut tr = MockTransport::with_serial(BoardName::Churro, MockFault::None, "STKXML01");
        let xml = concat!(
            "<WifiConfigStoreData><NetworkList>",
            "<Network><WifiConfiguration>",
            "<string name=\"ConfigKey\">&quot;CafeOpen&quot;NONE</string>",
            "<string name=\"SSID\">&quot;CafeOpen&quot;</string>",
            "<null name=\"PreSharedKey\" />",
            "</WifiConfiguration></Network>",
            "<Network><WifiConfiguration>",
            "<string name=\"ConfigKey\">&quot;Corp&quot;WPA_EAP</string>",
            "<string name=\"SSID\">&quot;Corp&quot;</string>",
            "<null name=\"PreSharedKey\" />",
            "</WifiConfiguration></Network>",
            "<Network><WifiConfiguration>",
            "<string name=\"ConfigKey\">&quot;Tom &amp; Jerry&quot;WPA_PSK</string>",
            "<string name=\"SSID\">&quot;Tom &amp; Jerry&quot;</string>",
            "<string name=\"PreSharedKey\">&quot;pass&quot;word&amp;1&quot;</string>",
            "</WifiConfiguration></Network>",
            "</NetworkList></WifiConfigStoreData>\n"
        );
        {
            let mut st = tr.state.lock().unwrap();
            st.userdata_files.clear();
            // Also place an empty header-only TECHO5 wpa_supplicant.conf (must be ignored!)
            st.userdata_files.insert(
                "techo5-linux/wpa_supplicant.conf".to_string(),
                b"ctrl_interface=/run/wpa\nupdate_config=0\n".to_vec(),
            );
            st.userdata_files.insert("misc/wifi/WifiConfigStore.xml".to_string(), xml.as_bytes().to_vec());
            st.userdata_files.insert("cannoli64/authorized_keys".to_string(), TEST_PUBKEY.as_bytes().to_vec());
        }
        let mut conn = mock_probe(&mut tr, BoardName::Churro, BootEntryMode::AttachConsole, WorkflowMode::Install, None, None);
        let wifi = conn.existing_creds.wifi.as_ref().expect("expected stock XML wifi");
        assert_eq!(wifi.source, WifiSourceKind::StockWifiConfigStoreXml);
        assert_eq!(wifi.ssids, vec!["CafeOpen".to_string(), "Tom & Jerry".to_string()]);
        assert_eq!(wifi.network_count, 2);

        let bkp = run_backup(&ws, "STKXML01", BoardName::Churro, WorkflowMode::Install, &mut conn, &["uboot_a".to_string()], &cancel, &mut log, &mut prog).unwrap();
        let inputs = FlashInputs {
            board: BoardName::Churro,
            device_name: "STKXML01",
            mode: WorkflowMode::Install,
            boot_fit: &boot_fit,
            boot_label: "boot.itb",
            system_sqfs: &sqfs,
            system_label: "sys.sqfs",
            nand_uboot: &uboot,
            uboot_label: "uboot_a.img",
            tee_img: None,
            allow_old_tee: false,
            wifi: WifiSeedPlan::ReuseExisting { country: Some("DE") },
            ssh: SshSeedPlan::ConfigureNew(TEST_PUBKEY),
            techo5_name: None,
            hostname: None,
            esphome_key: None,
            rollback_uboot_path: bkp.rollback_uboot_path.as_deref(),
            rollback_uboot_sha256: bkp.rollback_uboot_sha256.as_deref(),
        };
        let plan = build_install_plan(&conn, &inputs).unwrap();
        execute_install_plan(&ws, &mut conn, &plan, &inputs, Duration::from_secs(10), &cancel, &mut log, &mut prog).unwrap();

        let st = tr.state.lock().unwrap();
        let wpa = String::from_utf8(st.userdata_files["techo5-linux/wpa_supplicant.conf"].clone()).unwrap();
        assert!(wpa.contains("country=DE"));
        assert!(wpa.contains("ssid=\"CafeOpen\"\n\tscan_ssid=1\n\tkey_mgmt=NONE"));
        assert!(wpa.contains("ssid=\"Tom & Jerry\"\n\tscan_ssid=1\n\tpsk=\"pass\\\"word&1\""));
        assert!(!wpa.contains("Corp"));
        // Stale legacy cannoli64 key must be removed when ConfigureNew writes a new key
        assert!(!st.userdata_files.contains_key("cannoli64/authorized_keys"));
        assert!(st.userdata_files.contains_key("techo5-linux/authorized_keys"));
        let _ = std::fs::remove_dir_all(&dir);
    }

    // 3. Stock OS wpa_supplicant.conf (strips Android-only fields) + TECHO5 wifi.conf
    #[cfg(unix)]
    {
        let (dir, ws) = temp_ws("reuse-stock-wpa");
        let mut tr = MockTransport::with_serial(BoardName::Cannoli, MockFault::None, "STKWPA01");
        let stock_wpa = concat!(
            "ctrl_interface=DIR=/data/misc/wifi/sockets\n",
            "country=GB\n",
            "network={\n",
            "\tssid=\"OldFireNet\"\n",
            "\tpsk=\"synthetic-psk-99\"\n",
            "\tmax_oper_chwidth=1\n",
            "\tid_str=\"%7B%7D\"\n",
            "}\n"
        );
        {
            let mut st = tr.state.lock().unwrap();
            st.userdata_files.clear();
            st.userdata_files.insert("misc/wifi/wpa_supplicant.conf".to_string(), stock_wpa.as_bytes().to_vec());
        }
        let mut conn = mock_probe(&mut tr, BoardName::Cannoli, BootEntryMode::AttachConsole, WorkflowMode::Install, None, None);
        let wifi = conn.existing_creds.wifi.as_ref().expect("expected stock wpa");
        assert_eq!(wifi.source, WifiSourceKind::StockWpaSupplicant);
        assert_eq!(wifi.ssids, vec!["OldFireNet".to_string()]);
        assert!(conn.existing_creds.ssh.is_none());

        let bkp = run_backup(&ws, "STKWPA01", BoardName::Cannoli, WorkflowMode::Install, &mut conn, &["uboot_a".to_string()], &cancel, &mut log, &mut prog).unwrap();
        // Refuses SSH ReuseExisting when stock OS has no SSH keys!
        let bad_ssh_inputs = FlashInputs {
            board: BoardName::Cannoli,
            device_name: "STKWPA01",
            mode: WorkflowMode::Install,
            boot_fit: &boot_fit,
            boot_label: "boot.itb",
            system_sqfs: &sqfs,
            system_label: "sys.sqfs",
            nand_uboot: &uboot,
            uboot_label: "uboot_a.img",
            tee_img: None,
            allow_old_tee: false,
            wifi: WifiSeedPlan::ReuseExisting { country: None },
            ssh: SshSeedPlan::ReuseExisting,
            techo5_name: None,
            hostname: None,
            esphome_key: None,
            rollback_uboot_path: bkp.rollback_uboot_path.as_deref(),
            rollback_uboot_sha256: bkp.rollback_uboot_sha256.as_deref(),
        };
        assert!(build_install_plan(&conn, &bad_ssh_inputs).unwrap_err().contains("No existing SSH"));

        let good_inputs = FlashInputs { ssh: SshSeedPlan::ConfigureNew(TEST_PUBKEY), ..bad_ssh_inputs };
        let plan = build_install_plan(&conn, &good_inputs).unwrap();
        execute_install_plan(&ws, &mut conn, &plan, &good_inputs, Duration::from_secs(10), &cancel, &mut log, &mut prog).unwrap();
        let st = tr.state.lock().unwrap();
        let wpa = String::from_utf8(st.userdata_files["techo5-linux/wpa_supplicant.conf"].clone()).unwrap();
        assert!(wpa.contains("country=GB"));
        assert!(wpa.contains("ssid=\"OldFireNet\""));
        assert!(wpa.contains("psk=\"synthetic-psk-99\""));
        assert!(!wpa.contains("max_oper_chwidth"));
        assert!(!wpa.contains("id_str"));
        let _ = std::fs::remove_dir_all(&dir);
    }

    // 4. TECHO5 wifi.conf + fail-closed when userdata has no Wi-Fi
    #[cfg(unix)]
    {
        let (dir, ws) = temp_ws("reuse-wificonf");
        let mut tr = MockTransport::with_serial(BoardName::Cannoli, MockFault::None, "WIFICONF1");
        let hex_psk = "b".repeat(64);
        {
            let mut st = tr.state.lock().unwrap();
            st.userdata_files.clear();
            st.userdata_files.insert(
                "techo5-linux/wifi.conf".to_string(),
                format!("ssid=4c61624e6574\npsk={hex_psk}\n").into_bytes(),
            );
        }
        let mut conn = mock_probe(&mut tr, BoardName::Cannoli, BootEntryMode::AttachConsole, WorkflowMode::Install, None, None);
        let wifi = conn.existing_creds.wifi.as_ref().expect("expected wifi.conf");
        assert_eq!(wifi.source, WifiSourceKind::Techo5WifiConf);
        assert_eq!(wifi.ssids, vec!["LabNet".to_string()]);

        let bkp = run_backup(&ws, "WIFICONF1", BoardName::Cannoli, WorkflowMode::Install, &mut conn, &["uboot_a".to_string()], &cancel, &mut log, &mut prog).unwrap();
        let inputs = FlashInputs {
            board: BoardName::Cannoli,
            device_name: "WIFICONF1",
            mode: WorkflowMode::Install,
            boot_fit: &boot_fit,
            boot_label: "boot.itb",
            system_sqfs: &sqfs,
            system_label: "sys.sqfs",
            nand_uboot: &uboot,
            uboot_label: "uboot_a.img",
            tee_img: None,
            allow_old_tee: false,
            wifi: WifiSeedPlan::ReuseExisting { country: Some("US") },
            ssh: SshSeedPlan::ConfigureNew(TEST_PUBKEY),
            techo5_name: None,
            hostname: None,
            esphome_key: None,
            rollback_uboot_path: bkp.rollback_uboot_path.as_deref(),
            rollback_uboot_sha256: bkp.rollback_uboot_sha256.as_deref(),
        };
        let plan = build_install_plan(&conn, &inputs).unwrap();
        execute_install_plan(&ws, &mut conn, &plan, &inputs, Duration::from_secs(10), &cancel, &mut log, &mut prog).unwrap();
        let st = tr.state.lock().unwrap();
        let wpa = String::from_utf8(st.userdata_files["techo5-linux/wpa_supplicant.conf"].clone()).unwrap();
        assert!(wpa.contains("country=US"));
        assert!(wpa.contains("ssid=4c61624e6574"));
        assert!(wpa.contains(&format!("psk={hex_psk}")));
        let _ = std::fs::remove_dir_all(&dir);
    }

    // 5. Empty / unmountable userdata refuses ReuseExisting cleanly
    {
        let mut tr = MockTransport::with_serial(BoardName::Cannoli, MockFault::None, "EMPTY01");
        tr.state.lock().unwrap().userdata_files.clear();
        let conn = mock_probe(&mut tr, BoardName::Cannoli, BootEntryMode::AttachConsole, WorkflowMode::Install, None, None);
        assert!(conn.existing_creds.wifi.is_none());
        assert!(conn.existing_creds.ssh.is_none());
        let inputs = FlashInputs {
            board: BoardName::Cannoli,
            device_name: "EMPTY01",
            mode: WorkflowMode::Repair,
            boot_fit: &boot_fit,
            boot_label: "boot.itb",
            system_sqfs: &sqfs,
            system_label: "sys.sqfs",
            nand_uboot: &uboot,
            uboot_label: "uboot_a.img",
            tee_img: None,
            allow_old_tee: false,
            wifi: WifiSeedPlan::ReuseExisting { country: None },
            ssh: SshSeedPlan::None,
            techo5_name: None,
            hostname: None,
            esphome_key: None,
            rollback_uboot_path: None,
            rollback_uboot_sha256: None,
        };
        assert!(build_install_plan(&conn, &inputs).unwrap_err().contains("No existing Wi-Fi"));
    }
}

#[test]
fn identity_and_esphome_key_probe_validation_and_seeding() {
    assert_eq!(sanitize_hostname("Living Room Dot!"), "living-room-dot");
    assert_eq!(sanitize_hostname("  ---Echo_5--- "), "echo-5");
    assert_eq!(validate_hostname("Echo-Desk-1").unwrap(), "echo-desk-1");
    assert!(validate_hostname("-bad").is_err());
    assert!(validate_hostname("bad_name").is_err());
    assert_eq!(validate_techo5_name("  Studio Dot ").unwrap(), "Studio Dot");
    assert!(validate_techo5_name("bad\nname").is_err());

    let gen_key = generate_esphome_key();
    assert_eq!(gen_key.len(), 44);
    assert_eq!(validate_esphome_key(&gen_key).unwrap(), gen_key);
    assert!(validate_esphome_key("not-base64!!!").is_err());
    assert!(validate_esphome_key("AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA=").is_err());

    let raw = std::fs::read_to_string(concat!(
        env!("CARGO_MANIFEST_DIR"),
        "/tests/fixtures/golden-vectors.json"
    ))
    .unwrap();
    let golden: GoldenFile = serde_json::from_str(&raw).unwrap();
    let fit_case = golden.fit_cases.iter().find(|c| c.board == "cannoli").unwrap();
    let boot_fit = hex::decode(&fit_case.input_hex).unwrap();
    let mut sqfs = vec![0x22u8; 32 * 1024];
    sqfs[..4].copy_from_slice(&SQUASHFS_MAGIC);
    let mut uboot = vec![0xeeu8; UBOOT_SIZE];
    uboot[..4].copy_from_slice(&FIT_MAGIC);
    let cancel = AtomicBool::new(false);
    let mut prog = |_d: u64, _t: u64, _s: &str| {};

    let existing_psk = generate_esphome_key();
    let (dir, ws) = temp_ws("identity-esphome");
    let mut tr = MockTransport::with_serial(BoardName::Cannoli, MockFault::None, "IDTEST01");
    {
        let mut st = tr.state.lock().unwrap();
        st.userdata_files.insert("misc/echolocal/name".to_string(), b"Study Dot\n".to_vec());
        st.userdata_files.insert("techo5-linux/hostname".to_string(), b"study-dot\n".to_vec());
        st.userdata_files.insert(
            "misc/echolocal/psk".to_string(),
            format!("{existing_psk}\n").into_bytes(),
        );
    }

    let mut probe_logs = Vec::new();
    let mut conn = {
        let mut log = |_l: LogLevel, _s: &str, m: &str| probe_logs.push(m.to_string());
        boot_and_probe(
            &mut tr,
            BoardName::Cannoli,
            BootEntryMode::AttachConsole,
            WorkflowMode::Install,
            None,
            None,
            None,
            &cancel,
            &mut log,
            &mut prog,
        )
        .unwrap()
        .1
        .unwrap()
    };
    assert_eq!(conn.existing_creds.techo5_name.as_deref(), Some("Study Dot"));
    assert_eq!(conn.existing_creds.hostname.as_deref(), Some("study-dot"));
    assert!(conn.existing_creds.has_esphome_key);
    // The existing ESPHome PSK must NEVER appear in probe logs!
    assert!(!probe_logs.iter().any(|l| l.contains(&existing_psk)));

    let mut log = |_l: LogLevel, _s: &str, _m: &str| {};
    let bkp = run_backup(
        &ws,
        "IDTEST01",
        BoardName::Cannoli,
        WorkflowMode::Install,
        &mut conn,
        &["uboot_a".to_string()],
        &cancel,
        &mut log,
        &mut prog,
    )
    .unwrap();

    // When esphome_key is None, plan notes keeping existing key
    let keep_inputs = FlashInputs {
        board: BoardName::Cannoli,
        device_name: "IDTEST01",
        mode: WorkflowMode::Install,
        boot_fit: &boot_fit,
        boot_label: "boot.itb",
        system_sqfs: &sqfs,
        system_label: "sys.sqfs",
        nand_uboot: &uboot,
        uboot_label: "uboot_a.img",
        tee_img: None,
        allow_old_tee: false,
        wifi: WifiSeedPlan::None,
        ssh: SshSeedPlan::None,
        techo5_name: None,
        hostname: None,
        esphome_key: None,
        rollback_uboot_path: bkp.rollback_uboot_path.as_deref(),
        rollback_uboot_sha256: bkp.rollback_uboot_sha256.as_deref(),
    };
    let keep_plan = build_install_plan(&conn, &keep_inputs).unwrap();
    assert!(keep_plan.seed_names.iter().any(|s| s.contains("ESPHome key: keep existing")));

    // Writing a new name, explicit hostname, and new ESPHome key
    let write_inputs = FlashInputs {
        techo5_name: Some("Lab Dot"),
        hostname: Some("echo-lab"),
        esphome_key: Some(&gen_key),
        ..keep_inputs
    };
    let write_plan = build_install_plan(&conn, &write_inputs).unwrap();
    assert!(write_plan.seed_names.iter().any(|s| s.contains("ESPHome key: write new")));
    assert!(!write_plan.seed_names.iter().any(|s| s.contains(&gen_key)));

    let mut flash_logs = Vec::new();
    {
        let mut flog = |_l: LogLevel, _s: &str, m: &str| flash_logs.push(m.to_string());
        execute_install_plan(
            &ws,
            &mut conn,
            &write_plan,
            &write_inputs,
            Duration::from_secs(10),
            &cancel,
            &mut flog,
            &mut prog,
        )
        .unwrap();
    }
    assert!(!flash_logs.iter().any(|l| l.contains(&gen_key)));
    let st = tr.state.lock().unwrap();
    assert_eq!(String::from_utf8(st.userdata_files["misc/echolocal/name"].clone()).unwrap(), "Lab Dot\n");
    assert_eq!(String::from_utf8(st.userdata_files["techo5-linux/hostname"].clone()).unwrap(), "echo-lab\n");
    assert_eq!(
        String::from_utf8(st.userdata_files["misc/echolocal/psk"].clone()).unwrap(),
        format!("{gen_key}\n")
    );
    let _ = std::fs::remove_dir_all(&dir);
}
