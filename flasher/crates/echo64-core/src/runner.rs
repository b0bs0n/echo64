// SPDX-License-Identifier: GPL-2.0-only
//! High-level workflow runner shared by both the `ratatui` TUI and scriptable CLI commands.
//!
//! Orchestrates:
//! - 8349 firmware preparation (local `.bin` OR fast ~1.5 MiB HTTP Range slice -> `firmware/built/<board>/`)
//! - 3-stage RAM boot & hardware probe (BL2 -> Fastboot -> USB Gadget Console)
//! - Verified disk UBI backup with SHA-256 readback & `backup-manifest.json`
//! - Frozen-plan NAND install with atomic checkpoints, detached `setsid ubiupdatevol`,
//!   SHA-256 readback, automatic `uboot_a` rollback, and RAM-only Wi-Fi + SSH seeding
//! - Safe Restore mode (defaulting strictly to `boot_a`/`system_a`/`uboot_a`/`userdata`)

use std::collections::BTreeMap;
use std::fs::{self, File};
use std::path::{Path, PathBuf};
use std::sync::atomic::AtomicBool;
use std::time::Duration;

use crate::boards::{BoardName, FIT_MAGIC, UBOOT_SIZE};
use crate::fdt::enable_fit_install_mode;
use crate::ota::{
    extract_stock_8349_ota, ByteSource, FileByteSource, HttpRangeByteSource, HttpSourceInit,
};
use crate::release::build_http_client;
use crate::seed::{
    build_probe_credentials_script, build_ssh_reuse_script, build_wifi_import_script,
    parse_probe_credentials_output, sanitize_hostname, validate_esphome_key, validate_hostname,
    validate_techo5_name, ExistingCredentials, WifiSourceKind,
};
use crate::sha256_hex;
use crate::time::{utc_now_compact, utc_now_rfc3339};
use crate::transport::{DeviceTransport, FastbootInfo, GadgetSession, LogFn, LogLevel, ProgressFn};
use crate::ubi::{
    assert_ubi_dev_path, build_frozen_write_plan, is_usable_uboot_rollback, parse_volumes,
    require_sha256_hex, sh_quote, FrozenWritePlan, PlanArtifact, TeeCheckResult, UbiVolume,
    DEFAULT_RESTORE_VOLUMES, FIRMWARE_OPT_IN_VOLUMES, UBI_LIST_CMD,
};
use crate::uboot_prep::prepare_uboot_from_ota;
use crate::workspace::{
    sanitize_device_name, write_json, BackupManifestV1, BackupVolumeEntry, BuiltFirmwareMeta,
    CheckpointStatus, FlashCheckpoint, Workspace,
};

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum WorkflowMode {
    Install,
    Backup,
    Restore,
    RescueShell,
    RamBoot,
    Repair,
}

impl WorkflowMode {
    pub fn as_str(self) -> &'static str {
        match self {
            WorkflowMode::Install => "install",
            WorkflowMode::Backup => "backup",
            WorkflowMode::Restore => "restore",
            WorkflowMode::RescueShell => "rescue",
            WorkflowMode::RamBoot => "ramboot",
            WorkflowMode::Repair => "repair",
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum BootEntryMode {
    Full,
    SkipBl2,
    AttachConsole,
}

/// Prepare verified 8349 firmware (`uboot_a.img`, `uboot-ram.img`, `tee1.img`) for `board`.
///
/// Checks `firmware/stock/<filename>` first; otherwise slices only ~1.5 MiB over HTTP `Range:`
/// (automatically falling back to saving the full `.bin` if the server returns `200 OK`).
pub fn prepare_firmware_8349(
    ws: &Workspace,
    board: BoardName,
    mut on_log: impl FnMut(LogLevel, &str),
) -> Result<BuiltFirmwareMeta, String> {
    let spec = board.ota_spec();
    let local_bin = ws.firmware_stock_dir().join(spec.filename);

    let (extracted, source_label) = if local_bin.is_file() {
        on_log(
            LogLevel::Info,
            &format!("Using local 8349 archive {}", local_bin.display()),
        );
        let src = FileByteSource::open(&local_bin)?;
        let ex = extract_stock_8349_ota(&src, board, |msg| on_log(LogLevel::Info, msg))?;
        (ex, format!("local:{}", spec.filename))
    } else {
        on_log(
            LogLevel::Info,
            &format!(
                "Fetching ~1.5 MiB slice of official 8349 firmware for {} via HTTP Range...",
                board.spec().model
            ),
        );
        let client = build_http_client();
        match HttpRangeByteSource::probe(client, spec.download_url, &local_bin)? {
            HttpSourceInit::Range(src) => {
                let ex = extract_stock_8349_ota(&src, board, |msg| on_log(LogLevel::Info, msg))?;
                on_log(
                    LogLevel::Info,
                    &format!(
                        "Sliced {:.2} MiB over HTTP Range (skipped {:.1} MiB)",
                        ex.bytes_read as f64 / 1_048_576.0,
                        (src.total_len().saturating_sub(ex.bytes_read)) as f64 / 1_048_576.0
                    ),
                );
                (ex, format!("http-range:{}", spec.filename))
            }
            HttpSourceInit::SavedFullFile(src) => {
                on_log(
                    LogLevel::Info,
                    "Server returned full archive (200 OK); saved to firmware/stock/ and extracting locally.",
                );
                let ex = extract_stock_8349_ota(&src, board, |msg| on_log(LogLevel::Info, msg))?;
                (ex, format!("http-full:{}", spec.filename))
            }
        }
    };

    on_log(
        LogLevel::Info,
        "Building dual-slot unlocked bootloader & verifying BL2 RSA-PSS signatures...",
    );
    let prepared = prepare_uboot_from_ota(&extracted)?;
    let meta = ws.save_built_firmware(
        board,
        &prepared.canonical.nand_image,
        &prepared.canonical.ram_image,
        &extracted.tee_img,
        &source_label,
    )?;
    on_log(
        LogLevel::Info,
        &format!(
            "Prepared {} firmware: uboot_a={} ram={} tee={} (BL2 RSA-PSS OK)",
            board.as_str(),
            &meta.uboot_nand_sha256[..12],
            &meta.uboot_ram_sha256[..12],
            &meta.tee_sha256[..12]
        ),
    );
    Ok(meta)
}

pub struct ConnectedDevice {
    pub session: Box<dyn GadgetSession>,
    pub serial: Option<String>,
    pub ubi_ro_mode: i32,
    pub volumes: BTreeMap<String, UbiVolume>,
    pub tee_checks: Vec<TeeCheckResult>,
    pub existing_creds: ExistingCredentials,
}

/// Probe `ubi0:userdata` read-only for existing Wi-Fi and SSH credentials from previous
/// TECHO5, echo64, or stock OS installations. Always leaves `/mnt/data` unmounted.
pub fn probe_existing_credentials(
    session: &mut dyn GadgetSession,
    volumes: &BTreeMap<String, UbiVolume>,
    on_log: LogFn<'_>,
) -> ExistingCredentials {
    if !volumes.contains_key("userdata") {
        return ExistingCredentials::default();
    }
    let script = build_probe_credentials_script();
    let res = match session.exec(&script, Duration::from_secs(30)) {
        Ok(r) => r,
        Err(e) => {
            on_log(
                LogLevel::Warn,
                "creds",
                &format!("Could not probe existing credentials on userdata: {e}"),
            );
            return ExistingCredentials::default();
        }
    };
    let creds = parse_probe_credentials_output(&res.stdout);
    if !creds.userdata_mounted {
        on_log(
            LogLevel::Warn,
            "creds",
            "Could not mount userdata read-only to inspect existing Wi-Fi/SSH (may be blank or unformatted).",
        );
        return creds;
    }
    match &creds.wifi {
        Some(w) => on_log(
            LogLevel::Info,
            "creds",
            &format!("Detected existing Wi-Fi: {}", w.summary()),
        ),
        None => on_log(LogLevel::Info, "creds", "No saved Wi-Fi found on /data."),
    }
    match &creds.ssh {
        Some(s) => on_log(
            LogLevel::Info,
            "creds",
            &format!("Detected existing SSH: {}", s.summary()),
        ),
        None => on_log(LogLevel::Info, "creds", "No existing SSH authorized_keys found on /data."),
    }
    if creds.has_dropbear_host_key {
        on_log(
            LogLevel::Info,
            "creds",
            "Existing Dropbear SSH host key on /data will be preserved automatically.",
        );
    }
    if creds.techo5_name.is_some() || creds.hostname.is_some() {
        on_log(
            LogLevel::Info,
            "creds",
            &format!(
                "Detected existing device identity: name={}, hostname={}",
                creds.techo5_name.as_deref().unwrap_or("<none>"),
                creds.hostname.as_deref().unwrap_or("<auto>")
            ),
        );
    }
    if creds.has_esphome_key {
        on_log(
            LogLevel::Info,
            "creds",
            "Existing ESPHome encryption key on /data will be preserved unless replaced.",
        );
    }
    creds
}

fn volume_sha256(session: &mut dyn GadgetSession, dev: &str, len: usize, label: &str) -> Result<String, String> {
    let out = session.checked(
        &format!("head -c {len} {} | sha256sum", sh_quote(dev)),
        &format!("hash {label}"),
        Duration::from_secs(90),
    )?;
    require_sha256_hex(&out, label)
}

/// Resolve the per-device folder key under `devices/<id>/`, preferring an explicit override
/// or otherwise the connected Echo's hardware serial number.
pub fn resolve_device_id(
    connected: &ConnectedDevice,
    override_id: Option<&str>,
) -> Result<String, String> {
    if let Some(raw) = override_id {
        let clean = sanitize_device_name(raw);
        if !clean.is_empty() {
            return Ok(clean);
        }
    }
    if let Some(ref ser) = connected.serial {
        let clean = sanitize_device_name(ser);
        if !clean.is_empty() {
            return Ok(clean);
        }
    }
    Err("connected Echo reported no hardware serial number — pass --device <name>".to_string())
}

/// Run the 3-stage RAM boot (`BL2 -> Fastboot -> USB Gadget`) and probe device hardware.
#[allow(clippy::too_many_arguments)]
pub fn boot_and_probe(
    transport: &mut dyn DeviceTransport,
    board: BoardName,
    entry_mode: BootEntryMode,
    workflow: WorkflowMode,
    ram_uboot: Option<&[u8]>,
    boot_fit: Option<&[u8]>,
    explicit_port: Option<&Path>,
    cancel: &AtomicBool,
    on_log: LogFn<'_>,
    on_progress: ProgressFn<'_>,
) -> Result<(Option<FastbootInfo>, Option<ConnectedDevice>), String> {
    let spec = board.spec();
    let mut fb_info = None;

    if entry_mode == BootEntryMode::Full {
        let ram = ram_uboot.ok_or_else(|| "built RAM U-Boot is missing — prepare 8349 firmware first".to_string())?;
        transport.bl2_upload(
            spec,
            ram,
            Duration::from_secs(60),
            cancel,
            on_log,
            on_progress,
        )?;
    }

    if entry_mode != BootEntryMode::AttachConsole {
        let fit = boot_fit.ok_or_else(|| "Linux 6.12 boot FIT is missing".to_string())?;
        let fit_to_boot = if workflow == WorkflowMode::RamBoot {
            fit.to_vec()
        } else {
            enable_fit_install_mode(fit, spec)?
        };
        let info = transport.fastboot_boot_fit(
            spec,
            &fit_to_boot,
            Duration::from_secs(30),
            cancel,
            on_log,
            on_progress,
        )?;
        fb_info = Some(info);
        if workflow == WorkflowMode::RamBoot {
            return Ok((fb_info, None));
        }
    }

    let mut session = transport.connect_gadget(
        spec,
        Duration::from_secs(45),
        explicit_port,
        cancel,
        on_log,
    )?;

    let compat_raw = session.checked(
        "tr '\\0' '\\n' < /proc/device-tree/compatible",
        "read DT compatible",
        Duration::from_secs(20),
    )?;
    let compatibles: Vec<String> = compat_raw
        .lines()
        .map(str::trim)
        .filter(|s| !s.is_empty())
        .map(str::to_string)
        .collect();
    if !compatibles.iter().any(|c| c == &spec.compatible) {
        return Err(format!(
            "connected board [{}] does not match selected {} ({})",
            compatibles.join(", "),
            spec.name,
            spec.compatible
        ));
    }

    let mut serial = None;
    for cmd in [
        "tr -d '\\0' < /proc/device-tree/serial-number 2>/dev/null || true",
        "sed -n 's/.*androidboot\\.serialno=\\([^ ]*\\).*/\\1/p' /proc/cmdline 2>/dev/null || true",
    ] {
        if let Ok(res) = session.exec(cmd, Duration::from_secs(10)) {
            if res.rc == 0 {
                let clean = sanitize_device_name(res.stdout.trim());
                if !clean.is_empty() {
                    serial = Some(clean);
                    break;
                }
            }
        }
    }
    if serial.is_none() {
        serial = fb_info
            .as_ref()
            .and_then(|f| f.serialno.as_deref())
            .map(sanitize_device_name)
            .filter(|s| !s.is_empty());
    }
    if let Some(ref ser) = serial {
        on_log(LogLevel::Info, "device", &format!("Hardware serial: {ser}"));
    }

    let ro_str = session.checked(
        "cat /sys/class/ubi/ubi0/ro_mode",
        "read ubi0 ro_mode",
        Duration::from_secs(15),
    )?;
    let ubi_ro_mode = ro_str.trim().parse::<i32>().unwrap_or(1);
    if ubi_ro_mode != 0 {
        on_log(
            LogLevel::Warn,
            "ubi",
            &format!("ubi0 is read-only (ro_mode={ubi_ro_mode}); NAND writes will be refused."),
        );
    }

    session.checked(
        "command -v ubiupdatevol",
        "verify ubiupdatevol in initramfs",
        Duration::from_secs(15),
    )?;

    let vols_raw = session.checked(UBI_LIST_CMD, "enumerate ubi0 volumes", Duration::from_secs(20))?;
    let volumes = parse_volumes(&vols_raw);

    let mut tee_checks = Vec::new();
    for tname in ["tee1", "tee2"] {
        let check = match volumes.get(tname) {
            None => TeeCheckResult {
                volume: tname.to_string(),
                present: false,
                matches_8349: false,
                reason: Some("volume missing".to_string()),
            },
            Some(v) if v.updating || (v.used as usize) < spec.tee_size => TeeCheckResult {
                volume: tname.to_string(),
                present: true,
                matches_8349: false,
                reason: Some(if v.updating {
                    "upd_marker=1".to_string()
                } else {
                    format!("used={} < {}", v.used, spec.tee_size)
                }),
            },
            Some(v) => {
                let ok = volume_sha256(session.as_mut(), &v.dev, spec.tee_size, tname)? == spec.tee_sha256;
                TeeCheckResult {
                    volume: tname.to_string(),
                    present: true,
                    matches_8349: ok,
                    reason: (!ok).then(|| "older BL31 hash".to_string()),
                }
            }
        };
        tee_checks.push(check);
    }

    on_log(
        LogLevel::Info,
        "ubi",
        &format!("Hardware verified ({}, ro_mode={}, {} UBI volumes).", spec.compatible, ubi_ro_mode, volumes.len()),
    );

    let existing_creds = probe_existing_credentials(session.as_mut(), &volumes, on_log);

    Ok((
        fb_info,
        Some(ConnectedDevice {
            session,
            serial,
            ubi_ro_mode,
            volumes,
            tee_checks,
            existing_creds,
        }),
    ))
}

#[derive(Debug, Clone)]
pub struct BackupResult {
    pub backup_dir: PathBuf,
    pub manifest: BackupManifestV1,
    pub rollback_uboot_path: Option<PathBuf>,
    pub rollback_uboot_sha256: Option<String>,
}

/// Stream selected UBI volumes to `devices/<device>/backups/<timestamp>/` and SHA-256 verify on disk.
#[allow(clippy::too_many_arguments)]
pub fn run_backup(
    ws: &Workspace,
    device_name: &str,
    board: BoardName,
    workflow: WorkflowMode,
    connected: &mut ConnectedDevice,
    selected_volumes: &[String],
    cancel: &AtomicBool,
    on_log: LogFn<'_>,
    on_progress: ProgressFn<'_>,
) -> Result<BackupResult, String> {
    let mut proj = ws.ensure_device(device_name, board)?;
    let stamp = utc_now_compact();
    let backup_dir = ws.device_dir(&proj.serial).join("backups").join(&stamp);
    fs::create_dir_all(&backup_dir).map_err(|e| format!("mkdir backup dir failed: {e}"))?;

    let mut targets: Vec<String> = selected_volumes.to_vec();
    if workflow == WorkflowMode::Install && !targets.iter().any(|v| v == "uboot_a") {
        targets.insert(0, "uboot_a".to_string());
    }

    let mut manifest_vols = Vec::new();
    let mut rollback_path = None;
    let mut rollback_sha = None;

    for vol_name in &targets {
        let Some(v) = connected.volumes.get(vol_name) else {
            continue;
        };
        if v.used == 0 {
            manifest_vols.push(BackupVolumeEntry {
                name: v.name.clone(),
                status: "empty".to_string(),
                size: 0,
                sha256: None,
                filename: None,
            });
            continue;
        }
        if v.updating {
            manifest_vols.push(BackupVolumeEntry {
                name: v.name.clone(),
                status: "skipped".to_string(),
                size: v.used,
                sha256: None,
                filename: None,
            });
            on_log(
                LogLevel::Warn,
                "ubi",
                &format!("Skipped {} (upd_marker=1).", v.name),
            );
            continue;
        }

        let usable_rb = v.name == "uboot_a" && is_usable_uboot_rollback(Some(v));
        let pull_size = if usable_rb { UBOOT_SIZE as u64 } else { v.used };
        let filename = format!("{}.orig.img", v.name);
        let out_path = backup_dir.join(&filename);
        let tmp_path = backup_dir.join(format!("{filename}.tmp"));

        on_log(
            LogLevel::Info,
            "ubi",
            &format!("Backing up {} ({}, {} B)...", v.name, v.dev, pull_size),
        );
        let (pulled_sha, pulled_bytes) = {
            let mut f = File::create(&tmp_path).map_err(|e| format!("create tmp backup: {e}"))?;
            let res = connected
                .session
                .pull_volume(&v.dev, pull_size, &mut f, cancel, on_progress);
            match res {
                Ok(ok) => {
                    f.sync_all().map_err(|e| format!("fsync backup: {e}"))?;
                    ok
                }
                Err(e) => {
                    let _ = fs::remove_file(&tmp_path);
                    return Err(e);
                }
            }
        };
        fs::rename(&tmp_path, &out_path).map_err(|e| format!("rename backup: {e}"))?;

        let stored_bytes = fs::read(&out_path).map_err(|e| format!("readback backup: {e}"))?;
        let stored_sha = sha256_hex(&stored_bytes);
        if stored_sha != pulled_sha {
            let _ = fs::remove_file(&out_path);
            return Err(format!("disk readback mismatch for {}", v.name));
        }
        if usable_rb && stored_bytes.starts_with(&FIT_MAGIC) {
            rollback_path = Some(out_path.clone());
            rollback_sha = Some(stored_sha.clone());
        }

        manifest_vols.push(BackupVolumeEntry {
            name: v.name.clone(),
            status: "backed_up".to_string(),
            size: pulled_bytes,
            sha256: Some(stored_sha.clone()),
            filename: Some(filename),
        });
        on_log(
            LogLevel::Info,
            "ubi",
            &format!("Verified backup {}: sha256={}... OK", v.name, &stored_sha[..16]),
        );
    }

    if workflow == WorkflowMode::Install && rollback_path.is_none() {
        return Err("cannot unlock Install without a verified uboot_a rollback backup".to_string());
    }

    let manifest = BackupManifestV1 {
        schema: 1,
        created_at: utc_now_rfc3339(),
        board,
        serial: connected.serial.clone().or_else(|| Some(proj.serial.clone())),
        pristine: workflow != WorkflowMode::Repair && proj.backups.is_empty(),
        volumes: manifest_vols,
    };
    write_json(&backup_dir.join("backup-manifest.json"), &manifest)?;

    proj.backups.insert(0, stamp);
    proj.updated_at = manifest.created_at.clone();
    ws.save_device(&proj)?;

    Ok(BackupResult {
        backup_dir,
        manifest,
        rollback_uboot_path: rollback_path,
        rollback_uboot_sha256: rollback_sha,
    })
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum WifiSeedPlan<'a> {
    None,
    ConfigureNew(&'a str),
    ReuseExisting { country: Option<&'a str> },
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum SshSeedPlan<'a> {
    None,
    ConfigureNew(&'a str),
    ReuseExisting,
}

pub struct FlashInputs<'a> {
    pub board: BoardName,
    pub device_name: &'a str,
    pub mode: WorkflowMode,
    pub boot_fit: &'a [u8],
    pub boot_label: &'a str,
    pub system_sqfs: &'a [u8],
    pub system_label: &'a str,
    pub nand_uboot: &'a [u8],
    pub uboot_label: &'a str,
    pub tee_img: Option<&'a [u8]>,
    pub allow_old_tee: bool,
    pub wifi: WifiSeedPlan<'a>,
    pub ssh: SshSeedPlan<'a>,
    /// Optional TECHO5 display name to write to `/data/misc/echolocal/name`.
    pub techo5_name: Option<&'a str>,
    /// Optional Linux hostname to write to `/data/techo5-linux/hostname` (auto-derived from `techo5_name` when omitted).
    pub hostname: Option<&'a str>,
    /// Optional 32-byte base64 ESPHome / Home Assistant Noise encryption key (`/data/misc/echolocal/psk`, mode `0600`).
    /// When `None`, any existing key on `/data` is preserved untouched (or `echod` generates one on first boot).
    pub esphome_key: Option<&'a str>,
    pub rollback_uboot_path: Option<&'a Path>,
    pub rollback_uboot_sha256: Option<&'a str>,
}

/// Build a capacity-checked frozen write plan for review before typing `WRITE`.
pub fn build_install_plan(
    connected: &ConnectedDevice,
    inputs: &FlashInputs<'_>,
) -> Result<FrozenWritePlan, String> {
    let spec = inputs.board.spec();
    if connected.ubi_ro_mode != 0 {
        return Err(format!("ubi0 is read-only (ro_mode={})", connected.ubi_ro_mode));
    }
    if inputs.mode == WorkflowMode::Install && inputs.rollback_uboot_path.is_none() {
        return Err("verified uboot_a backup is required before Install".to_string());
    }

    let mismatched_tees: Vec<&str> = connected
        .tee_checks
        .iter()
        .filter(|t| !t.matches_8349 && (t.present || !inputs.allow_old_tee))
        .map(|t| t.volume.as_str())
        .collect();

    let mut tee_targets = Vec::new();
    let tee_sha_owned: String;
    if !mismatched_tees.is_empty() {
        if let Some(tee_bytes) = inputs.tee_img {
            tee_sha_owned = sha256_hex(tee_bytes);
            if tee_bytes.len() != spec.tee_size || tee_sha_owned != spec.tee_sha256 {
                return Err("TEE image digest/size does not match 8349 BL31".to_string());
            }
            for &tname in &mismatched_tees {
                tee_targets.push((
                    tname,
                    PlanArtifact {
                        label: "tee1.img (8349)",
                        size: tee_bytes.len() as u64,
                        sha256: &tee_sha_owned,
                    },
                ));
            }
        } else if !inputs.allow_old_tee {
            return Err(format!(
                "{} do not match 8349 BL31; prepare 8349 firmware first",
                mismatched_tees.join(", ")
            ));
        }
    }

    let boot_sha = sha256_hex(inputs.boot_fit);
    let sys_sha = sha256_hex(inputs.system_sqfs);
    let uboot_sha = sha256_hex(inputs.nand_uboot);
    let mut seed_names = Vec::new();
    match inputs.wifi {
        WifiSeedPlan::None => {}
        WifiSeedPlan::ConfigureNew(_) => {
            seed_names.push("Wi-Fi: write new (/data/techo5-linux/wpa_supplicant.conf)".to_string());
        }
        WifiSeedPlan::ReuseExisting { country } => {
            let detected = connected.existing_creds.wifi.as_ref().ok_or_else(|| {
                "No existing Wi-Fi configuration found on Echo /data — go back to Step 2 and enter Wi-Fi credentials"
                    .to_string()
            })?;
            // Pre-validate country code & source path before unlocking the write gate.
            let _ = build_wifi_import_script(detected.source, &detected.device_path, country)?;
            let verb = if detected.source == WifiSourceKind::Techo5WpaSupplicant {
                "keep existing"
            } else {
                "import"
            };
            seed_names.push(format!("Wi-Fi: {verb} ({})", detected.summary()));
        }
    }
    match inputs.ssh {
        SshSeedPlan::None => {}
        SshSeedPlan::ConfigureNew(_) => {
            seed_names.push("SSH: write new (/data/techo5-linux/authorized_keys)".to_string());
        }
        SshSeedPlan::ReuseExisting => {
            let detected = connected.existing_creds.ssh.as_ref().ok_or_else(|| {
                "No existing SSH authorized_keys found on Echo /data — go back to Step 2 and generate or import an SSH key"
                    .to_string()
            })?;
            let _ = build_ssh_reuse_script(&detected.device_path)?;
            seed_names.push(format!("SSH: reuse ({})", detected.summary()));
        }
    }
    let identity = resolve_identity(inputs)?;
    if let Some(nm) = &identity.name {
        seed_names.push(format!("TECHO5 name: \"{nm}\" (/data/misc/echolocal/name)"));
    }
    if let Some(hn) = &identity.hostname {
        seed_names.push(format!("Hostname: {hn} (/data/techo5-linux/hostname)"));
    }
    if identity.esphome_key.is_some() {
        seed_names.push("ESPHome key: write new (/data/misc/echolocal/psk)".to_string());
    } else if connected.existing_creds.has_esphome_key {
        seed_names.push("ESPHome key: keep existing (/data/misc/echolocal/psk)".to_string());
    }

    build_frozen_write_plan(
        spec,
        inputs.mode.as_str(),
        &connected.volumes,
        PlanArtifact {
            label: inputs.boot_label,
            size: inputs.boot_fit.len() as u64,
            sha256: &boot_sha,
        },
        PlanArtifact {
            label: inputs.system_label,
            size: inputs.system_sqfs.len() as u64,
            sha256: &sys_sha,
        },
        PlanArtifact {
            label: inputs.uboot_label,
            size: inputs.nand_uboot.len() as u64,
            sha256: &uboot_sha,
        },
        &tee_targets,
        seed_names,
    )
}

fn new_cp(
    prefix: &str,
    device_name: &str,
    board: BoardName,
    rb_path: Option<&Path>,
    rb_sha: Option<&str>,
) -> FlashCheckpoint {
    FlashCheckpoint {
        run_id: format!("{prefix}-{}", utc_now_compact()),
        device_name: device_name.to_string(),
        board,
        status: CheckpointStatus::Staging,
        current_volume: None,
        done_path: None,
        log_path: None,
        rollback_uboot_path: rb_path.map(|p| p.display().to_string()),
        rollback_uboot_sha256: rb_sha.map(str::to_string),
        updated_at: utc_now_rfc3339(),
        error: None,
    }
}

fn finish_cp(ws: &Workspace, cp: &mut FlashCheckpoint, device_name: &str) -> Result<(), String> {
    cp.current_volume = None;
    cp.done_path = None;
    cp.log_path = None;
    save_cp(ws, cp, CheckpointStatus::Completed, None)?;
    ws.clear_checkpoint(device_name);
    Ok(())
}

/// Validated optional device identity from [`FlashInputs`] (blank fields mean "keep existing").
struct ResolvedIdentity {
    name: Option<String>,
    /// Explicit hostname, or one derived from `name`.
    hostname: Option<String>,
    esphome_key: Option<String>,
}

impl ResolvedIdentity {
    fn is_empty(&self) -> bool {
        self.name.is_none() && self.hostname.is_none() && self.esphome_key.is_none()
    }
}

fn resolve_identity(inputs: &FlashInputs<'_>) -> Result<ResolvedIdentity, String> {
    fn given(v: Option<&str>) -> Option<&str> {
        v.map(str::trim).filter(|s| !s.is_empty())
    }
    let name = given(inputs.techo5_name).map(validate_techo5_name).transpose()?;
    let hostname = match given(inputs.hostname) {
        Some(h) => Some(validate_hostname(h)?),
        None => name.as_deref().map(sanitize_hostname).filter(|h| !h.is_empty()),
    };
    let esphome_key = given(inputs.esphome_key).map(validate_esphome_key).transpose()?;
    Ok(ResolvedIdentity { name, hostname, esphome_key })
}

/// Push `content` to `path` on the device and set its octal `mode` (e.g. `"600"`).
fn seed_file(
    session: &mut dyn GadgetSession,
    path: &str,
    content: &str,
    mode: &str,
    cancel: &AtomicBool,
    on_progress: ProgressFn<'_>,
) -> Result<(), String> {
    let b = content.as_bytes();
    let sha = sha256_hex(b);
    session.push_bytes(path, b, &sha, cancel, on_progress)?;
    session.checked(
        &format!("chmod {mode} {}", sh_quote(path)),
        &format!("chmod {path}"),
        Duration::from_secs(10),
    )?;
    Ok(())
}

fn save_cp(
    ws: &Workspace,
    cp: &mut FlashCheckpoint,
    status: CheckpointStatus,
    err: Option<String>,
) -> Result<(), String> {
    cp.status = status;
    if err.is_some() {
        cp.error = err;
    }
    cp.updated_at = utc_now_rfc3339();
    ws.save_checkpoint(cp)
}

enum VolumeWriteOutcome {
    Verified,
    TimedOut { done_path: String },
    Failed(String),
}

/// Shared stage -> detached `ubiupdatevol` -> SHA-256 readback -> cleanup path used by both
/// Install and Restore so checkpointing and verification stay identical.
#[allow(clippy::too_many_arguments)]
fn stage_write_verify_volume(
    ws: &Workspace,
    cp: &mut FlashCheckpoint,
    connected: &mut ConnectedDevice,
    vol_name: &str,
    dev: &str,
    stage_path: &str,
    bytes: &[u8],
    expected_sha: &str,
    write_timeout: Duration,
    cancel: &AtomicBool,
    on_progress: ProgressFn<'_>,
) -> Result<VolumeWriteOutcome, String> {
    cp.current_volume = Some(vol_name.to_string());
    save_cp(ws, cp, CheckpointStatus::Staging, None)?;
    connected
        .session
        .push_bytes(stage_path, bytes, expected_sha, cancel, on_progress)?;

    cp.done_path = Some(format!("{stage_path}.rc"));
    cp.log_path = Some(format!("{stage_path}.log"));
    save_cp(ws, cp, CheckpointStatus::Writing, None)?;

    let res = connected
        .session
        .update_volume_detached(dev, stage_path, write_timeout, cancel)?;
    if res.timed_out {
        save_cp(
            ws,
            cp,
            CheckpointStatus::Degraded,
            Some(format!("write timeout on {vol_name}")),
        )?;
        return Ok(VolumeWriteOutcome::TimedOut {
            done_path: res.done_path,
        });
    }
    if res.rc != Some(0) {
        return Ok(VolumeWriteOutcome::Failed(format!(
            "ubiupdatevol {vol_name} exited {:?}",
            res.rc
        )));
    }
    if volume_sha256(connected.session.as_mut(), dev, bytes.len(), vol_name)? != expected_sha {
        return Ok(VolumeWriteOutcome::Failed(format!(
            "SHA-256 readback mismatch after writing {vol_name}"
        )));
    }
    let _ = connected
        .session
        .cleanup_detached_write(&res.done_path, &res.log_path);
    let _ = connected
        .session
        .exec(&format!("rm -f {}", sh_quote(stage_path)), Duration::from_secs(10));
    Ok(VolumeWriteOutcome::Verified)
}

/// Execute the frozen write plan with atomic checkpoints, detached `setsid ubiupdatevol`,
/// SHA-256 readback, automatic `uboot_a` rollback on failure, and `/data` Wi-Fi + SSH seeding.
#[allow(clippy::too_many_arguments)]
pub fn execute_install_plan(
    ws: &Workspace,
    connected: &mut ConnectedDevice,
    plan: &FrozenWritePlan,
    inputs: &FlashInputs<'_>,
    write_timeout: Duration,
    cancel: &AtomicBool,
    on_log: LogFn<'_>,
    on_progress: ProgressFn<'_>,
) -> Result<(), String> {
    // Validate identity inputs before touching NAND so a bad value cannot fail mid-run.
    let identity = resolve_identity(inputs)?;
    let mut cp = new_cp(
        "run",
        inputs.device_name,
        inputs.board,
        inputs.rollback_uboot_path,
        inputs.rollback_uboot_sha256,
    );
    ws.save_checkpoint(&cp)?;

    for item in &plan.items {
        let bytes: &[u8] = match item.volume.as_str() {
            "boot_a" => inputs.boot_fit,
            "system_a" => inputs.system_sqfs,
            "uboot_a" => inputs.nand_uboot,
            "tee1" | "tee2" => inputs
                .tee_img
                .ok_or_else(|| "missing TEE bytes for plan item".to_string())?,
            other => return Err(format!("unexpected plan volume '{other}'")),
        };

        on_log(
            LogLevel::Info,
            "flash",
            &format!("Writing {} -> {} ({} B)...", item.volume, item.dev, bytes.len()),
        );
        match stage_write_verify_volume(
            ws,
            &mut cp,
            connected,
            &item.volume,
            &item.dev,
            &item.stage_path,
            bytes,
            &item.sha256,
            write_timeout,
            cancel,
            on_progress,
        )? {
            VolumeWriteOutcome::Verified => {
                on_log(
                    LogLevel::Info,
                    "flash",
                    &format!(
                        "Verified {} ({} B, sha256={}... OK).",
                        item.volume,
                        item.size,
                        &item.sha256[..12]
                    ),
                );
            }
            VolumeWriteOutcome::TimedOut { done_path } => {
                return Err(format!(
                    "DEGRADED: detached write to {} timed out — do NOT power off! Use Repair mode to poll {done_path}",
                    item.volume
                ));
            }
            VolumeWriteOutcome::Failed(reason) if item.is_uboot_a => {
                on_log(
                    LogLevel::Error,
                    "flash",
                    &format!("{reason} — initiating automatic uboot_a rollback!"),
                );
                save_cp(ws, &mut cp, CheckpointStatus::RollingBack, Some(reason.clone()))?;

                if let (Some(rb_path), Some(rb_sha)) =
                    (inputs.rollback_uboot_path, inputs.rollback_uboot_sha256)
                {
                    let rb_bytes =
                        fs::read(rb_path).map_err(|e| format!("cannot read rollback uboot_a: {e}"))?;
                    let rb_stage = "/tmp/e64/uboot_a.rollback.img";
                    connected
                        .session
                        .push_bytes(rb_stage, &rb_bytes, rb_sha, cancel, on_progress)?;
                    let rb_res = connected.session.update_volume_detached(
                        &item.dev,
                        rb_stage,
                        write_timeout,
                        cancel,
                    )?;
                    if rb_res.rc == Some(0)
                        && volume_sha256(connected.session.as_mut(), &item.dev, rb_bytes.len(), "rollback uboot_a")? == rb_sha
                    {
                        save_cp(ws, &mut cp, CheckpointStatus::RolledBack, None)?;
                        let _ = connected
                            .session
                            .cleanup_detached_write(&rb_res.done_path, &rb_res.log_path);
                        return Err(format!(
                            "{reason}. Automatic rollback restored original uboot_a (verified OK)."
                        ));
                    }
                }
                save_cp(ws, &mut cp, CheckpointStatus::Degraded, None)?;
                return Err(format!(
                    "CRITICAL: {reason}, and automatic uboot_a rollback did not verify! Do NOT reboot — use Repair mode."
                ));
            }
            VolumeWriteOutcome::Failed(reason) => {
                save_cp(ws, &mut cp, CheckpointStatus::Failed, Some(reason.clone()))?;
                return Err(reason);
            }
        }
    }

    // Seed or import Wi-Fi, SSH, and optional device name/hostname onto /data (never baked into SquashFS!)
    let need_seed =
        inputs.wifi != WifiSeedPlan::None || inputs.ssh != SshSeedPlan::None || !identity.is_empty();
    if need_seed {
        on_log(LogLevel::Info, "flash", "Mounting /data and configuring credentials & device identity...");
        connected.session.checked(
            "mkdir -p /mnt/data && (grep -q ' /mnt/data ' /proc/mounts 2>/dev/null || mount -t ubifs -o rw,noatime ubi0:userdata /mnt/data)",
            "mount userdata",
            Duration::from_secs(20),
        )?;

        let seed_res: Result<(), String> = (|| {
            connected.session.checked(
                "mkdir -p -m 0700 /mnt/data/techo5-linux",
                "mkdir /mnt/data/techo5-linux",
                Duration::from_secs(10),
            )?;

            match inputs.wifi {
                WifiSeedPlan::None => {}
                WifiSeedPlan::ConfigureNew(wpa) => {
                    seed_file(
                        connected.session.as_mut(),
                        "/mnt/data/techo5-linux/wpa_supplicant.conf",
                        wpa,
                        "600",
                        cancel,
                        on_progress,
                    )?;
                }
                WifiSeedPlan::ReuseExisting { country } => {
                    let detected = connected.existing_creds.wifi.as_ref().ok_or_else(|| {
                        "No existing Wi-Fi configuration detected on /data to reuse".to_string()
                    })?;
                    let script = build_wifi_import_script(detected.source, &detected.device_path, country)?;
                    connected.session.checked(
                        &script,
                        &format!("import Wi-Fi ({})", detected.source.label()),
                        Duration::from_secs(20),
                    )?;
                    on_log(
                        LogLevel::Info,
                        "flash",
                        &format!("Configured Wi-Fi from {} ({}).", detected.source.label(), detected.summary()),
                    );
                }
            }

            match inputs.ssh {
                SshSeedPlan::None => {}
                SshSeedPlan::ConfigureNew(keys) => {
                    seed_file(
                        connected.session.as_mut(),
                        "/mnt/data/techo5-linux/authorized_keys",
                        keys,
                        "600",
                        cancel,
                        on_progress,
                    )?;
                    // Prevent stale legacy cannoli64 keys from shadowing /data/techo5-linux/authorized_keys
                    let _ = connected.session.exec(
                        "rm -f /mnt/data/cannoli64/authorized_keys",
                        Duration::from_secs(10),
                    );
                }
                SshSeedPlan::ReuseExisting => {
                    let detected = connected.existing_creds.ssh.as_ref().ok_or_else(|| {
                        "No existing SSH authorized_keys detected on /data to reuse".to_string()
                    })?;
                    let script = build_ssh_reuse_script(&detected.device_path)?;
                    connected.session.checked(
                        &script,
                        &format!("reuse SSH keys ({})", detected.source.label()),
                        Duration::from_secs(15),
                    )?;
                    on_log(
                        LogLevel::Info,
                        "flash",
                        &format!("Configured SSH from {} ({}).", detected.source.label(), detected.summary()),
                    );
                }
            }

            if identity.name.is_some() || identity.esphome_key.is_some() {
                connected.session.checked(
                    "mkdir -p /mnt/data/misc/echolocal && chmod 700 /mnt/data/misc/echolocal",
                    "mkdir /mnt/data/misc/echolocal",
                    Duration::from_secs(10),
                )?;
            }

            if let Some(nm) = &identity.name {
                seed_file(
                    connected.session.as_mut(),
                    "/mnt/data/misc/echolocal/name",
                    &format!("{nm}\n"),
                    "644",
                    cancel,
                    on_progress,
                )?;
                on_log(LogLevel::Info, "flash", &format!("Set TECHO5 device name: \"{nm}\"."));
            }

            if let Some(hn) = &identity.hostname {
                seed_file(
                    connected.session.as_mut(),
                    "/mnt/data/techo5-linux/hostname",
                    &format!("{hn}\n"),
                    "644",
                    cancel,
                    on_progress,
                )?;
                on_log(LogLevel::Info, "flash", &format!("Set Linux hostname: {hn}."));
            }

            if let Some(psk) = &identity.esphome_key {
                seed_file(
                    connected.session.as_mut(),
                    "/mnt/data/misc/echolocal/psk",
                    &format!("{psk}\n"),
                    "600",
                    cancel,
                    on_progress,
                )?;
                on_log(
                    LogLevel::Info,
                    "flash",
                    "Configured ESPHome encryption key (/data/misc/echolocal/psk, mode 0600).",
                );
            }
            Ok(())
        })();

        let umount_res = connected.session.checked(
            "sync && umount /mnt/data",
            "sync and unmount userdata",
            Duration::from_secs(20),
        );
        seed_res?;
        umount_res?;
        on_log(LogLevel::Info, "flash", "Wi-Fi, SSH, and device identity configured cleanly.");
    }

    finish_cp(ws, &mut cp, inputs.device_name)?;
    on_log(LogLevel::Info, "flash", "Installation complete and verified!");
    Ok(())
}

/// Restore selected backed-up volumes from a saved backup directory with atomic checkpoints.
/// Rejects `tee1`/`tee2`/`mcupm_a`/`scp_a` unless `allow_firmware_restore == true`.
#[allow(clippy::too_many_arguments)]
pub fn execute_restore(
    ws: &Workspace,
    device_name: &str,
    connected: &mut ConnectedDevice,
    backup_dir: &Path,
    manifest: &BackupManifestV1,
    selected_volumes: &[String],
    allow_firmware_restore: bool,
    write_timeout: Duration,
    cancel: &AtomicBool,
    on_log: LogFn<'_>,
    on_progress: ProgressFn<'_>,
) -> Result<(), String> {
    if connected.ubi_ro_mode != 0 {
        return Err(format!("ubi0 is read-only (ro_mode={})", connected.ubi_ro_mode));
    }
    if let (Some(ref actual_ser), Some(ref backup_ser)) = (&connected.serial, &manifest.serial) {
        if actual_ser != backup_ser {
            return Err(format!(
                "refusing to restore backup from serial '{backup_ser}' onto connected Echo '{actual_ser}'"
            ));
        }
    }
    for name in selected_volumes {
        if FIRMWARE_OPT_IN_VOLUMES.contains(&name.as_str()) && !allow_firmware_restore {
            return Err(format!(
                "refusing to restore firmware partition '{name}' without explicit opt-in (default restore set: {:?})",
                DEFAULT_RESTORE_VOLUMES
            ));
        }
    }

    let mut cp = new_cp("restore", device_name, manifest.board, None, None);
    ws.save_checkpoint(&cp)?;

    // Write uboot_a LAST during restore too
    let mut ordered: Vec<&String> = selected_volumes.iter().filter(|v| v.as_str() != "uboot_a").collect();
    if let Some(u) = selected_volumes.iter().find(|v| v.as_str() == "uboot_a") {
        ordered.push(u);
    }

    for vol_name in ordered {
        let entry = manifest
            .volumes
            .iter()
            .find(|v| &v.name == vol_name && v.status == "backed_up")
            .ok_or_else(|| format!("backup does not contain '{vol_name}'"))?;
        let fname = entry
            .filename
            .as_ref()
            .ok_or_else(|| format!("missing filename for '{vol_name}'"))?;
        let expected_sha = entry
            .sha256
            .as_ref()
            .ok_or_else(|| format!("missing sha256 for '{vol_name}'"))?;
        let dev = connected
            .volumes
            .get(vol_name)
            .ok_or_else(|| format!("device missing volume '{vol_name}'"))?
            .dev
            .clone();
        assert_ubi_dev_path(&dev)?;

        let bytes = fs::read(backup_dir.join(fname))
            .map_err(|e| format!("failed reading backup file {fname}: {e}"))?;
        if &sha256_hex(&bytes) != expected_sha {
            return Err(format!("backup file {fname} failed SHA-256 integrity check"));
        }

        let stage = format!("/tmp/e64/restore-{vol_name}.img");
        match stage_write_verify_volume(
            ws,
            &mut cp,
            connected,
            vol_name,
            &dev,
            &stage,
            &bytes,
            expected_sha,
            write_timeout,
            cancel,
            on_progress,
        )? {
            VolumeWriteOutcome::Verified => {
                on_log(LogLevel::Info, "restore", &format!("Restored & verified {vol_name} OK."));
            }
            VolumeWriteOutcome::TimedOut { .. } => {
                return Err(format!(
                    "DEGRADED: restore of {vol_name} timed out — do NOT power off"
                ));
            }
            VolumeWriteOutcome::Failed(reason) => {
                save_cp(ws, &mut cp, CheckpointStatus::Failed, Some(reason.clone()))?;
                return Err(reason);
            }
        }
    }

    finish_cp(ws, &mut cp, device_name)
}

pub fn reboot_device(connected: &mut ConnectedDevice) {
    let _ = connected
        .session
        .exec("sync && reboot -f", Duration::from_secs(5));
}
