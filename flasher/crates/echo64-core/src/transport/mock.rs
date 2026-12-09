// SPDX-License-Identifier: GPL-2.0-only
//! Lean deterministic mock transport for testing `runner.rs` without physical hardware.

use std::collections::BTreeMap;
#[cfg(unix)]
use std::fs;
use std::io::Write;
use std::path::Path;
#[cfg(unix)]
use std::path::PathBuf;
use std::sync::atomic::AtomicBool;
#[cfg(unix)]
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::{Arc, Mutex};
use std::time::Duration;

use crate::boards::{BoardName, BoardSpec, FIT_MAGIC, UBOOT_SIZE};
#[cfg(unix)]
use crate::seed::build_probe_credentials_body;
use crate::sha256_hex;
use crate::transport::{
    DetachedWriteResult, DeviceTransport, ExecResult, FastbootInfo, GadgetSession, LogFn, LogLevel,
    ProgressFn,
};

const VOLS: &[&str] = &[
    "uboot_a", "boot_a", "system_a", "tee1", "tee2", "mcupm_a", "scp_a", "userdata",
];

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum MockFault {
    None,
    UbootReadbackFail,
    WriteTimeout,
}

#[derive(Debug, Clone)]
pub struct MockDeviceState {
    pub board: BoardName,
    pub serial: String,
    pub volumes: BTreeMap<String, Vec<u8>>,
    pub staged: BTreeMap<String, Vec<u8>>,
    pub seed_files: BTreeMap<String, Vec<u8>>,
    /// Simulated files under `/mnt/data/` (relative paths like `techo5-linux/wpa_supplicant.conf`).
    pub userdata_files: BTreeMap<String, Vec<u8>>,
    pub userdata_mountable: bool,
    pub uboot_fail_once: bool,
    pub timed_out_once: bool,
}

impl MockDeviceState {
    pub fn with_serial(board: BoardName, fault: MockFault, serial: &str) -> Self {
        let spec = board.spec();
        let mut stock_uboot = vec![0xffu8; UBOOT_SIZE];
        stock_uboot[..4].copy_from_slice(&FIT_MAGIC);
        let tee = vec![0x33u8; spec.tee_size];
        let volumes = BTreeMap::from([
            ("uboot_a".to_string(), stock_uboot),
            ("boot_a".to_string(), vec![0x11u8; 64 * 1024]),
            ("system_a".to_string(), vec![0x22u8; 128 * 1024]),
            ("tee1".to_string(), tee.clone()),
            ("tee2".to_string(), tee),
            ("mcupm_a".to_string(), vec![0x44u8; 16 * 1024]),
            ("scp_a".to_string(), vec![0x55u8; 16 * 1024]),
            ("userdata".to_string(), vec![0x66u8; 32 * 1024]),
        ]);
        let mock_xml = concat!(
            "<WifiConfigStoreData><NetworkList><Network><WifiConfiguration>",
            "<string name=\"ConfigKey\">&quot;MockHomeWiFi&quot;WPA_PSK</string>",
            "<string name=\"SSID\">&quot;MockHomeWiFi&quot;</string>",
            "<string name=\"PreSharedKey\">&quot;mock-passphrase-123&quot;</string>",
            "</WifiConfiguration></Network></NetworkList></WifiConfigStoreData>\n"
        );
        let userdata_files = BTreeMap::from([(
            "misc/wifi/WifiConfigStore.xml".to_string(),
            mock_xml.as_bytes().to_vec(),
        )]);
        Self {
            board,
            serial: serial.to_string(),
            volumes,
            staged: BTreeMap::new(),
            seed_files: BTreeMap::new(),
            userdata_files,
            userdata_mountable: true,
            uboot_fail_once: fault == MockFault::UbootReadbackFail,
            timed_out_once: fault == MockFault::WriteTimeout,
        }
    }
}

#[cfg(unix)]
fn mock_temp_dir(tag: &str) -> PathBuf {
    static NEXT: AtomicUsize = AtomicUsize::new(1);
    let id = NEXT.fetch_add(1, Ordering::Relaxed);
    std::env::temp_dir().join(format!("echo64-mock-{tag}-{}-{id}", std::process::id()))
}

#[cfg(unix)]
fn materialize_userdata(dir: &Path, files: &BTreeMap<String, Vec<u8>>) -> Result<(), String> {
    fs::create_dir_all(dir).map_err(|e| format!("mock mkdir: {e}"))?;
    for (rel, data) in files {
        let p = dir.join(rel);
        if let Some(parent) = p.parent() {
            fs::create_dir_all(parent).map_err(|e| format!("mock mkdir parent: {e}"))?;
        }
        fs::write(&p, data).map_err(|e| format!("mock write {}: {e}", p.display()))?;
    }
    Ok(())
}

#[cfg(unix)]
fn collect_userdata(root: &Path, cur: &Path, out: &mut BTreeMap<String, Vec<u8>>) {
    let Ok(rd) = fs::read_dir(cur) else { return };
    for entry in rd.flatten() {
        let p = entry.path();
        if p.is_dir() {
            collect_userdata(root, &p, out);
        } else if p.is_file() {
            if let Ok(rel) = p.strip_prefix(root) {
                if let Ok(bytes) = fs::read(&p) {
                    let key = rel.to_string_lossy().replace('\\', "/");
                    out.insert(key, bytes);
                }
            }
        }
    }
}

#[cfg(unix)]
fn run_mock_userdata_shell(
    st: &mut MockDeviceState,
    script: &str,
    write_back: bool,
) -> Result<ExecResult, String> {
    let dir = mock_temp_dir("udata");
    materialize_userdata(&dir, &st.userdata_files)?;
    let dir_str = dir.to_string_lossy().into_owned();
    let rewritten = script.replace("/mnt/data", &dir_str);
    let out = std::process::Command::new("sh")
        .arg("-c")
        .arg(&rewritten)
        .output();
    if write_back {
        let mut updated = BTreeMap::new();
        collect_userdata(&dir, &dir, &mut updated);
        st.userdata_files = updated;
    }
    let _ = fs::remove_dir_all(&dir);
    let out = out.map_err(|e| format!("mock sh failed: {e}"))?;
    Ok(ExecResult {
        rc: out.status.code().unwrap_or(1),
        stdout: String::from_utf8_lossy(&out.stdout).into_owned(),
    })
}

#[cfg(not(unix))]
fn mock_probe_fallback(st: &MockDeviceState) -> String {
    let mut out = String::from("USERDATA_OK=1\n");
    if st.userdata_files.contains_key("techo5-linux/wpa_supplicant.conf") {
        out.push_str("WIFI_SRC=techo5_wpa|/mnt/data/techo5-linux/wpa_supplicant.conf\nWIFI_SSID=\"MockTecho5\"\n");
    } else if st.userdata_files.contains_key("techo5-linux/wifi.conf") {
        out.push_str("WIFI_SRC=techo5_wifi_conf|/mnt/data/techo5-linux/wifi.conf\nWIFI_SSID=\"MockWifiConf\"\n");
    } else if st.userdata_files.contains_key("misc/wifi/WifiConfigStore.xml") {
        out.push_str("WIFI_SRC=stock_xml|/mnt/data/misc/wifi/WifiConfigStore.xml\nWIFI_SSID=\"MockHomeWiFi\"\n");
    } else if st.userdata_files.contains_key("misc/wifi/wpa_supplicant.conf") {
        out.push_str("WIFI_SRC=stock_wpa|/mnt/data/misc/wifi/wpa_supplicant.conf\nWIFI_SSID=\"MockStockWpa\"\n");
    }
    for (tag, rel) in [
        ("echo64_legacy", "cannoli64/authorized_keys"),
        ("techo5_linux", "techo5-linux/authorized_keys"),
        ("techo5_echolocal", "misc/echolocal/ssh/authorized_keys"),
        ("legacy_flasher", "ssh/authorized_keys"),
    ] {
        if let Some(bytes) = st.userdata_files.get(rel) {
            if !bytes.is_empty() {
                out.push_str(&format!("SSH_CAND={tag}|/mnt/data/{rel}\nSSH_KEYS_BEGIN\n"));
                out.push_str(&String::from_utf8_lossy(bytes));
                out.push_str("\nSSH_KEYS_END\n");
            }
        }
    }
    if st.userdata_files.contains_key("techo5-linux/dropbear/dropbear_ed25519_host_key") {
        out.push_str("HOSTKEY=1\n");
    }
    if let Some(bytes) = st.userdata_files.get("misc/echolocal/name") {
        let s = String::from_utf8_lossy(bytes).trim().to_string();
        if !s.is_empty() {
            out.push_str(&format!("TECHO5_NAME={s}\n"));
        }
    }
    if let Some(bytes) = st.userdata_files.get("techo5-linux/hostname") {
        let s = String::from_utf8_lossy(bytes).trim().to_string();
        if !s.is_empty() {
            out.push_str(&format!("HOSTNAME={s}\n"));
        }
    }
    if let Some(bytes) = st.userdata_files.get("misc/echolocal/psk") {
        let s = String::from_utf8_lossy(bytes).trim().to_string();
        if (43..=44).contains(&s.len()) {
            out.push_str("HAS_ESPHOME_KEY=1\n");
        }
    }
    out
}

pub struct MockTransport {
    pub state: Arc<Mutex<MockDeviceState>>,
}

impl MockTransport {
    pub fn new(board: BoardName, fault: MockFault) -> Self {
        let ser = match board {
            BoardName::Cannoli => "MOCKCANNOLI0001",
            BoardName::Churro => "MOCKCHURRO0001",
        };
        Self::with_serial(board, fault, ser)
    }

    pub fn with_serial(board: BoardName, fault: MockFault, serial: &str) -> Self {
        Self {
            state: Arc::new(Mutex::new(MockDeviceState::with_serial(board, fault, serial))),
        }
    }
}

struct MockGadgetSession {
    state: Arc<Mutex<MockDeviceState>>,
}

fn ok(stdout: impl Into<String>) -> Result<ExecResult, String> {
    Ok(ExecResult { rc: 0, stdout: stdout.into() })
}

fn vol_name_for_dev(dev: &str) -> Option<&'static str> {
    dev.strip_prefix("/dev/ubi0_")
        .and_then(|s| s.parse::<usize>().ok())
        .and_then(|i| VOLS.get(i).copied())
}

impl GadgetSession for MockGadgetSession {
    fn label(&self) -> &str {
        "mock:/dev/ttyGS0"
    }

    fn exec(&mut self, cmd: &str, _timeout: Duration) -> Result<ExecResult, String> {
        let mut st = self.state.lock().unwrap();
        let spec = st.board.spec();
        if cmd.contains("USERDATA_OK=") {
            if !st.userdata_mountable {
                return ok("USERDATA_OK=0\n");
            }
            #[cfg(unix)]
            {
                let dir = mock_temp_dir("probe");
                materialize_userdata(&dir, &st.userdata_files)?;
                let dir_str = dir.to_string_lossy().into_owned();
                let body = build_probe_credentials_body(&dir_str);
                let out = std::process::Command::new("sh")
                    .arg("-c")
                    .arg(&body)
                    .output();
                let _ = fs::remove_dir_all(&dir);
                let out = out.map_err(|e| format!("mock probe sh failed: {e}"))?;
                let rewritten_stdout = String::from_utf8_lossy(&out.stdout).replace(&dir_str, "/mnt/data");
                return Ok(ExecResult {
                    rc: out.status.code().unwrap_or(1),
                    stdout: format!("USERDATA_OK=1\n{rewritten_stdout}"),
                });
            }
            #[cfg(not(unix))]
            {
                return ok(mock_probe_fallback(&st));
            }
        }
        if cmd.contains("/mnt/data/")
            && !cmd.contains("mount -t ubifs")
            && !cmd.contains("umount /mnt/data")
            && cmd != "mkdir -p -m 0700 /mnt/data/techo5-linux"
            && !cmd.starts_with("mkdir -p /mnt/data/")
            && !cmd.starts_with("chmod ")
        {
            #[cfg(unix)]
            {
                return run_mock_userdata_shell(&mut st, cmd, true);
            }
            #[cfg(not(unix))]
            {
                if cmd.contains("wpa_supplicant.conf") {
                    st.userdata_files.insert(
                        "techo5-linux/wpa_supplicant.conf".to_string(),
                        b"ctrl_interface=/var/run/wpa_supplicant\nnetwork={\n\tssid=\"MockImported\"\n\tpsk=\"mock-secret\"\n}\n".to_vec(),
                    );
                } else if cmd.contains("authorized_keys") && !cmd.starts_with("rm -f ") {
                    if let Some(k) = st
                        .userdata_files
                        .get("misc/echolocal/ssh/authorized_keys")
                        .or_else(|| st.userdata_files.get("cannoli64/authorized_keys"))
                        .or_else(|| st.userdata_files.get("ssh/authorized_keys"))
                        .cloned()
                    {
                        st.userdata_files.insert("techo5-linux/authorized_keys".to_string(), k);
                    }
                } else if cmd == "rm -f /mnt/data/cannoli64/authorized_keys" {
                    st.userdata_files.remove("cannoli64/authorized_keys");
                }
                return ok("");
            }
        }
        if cmd.contains("/proc/device-tree/compatible") {
            return ok(format!("{}\nmediatek,mt8519", spec.compatible));
        }
        if cmd.contains("serial-number") || cmd.contains("androidboot.serialno") {
            return ok(st.serial.clone());
        }
        if cmd.contains("/sys/class/ubi/ubi0/ro_mode") {
            return ok("0");
        }
        if cmd.contains("command -v ubiupdatevol") {
            return ok("/usr/sbin/ubiupdatevol");
        }
        if cmd.contains("/sys/class/ubi/ubi0_*") {
            let lines: Vec<String> = VOLS
                .iter()
                .enumerate()
                .filter_map(|(id, &name)| {
                    let data = st.volumes.get(name)?;
                    let ebs = match name {
                        "system_a" => 1100,
                        "boot_a" => 140,
                        _ => 20,
                    };
                    Some(format!("ubi0_{id}|{name}|dynamic|{ebs}|126976|{}|0", data.len()))
                })
                .collect();
            return ok(lines.join("\n"));
        }
        if cmd.contains("sha256sum") && cmd.contains("/dev/ubi0_") {
            for (id, &name) in VOLS.iter().enumerate() {
                if !cmd.contains(&format!("/dev/ubi0_{id}")) {
                    continue;
                }
                if name == "tee1" || name == "tee2" {
                    return ok(format!("{}  -", spec.tee_sha256));
                }
                if let Some(bytes) = st.volumes.get(name) {
                    let n = cmd
                        .split("head -c ")
                        .nth(1)
                        .and_then(|s| s.split_whitespace().next())
                        .and_then(|s| s.parse::<usize>().ok())
                        .unwrap_or(bytes.len());
                    return ok(format!("{}  -", sha256_hex(&bytes[..n.min(bytes.len())])));
                }
            }
        }
        ok("")
    }

    fn push_bytes(
        &mut self,
        remote_path: &str,
        data: &[u8],
        expected_sha256: &str,
        _cancel: &AtomicBool,
        on_progress: ProgressFn<'_>,
    ) -> Result<String, String> {
        let actual = sha256_hex(data);
        if actual != expected_sha256 {
            return Err("mock push SHA mismatch".to_string());
        }
        let mut st = self.state.lock().unwrap();
        if let Some(rel) = remote_path.strip_prefix("/mnt/data/") {
            st.userdata_files.insert(rel.to_string(), data.to_vec());
        }
        let map = if remote_path.starts_with("/mnt/data/") {
            &mut st.seed_files
        } else {
            &mut st.staged
        };
        map.insert(remote_path.to_string(), data.to_vec());
        on_progress(data.len() as u64, data.len() as u64, remote_path);
        Ok(actual)
    }

    fn pull_volume(
        &mut self,
        dev: &str,
        size: u64,
        sink: &mut dyn Write,
        _cancel: &AtomicBool,
        on_progress: ProgressFn<'_>,
    ) -> Result<(String, u64), String> {
        let st = self.state.lock().unwrap();
        let name = vol_name_for_dev(dev).ok_or_else(|| format!("unknown mock dev {dev}"))?;
        let data = st.volumes.get(name).ok_or_else(|| format!("missing mock volume {name}"))?;
        let take = (size as usize).min(data.len());
        sink.write_all(&data[..take])
            .map_err(|e| format!("mock pull write failed: {e}"))?;
        on_progress(take as u64, size, name);
        Ok((sha256_hex(&data[..take]), take as u64))
    }

    fn update_volume_detached(
        &mut self,
        dev: &str,
        stage_path: &str,
        _timeout: Duration,
        _cancel: &AtomicBool,
    ) -> Result<DetachedWriteResult, String> {
        let mut st = self.state.lock().unwrap();
        let name = vol_name_for_dev(dev).ok_or_else(|| format!("unknown mock dev {dev}"))?;
        let mut data = st
            .staged
            .get(stage_path)
            .cloned()
            .ok_or_else(|| format!("stage file {stage_path} missing"))?;
        let (done_path, log_path) = (format!("{stage_path}.rc"), format!("{stage_path}.log"));

        if name == "boot_a" && st.timed_out_once {
            st.timed_out_once = false;
            st.volumes.insert(name.to_string(), data);
            return Ok(DetachedWriteResult { rc: None, timed_out: true, done_path, log_path });
        }
        if name == "uboot_a" && st.uboot_fail_once && !stage_path.contains("rollback") {
            st.uboot_fail_once = false;
            if let Some(last) = data.last_mut() {
                *last ^= 0x55;
            }
        }
        st.volumes.insert(name.to_string(), data);
        Ok(DetachedWriteResult { rc: Some(0), timed_out: false, done_path, log_path })
    }

    fn poll_detached_write(
        &mut self,
        done_path: &str,
        log_path: &str,
        _timeout: Duration,
        _cancel: &AtomicBool,
    ) -> Result<DetachedWriteResult, String> {
        Ok(DetachedWriteResult {
            rc: Some(0),
            timed_out: false,
            done_path: done_path.to_string(),
            log_path: log_path.to_string(),
        })
    }

    fn cleanup_detached_write(&mut self, _done_path: &str, _log_path: &str) -> Result<(), String> {
        Ok(())
    }

    fn run_interactive_shell(
        &mut self,
        poll_input: &mut dyn FnMut(Duration) -> Result<Option<Vec<u8>>, ()>,
        output: &mut dyn Write,
    ) -> Result<(), String> {
        let _ = output.write_all(b"echo64-rescue:/# (mock interactive rescue shell; press Ctrl-] to exit)\r\n");
        let _ = output.flush();
        while let Ok(inp) = poll_input(Duration::from_millis(20)) {
            if let Some(bytes) = inp {
                let _ = output.write_all(&bytes);
                let _ = output.flush();
            }
        }
        Ok(())
    }
}

impl DeviceTransport for MockTransport {
    fn bl2_upload(
        &mut self,
        _board: &BoardSpec,
        ram_uboot: &[u8],
        _wait_timeout: Duration,
        _cancel: &AtomicBool,
        on_log: LogFn<'_>,
        on_progress: ProgressFn<'_>,
    ) -> Result<(), String> {
        on_log(LogLevel::Info, "bl2", "Mock BL2 handshake + upload OK");
        on_progress(ram_uboot.len() as u64, ram_uboot.len() as u64, "Mock BL2");
        Ok(())
    }

    fn fastboot_boot_fit(
        &mut self,
        board: &BoardSpec,
        fit_bytes: &[u8],
        _wait_timeout: Duration,
        _cancel: &AtomicBool,
        on_log: LogFn<'_>,
        on_progress: ProgressFn<'_>,
    ) -> Result<FastbootInfo, String> {
        on_log(LogLevel::Info, "fastboot", "Mock Fastboot FIT download + boot OK");
        on_progress(fit_bytes.len() as u64, fit_bytes.len() as u64, "Mock Fastboot");
        let serial = self.state.lock().unwrap().serial.clone();
        Ok(FastbootInfo {
            product: board.name.clone(),
            serialno: Some(serial),
            max_download_size: 32 * 1024 * 1024,
        })
    }

    fn connect_gadget(
        &mut self,
        _board: &BoardSpec,
        _wait_timeout: Duration,
        _explicit_port: Option<&Path>,
        _cancel: &AtomicBool,
        on_log: LogFn<'_>,
    ) -> Result<Box<dyn GadgetSession>, String> {
        on_log(LogLevel::Info, "gadget", "Mock USB gadget console connected");
        Ok(Box::new(MockGadgetSession { state: Arc::clone(&self.state) }))
    }
}
