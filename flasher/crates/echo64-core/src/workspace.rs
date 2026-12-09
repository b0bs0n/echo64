// SPDX-License-Identifier: GPL-2.0-only
//! Portable directory-local workspace manager, atomic checkpoint persistence, and disk backup store.
//!
//! Layout:
//!   <root>/
//!     .echo64-workspace
//!     config.json                       (workspace defaults shared across devices)
//!     firmware/stock/
//!     firmware/built/<board>/{uboot_a.img,uboot-ram.img,tee1.img,meta.json}
//!     releases/
//!     cache/apk/
//!     keys/
//!     devices/<serial>/{config.json,project.json,checkpoint.json,backups/<ts>/,logs/}

use std::fs::{self, File};
use std::io::Write;
use std::path::{Path, PathBuf};

use serde::de::DeserializeOwned;
use serde::{Deserialize, Serialize};

use crate::apk::{preset_optional_packages, RootfsProfile};
use crate::boards::{BoardName, UBOOT_SIZE};
use crate::seed::{SshSeedMode, WifiSeedMode};
use crate::sha256_hex;
use crate::time::utc_now_rfc3339;
use crate::uboot::check_uboot;

pub const WORKSPACE_MARKER: &str = ".echo64-workspace";

/// Atomic file write (`write(<path>.tmp) + sync_all() + rename`), safe across POSIX and NTFS.
pub fn atomic_write(path: &Path, data: &[u8]) -> Result<(), String> {
    if let Some(parent) = path.parent() {
        fs::create_dir_all(parent).map_err(|e| format!("mkdir {} failed: {e}", parent.display()))?;
    }
    let mut tmp_os = path.as_os_str().to_os_string();
    tmp_os.push(".tmp");
    let tmp = PathBuf::from(tmp_os);
    {
        let mut f = File::create(&tmp).map_err(|e| format!("create {} failed: {e}", tmp.display()))?;
        f.write_all(data).map_err(|e| format!("write {} failed: {e}", tmp.display()))?;
        f.sync_all().map_err(|e| format!("fsync {} failed: {e}", tmp.display()))?;
    }
    fs::rename(&tmp, path).map_err(|e| format!("rename {} -> {} failed: {e}", tmp.display(), path.display()))
}

pub fn read_json<T: DeserializeOwned>(path: &Path) -> Result<T, String> {
    let bytes = fs::read(path).map_err(|e| format!("read {} failed: {e}", path.display()))?;
    serde_json::from_slice(&bytes).map_err(|e| format!("invalid {}: {e}", path.display()))
}

pub fn write_json<T: Serialize>(path: &Path, val: &T) -> Result<(), String> {
    let json = serde_json::to_vec_pretty(val).map_err(|e| format!("serialize {} failed: {e}", path.display()))?;
    atomic_write(path, &json)
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct WorkspaceConfig {
    pub default_board: BoardName,
    pub default_profile: RootfsProfile,
    #[serde(default)]
    pub wifi_mode: WifiSeedMode,
    #[serde(default)]
    pub ssh_mode: SshSeedMode,
    pub ssh_pubkey_path: Option<String>,
    pub wifi_ssid: Option<String>,
    pub wifi_country: Option<String>,
}

impl Default for WorkspaceConfig {
    fn default() -> Self {
        Self {
            default_board: BoardName::Cannoli,
            default_profile: RootfsProfile::Techo5,
            wifi_mode: WifiSeedMode::ReuseExisting,
            ssh_mode: SshSeedMode::ConfigureNew,
            ssh_pubkey_path: None,
            wifi_ssid: None,
            wifi_country: None,
        }
    }
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct BuiltFirmwareMeta {
    pub board: BoardName,
    pub created_at: String,
    pub source: String,
    pub uboot_nand_sha256: String,
    pub uboot_ram_sha256: String,
    pub tee_sha256: String,
    pub rsa_pss_verified: bool,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct BackupVolumeEntry {
    pub name: String,
    pub status: String, // "backed_up" | "empty" | "skipped"
    pub size: u64,
    pub sha256: Option<String>,
    pub filename: Option<String>,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct BackupManifestV1 {
    pub schema: u32,
    pub created_at: String,
    pub board: BoardName,
    #[serde(default)]
    pub serial: Option<String>,
    pub pristine: bool,
    pub volumes: Vec<BackupVolumeEntry>,
}

/// Per-device saved configuration at `devices/<serial>/config.json`.
/// Never persists Wi-Fi passwords or SSH private keys.
#[derive(Debug, Clone, Serialize, Deserialize, PartialEq, Eq)]
pub struct DeviceConfig {
    pub board: BoardName,
    pub profile: RootfsProfile,
    #[serde(default)]
    pub optional_packages: Vec<String>,
    #[serde(default)]
    pub wifi_mode: WifiSeedMode,
    #[serde(default)]
    pub ssh_mode: SshSeedMode,
    #[serde(default)]
    pub wifi_ssid: Option<String>,
    #[serde(default)]
    pub wifi_country: Option<String>,
    #[serde(default)]
    pub ssh_pubkey_path: Option<String>,
    #[serde(default)]
    pub techo5_name: Option<String>,
    #[serde(default)]
    pub hostname: Option<String>,
    #[serde(default)]
    pub label: Option<String>,
}

impl DeviceConfig {
    pub fn from_workspace_defaults(board: BoardName, ws_cfg: &WorkspaceConfig) -> Self {
        Self {
            board,
            profile: ws_cfg.default_profile,
            optional_packages: preset_optional_packages(ws_cfg.default_profile),
            wifi_mode: ws_cfg.wifi_mode,
            ssh_mode: ws_cfg.ssh_mode,
            wifi_ssid: ws_cfg.wifi_ssid.clone(),
            wifi_country: ws_cfg.wifi_country.clone(),
            ssh_pubkey_path: ws_cfg.ssh_pubkey_path.clone(),
            techo5_name: None,
            hostname: None,
            label: None,
        }
    }
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct DeviceProject {
    #[serde(alias = "name")]
    pub serial: String,
    pub board: BoardName,
    #[serde(default)]
    pub label: Option<String>,
    pub created_at: String,
    pub updated_at: String,
    pub backups: Vec<String>, // backup directory timestamps under backups/
}

#[derive(Debug, Clone, Serialize, Deserialize, PartialEq, Eq)]
#[serde(rename_all = "snake_case")]
pub enum CheckpointStatus {
    Staging,
    Writing,
    Degraded,
    RollingBack,
    RolledBack,
    Completed,
    Failed,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct FlashCheckpoint {
    pub run_id: String,
    pub device_name: String,
    pub board: BoardName,
    pub status: CheckpointStatus,
    pub current_volume: Option<String>,
    pub done_path: Option<String>,
    pub log_path: Option<String>,
    pub rollback_uboot_path: Option<String>,
    pub rollback_uboot_sha256: Option<String>,
    pub updated_at: String,
    pub error: Option<String>,
}

#[derive(Debug, Clone)]
pub struct Workspace {
    pub root: PathBuf,
}

impl Workspace {
    pub fn is_initialized(dir: &Path) -> bool {
        dir.join(WORKSPACE_MARKER).is_file()
    }

    pub fn init(root: PathBuf) -> Result<Self, String> {
        let ws = Self { root };
        for sub in [
            ws.firmware_stock_dir(),
            ws.firmware_built_dir(BoardName::Cannoli),
            ws.firmware_built_dir(BoardName::Churro),
            ws.releases_dir(),
            ws.apk_cache_dir(),
            ws.keys_dir(),
            ws.devices_dir(),
        ] {
            fs::create_dir_all(&sub)
                .map_err(|e| format!("failed creating {}: {e}", sub.display()))?;
        }
        let marker = ws.root.join(WORKSPACE_MARKER);
        if !marker.exists() {
            atomic_write(&marker, b"schema=1\n")?;
        }
        let cfg_path = ws.config_path();
        if !cfg_path.exists() {
            ws.save_config(&WorkspaceConfig::default())?;
        }
        Ok(ws)
    }

    pub fn open(root: PathBuf) -> Result<Self, String> {
        if !Self::is_initialized(&root) {
            return Err(format!("{} is not an initialized echo64 workspace", root.display()));
        }
        Ok(Self { root })
    }

    pub fn open_or_init(root: PathBuf) -> Result<Self, String> {
        if Self::is_initialized(&root) {
            Self::open(root)
        } else {
            Self::init(root)
        }
    }

    pub fn config_path(&self) -> PathBuf {
        self.root.join("config.json")
    }
    pub fn firmware_stock_dir(&self) -> PathBuf {
        self.root.join("firmware").join("stock")
    }
    pub fn firmware_built_dir(&self, board: BoardName) -> PathBuf {
        self.root.join("firmware").join("built").join(board.as_str())
    }
    pub fn releases_dir(&self) -> PathBuf {
        self.root.join("releases")
    }
    pub fn apk_cache_dir(&self) -> PathBuf {
        self.root.join("cache").join("apk")
    }
    pub fn keys_dir(&self) -> PathBuf {
        self.root.join("keys")
    }
    pub fn devices_dir(&self) -> PathBuf {
        self.root.join("devices")
    }
    pub fn device_dir(&self, serial: &str) -> PathBuf {
        self.devices_dir().join(sanitize_device_name(serial))
    }
    pub fn device_config_path(&self, serial: &str) -> PathBuf {
        self.device_dir(serial).join("config.json")
    }

    pub fn load_config_checked(&self) -> Result<WorkspaceConfig, String> {
        if !self.config_path().is_file() {
            return Ok(WorkspaceConfig::default());
        }
        read_json(&self.config_path())
    }

    pub fn load_config(&self) -> WorkspaceConfig {
        self.load_config_checked().unwrap_or_default()
    }

    pub fn save_config(&self, cfg: &WorkspaceConfig) -> Result<(), String> {
        write_json(&self.config_path(), cfg)
    }

    /// Save verified built bootloader + TEE artifacts into `firmware/built/<board>/`.
    pub fn save_built_firmware(
        &self,
        board: BoardName,
        nand_uboot: &[u8],
        ram_uboot: &[u8],
        tee_img: &[u8],
        source: &str,
    ) -> Result<BuiltFirmwareMeta, String> {
        let dir = self.firmware_built_dir(board);
        atomic_write(&dir.join("uboot_a.img"), nand_uboot)?;
        atomic_write(&dir.join("uboot-ram.img"), ram_uboot)?;
        atomic_write(&dir.join("tee1.img"), tee_img)?;
        let meta = BuiltFirmwareMeta {
            board,
            created_at: utc_now_rfc3339(),
            source: source.to_string(),
            uboot_nand_sha256: sha256_hex(nand_uboot),
            uboot_ram_sha256: sha256_hex(ram_uboot),
            tee_sha256: sha256_hex(tee_img),
            rsa_pss_verified: true,
        };
        write_json(&dir.join("meta.json"), &meta)?;
        Ok(meta)
    }

    /// Check if verified built 8349 firmware is already on disk for `board`.
    #[allow(clippy::type_complexity)]
    pub fn load_built_firmware(
        &self,
        board: BoardName,
    ) -> Result<Option<(Vec<u8>, Vec<u8>, Vec<u8>, BuiltFirmwareMeta)>, String> {
        let dir = self.firmware_built_dir(board);
        let meta_path = dir.join("meta.json");
        if !meta_path.is_file() {
            return Ok(None);
        }
        let meta: BuiltFirmwareMeta = read_json(&meta_path)?;
        let nand = fs::read(dir.join("uboot_a.img")).map_err(|e| format!("read uboot_a.img: {e}"))?;
        let ram = fs::read(dir.join("uboot-ram.img")).map_err(|e| format!("read uboot-ram.img: {e}"))?;
        let tee = fs::read(dir.join("tee1.img")).map_err(|e| format!("read tee1.img: {e}"))?;

        let spec = board.spec();
        if nand.len() != UBOOT_SIZE || ram.len() != UBOOT_SIZE {
            return Err("cached uboot image size corrupted".to_string());
        }
        check_uboot(&nand, spec)?;
        check_uboot(&ram, spec)?;
        if sha256_hex(&nand) != meta.uboot_nand_sha256
            || sha256_hex(&ram) != meta.uboot_ram_sha256
            || sha256_hex(&tee) != spec.tee_sha256
        {
            return Err("cached built firmware digest mismatch — re-prepare firmware".to_string());
        }
        Ok(Some((nand, ram, tee, meta)))
    }

    pub fn list_devices(&self) -> Vec<DeviceProject> {
        let Ok(entries) = fs::read_dir(self.devices_dir()) else {
            return Vec::new();
        };
        let mut out: Vec<DeviceProject> = entries
            .flatten()
            .filter_map(|e| read_json(&e.path().join("project.json")).ok())
            .collect();
        out.sort_by(|a, b| b.updated_at.cmp(&a.updated_at));
        out
    }

    pub fn ensure_device(&self, serial: &str, board: BoardName) -> Result<DeviceProject, String> {
        let clean = sanitize_device_name(serial);
        if clean.is_empty() {
            return Err("device serial/identifier cannot be empty".to_string());
        }
        let dir = self.device_dir(&clean);
        fs::create_dir_all(dir.join("backups")).map_err(|e| format!("mkdir backups: {e}"))?;
        fs::create_dir_all(dir.join("logs")).map_err(|e| format!("mkdir logs: {e}"))?;
        let pj = dir.join("project.json");
        if pj.is_file() {
            let proj: DeviceProject = read_json(&pj)?;
            if proj.board != board {
                return Err(format!(
                    "device '{}' belongs to {}, not {} — refusing board mismatch",
                    proj.serial, proj.board, board
                ));
            }
            if !self.device_config_path(&clean).is_file() {
                let mut dcfg = DeviceConfig::from_workspace_defaults(board, &self.load_config());
                dcfg.label = proj.label.clone();
                let _ = self.save_device_config(&clean, &dcfg);
            }
            return Ok(proj);
        }
        let now = utc_now_rfc3339();
        let proj = DeviceProject {
            serial: clean.clone(),
            board,
            label: None,
            created_at: now.clone(),
            updated_at: now,
            backups: Vec::new(),
        };
        self.save_device(&proj)?;
        let dcfg = DeviceConfig::from_workspace_defaults(board, &self.load_config());
        self.save_device_config(&clean, &dcfg)?;
        Ok(proj)
    }

    pub fn load_device_config_checked(&self, serial: &str) -> Result<Option<DeviceConfig>, String> {
        let path = self.device_config_path(serial);
        if !path.is_file() {
            return Ok(None);
        }
        read_json(&path).map(Some)
    }

    pub fn load_device_config(&self, serial: &str) -> Option<DeviceConfig> {
        self.load_device_config_checked(serial).ok().flatten()
    }

    pub fn save_device_config(&self, serial: &str, cfg: &DeviceConfig) -> Result<(), String> {
        let clean = sanitize_device_name(serial);
        if clean.is_empty() {
            return Err("device serial cannot be empty".to_string());
        }
        write_json(&self.device_config_path(&clean), cfg)
    }

    pub fn save_device(&self, proj: &DeviceProject) -> Result<(), String> {
        write_json(&self.device_dir(&proj.serial).join("project.json"), proj)
    }

    pub fn save_checkpoint(&self, cp: &FlashCheckpoint) -> Result<(), String> {
        write_json(&self.device_dir(&cp.device_name).join("checkpoint.json"), cp)
    }

    pub fn load_checkpoint(&self, device_name: &str) -> Option<FlashCheckpoint> {
        read_json(&self.device_dir(device_name).join("checkpoint.json")).ok()
    }

    pub fn clear_checkpoint(&self, device_name: &str) {
        let _ = fs::remove_file(self.device_dir(device_name).join("checkpoint.json"));
    }

    pub fn find_interrupted_checkpoints(&self) -> Vec<FlashCheckpoint> {
        self.list_devices()
            .into_iter()
            .filter_map(|p| self.load_checkpoint(&p.serial))
            .filter(|cp| cp.status != CheckpointStatus::Completed)
            .collect()
    }

    pub fn list_backups(&self, device_name: &str) -> Vec<(String, PathBuf, BackupManifestV1)> {
        let mut out = Vec::new();
        let bdir = self.device_dir(device_name).join("backups");
        let Ok(entries) = fs::read_dir(&bdir) else {
            return out;
        };
        for entry in entries.flatten() {
            let mp = entry.path().join("backup-manifest.json");
            if let Ok(bytes) = fs::read(&mp) {
                if let Ok(m) = serde_json::from_slice::<BackupManifestV1>(&bytes) {
                    let id = entry.file_name().to_string_lossy().into_owned();
                    out.push((id, entry.path(), m));
                }
            }
        }
        out.sort_by(|a, b| b.0.cmp(&a.0));
        out
    }
}

pub fn sanitize_device_name(raw: &str) -> String {
    raw.trim()
        .chars()
        .map(|c| {
            if c.is_ascii_alphanumeric() || c == '-' || c == '_' {
                c
            } else {
                '-'
            }
        })
        .collect::<String>()
        .trim_matches('-')
        .to_string()
}
