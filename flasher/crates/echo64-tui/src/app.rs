// SPDX-License-Identifier: GPL-2.0-only
//! Interactive TUI application state, background worker dispatch, keyboard (arrows + vim)
//! and mouse navigation controller.

use std::path::PathBuf;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::mpsc::{self, Receiver, Sender};
use std::sync::Arc;
use std::time::Duration;

use crossterm::event::{KeyCode, KeyEvent, KeyModifiers, MouseButton, MouseEvent, MouseEventKind};
use ratatui::layout::Rect;

use echo64_core::apk::{
    build_custom_squashfs, build_world_packages, load_online_apk_catalog,
    preset_optional_packages, OnlineApkCatalog, RootfsProfile, OPTIONAL_PACKAGES,
};
use echo64_core::boards::BoardName;
use echo64_core::fdt::validate_nand_boot_fit;
use echo64_core::release::{
    build_http_client, fetch_verified_boot_fit, fetch_verified_release_file,
    fetch_verified_release_sums, VerifiedReleaseSums,
};
use echo64_core::runner::{
    boot_and_probe, build_install_plan, execute_install_plan, execute_restore,
    prepare_firmware_8349, reboot_device, run_backup, BackupResult, BootEntryMode,
    ConnectedDevice, FlashInputs, SshSeedPlan, WifiSeedPlan, WorkflowMode,
};
use echo64_core::seed::{
    build_wpa_supplicant_conf, generate_ed25519_keypair, generate_esphome_key, sanitize_hostname,
    validate_authorized_keys, validate_esphome_key, validate_hostname, validate_techo5_name,
    SecretRedactor, SshSeedMode, WifiSeedMode,
};
use echo64_core::time::{utc_now_hms, utc_now_rfc3339};
use echo64_core::transport::mock::{MockFault, MockTransport};
use echo64_core::transport::{DeviceTransport, FastbootInfo, LogLevel, NativeTransport};
use echo64_core::ubi::{FrozenWritePlan, DEFAULT_BACKUP_VOLUMES, DEFAULT_RESTORE_VOLUMES};
use echo64_core::workspace::{
    BackupManifestV1, BuiltFirmwareMeta, DeviceConfig, DeviceProject, FlashCheckpoint, Workspace,
    WorkspaceConfig,
};

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Screen {
    InitWorkspace,
    FirstStartPrep,
    Step1Device,
    Step2Software,
    Step3Connect,
    Step4Backup,
    Step5Flash,
    Step6Done,
}

impl Screen {
    pub fn step_index(self) -> Option<usize> {
        match self {
            Screen::Step1Device => Some(0),
            Screen::Step2Software => Some(1),
            Screen::Step3Connect => Some(2),
            Screen::Step4Backup => Some(3),
            Screen::Step5Flash => Some(4),
            Screen::Step6Done => Some(5),
            _ => None,
        }
    }

    pub fn from_step_index(idx: usize) -> Option<Self> {
        match idx {
            0 => Some(Screen::Step1Device),
            1 => Some(Screen::Step2Software),
            2 => Some(Screen::Step3Connect),
            3 => Some(Screen::Step4Backup),
            4 => Some(Screen::Step5Flash),
            5 => Some(Screen::Step6Done),
            _ => None,
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum InputField {
    None,
    DeviceLabel,
    Techo5Name,
    Hostname,
    EsphomeKey,
    WifiSsid,
    WifiPsk,
    WifiCountry,
    SshKeyPath,
    WriteConfirm,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ClickTarget {
    StepTab(usize),
    FocusItem(usize),
    ToggleConsole,
    ToggleMouseCapture,
    CopyConsole,
}

#[derive(Debug, Default)]
pub struct HitMap {
    pub targets: Vec<(Rect, ClickTarget)>,
    pub main_area: Rect,
    pub console_area: Rect,
    pub modal_area: Option<Rect>,
}

impl HitMap {
    pub fn clear(&mut self) {
        self.targets.clear();
        self.modal_area = None;
    }

    pub fn push(&mut self, rect: Rect, target: ClickTarget) {
        self.targets.push((rect, target));
    }

    pub fn hit(&self, col: u16, row: u16) -> Option<ClickTarget> {
        self.targets
            .iter()
            .rev()
            .find(|(rect, _)| rect_contains(*rect, col, row))
            .map(|&(_, target)| target)
    }
}

pub fn rect_contains(r: Rect, col: u16, row: u16) -> bool {
    col >= r.x && col < r.x.saturating_add(r.width) && row >= r.y && row < r.y.saturating_add(r.height)
}

fn cycle_slice<T: Copy + PartialEq>(items: &[T], cur: T, forward: bool) -> T {
    let pos = items.iter().position(|&x| x == cur).unwrap_or(0);
    let next = if forward { (pos + 1) % items.len() } else { (pos + items.len() - 1) % items.len() };
    items[next]
}

fn non_empty(s: &str) -> Option<String> {
    let t = s.trim();
    (!t.is_empty()).then(|| t.to_string())
}

/// Validation error for an optional text field (blank is always valid).
fn optional_field_error(value: &str, validate: fn(&str) -> Result<String, String>) -> Option<String> {
    if value.trim().is_empty() {
        None
    } else {
        validate(value).err()
    }
}

fn send_log(tx: &Sender<WorkerEvent>, lvl: LogLevel, src: &str, msg: impl Into<String>) {
    let _ = tx.send(WorkerEvent::Log(lvl, src.to_string(), msg.into()));
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum RowAction {
    InitWsHere,
    InitWsSubdir,
    PrepBoard(BoardName),
    PrepBoth,
    SkipToMain,
    CycleUnit,
    CycleModel,
    CycleWorkflow,
    Edit(InputField),
    PrepSelectedBoard,
    FetchCatalog,
    CyclePreset,
    TogglePkg(usize),
    FetchPrebuilt,
    BuildSqfs,
    CycleWifiMode,
    CycleSshMode,
    GenSshKey,
    GenEsphomeKey,
    CopyEsphomeKey,
    CycleEntryMode,
    StartConnect,
    StartBackup,
    ToggleFwRestore,
    SelectBackup(usize),
    OpenWriteGate,
    OpenRescueShell,
    RebootEcho,
    NewSession,
    Quit,
    GotoStep(usize),
}

#[derive(Debug, Clone)]
pub struct LogLine {
    pub ts: String,
    pub level: LogLevel,
    pub source: String,
    pub message: String,
}

pub enum WorkerEvent {
    Log(LogLevel, String, String),
    Progress(u64, u64, String),
    FirmwarePrepared(BoardName, BuiltFirmwareMeta),
    FirmwarePrepDone,
    CatalogLoaded {
        sums: VerifiedReleaseSums,
        catalog: OnlineApkCatalog,
        boot_fit: Vec<u8>,
        boot_label: String,
    },
    SystemImageReady {
        bytes: Vec<u8>,
        label: String,
        source: String,
    },
    Connected {
        fastboot: Option<FastbootInfo>,
        device: Option<ConnectedDevice>,
    },
    ReturnDevice(ConnectedDevice),
    BackupDone(BackupResult),
    OperationDone,
    Error(String),
}

struct PreparedInstallAssets {
    nand: Vec<u8>,
    tee: Vec<u8>,
    boot_lbl: String,
    boot_bytes: Vec<u8>,
    sys_lbl: String,
    sys_bytes: Vec<u8>,
    wifi_mode: WifiSeedMode,
    wpa: Option<String>,
    wifi_country: Option<String>,
    ssh_mode: SshSeedMode,
    auth_keys: Option<String>,
    techo5_name: Option<String>,
    hostname: Option<String>,
    esphome_key: Option<String>,
    rb_path: Option<PathBuf>,
    rb_sha: Option<String>,
}

impl PreparedInstallAssets {
    fn as_inputs<'a>(
        &'a self,
        board: BoardName,
        device_name: &'a str,
        mode: WorkflowMode,
    ) -> FlashInputs<'a> {
        let wifi = match self.wifi_mode {
            WifiSeedMode::ReuseExisting => WifiSeedPlan::ReuseExisting {
                country: self.wifi_country.as_deref(),
            },
            WifiSeedMode::ConfigureNew => match self.wpa.as_deref() {
                Some(w) => WifiSeedPlan::ConfigureNew(w),
                None => WifiSeedPlan::None,
            },
        };
        let ssh = match self.ssh_mode {
            SshSeedMode::ReuseExisting => SshSeedPlan::ReuseExisting,
            SshSeedMode::ConfigureNew => match self.auth_keys.as_deref() {
                Some(k) => SshSeedPlan::ConfigureNew(k),
                None => SshSeedPlan::None,
            },
        };
        FlashInputs {
            board,
            device_name,
            mode,
            boot_fit: &self.boot_bytes,
            boot_label: &self.boot_lbl,
            system_sqfs: &self.sys_bytes,
            system_label: &self.sys_lbl,
            nand_uboot: &self.nand,
            uboot_label: "uboot_a.img (8349 built)",
            tee_img: Some(&self.tee),
            allow_old_tee: false,
            wifi,
            ssh,
            techo5_name: self.techo5_name.as_deref(),
            hostname: self.hostname.as_deref(),
            esphome_key: self.esphome_key.as_deref(),
            rollback_uboot_path: self.rb_path.as_deref(),
            rollback_uboot_sha256: self.rb_sha.as_deref(),
        }
    }
}

pub struct App {
    pub screen: Screen,
    pub focus_idx: usize,
    pub main_scroll: u16,
    pub console_scroll_from_bottom: usize,
    pub hit_map: HitMap,

    pub should_quit: bool,
    pub cwd: PathBuf,
    pub cwd_is_empty: bool,
    pub ws: Option<Workspace>,

    pub use_mock: bool,
    pub entry_mode: BootEntryMode,
    pub attach_port: Option<PathBuf>,

    pub known_devices: Vec<DeviceProject>,
    pub selected_device_idx: Option<usize>,
    pub active_serial: Option<String>,
    pub device_label: String,
    pub board: BoardName,
    pub workflow: WorkflowMode,
    pub interrupted_checkpoints: Vec<FlashCheckpoint>,

    pub cannoli_fw: Option<BuiltFirmwareMeta>,
    pub churro_fw: Option<BuiltFirmwareMeta>,
    pub release_sums: Option<VerifiedReleaseSums>,
    pub apk_catalog: Option<OnlineApkCatalog>,
    pub boot_fit: Option<(String, Vec<u8>)>,
    pub system_image: Option<(String, String, Vec<u8>)>,
    pub profile: RootfsProfile,
    pub selected_optional: Vec<String>,

    pub wifi_mode: WifiSeedMode,
    pub ssh_mode: SshSeedMode,
    pub wifi_ssid: String,
    pub wifi_psk: String,
    pub wifi_country: String,
    pub techo5_name: String,
    pub hostname: String,
    pub esphome_key: String,
    pub ssh_pubkey_text: String,
    pub ssh_pubkey_label: String,
    pub generated_privkey_path: Option<PathBuf>,
    pub active_input: InputField,
    pub write_confirm_text: String,

    pub fastboot_info: Option<FastbootInfo>,
    pub connected: Option<ConnectedDevice>,
    pub latest_backup: Option<BackupResult>,
    pub available_backups: Vec<(String, PathBuf, BackupManifestV1)>,
    pub selected_restore_idx: usize,
    pub allow_firmware_restore: bool,
    pub frozen_plan: Option<FrozenWritePlan>,
    pub flash_locked: bool,

    pub busy_label: Option<String>,
    pub progress: Option<(u64, u64, String)>,
    pub last_error: Option<String>,
    pub logs: Vec<LogLine>,
    pub console_expanded: bool,
    pub mouse_capture_enabled: bool,
    pub pending_interactive_shell: bool,
    pub redactor: SecretRedactor,
    pub cancel: Arc<AtomicBool>,
    worker_handle: Option<std::thread::JoinHandle<()>>,
    tx: Sender<WorkerEvent>,
    rx: Receiver<WorkerEvent>,
}

impl App {
    pub fn new(
        explicit_dir: Option<PathBuf>,
        use_mock: bool,
        skip_bl2: bool,
        attach_port: Option<PathBuf>,
    ) -> Result<Self, String> {
        let cwd = std::env::current_dir().map_err(|e| format!("cannot read cwd: {e}"))?;
        let cwd_is_empty = std::fs::read_dir(&cwd).map(|mut rd| rd.next().is_none()).unwrap_or(false);
        let (tx, rx) = mpsc::channel();
        let entry_mode = if attach_port.is_some() {
            BootEntryMode::AttachConsole
        } else if skip_bl2 {
            BootEntryMode::SkipBl2
        } else {
            BootEntryMode::Full
        };

        let mut app = Self {
            screen: Screen::InitWorkspace,
            focus_idx: usize::from(!cwd_is_empty),
            main_scroll: 0,
            console_scroll_from_bottom: 0,
            hit_map: HitMap::default(),
            should_quit: false,
            cwd: cwd.clone(),
            cwd_is_empty,
            ws: None,
            use_mock,
            entry_mode,
            attach_port,
            known_devices: Vec::new(),
            selected_device_idx: None,
            active_serial: None,
            device_label: String::new(),
            board: BoardName::Cannoli,
            workflow: WorkflowMode::Install,
            interrupted_checkpoints: Vec::new(),
            cannoli_fw: None,
            churro_fw: None,
            release_sums: None,
            apk_catalog: None,
            boot_fit: None,
            system_image: None,
            profile: RootfsProfile::Techo5,
            selected_optional: preset_optional_packages(RootfsProfile::Techo5),
            wifi_mode: WifiSeedMode::ReuseExisting,
            ssh_mode: SshSeedMode::ConfigureNew,
            wifi_ssid: String::new(),
            wifi_psk: String::new(),
            wifi_country: "US".to_string(),
            techo5_name: String::new(),
            hostname: String::new(),
            esphome_key: String::new(),
            ssh_pubkey_text: String::new(),
            ssh_pubkey_label: String::new(),
            generated_privkey_path: None,
            active_input: InputField::None,
            write_confirm_text: String::new(),
            fastboot_info: None,
            connected: None,
            latest_backup: None,
            available_backups: Vec::new(),
            selected_restore_idx: 0,
            allow_firmware_restore: false,
            frozen_plan: None,
            flash_locked: false,
            busy_label: None,
            progress: None,
            last_error: None,
            logs: Vec::new(),
            console_expanded: false,
            mouse_capture_enabled: true,
            pending_interactive_shell: false,
            redactor: SecretRedactor::default(),
            cancel: Arc::new(AtomicBool::new(false)),
            worker_handle: None,
            tx,
            rx,
        };

        if let Some(dir) = explicit_dir {
            app.attach_workspace(Workspace::open_or_init(dir)?);
        } else if Workspace::is_initialized(&cwd) {
            app.attach_workspace(Workspace::open(cwd)?);
        } else {
            app.push_log(
                LogLevel::Info,
                "app",
                "No workspace marker found in current directory. Choose where to initialize.",
            );
        }
        Ok(app)
    }

    pub fn shutdown(&mut self) {
        self.cancel.store(true, Ordering::Relaxed);
        if let Some(handle) = self.worker_handle.take() {
            let _ = handle.join();
        }
    }

    pub fn set_screen(&mut self, next: Screen) {
        if self.screen != next {
            self.screen = next;
            self.focus_idx = 0;
            self.main_scroll = 0;
            self.last_error = None;
        }
    }

    fn screen_actions(&self) -> Vec<RowAction> {
        match self.screen {
            Screen::InitWorkspace => vec![RowAction::InitWsHere, RowAction::InitWsSubdir],
            Screen::FirstStartPrep => vec![
                RowAction::PrepBoard(BoardName::Cannoli),
                RowAction::PrepBoard(BoardName::Churro),
                RowAction::PrepBoth,
                RowAction::SkipToMain,
            ],
            Screen::Step1Device => vec![
                RowAction::CycleUnit,
                RowAction::CycleModel,
                RowAction::CycleWorkflow,
                RowAction::Edit(InputField::DeviceLabel),
                RowAction::PrepSelectedBoard,
                RowAction::GotoStep(1),
            ],
            Screen::Step2Software => {
                let mut v = vec![RowAction::FetchCatalog, RowAction::CyclePreset];
                v.extend((0..OPTIONAL_PACKAGES.len()).map(RowAction::TogglePkg));
                v.extend([RowAction::FetchPrebuilt, RowAction::BuildSqfs, RowAction::CycleWifiMode]);
                if self.wifi_mode == WifiSeedMode::ConfigureNew {
                    v.extend([RowAction::Edit(InputField::WifiSsid), RowAction::Edit(InputField::WifiPsk)]);
                }
                v.extend([RowAction::Edit(InputField::WifiCountry), RowAction::CycleSshMode]);
                if self.ssh_mode == SshSeedMode::ConfigureNew {
                    v.extend([RowAction::GenSshKey, RowAction::Edit(InputField::SshKeyPath)]);
                }
                v.extend([
                    RowAction::Edit(InputField::Techo5Name),
                    RowAction::Edit(InputField::Hostname),
                    RowAction::GenEsphomeKey,
                    RowAction::Edit(InputField::EsphomeKey),
                    RowAction::GotoStep(2),
                    RowAction::GotoStep(0),
                ]);
                v
            }
            Screen::Step3Connect => {
                vec![RowAction::CycleEntryMode, RowAction::StartConnect, RowAction::GotoStep(1)]
            }
            Screen::Step4Backup => vec![RowAction::StartBackup, RowAction::GotoStep(2)],
            Screen::Step5Flash if self.workflow == WorkflowMode::Restore => {
                let mut v = vec![RowAction::ToggleFwRestore];
                v.extend((0..self.available_backups.len()).map(RowAction::SelectBackup));
                v.extend([RowAction::OpenWriteGate, RowAction::GotoStep(2)]);
                v
            }
            Screen::Step5Flash => vec![RowAction::OpenWriteGate, RowAction::GotoStep(3)],
            Screen::Step6Done => {
                let mut v = Vec::new();
                if self.shows_esphome_key() {
                    v.push(RowAction::CopyEsphomeKey);
                }
                if self.connected.is_some() {
                    v.push(RowAction::OpenRescueShell);
                }
                v.extend([RowAction::RebootEcho, RowAction::NewSession, RowAction::Quit]);
                v
            }
        }
    }

    pub fn focus_item_count(&self) -> usize {
        self.screen_actions().len()
    }

    pub fn can_enter_step(&self, idx: usize) -> Result<(), String> {
        if self.flash_locked {
            return Err("Navigation locked while NAND flash write is active.".to_string());
        }
        if self.ws.is_none() {
            return Err("Initialize a workspace first.".to_string());
        }
        match idx {
            0 | 1 => Ok(()),
            2 => {
                let missing = self.software_ready_missing();
                if missing.is_empty() { Ok(()) } else { Err(format!("Still needed: {}", missing.join(" · "))) }
            }
            3 => self.connected.as_ref().map(|_| ()).ok_or_else(|| "Connect to the USB installer console in Step 3 first.".to_string()),
            4 => {
                if self.connected.is_none() {
                    return Err("Connect to the USB installer console in Step 3 first.".to_string());
                }
                if self.workflow == WorkflowMode::Install && self.latest_backup.is_none() {
                    return Err("Complete verified pre-flash backup in Step 4 first.".to_string());
                }
                Ok(())
            }
            5 => {
                if self.fastboot_info.is_some() || self.latest_backup.is_some() || self.connected.is_some() {
                    Ok(())
                } else {
                    Err("Complete the active operation first.".to_string())
                }
            }
            _ => Err("Invalid step.".to_string()),
        }
    }

    pub fn try_goto_step(&mut self, idx: usize) {
        match self.can_enter_step(idx) {
            Ok(()) => {
                if let Some(target) = Screen::from_step_index(idx) {
                    self.set_screen(target);
                    if target == Screen::Step2Software
                        && self.release_sums.is_none()
                        && !self.use_mock
                        && self.busy_label.is_none()
                    {
                        self.spawn_fetch_catalog();
                    } else if target == Screen::Step5Flash && self.workflow != WorkflowMode::Restore {
                        self.refresh_install_plan();
                    }
                }
            }
            Err(reason) => self.last_error = Some(reason),
        }
    }

    pub fn attach_workspace(&mut self, ws: Workspace) {
        let cfg = ws.load_config_checked().unwrap_or_else(|e| {
            self.push_log(LogLevel::Warn, "workspace", &format!("{e} — using defaults"));
            WorkspaceConfig::default()
        });
        self.board = cfg.default_board;
        self.profile = cfg.default_profile;
        self.selected_optional = preset_optional_packages(self.profile);
        self.wifi_mode = cfg.wifi_mode;
        self.ssh_mode = cfg.ssh_mode;
        self.wifi_ssid = cfg.wifi_ssid.unwrap_or_default();
        self.wifi_country = cfg.wifi_country.unwrap_or_else(|| "US".to_string());
        if let Some(ref pub_path) = cfg.ssh_pubkey_path {
            self.load_ssh_pubkey_from_path(pub_path);
        }
        if self.ssh_pubkey_text.is_empty() {
            let candidate = ws.keys_dir().join(format!("echo64-{}-id_ed25519.pub", self.board.as_str()));
            self.load_ssh_pubkey_from_path(&candidate.display().to_string());
        }

        self.cannoli_fw = ws.load_built_firmware(BoardName::Cannoli).ok().flatten().map(|x| x.3);
        self.churro_fw = ws.load_built_firmware(BoardName::Churro).ok().flatten().map(|x| x.3);
        self.interrupted_checkpoints = ws.find_interrupted_checkpoints();
        self.known_devices = ws.list_devices();
        self.detach_device();

        self.push_log(
            LogLevel::Info,
            "workspace",
            &format!("Loaded workspace at {} ({} saved Echo device(s))", ws.root.display(), self.known_devices.len()),
        );
        let has_any_fw = self.cannoli_fw.is_some() || self.churro_fw.is_some();
        self.ws = Some(ws);
        self.set_screen(if has_any_fw { Screen::Step1Device } else { Screen::FirstStartPrep });
    }

    fn detach_device(&mut self) {
        self.selected_device_idx = None;
        self.active_serial = None;
        self.device_label.clear();
        self.techo5_name.clear();
        self.hostname.clear();
        self.esphome_key.clear();
        self.available_backups.clear();
        self.selected_restore_idx = 0;
    }

    /// Hostname the unit will boot with, using the same precedence as the installer and
    /// `echo64-init`: entered hostname, entered name, existing hostname, existing name, board.
    pub fn effective_ssh_host(&self) -> String {
        let derive = |nm: &str| Some(sanitize_hostname(nm)).filter(|h| !h.is_empty());
        let existing = self.connected.as_ref().map(|c| &c.existing_creds);
        validate_hostname(&self.hostname)
            .ok()
            .or_else(|| derive(&self.techo5_name))
            .or_else(|| existing.and_then(|c| c.hostname.clone()))
            .or_else(|| existing.and_then(|c| c.techo5_name.as_deref()).and_then(derive))
            .unwrap_or_else(|| self.board.as_str().to_string())
    }

    /// Whether Step 6 shows (and offers to copy) the ESPHome key entered in this session.
    pub fn shows_esphome_key(&self) -> bool {
        matches!(self.workflow, WorkflowMode::Install | WorkflowMode::Repair)
            && !self.esphome_key.trim().is_empty()
    }

    pub fn effective_serial(&self) -> Option<String> {
        self.connected
            .as_ref()
            .and_then(|c| c.serial.clone())
            .or_else(|| self.active_serial.clone())
            .or_else(|| self.fastboot_info.as_ref().and_then(|f| f.serialno.clone()))
    }

    fn device_id_or_fallback(&self, conn: Option<&ConnectedDevice>) -> String {
        conn.and_then(|c| c.serial.clone())
            .or_else(|| self.effective_serial())
            .unwrap_or_else(|| format!("{}-unknown", self.board.as_str()))
    }

    fn load_ssh_pubkey_from_path(&mut self, pub_path: &str) {
        if let Ok(text) = std::fs::read_to_string(pub_path) {
            if validate_authorized_keys(&text).is_ok() {
                self.ssh_pubkey_text = format!("{}\n", text.trim());
                self.ssh_pubkey_label = pub_path.to_string();
            }
        }
    }

    pub fn persist_active_device_config(&mut self) {
        let (Some(ws), Some(serial)) = (&self.ws, &self.active_serial) else { return };
        let label = non_empty(&self.device_label);
        let dcfg = DeviceConfig {
            board: self.board,
            profile: self.profile,
            optional_packages: self.selected_optional.clone(),
            wifi_mode: self.wifi_mode,
            ssh_mode: self.ssh_mode,
            wifi_ssid: non_empty(&self.wifi_ssid),
            wifi_country: non_empty(&self.wifi_country).map(|c| c.to_ascii_uppercase()),
            ssh_pubkey_path: non_empty(&self.ssh_pubkey_label),
            label: label.clone(),
            techo5_name: non_empty(&self.techo5_name),
            hostname: non_empty(&self.hostname).map(|h| h.to_ascii_lowercase()),
        };
        let _ = ws.save_device_config(serial, &dcfg);
        if let Ok(mut proj) = ws.ensure_device(serial, self.board) {
            proj.label = label;
            proj.updated_at = utc_now_rfc3339();
            let _ = ws.save_device(&proj);
        }
        self.known_devices = ws.list_devices();
        self.selected_device_idx = self.known_devices.iter().position(|d| &d.serial == serial);
    }

    fn persist_workspace_defaults(&self) {
        let Some(ws) = &self.ws else { return };
        let mut cfg = ws.load_config();
        cfg.default_board = self.board;
        cfg.default_profile = self.profile;
        cfg.wifi_mode = self.wifi_mode;
        cfg.ssh_mode = self.ssh_mode;
        if let Some(s) = non_empty(&self.wifi_ssid) {
            cfg.wifi_ssid = Some(s);
        }
        if let Some(c) = non_empty(&self.wifi_country) {
            cfg.wifi_country = Some(c.to_ascii_uppercase());
        }
        if let Some(p) = non_empty(&self.ssh_pubkey_label) {
            cfg.ssh_pubkey_path = Some(p);
        }
        let _ = ws.save_config(&cfg);
    }

    fn apply_selected_device(&mut self) {
        let Some(ws) = self.ws.clone() else { return };
        let ws_cfg = ws.load_config();

        if let Some(proj) = self.selected_device_idx.and_then(|i| self.known_devices.get(i).cloned()) {
            if self.board != proj.board {
                self.board = proj.board;
                self.boot_fit = None;
                self.system_image = None;
            }
            self.active_serial = Some(proj.serial.clone());
            self.device_label = proj.label.unwrap_or_default();
            self.techo5_name.clear();
            self.hostname.clear();
            self.esphome_key.clear();
            self.available_backups = ws.list_backups(&proj.serial);
            self.selected_restore_idx = 0;

            if let Some(dcfg) = ws.load_device_config(&proj.serial) {
                self.profile = dcfg.profile;
                self.selected_optional = if dcfg.optional_packages.is_empty() && dcfg.profile != RootfsProfile::Custom {
                    preset_optional_packages(dcfg.profile)
                } else {
                    dcfg.optional_packages
                };
                self.wifi_mode = dcfg.wifi_mode;
                self.ssh_mode = dcfg.ssh_mode;
                self.wifi_ssid = dcfg.wifi_ssid.or(ws_cfg.wifi_ssid).unwrap_or_default();
                self.wifi_country = dcfg.wifi_country.or(ws_cfg.wifi_country).unwrap_or_else(|| "US".to_string());
                if let Some(ref p) = dcfg.ssh_pubkey_path.or(ws_cfg.ssh_pubkey_path) {
                    self.load_ssh_pubkey_from_path(p);
                }
                if let Some(lbl) = dcfg.label {
                    self.device_label = lbl;
                }
                if let Some(nm) = dcfg.techo5_name {
                    self.techo5_name = nm;
                }
                if let Some(hn) = dcfg.hostname {
                    self.hostname = hn;
                }
            }
            self.push_log(
                LogLevel::Info,
                "device",
                &format!(
                    "Selected saved Echo {} ({}, {} backup(s)) — loaded devices/{}/config.json",
                    proj.serial, proj.board.as_str(), self.available_backups.len(), proj.serial
                ),
            );
            return;
        }

        self.detach_device();
        self.profile = ws_cfg.default_profile;
        self.selected_optional = preset_optional_packages(ws_cfg.default_profile);
        self.wifi_mode = ws_cfg.wifi_mode;
        self.ssh_mode = ws_cfg.ssh_mode;
        self.wifi_ssid = ws_cfg.wifi_ssid.unwrap_or_default();
        self.wifi_country = ws_cfg.wifi_country.unwrap_or_else(|| "US".to_string());
        if let Some(ref p) = ws_cfg.ssh_pubkey_path {
            self.load_ssh_pubkey_from_path(p);
        }
    }

    fn cycle_saved_device(&mut self, forward: bool) {
        let total = self.known_devices.len() + 1;
        let cur = self.selected_device_idx.map_or(0, |i| i + 1);
        let next = if forward { (cur + 1) % total } else { (cur + total - 1) % total };
        self.selected_device_idx = next.checked_sub(1);
        self.apply_selected_device();
    }

    fn bind_connected_serial(
        &mut self,
        fastboot: Option<&FastbootInfo>,
        device: Option<&ConnectedDevice>,
    ) -> Result<(), String> {
        let Some(ws) = self.ws.clone() else { return Ok(()) };
        let detected = device
            .and_then(|d| d.serial.clone())
            .or_else(|| fastboot.and_then(|f| f.serialno.clone()));

        let serial = match (self.active_serial.clone(), detected) {
            (Some(expected), Some(actual)) if expected != actual => {
                if matches!(self.workflow, WorkflowMode::Restore | WorkflowMode::Repair) {
                    return Err(format!(
                        "Connected Echo serial '{actual}' does not match selected device '{expected}' — refusing to mix backups/checkpoints across devices."
                    ));
                }
                self.push_log(
                    LogLevel::Warn,
                    "device",
                    &format!("Connected Echo serial '{actual}' differs from selected '{expected}' — switching to devices/{actual}/"),
                );
                actual
            }
            (_, Some(actual)) => actual,
            (Some(existing), None) => existing,
            (None, None) => {
                let fallback = format!("{}-unknown", self.board.as_str());
                self.push_log(LogLevel::Warn, "device", &format!("Echo reported no hardware serial; using devices/{fallback}/"));
                fallback
            }
        };

        let existed = self.known_devices.iter().any(|d| d.serial == serial);
        let proj = ws.ensure_device(&serial, self.board)?;
        self.active_serial = Some(serial.clone());
        if self.device_label.trim().is_empty() {
            if let Some(lbl) = proj.label {
                self.device_label = lbl;
            }
        }
        self.persist_active_device_config();
        self.available_backups = ws.list_backups(&serial);
        self.selected_restore_idx = 0;
        self.interrupted_checkpoints = ws.find_interrupted_checkpoints();

        self.push_log(
            LogLevel::Info,
            "device",
            &format!(
                "{} device folder devices/{}/ ({} backup(s))",
                if existed { "Opened existing" } else { "Created per-serial" },
                serial,
                self.available_backups.len()
            ),
        );
        Ok(())
    }

    pub fn active_fw_ready(&self) -> bool {
        match self.board {
            BoardName::Cannoli => self.cannoli_fw.is_some(),
            BoardName::Churro => self.churro_fw.is_some(),
        }
    }

    pub fn push_log(&mut self, level: LogLevel, source: &str, message: &str) {
        let safe = self.redactor.redact(message);
        self.logs.push(LogLine {
            ts: utc_now_hms(),
            level,
            source: source.to_string(),
            message: safe,
        });
        if self.logs.len() > 500 {
            self.logs.drain(..100);
        }
    }

    fn clear_busy(&mut self) {
        self.busy_label = None;
        self.progress = None;
    }

    pub fn poll_worker(&mut self) {
        while let Ok(ev) = self.rx.try_recv() {
            match ev {
                WorkerEvent::Log(lvl, src, msg) => self.push_log(lvl, &src, &msg),
                WorkerEvent::Progress(d, t, detail) => self.progress = Some((d, t, detail)),
                WorkerEvent::FirmwarePrepared(board, meta) => match board {
                    BoardName::Cannoli => self.cannoli_fw = Some(meta),
                    BoardName::Churro => self.churro_fw = Some(meta),
                },
                WorkerEvent::FirmwarePrepDone => {
                    self.clear_busy();
                    if self.screen == Screen::FirstStartPrep {
                        self.set_screen(Screen::Step1Device);
                    }
                }
                WorkerEvent::CatalogLoaded { sums, catalog, boot_fit, boot_label } => {
                    self.release_sums = Some(sums);
                    self.apk_catalog = Some(catalog);
                    self.boot_fit = Some((boot_label, boot_fit));
                    self.clear_busy();
                }
                WorkerEvent::SystemImageReady { bytes, label, source } => {
                    self.system_image = Some((label, source, bytes));
                    self.clear_busy();
                }
                WorkerEvent::Connected { fastboot, device } => {
                    self.clear_busy();
                    if let Err(err) = self.bind_connected_serial(fastboot.as_ref(), device.as_ref()) {
                        self.last_error = Some(err.clone());
                        self.push_log(LogLevel::Error, "device", &err);
                        continue;
                    }
                    if fastboot.is_some() {
                        self.fastboot_info = fastboot;
                    }
                    self.connected = device;
                    let mut reuse_missing = Vec::new();
                    if matches!(self.workflow, WorkflowMode::Install | WorkflowMode::Repair) {
                        if let Some(ref conn) = self.connected {
                            if self.wifi_mode == WifiSeedMode::ReuseExisting && conn.existing_creds.wifi.is_none() {
                                reuse_missing.push("Wi-Fi");
                            }
                            if self.ssh_mode == SshSeedMode::ReuseExisting && conn.existing_creds.ssh.is_none() {
                                reuse_missing.push("SSH");
                            }
                        }
                    }
                    if self.screen == Screen::Step3Connect {
                        let next = match self.workflow {
                            WorkflowMode::RamBoot | WorkflowMode::RescueShell => Screen::Step6Done,
                            WorkflowMode::Restore => Screen::Step5Flash,
                            _ => Screen::Step4Backup,
                        };
                        self.set_screen(next);
                        if self.workflow == WorkflowMode::RescueShell && self.connected.is_some() {
                            self.pending_interactive_shell = true;
                        }
                    }
                    if !reuse_missing.is_empty() {
                        let msg = format!(
                            "No existing {} found on this Echo's /data — go back to Step 2 to configure new credentials before flashing.",
                            reuse_missing.join(" or ")
                        );
                        self.push_log(LogLevel::Warn, "creds", &msg);
                        self.last_error = Some(msg);
                    }
                }
                WorkerEvent::ReturnDevice(conn) => self.connected = Some(conn),
                WorkerEvent::BackupDone(bkp) => {
                    if let (Some(ws), Some(serial)) = (&self.ws, self.effective_serial()) {
                        self.available_backups = ws.list_backups(&serial);
                        self.known_devices = ws.list_devices();
                        self.selected_device_idx = self.known_devices.iter().position(|d| d.serial == serial);
                    }
                    self.latest_backup = Some(bkp);
                    self.clear_busy();
                    if self.workflow == WorkflowMode::Backup {
                        self.set_screen(Screen::Step6Done);
                    } else {
                        self.refresh_install_plan();
                        self.set_screen(Screen::Step5Flash);
                    }
                }
                WorkerEvent::OperationDone => {
                    self.flash_locked = false;
                    self.clear_busy();
                    self.set_screen(Screen::Step6Done);
                }
                WorkerEvent::Error(msg) => {
                    self.flash_locked = false;
                    self.clear_busy();
                    self.last_error = Some(msg.clone());
                    self.push_log(LogLevel::Error, "app", &msg);
                }
            }
        }
    }

    pub fn software_ready_missing(&self) -> Vec<String> {
        let mut missing = Vec::new();
        if !self.active_fw_ready() {
            missing.push(format!("8349 firmware for {}", self.board));
        }
        if self.entry_mode != BootEntryMode::AttachConsole && self.boot_fit.is_none() {
            missing.push("Linux 6.12 boot image (Fetch releases)".to_string());
        }
        if matches!(self.workflow, WorkflowMode::Install | WorkflowMode::Repair) {
            if self.system_image.is_none() {
                missing.push("system image (Prebuilt or Build custom)".to_string());
            }
            match self.wifi_mode {
                WifiSeedMode::ConfigureNew => {
                    if build_wpa_supplicant_conf(&self.wifi_ssid, &self.wifi_psk, &self.wifi_country).is_err() {
                        missing.push("valid Wi-Fi SSID, password & country".to_string());
                    }
                }
                WifiSeedMode::ReuseExisting => {
                    let cc = self.wifi_country.trim();
                    if !cc.is_empty() && (cc.len() != 2 || !cc.bytes().all(|b| b.is_ascii_alphabetic())) {
                        missing.push("2-letter Wi-Fi country (or leave empty)".to_string());
                    }
                    if let Some(ref conn) = self.connected {
                        if conn.existing_creds.wifi.is_none() {
                            missing.push("no saved Wi-Fi on Echo (switch to Configure new)".to_string());
                        }
                    }
                }
            }
            match self.ssh_mode {
                SshSeedMode::ConfigureNew => {
                    if validate_authorized_keys(&self.ssh_pubkey_text).is_err() {
                        missing.push("SSH public key (Generate or Import)".to_string());
                    }
                }
                SshSeedMode::ReuseExisting => {
                    if let Some(ref conn) = self.connected {
                        if conn.existing_creds.ssh.is_none() {
                            missing.push("no existing SSH keys on Echo (switch to Configure new)".to_string());
                        }
                    }
                }
            }
            if optional_field_error(&self.techo5_name, validate_techo5_name).is_some() {
                missing.push("valid TECHO5 device name (1–64 printable chars)".to_string());
            }
            if optional_field_error(&self.hostname, validate_hostname).is_some() {
                missing.push("valid hostname ([a-z0-9-], max 63 chars)".to_string());
            }
            if optional_field_error(&self.esphome_key, validate_esphome_key).is_some() {
                missing.push("valid ESPHome key (32-byte base64, or leave blank)".to_string());
            }
        }
        missing
    }

    fn prepare_install_assets(&self) -> Result<PreparedInstallAssets, String> {
        let ws = self.ws.as_ref().ok_or("Workspace not initialized.")?;
        let (nand, _, tee, _) = ws
            .load_built_firmware(self.board)
            .ok()
            .flatten()
            .ok_or("Built firmware missing.")?;
        let (Some((boot_lbl, boot_bytes)), Some((sys_lbl, _, sys_bytes))) =
            (self.boot_fit.clone(), self.system_image.clone())
        else {
            return Err("Missing boot or system image.".to_string());
        };
        Ok(PreparedInstallAssets {
            nand,
            tee,
            boot_lbl,
            boot_bytes,
            sys_lbl,
            sys_bytes,
            wifi_mode: self.wifi_mode,
            wpa: build_wpa_supplicant_conf(&self.wifi_ssid, &self.wifi_psk, &self.wifi_country).ok(),
            wifi_country: non_empty(&self.wifi_country).map(|c| c.to_ascii_uppercase()),
            ssh_mode: self.ssh_mode,
            auth_keys: non_empty(&self.ssh_pubkey_text).map(|s| format!("{s}\n")),
            techo5_name: non_empty(&self.techo5_name),
            hostname: non_empty(&self.hostname),
            esphome_key: non_empty(&self.esphome_key),
            rb_path: self.latest_backup.as_ref().and_then(|b| b.rollback_uboot_path.clone()),
            rb_sha: self.latest_backup.as_ref().and_then(|b| b.rollback_uboot_sha256.clone()),
        })
    }

    pub fn refresh_install_plan(&mut self) {
        self.frozen_plan = None;
        let Some(conn) = &self.connected else { return };
        let Ok(assets) = self.prepare_install_assets() else { return };
        let device_id = self.device_id_or_fallback(Some(conn));
        let inputs = assets.as_inputs(self.board, &device_id, self.workflow);
        match build_install_plan(conn, &inputs) {
            Ok(plan) => self.frozen_plan = Some(plan),
            Err(e) => self.last_error = Some(e),
        }
    }

    fn cycle_board(&mut self) {
        self.board = match self.board {
            BoardName::Cannoli => BoardName::Churro,
            BoardName::Churro => BoardName::Cannoli,
        };
        if self.selected_device_idx.is_some() {
            self.detach_device();
        }
        self.boot_fit = None;
        self.system_image = None;
        self.push_log(LogLevel::Info, "app", &format!("Selected model: {}", self.board.spec().model));
    }

    fn cycle_workflow(&mut self, forward: bool) {
        const ORDER: &[WorkflowMode] = &[
            WorkflowMode::Install,
            WorkflowMode::Backup,
            WorkflowMode::Restore,
            WorkflowMode::RescueShell,
            WorkflowMode::RamBoot,
            WorkflowMode::Repair,
        ];
        self.workflow = cycle_slice(ORDER, self.workflow, forward);
    }

    fn cycle_preset(&mut self, forward: bool) {
        const ORDER: &[RootfsProfile] = &[RootfsProfile::Techo5, RootfsProfile::Base, RootfsProfile::Full];
        self.set_preset(cycle_slice(ORDER, self.profile, forward));
    }

    fn set_preset(&mut self, profile: RootfsProfile) {
        self.profile = profile;
        self.selected_optional = preset_optional_packages(profile);
        self.system_image = None;
        self.persist_active_device_config();
    }

    fn toggle_wifi_mode(&mut self) {
        self.wifi_mode = match self.wifi_mode {
            WifiSeedMode::ReuseExisting => WifiSeedMode::ConfigureNew,
            WifiSeedMode::ConfigureNew => WifiSeedMode::ReuseExisting,
        };
        self.focus_idx = self.focus_idx.min(self.focus_item_count().saturating_sub(1));
        self.persist_workspace_defaults();
        self.persist_active_device_config();
    }

    fn toggle_ssh_mode(&mut self) {
        self.ssh_mode = match self.ssh_mode {
            SshSeedMode::ReuseExisting => SshSeedMode::ConfigureNew,
            SshSeedMode::ConfigureNew => SshSeedMode::ReuseExisting,
        };
        self.focus_idx = self.focus_idx.min(self.focus_item_count().saturating_sub(1));
        self.persist_workspace_defaults();
        self.persist_active_device_config();
    }

    fn cycle_entry_mode(&mut self, forward: bool) {
        const ORDER: &[BootEntryMode] = &[
            BootEntryMode::Full,
            BootEntryMode::SkipBl2,
            BootEntryMode::AttachConsole,
        ];
        self.entry_mode = cycle_slice(ORDER, self.entry_mode, forward);
    }

    fn generate_ssh_key(&mut self) {
        let Some(ws) = self.ws.clone() else { return };
        match generate_ed25519_keypair(&ws.keys_dir(), self.board) {
            Ok(kp) => {
                self.ssh_pubkey_text = format!("{}\n", kp.public_key_line);
                self.ssh_pubkey_label = kp.public_key_path.display().to_string();
                self.generated_privkey_path = Some(kp.private_key_path.clone());
                self.last_error = None;
                self.persist_workspace_defaults();
                self.persist_active_device_config();
                self.push_log(
                    LogLevel::Info,
                    "ssh",
                    &format!("Generated Ed25519 key ({}) at {}", kp.fingerprint_sha256, kp.private_key_path.display()),
                );
            }
            Err(e) => self.last_error = Some(e),
        }
    }

    fn generate_esphome_key_action(&mut self) {
        let key = generate_esphome_key();
        self.redactor.register(&key);
        self.esphome_key = key;
        self.last_error = None;
        self.push_log(
            LogLevel::Info,
            "esphome",
            "Generated fresh 32-byte ESPHome encryption key (kept in RAM; full key shown on Step 6 Done).",
        );
    }

    fn copy_esphome_key(&mut self) {
        let key = self.esphome_key.trim().to_string();
        if key.is_empty() {
            self.push_log(LogLevel::Warn, "esphome", "No ESPHome encryption key set in this session.");
            return;
        }
        match crate::shell::copy_to_clipboard(&key) {
            Ok(method) => self.push_log(
                LogLevel::Info,
                "esphome",
                &format!("Copied ESPHome encryption key to clipboard ({method})."),
            ),
            Err(e) => {
                self.last_error = Some(e.clone());
                self.push_log(LogLevel::Error, "esphome", &e);
            }
        }
    }

    fn request_quit(&mut self) {
        if self.flash_locked {
            self.push_log(LogLevel::Warn, "app", "Quit blocked while NAND flash write is active!");
        } else {
            self.cancel.store(true, Ordering::Relaxed);
            self.should_quit = true;
        }
    }

    fn move_focus(&mut self, delta: isize) {
        let actions = self.screen_actions();
        if actions.is_empty() {
            return;
        }
        let next = (self.focus_idx as isize + delta).rem_euclid(actions.len() as isize) as usize;
        self.focus_idx = next;
        if let RowAction::SelectBackup(i) = actions[next] {
            self.selected_restore_idx = i;
        }
    }

    fn previous_step_index(&self) -> Option<usize> {
        match self.screen.step_index()? {
            0 => None,
            1 => Some(0),
            2 => Some(1),
            3 => Some(2),
            4 => Some(if self.workflow == WorkflowMode::Restore { 2 } else { 3 }),
            5 => Some(match self.workflow {
                WorkflowMode::RamBoot | WorkflowMode::RescueShell => 2,
                WorkflowMode::Backup => 3,
                _ => 4,
            }),
            _ => None,
        }
    }

    fn handle_horizontal(&mut self, forward: bool) {
        match self.screen_actions().get(self.focus_idx).copied() {
            Some(RowAction::CycleUnit) => self.cycle_saved_device(forward),
            Some(RowAction::CycleModel) => self.cycle_board(),
            Some(RowAction::CycleWorkflow) => self.cycle_workflow(forward),
            Some(RowAction::CyclePreset) => self.cycle_preset(forward),
            Some(RowAction::CycleWifiMode) => self.toggle_wifi_mode(),
            Some(RowAction::CycleSshMode) => self.toggle_ssh_mode(),
            Some(RowAction::CycleEntryMode) => self.cycle_entry_mode(forward),
            Some(RowAction::ToggleFwRestore) => self.allow_firmware_restore = !self.allow_firmware_restore,
            _ => {
                if forward {
                    if let Some(cur) = self.screen.step_index() {
                        if cur + 1 < 6 {
                            self.try_goto_step(cur + 1);
                        }
                    }
                } else if let Some(prev) = self.previous_step_index() {
                    self.try_goto_step(prev);
                }
            }
        }
    }

    pub fn copy_console_logs(&mut self) {
        if self.logs.is_empty() {
            self.push_log(LogLevel::Warn, "app", "Console log is empty.");
            return;
        }
        let count = self.logs.len();
        let text: String = self
            .logs
            .iter()
            .map(|l| format!("[{}] [{}] {}", l.ts, l.source, l.message))
            .collect::<Vec<_>>()
            .join("\n");
        match crate::shell::copy_to_clipboard(&text) {
            Ok(method) => self.push_log(
                LogLevel::Info,
                "app",
                &format!("Copied {count} console line(s) to clipboard ({method})."),
            ),
            Err(e) => {
                self.last_error = Some(e.clone());
                self.push_log(LogLevel::Error, "app", &e);
            }
        }
    }

    pub fn toggle_mouse_capture(&mut self) {
        self.mouse_capture_enabled = !self.mouse_capture_enabled;
        let msg = if self.mouse_capture_enabled {
            "Mouse clicks re-enabled (press [v] anytime to mark & copy text)."
        } else {
            "TEXT SELECT MODE: drag with your mouse & copy normally (press [v] to re-enable clicks)."
        };
        self.push_log(LogLevel::Info, "app", msg);
    }

    pub fn activate_focused(&mut self) {
        let Some(action) = self.screen_actions().get(self.focus_idx).copied() else { return };
        match action {
            RowAction::InitWsHere | RowAction::InitWsSubdir => {
                let target = if action == RowAction::InitWsHere {
                    self.cwd.clone()
                } else {
                    self.cwd.join("echo64-workspace")
                };
                match Workspace::init(target) {
                    Ok(ws) => self.attach_workspace(ws),
                    Err(e) => self.last_error = Some(e),
                }
            }
            RowAction::PrepBoard(b) => {
                self.board = b;
                self.spawn_firmware_prep(vec![b]);
            }
            RowAction::PrepBoth => {
                self.board = BoardName::Cannoli;
                self.spawn_firmware_prep(BoardName::ALL.to_vec());
            }
            RowAction::SkipToMain => self.set_screen(Screen::Step1Device),
            RowAction::CycleUnit => self.cycle_saved_device(true),
            RowAction::CycleModel => self.cycle_board(),
            RowAction::CycleWorkflow => self.cycle_workflow(true),
            RowAction::Edit(field) => self.active_input = field,
            RowAction::PrepSelectedBoard => self.spawn_firmware_prep(vec![self.board]),
            RowAction::FetchCatalog => self.spawn_fetch_catalog(),
            RowAction::CyclePreset => self.cycle_preset(true),
            RowAction::TogglePkg(i) => {
                let pkg = OPTIONAL_PACKAGES[i].name.to_string();
                if let Some(pos) = self.selected_optional.iter().position(|p| p == &pkg) {
                    self.selected_optional.remove(pos);
                } else {
                    self.selected_optional.push(pkg);
                }
                self.profile = RootfsProfile::Custom;
                self.system_image = None;
                self.persist_active_device_config();
            }
            RowAction::FetchPrebuilt => self.spawn_fetch_prebuilt(),
            RowAction::BuildSqfs => self.spawn_build_sqfs(),
            RowAction::CycleWifiMode => self.toggle_wifi_mode(),
            RowAction::CycleSshMode => self.toggle_ssh_mode(),
            RowAction::GenSshKey => self.generate_ssh_key(),
            RowAction::GenEsphomeKey => self.generate_esphome_key_action(),
            RowAction::CopyEsphomeKey => self.copy_esphome_key(),
            RowAction::CycleEntryMode => self.cycle_entry_mode(true),
            RowAction::StartConnect => self.spawn_connect(),
            RowAction::StartBackup => self.spawn_backup(),
            RowAction::ToggleFwRestore => self.allow_firmware_restore = !self.allow_firmware_restore,
            RowAction::SelectBackup(i) => self.selected_restore_idx = i,
            RowAction::OpenWriteGate => {
                self.write_confirm_text.clear();
                self.active_input = InputField::WriteConfirm;
            }
            RowAction::OpenRescueShell => {
                if self.connected.is_some() {
                    self.pending_interactive_shell = true;
                } else {
                    self.last_error = Some("Not connected to USB rescue console.".to_string());
                }
            }
            RowAction::RebootEcho => {
                if let Some(ref mut conn) = self.connected {
                    reboot_device(conn);
                    self.push_log(LogLevel::Info, "app", "Sent reboot command to Echo.");
                }
            }
            RowAction::NewSession => {
                self.connected = None;
                self.fastboot_info = None;
                self.latest_backup = None;
                self.frozen_plan = None;
                self.detach_device();
                if let Some(ws) = &self.ws {
                    self.known_devices = ws.list_devices();
                    self.interrupted_checkpoints = ws.find_interrupted_checkpoints();
                }
                self.set_screen(Screen::Step1Device);
            }
            RowAction::Quit => self.request_quit(),
            RowAction::GotoStep(idx) => self.try_goto_step(idx),
        }
    }

    pub fn handle_mouse(&mut self, mouse: MouseEvent) {
        let (col, row) = (mouse.column, mouse.row);
        match mouse.kind {
            MouseEventKind::ScrollUp | MouseEventKind::ScrollDown => {
                let up = mouse.kind == MouseEventKind::ScrollUp;
                if rect_contains(self.hit_map.console_area, col, row) {
                    let max_off = self.logs.len().saturating_sub(3);
                    self.console_scroll_from_bottom = if up {
                        (self.console_scroll_from_bottom + 3).min(max_off)
                    } else {
                        self.console_scroll_from_bottom.saturating_sub(3)
                    };
                } else if rect_contains(self.hit_map.main_area, col, row)
                    && self.active_input == InputField::None
                    && self.busy_label.is_none()
                {
                    self.move_focus(if up { -1 } else { 1 });
                }
            }
            MouseEventKind::Down(MouseButton::Left) => {
                if self.active_input == InputField::WriteConfirm {
                    if let Some(mrect) = self.hit_map.modal_area {
                        if !rect_contains(mrect, col, row) {
                            self.active_input = InputField::None;
                            self.write_confirm_text.clear();
                        }
                    }
                    return;
                }
                if self.active_input != InputField::None {
                    self.commit_active_input();
                }
                if let Some(target) = self.hit_map.hit(col, row) {
                    match target {
                        ClickTarget::ToggleConsole => self.console_expanded = !self.console_expanded,
                        ClickTarget::ToggleMouseCapture => self.toggle_mouse_capture(),
                        ClickTarget::CopyConsole => self.copy_console_logs(),
                        ClickTarget::StepTab(step_idx) if self.busy_label.is_none() => self.try_goto_step(step_idx),
                        ClickTarget::FocusItem(item_idx)
                            if self.busy_label.is_none() && item_idx < self.focus_item_count() =>
                        {
                            self.focus_idx = item_idx;
                            self.activate_focused();
                        }
                        _ => {}
                    }
                }
            }
            _ => {}
        }
    }

    fn commit_active_input(&mut self) {
        match self.active_input {
            InputField::WifiPsk => self.redactor.register(&self.wifi_psk),
            InputField::DeviceLabel => self.persist_active_device_config(),
            InputField::Techo5Name => {
                self.techo5_name = self.techo5_name.trim().to_string();
                self.last_error = optional_field_error(&self.techo5_name, validate_techo5_name);
                self.persist_active_device_config();
            }
            InputField::Hostname => {
                self.hostname = self.hostname.trim().to_ascii_lowercase();
                self.last_error = optional_field_error(&self.hostname, validate_hostname);
                self.persist_active_device_config();
            }
            InputField::EsphomeKey => {
                // Register even an invalid entry so a mistyped key never reaches the log
                self.esphome_key = self.esphome_key.trim().to_string();
                self.redactor.register(&self.esphome_key);
                self.last_error = optional_field_error(&self.esphome_key, validate_esphome_key);
            }
            InputField::WifiSsid | InputField::WifiCountry => {
                self.persist_workspace_defaults();
                self.persist_active_device_config();
            }
            InputField::SshKeyPath => {
                let path = self.ssh_pubkey_label.trim().to_string();
                match std::fs::read_to_string(&path) {
                    Ok(text) => match validate_authorized_keys(&text) {
                        Ok(n) => {
                            self.ssh_pubkey_text = format!("{}\n", text.trim());
                            self.last_error = None;
                            self.persist_workspace_defaults();
                            self.persist_active_device_config();
                            self.push_log(LogLevel::Info, "ssh", &format!("Loaded {n} SSH public key(s) from {path}"));
                        }
                        Err(e) => self.last_error = Some(e),
                    },
                    Err(e) => self.last_error = Some(format!("Cannot read {path}: {e}")),
                }
            }
            InputField::WriteConfirm | InputField::None => {}
        }
        self.active_input = InputField::None;
    }

    fn spawn_worker(
        &mut self,
        busy_label: impl Into<String>,
        panic_msg: &'static str,
        f: impl FnOnce(&Sender<WorkerEvent>) -> Result<(), String> + Send + 'static,
    ) {
        self.last_error = None;
        self.busy_label = Some(busy_label.into());
        let tx = self.tx.clone();
        self.worker_handle = Some(std::thread::spawn(move || {
            match std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| f(&tx))) {
                Ok(Ok(())) => {}
                Ok(Err(e)) => { let _ = tx.send(WorkerEvent::Error(e)); }
                Err(_) => { let _ = tx.send(WorkerEvent::Error(panic_msg.to_string())); }
            }
        }));
    }

    fn spawn_device_worker(
        &mut self,
        busy_label: impl Into<String>,
        panic_msg: &'static str,
        lock_flash: bool,
        f: impl FnOnce(&mut ConnectedDevice, &Sender<WorkerEvent>) -> Result<WorkerEvent, String> + Send + 'static,
    ) {
        let Some(mut conn) = self.connected.take() else {
            self.last_error = Some("Not connected to USB gadget console.".to_string());
            return;
        };
        self.flash_locked = lock_flash;
        self.cancel.store(false, Ordering::Relaxed);
        self.spawn_worker(busy_label, panic_msg, move |tx| {
            let res = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| f(&mut conn, tx)));
            let _ = tx.send(WorkerEvent::ReturnDevice(conn));
            match res {
                Ok(Ok(done_ev)) => {
                    let _ = tx.send(done_ev);
                    Ok(())
                }
                Ok(Err(e)) => Err(e),
                Err(_) => Err(panic_msg.to_string()),
            }
        });
    }

    fn spawn_firmware_prep(&mut self, boards: Vec<BoardName>) {
        let Some(ws) = self.ws.clone() else { return };
        self.spawn_worker("Preparing 8349 firmware...", "internal panic during firmware prep", move |tx| {
            for b in boards {
                let meta = prepare_firmware_8349(&ws, b, |lvl, msg| send_log(tx, lvl, "prep", msg))?;
                let _ = tx.send(WorkerEvent::FirmwarePrepared(b, meta));
            }
            let _ = tx.send(WorkerEvent::FirmwarePrepDone);
            Ok(())
        });
    }

    fn spawn_fetch_catalog(&mut self) {
        let Some(ws) = self.ws.clone() else { return };
        let board = self.board;
        self.spawn_worker("Fetching signed releases & APK catalog...", "internal panic fetching catalog", move |tx| {
            let client = build_http_client();
            send_log(tx, LogLevel::Info, "release", "Verifying signed SHA256SUMS.sig (RSA-4096)...");
            let sums = fetch_verified_release_sums(&client, &ws.releases_dir())?;
            send_log(tx, LogLevel::Info, "apk", "Verifying signed echo64 & Alpine v3.25 APKINDEX catalogs...");
            let catalog = load_online_apk_catalog(&client, &ws.apk_cache_dir())?;
            let boot_label = board.expected_boot_filename();
            send_log(tx, LogLevel::Info, "release", format!("Fetching & verifying {boot_label}..."));
            let (_, boot_fit, _) = fetch_verified_boot_fit(&client, &ws.releases_dir(), &sums, board)?;
            validate_nand_boot_fit(&boot_fit, board.spec())?;
            send_log(
                tx,
                LogLevel::Info,
                "release",
                format!(
                    "Verified catalog ({} echo64 / {} total pkgs) & {boot_label} OK.",
                    catalog.echo64_count,
                    catalog.all_entries.len()
                ),
            );
            let _ = tx.send(WorkerEvent::CatalogLoaded { sums, catalog, boot_fit, boot_label });
            Ok(())
        });
    }

    fn spawn_fetch_prebuilt(&mut self) {
        let (Some(ws), Some(sums)) = (self.ws.clone(), self.release_sums.clone()) else {
            self.last_error = Some("Fetch releases first.".to_string());
            return;
        };
        let variant = match self.profile {
            RootfsProfile::Base => "base",
            RootfsProfile::Techo5 => "techo5",
            _ => {
                self.last_error = Some("Custom/Full selections use Build custom SquashFS.".to_string());
                return;
            }
        };
        let filename = self.board.expected_system_filename(variant);
        self.spawn_worker(format!("Downloading {filename}..."), "internal panic downloading prebuilt", move |tx| {
            let client = build_http_client();
            let (_, bytes, sha) = fetch_verified_release_file(&client, &ws.releases_dir(), &sums, &filename)?;
            send_log(
                tx,
                LogLevel::Info,
                "release",
                format!("Verified prebuilt {filename} ({:.2} MiB, sha256={}...).", bytes.len() as f64 / 1_048_576.0, &sha[..12]),
            );
            let _ = tx.send(WorkerEvent::SystemImageReady {
                bytes,
                label: filename,
                source: "RSA-4096 signed prebuilt".to_string(),
            });
            Ok(())
        });
    }

    fn spawn_build_sqfs(&mut self) {
        let (Some(ws), Some(catalog)) = (self.ws.clone(), self.apk_catalog.clone()) else {
            self.last_error = Some("Fetch releases & APK catalog first.".to_string());
            return;
        };
        let (board, profile) = (self.board, self.profile);
        let world = build_world_packages(board, &self.selected_optional);
        self.spawn_worker("Building custom ZSTD SquashFS natively...", "internal panic building SquashFS", move |tx| {
            let client = build_http_client();
            let built = build_custom_squashfs(
                &client,
                &catalog,
                board,
                profile,
                &world,
                &ws.apk_cache_dir(),
                &ws.releases_dir(),
                |cur, tot, detail| {
                    let _ = tx.send(WorkerEvent::Progress(cur as u64, tot as u64, detail.to_string()));
                },
            )?;
            send_log(
                tx,
                LogLevel::Info,
                "sqfs",
                format!(
                    "Built {} in {:.1}s ({} verified pkgs -> {:.2} MiB ZSTD SquashFS).",
                    built.filename,
                    built.duration_ms as f64 / 1000.0,
                    built.package_count,
                    built.bytes.len() as f64 / 1_048_576.0
                ),
            );
            let _ = tx.send(WorkerEvent::SystemImageReady {
                bytes: built.bytes,
                label: built.filename,
                source: format!("built locally from {} verified pkgs", built.package_count),
            });
            Ok(())
        });
    }

    fn spawn_connect(&mut self) {
        let Some(ws) = self.ws.clone() else { return };
        let (board, entry, workflow, use_mock) = (self.board, self.entry_mode, self.workflow, self.use_mock);
        let attach_port = self.attach_port.clone();
        let boot_fit = self.boot_fit.as_ref().map(|(_, b)| b.clone());
        let ram_uboot = ws.load_built_firmware(board).ok().flatten().map(|x| x.1);
        self.cancel.store(false, Ordering::Relaxed);
        let cancel = Arc::clone(&self.cancel);
        self.spawn_worker("Connecting to Echo over USB...", "internal panic during USB connect", move |tx| {
            let mut transport: Box<dyn DeviceTransport> = if use_mock {
                Box::new(MockTransport::new(board, MockFault::None))
            } else {
                Box::new(NativeTransport)
            };
            let mut log = |lvl: LogLevel, src: &str, msg: &str| send_log(tx, lvl, src, msg);
            let mut prog = |d: u64, t: u64, detail: &str| {
                let _ = tx.send(WorkerEvent::Progress(d, t, detail.to_string()));
            };
            let (fastboot, device) = boot_and_probe(
                transport.as_mut(),
                board,
                entry,
                workflow,
                ram_uboot.as_deref(),
                boot_fit.as_deref(),
                attach_port.as_deref(),
                &cancel,
                &mut log,
                &mut prog,
            )?;
            let _ = tx.send(WorkerEvent::Connected { fastboot, device });
            Ok(())
        });
    }

    fn spawn_backup(&mut self) {
        let Some(ws) = self.ws.clone() else { return };
        let (board, workflow) = (self.board, self.workflow);
        let device_name = self.device_id_or_fallback(self.connected.as_ref());
        let cancel = Arc::clone(&self.cancel);
        self.spawn_device_worker("Streaming verified UBI backup to disk...", "internal panic during backup", false, move |conn, tx| {
            let vols: Vec<String> = DEFAULT_BACKUP_VOLUMES.iter().map(|s| (*s).to_string()).collect();
            let mut log = |lvl: LogLevel, src: &str, msg: &str| send_log(tx, lvl, src, msg);
            let mut prog = |d: u64, t: u64, detail: &str| {
                let _ = tx.send(WorkerEvent::Progress(d, t, detail.to_string()));
            };
            let bkp = run_backup(&ws, &device_name, board, workflow, conn, &vols, &cancel, &mut log, &mut prog)?;
            Ok(WorkerEvent::BackupDone(bkp))
        });
    }

    fn spawn_flash_or_restore(&mut self) {
        let Some(ws) = self.ws.clone() else { return };
        let device_name = self.device_id_or_fallback(self.connected.as_ref());
        let cancel = Arc::clone(&self.cancel);

        if self.workflow == WorkflowMode::Restore {
            let Some((_, bdir, manifest)) = self.available_backups.get(self.selected_restore_idx).cloned() else {
                self.last_error = Some("No backup selected to restore.".to_string());
                return;
            };
            let allow_fw = self.allow_firmware_restore;
            let vols: Vec<String> = manifest
                .volumes
                .iter()
                .filter(|v| v.status == "backed_up" && (DEFAULT_RESTORE_VOLUMES.contains(&v.name.as_str()) || allow_fw))
                .map(|v| v.name.clone())
                .collect();
            self.spawn_device_worker("Restoring backup to NAND...", "internal panic during restore — check checkpoint", true, move |conn, tx| {
                let mut log = |lvl: LogLevel, src: &str, msg: &str| send_log(tx, lvl, src, msg);
                let mut prog = |d: u64, t: u64, detail: &str| {
                    let _ = tx.send(WorkerEvent::Progress(d, t, detail.to_string()));
                };
                execute_restore(&ws, &device_name, conn, &bdir, &manifest, &vols, allow_fw, Duration::from_secs(240), &cancel, &mut log, &mut prog)?;
                Ok(WorkerEvent::OperationDone)
            });
            return;
        }

        let Some(plan) = self.frozen_plan.clone() else {
            self.last_error = Some("Write plan is not ready.".to_string());
            return;
        };
        let assets = match self.prepare_install_assets() {
            Ok(a) => a,
            Err(e) => {
                self.last_error = Some(e);
                return;
            }
        };
        let (board, mode) = (self.board, self.workflow);
        self.spawn_device_worker("Flashing verified images to NAND...", "internal panic during flash — check checkpoint in Repair mode", true, move |conn, tx| {
            let inputs = assets.as_inputs(board, &device_name, mode);
            let mut log = |lvl: LogLevel, src: &str, msg: &str| send_log(tx, lvl, src, msg);
            let mut prog = |d: u64, t: u64, detail: &str| {
                let _ = tx.send(WorkerEvent::Progress(d, t, detail.to_string()));
            };
            execute_install_plan(&ws, conn, &plan, &inputs, Duration::from_secs(240), &cancel, &mut log, &mut prog)?;
            Ok(WorkerEvent::OperationDone)
        });
    }

    pub fn handle_key(&mut self, key: KeyEvent) {
        if key.modifiers.contains(KeyModifiers::CONTROL) && key.code == KeyCode::Char('c') {
            self.request_quit();
            return;
        }

        if self.active_input != InputField::None {
            match key.code {
                KeyCode::Esc => {
                    self.active_input = InputField::None;
                    self.write_confirm_text.clear();
                }
                KeyCode::Enter if self.active_input == InputField::WriteConfirm => {
                    if self.write_confirm_text == "WRITE" {
                        self.active_input = InputField::None;
                        self.write_confirm_text.clear();
                        self.spawn_flash_or_restore();
                    } else {
                        self.last_error = Some("Type WRITE in uppercase to confirm.".to_string());
                    }
                }
                KeyCode::Enter => self.commit_active_input(),
                KeyCode::Backspace => { self.active_input_mut().pop(); }
                KeyCode::Char(c) => self.active_input_mut().push(c),
                _ => {}
            }
            return;
        }

        match key.code {
            KeyCode::Char('q') => { self.request_quit(); return; }
            KeyCode::Char('c') => { self.console_expanded = !self.console_expanded; return; }
            KeyCode::Char('v') => { self.toggle_mouse_capture(); return; }
            KeyCode::Char('y') => { self.copy_console_logs(); return; }
            KeyCode::PageUp => {
                let max_off = self.logs.len().saturating_sub(3);
                self.console_scroll_from_bottom = (self.console_scroll_from_bottom + 5).min(max_off);
                return;
            }
            KeyCode::PageDown => {
                self.console_scroll_from_bottom = self.console_scroll_from_bottom.saturating_sub(5);
                return;
            }
            KeyCode::Home => {
                self.console_scroll_from_bottom = self.logs.len().saturating_sub(3);
                return;
            }
            KeyCode::End => { self.console_scroll_from_bottom = 0; return; }
            KeyCode::Esc if self.busy_label.is_some() => {
                if self.flash_locked {
                    self.push_log(LogLevel::Warn, "app", "Cancel blocked — NAND flash write is active!");
                } else {
                    self.cancel.store(true, Ordering::Relaxed);
                    self.push_log(LogLevel::Warn, "app", "Cancel requested...");
                }
                return;
            }
            _ => {}
        }

        if self.busy_label.is_some() {
            return;
        }

        match key.code {
            KeyCode::Down | KeyCode::Char('j') | KeyCode::Tab => { self.move_focus(1); return; }
            KeyCode::Up | KeyCode::Char('k') | KeyCode::BackTab => { self.move_focus(-1); return; }
            KeyCode::Left | KeyCode::Char('h') => { self.handle_horizontal(false); return; }
            KeyCode::Right | KeyCode::Char('l') => { self.handle_horizontal(true); return; }
            KeyCode::Enter | KeyCode::Char(' ') => { self.activate_focused(); return; }
            KeyCode::Backspace | KeyCode::Esc => {
                if let Some(prev) = self.previous_step_index() {
                    self.try_goto_step(prev);
                }
                return;
            }
            _ => {}
        }

        match (self.screen, key.code) {
            (Screen::InitWorkspace, KeyCode::Char('1')) => self.focus_idx = 0,
            (Screen::InitWorkspace, KeyCode::Char('2')) => self.focus_idx = 1,
            (Screen::FirstStartPrep, KeyCode::Char('1')) => self.focus_idx = 0,
            (Screen::FirstStartPrep, KeyCode::Char('2')) => self.focus_idx = 1,
            (Screen::FirstStartPrep, KeyCode::Char('3')) => self.focus_idx = 2,
            (Screen::FirstStartPrep, KeyCode::Char('s')) => self.set_screen(Screen::Step1Device),
            (Screen::Step1Device, KeyCode::Char('u')) => self.cycle_saved_device(true),
            (Screen::Step1Device, KeyCode::Char('b')) => self.cycle_board(),
            (Screen::Step1Device, KeyCode::Char('m')) => self.cycle_workflow(true),
            (Screen::Step1Device, KeyCode::Char('n')) => self.active_input = InputField::DeviceLabel,
            (Screen::Step1Device, KeyCode::Char('d')) => self.spawn_firmware_prep(vec![self.board]),
            (Screen::Step2Software, KeyCode::Char('d')) => self.spawn_firmware_prep(vec![self.board]),
            (Screen::Step2Software, KeyCode::Char('f')) => self.spawn_fetch_catalog(),
            (Screen::Step2Software, KeyCode::Char('p')) => self.spawn_fetch_prebuilt(),
            (Screen::Step2Software, KeyCode::Char('b')) => self.spawn_build_sqfs(),
            (Screen::Step2Software, KeyCode::Char('1')) => self.set_preset(RootfsProfile::Techo5),
            (Screen::Step2Software, KeyCode::Char('2')) => self.set_preset(RootfsProfile::Base),
            (Screen::Step2Software, KeyCode::Char('3')) => self.set_preset(RootfsProfile::Full),
            (Screen::Step2Software, KeyCode::Char('W')) => self.toggle_wifi_mode(),
            (Screen::Step2Software, KeyCode::Char('S')) => self.toggle_ssh_mode(),
            (Screen::Step2Software, KeyCode::Char('w')) => {
                self.wifi_mode = WifiSeedMode::ConfigureNew;
                self.active_input = InputField::WifiSsid;
            }
            (Screen::Step2Software, KeyCode::Char('P')) => {
                self.wifi_mode = WifiSeedMode::ConfigureNew;
                self.active_input = InputField::WifiPsk;
            }
            (Screen::Step2Software, KeyCode::Char('r')) => self.active_input = InputField::WifiCountry,
            (Screen::Step2Software, KeyCode::Char('g')) => {
                self.ssh_mode = SshSeedMode::ConfigureNew;
                self.generate_ssh_key();
            }
            (Screen::Step2Software, KeyCode::Char('i')) => {
                self.ssh_mode = SshSeedMode::ConfigureNew;
                self.active_input = InputField::SshKeyPath;
            }
            (Screen::Step2Software, KeyCode::Char('N')) => self.active_input = InputField::Techo5Name,
            (Screen::Step2Software, KeyCode::Char('H')) => self.active_input = InputField::Hostname,
            (Screen::Step2Software, KeyCode::Char('E')) => self.generate_esphome_key_action(),
            (Screen::Step2Software, KeyCode::Char('K')) => self.active_input = InputField::EsphomeKey,
            (Screen::Step3Connect, KeyCode::Char('e')) => self.cycle_entry_mode(true),
            (Screen::Step5Flash, KeyCode::Char('t')) if self.workflow == WorkflowMode::Restore => {
                self.allow_firmware_restore = !self.allow_firmware_restore;
            }
            (Screen::Step6Done, KeyCode::Char('r')) => {
                if let Some(ref mut conn) = self.connected {
                    reboot_device(conn);
                    self.push_log(LogLevel::Info, "app", "Sent reboot command to Echo.");
                }
            }
            _ => {}
        }
    }

    fn active_input_mut(&mut self) -> &mut String {
        match self.active_input {
            InputField::DeviceLabel => &mut self.device_label,
            InputField::Techo5Name => &mut self.techo5_name,
            InputField::Hostname => &mut self.hostname,
            InputField::EsphomeKey => &mut self.esphome_key,
            InputField::WifiSsid => &mut self.wifi_ssid,
            InputField::WifiPsk => &mut self.wifi_psk,
            InputField::WifiCountry => &mut self.wifi_country,
            InputField::SshKeyPath => &mut self.ssh_pubkey_label,
            InputField::WriteConfirm => &mut self.write_confirm_text,
            InputField::None => unreachable!(),
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crossterm::event::{KeyEventKind, KeyEventState, MouseButton, MouseEvent, MouseEventKind};
    use ratatui::backend::TestBackend;
    use ratatui::Terminal;
    use std::sync::atomic::AtomicUsize;

    fn key(code: KeyCode) -> KeyEvent {
        KeyEvent {
            code,
            modifiers: KeyModifiers::NONE,
            kind: KeyEventKind::Press,
            state: KeyEventState::NONE,
        }
    }

    fn mouse(kind: MouseEventKind, column: u16, row: u16) -> MouseEvent {
        MouseEvent { kind, column, row, modifiers: KeyModifiers::NONE }
    }

    fn test_app_in_step1() -> (App, PathBuf) {
        static NEXT_ID: AtomicUsize = AtomicUsize::new(1);
        let dir = std::env::temp_dir().join(format!(
            "echo64-tui-nav-test-{}-{}",
            std::process::id(),
            NEXT_ID.fetch_add(1, Ordering::Relaxed)
        ));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let mut app = App::new(Some(dir.clone()), true, false, None).unwrap();
        app.set_screen(Screen::Step1Device);
        (app, dir)
    }

    #[test]
    fn arrow_and_vim_keys_navigate_and_cycle_without_conflict() {
        let (mut app, dir) = test_app_in_step1();
        assert_eq!((app.screen, app.focus_idx, app.board), (Screen::Step1Device, 0, BoardName::Cannoli));

        app.handle_key(key(KeyCode::Char('j')));
        app.handle_key(key(KeyCode::Char('l')));
        assert_eq!(app.board, BoardName::Churro);
        app.handle_key(key(KeyCode::Left));
        assert_eq!(app.board, BoardName::Cannoli);

        app.handle_key(key(KeyCode::Down));
        app.handle_key(key(KeyCode::Right));
        assert_eq!(app.workflow, WorkflowMode::Backup);
        app.handle_key(key(KeyCode::Char('h')));
        assert_eq!(app.workflow, WorkflowMode::Install);

        app.focus_idx = 0;
        app.handle_key(key(KeyCode::Up));
        assert_eq!(app.focus_idx, 5);
        app.handle_key(key(KeyCode::Char('l')));
        assert_eq!(app.screen, Screen::Step2Software);

        for back_key in [KeyCode::Char('h'), KeyCode::Esc, KeyCode::Backspace] {
            app.try_goto_step(1);
            app.handle_key(key(back_key));
            assert_eq!(app.screen, Screen::Step1Device);
        }
        app.try_goto_step(1);
        app.focus_idx = app.focus_item_count() - 1;
        app.handle_key(key(KeyCode::Enter));
        assert_eq!(app.screen, Screen::Step1Device);

        app.handle_key(key(KeyCode::Tab));
        assert_eq!(app.focus_idx, 1);
        app.handle_key(key(KeyCode::BackTab));
        assert_eq!(app.focus_idx, 0);
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn multi_device_serial_binding_config_switch_and_restore_guard() {
        let (mut app, dir) = test_app_in_step1();
        app.board = BoardName::Cannoli;
        app.profile = RootfsProfile::Full;
        app.wifi_ssid = "NetOne".to_string();
        app.device_label = "desk".to_string();
        let fb1 = FastbootInfo { product: "cannoli".into(), serialno: Some("SYNTHUNIT1".into()), max_download_size: 32 << 20 };
        app.bind_connected_serial(Some(&fb1), None).unwrap();
        assert_eq!(app.active_serial.as_deref(), Some("SYNTHUNIT1"));
        assert!(app.ws.as_ref().unwrap().device_config_path("SYNTHUNIT1").is_file());

        app.selected_device_idx = None;
        app.apply_selected_device();
        app.board = BoardName::Churro;
        app.profile = RootfsProfile::Base;
        app.wifi_ssid = "NetTwo".to_string();
        app.device_label = "shelf".to_string();
        let fb2 = FastbootInfo { product: "churro".into(), serialno: Some("SYNTHUNIT2".into()), max_download_size: 32 << 20 };
        app.bind_connected_serial(Some(&fb2), None).unwrap();
        assert_eq!(app.known_devices.len(), 2);

        let idx1 = app.known_devices.iter().position(|d| d.serial == "SYNTHUNIT1").unwrap();
        app.selected_device_idx = Some(idx1);
        app.apply_selected_device();
        assert_eq!((app.board, app.profile), (BoardName::Cannoli, RootfsProfile::Full));
        assert_eq!((app.wifi_ssid.as_str(), app.device_label.as_str()), ("NetOne", "desk"));

        app.workflow = WorkflowMode::Restore;
        let err = app.bind_connected_serial(Some(&fb2), None).unwrap_err();
        assert!(err.contains("SYNTHUNIT2") && err.contains("SYNTHUNIT1"));
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn text_input_captures_hjkl_and_arrow_nav_resumes_after_enter() {
        let (mut app, dir) = test_app_in_step1();
        app.set_screen(Screen::Step2Software);
        // Switch Wi-Fi source from default ReuseExisting -> ConfigureNew to expose SSID input
        let wifi_mode_idx = 2 + OPTIONAL_PACKAGES.len() + 2;
        app.focus_idx = wifi_mode_idx;
        app.handle_key(key(KeyCode::Enter));
        assert_eq!(app.wifi_mode, WifiSeedMode::ConfigureNew);
        app.focus_idx = wifi_mode_idx + 1;
        app.handle_key(key(KeyCode::Enter));
        assert_eq!(app.active_input, InputField::WifiSsid);
        for ch in ['h', 'j', 'k', 'l', 'q', 'c'] {
            app.handle_key(key(KeyCode::Char(ch)));
        }
        assert_eq!(app.wifi_ssid, "hjklqc");
        assert!(!app.should_quit && !app.console_expanded);
        app.handle_key(key(KeyCode::Enter));
        assert_eq!(app.active_input, InputField::None);
        let before = app.focus_idx;
        app.handle_key(key(KeyCode::Char('j')));
        assert_eq!(app.focus_idx, before + 1);
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn mouse_clicks_tabs_rows_console_wheel_and_modal_dismiss() {
        let (mut app, dir) = test_app_in_step1();
        for i in 0..25 {
            app.push_log(LogLevel::Info, "test", &format!("log line {i}"));
        }
        let mut terminal = Terminal::new(TestBackend::new(100, 44)).unwrap();
        terminal.draw(|f| crate::ui::draw(f, &mut app)).unwrap();

        let tab2 = app.hit_map.targets.iter().find(|(_, t)| *t == ClickTarget::StepTab(1)).unwrap().0;
        let rendered: String = (tab2.x..tab2.x + tab2.width)
            .map(|x| terminal.backend().buffer()[(x, tab2.y)].symbol())
            .collect();
        assert_eq!(rendered, " 2. Software ");
        app.handle_mouse(mouse(MouseEventKind::Down(MouseButton::Left), tab2.x + 1, tab2.y));
        assert_eq!(app.screen, Screen::Step2Software);

        terminal.draw(|f| crate::ui::draw(f, &mut app)).unwrap();
        let pkg_row = app.hit_map.targets.iter().find(|(_, t)| *t == ClickTarget::FocusItem(2)).unwrap().0;
        let first_pkg = OPTIONAL_PACKAGES[0].name;
        let was_sel = app.selected_optional.iter().any(|p| p == first_pkg);
        app.handle_mouse(mouse(MouseEventKind::Down(MouseButton::Left), pkg_row.x + 2, pkg_row.y));
        assert_ne!(app.selected_optional.iter().any(|p| p == first_pkg), was_sel);

        let bar = app.hit_map.targets.iter().find(|(_, t)| *t == ClickTarget::ToggleConsole).unwrap().0;
        app.handle_mouse(mouse(MouseEventKind::Down(MouseButton::Left), bar.x + 4, bar.y));
        assert!(app.console_expanded);

        let c = app.hit_map.console_area;
        app.handle_mouse(mouse(MouseEventKind::ScrollUp, c.x + 2, c.y + 2));
        assert_eq!(app.console_scroll_from_bottom, 3);
        app.handle_mouse(mouse(MouseEventKind::ScrollDown, c.x + 2, c.y + 2));
        assert_eq!(app.console_scroll_from_bottom, 0);

        let m = app.hit_map.main_area;
        let f_before = app.focus_idx;
        app.handle_mouse(mouse(MouseEventKind::ScrollDown, m.x + 2, m.y + 2));
        assert_eq!(app.focus_idx, f_before + 1);

        app.active_input = InputField::WriteConfirm;
        app.write_confirm_text = "WR".to_string();
        terminal.draw(|f| crate::ui::draw(f, &mut app)).unwrap();
        app.handle_mouse(mouse(MouseEventKind::Down(MouseButton::Left), 0, 0));
        assert_eq!(app.active_input, InputField::None);
        assert!(app.write_confirm_text.is_empty());
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn reuse_mode_toggles_gate_step2_and_render_in_tui() {
        let (mut app, dir) = test_app_in_step1();
        app.set_screen(Screen::Step2Software);
        assert_eq!(app.wifi_mode, WifiSeedMode::ReuseExisting);
        assert_eq!(app.ssh_mode, SshSeedMode::ConfigureNew);

        // Before connecting, ReuseExisting Wi-Fi does not require typing SSID/PSK,
        // while ConfigureNew SSH still requires a key until toggled to ReuseExisting.
        let missing = app.software_ready_missing();
        assert!(!missing.iter().any(|m| m.contains("Wi-Fi")));
        assert!(missing.iter().any(|m| m.contains("SSH")));

        app.handle_key(key(KeyCode::Char('S')));
        assert_eq!(app.ssh_mode, SshSeedMode::ReuseExisting);
        let missing_after = app.software_ready_missing();
        assert!(!missing_after.iter().any(|m| m.contains("Wi-Fi") || m.contains("SSH")));

        let mut terminal = Terminal::new(TestBackend::new(100, 56)).unwrap();
        terminal.draw(|f| crate::ui::draw(f, &mut app)).unwrap();
        let focus_targets = app
            .hit_map
            .targets
            .iter()
            .filter(|(_, t)| matches!(t, ClickTarget::FocusItem(_)))
            .count();
        assert_eq!(focus_targets, app.focus_item_count());

        // Name -> derived hostname -> explicit hostname override, plus ESPHome keygen & redaction
        assert_eq!(app.effective_ssh_host(), "cannoli");
        app.techo5_name = "Kitchen Dot".to_string();
        assert_eq!(app.effective_ssh_host(), "kitchen-dot");
        app.hostname = "echo-kitchen".to_string();
        assert_eq!(app.effective_ssh_host(), "echo-kitchen");

        // An invalid non-ASCII key must render as INVALID without slicing inside a character
        app.esphome_key = "€".repeat(11);
        terminal.draw(|f| crate::ui::draw(f, &mut app)).unwrap();
        assert!(app.software_ready_missing().iter().any(|m| m.contains("ESPHome")));

        app.handle_key(key(KeyCode::Char('E')));
        assert_eq!(app.esphome_key.len(), 44);
        assert!(validate_esphome_key(&app.esphome_key).is_ok());
        assert_eq!(app.redactor.redact(&format!("key={}", app.esphome_key)), "key=[REDACTED]");
        app.set_screen(Screen::Step6Done);
        terminal.draw(|f| crate::ui::draw(f, &mut app)).unwrap();
        let done_focus_targets = app
            .hit_map
            .targets
            .iter()
            .filter(|(_, t)| matches!(t, ClickTarget::FocusItem(_)))
            .count();
        assert_eq!(done_focus_targets, app.focus_item_count());
        app.set_screen(Screen::Step2Software);

        // RescueShell needs only firmware + boot FIT (no SquashFS, Wi-Fi, or SSH)
        app.workflow = WorkflowMode::RescueShell;
        let rescue_missing = app.software_ready_missing();
        assert!(!rescue_missing.iter().any(|m| m.contains("system image") || m.contains("Wi-Fi") || m.contains("SSH")));

        // [v] toggles mouse capture for terminal text selection & console bar registers all 3 actions
        assert!(app.mouse_capture_enabled);
        app.handle_key(key(KeyCode::Char('v')));
        assert!(!app.mouse_capture_enabled);
        terminal.draw(|f| crate::ui::draw(f, &mut app)).unwrap();
        assert!(app.hit_map.targets.iter().any(|(_, t)| *t == ClickTarget::ToggleMouseCapture));
        assert!(app.hit_map.targets.iter().any(|(_, t)| *t == ClickTarget::CopyConsole));

        // CLI rescue subcommand parses cleanly
        let parsed = crate::cli::Cli::parse_from(vec!["rescue".into(), "--board".into(), "cannoli".into()]).unwrap();
        assert!(matches!(parsed.command, Some(crate::cli::Commands::Rescue { board: BoardName::Cannoli, fit: None })));

        let _ = std::fs::remove_dir_all(&dir);
    }
}
