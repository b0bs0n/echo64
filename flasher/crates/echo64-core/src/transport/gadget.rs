// SPDX-License-Identifier: GPL-2.0-only
//! Native Linux 6.12 USB Gadget Serial console (`/dev/ttyGS0`, `0525:a4a7` / `0525:a4a6`).
//!
//! Provides nonce-framed shell execution, raw binary file staging & UBI volume streaming
//! (SHA-256 verified), and detached `setsid ubiupdatevol` execution with `.rc`/`.log` polling.

use std::io::{ErrorKind, Read, Write};
use std::path::Path;
use std::sync::atomic::{AtomicBool, Ordering};
use std::time::{Duration, Instant};

use rand::RngCore;
use serialport::SerialPort;
use sha2::{Digest, Sha256};

use crate::boards::GADGET_USB_IDS;
use crate::transport::{
    find_usb_serial_ports, open_serial_port, DetachedWriteResult, ExecResult, GadgetSession, LogFn,
    LogLevel, ProgressFn,
};
use crate::ubi::{assert_ubi_dev_path, require_sha256_hex, sh_quote};

const PUSH_CHUNK: usize = 16 * 1024;
const PULL_CHUNK: usize = 32 * 1024;

fn random_nonce() -> String {
    let mut b = [0u8; 6];
    rand::rngs::OsRng.fill_bytes(&mut b);
    hex::encode(b)
}

pub struct SerialGadgetSession {
    label: String,
    port: Box<dyn SerialPort>,
    rx_buf: Vec<u8>,
}

impl SerialGadgetSession {
    fn drain_rx(&mut self) {
        self.rx_buf.clear();
        let prev = self.port.timeout();
        let _ = self.port.set_timeout(Duration::from_millis(20));
        let mut tmp = [0u8; 512];
        for _ in 0..8 {
            match self.port.read(&mut tmp) {
                Ok(0) => break,
                Ok(_) => continue,
                Err(_) => break,
            }
        }
        let _ = self.port.set_timeout(prev);
    }

    fn read_until(&mut self, marker: &[u8], timeout: Duration) -> Result<Vec<u8>, String> {
        let deadline = Instant::now() + timeout;
        let mut chunk = [0u8; 4096];
        loop {
            if let Some(pos) = self
                .rx_buf
                .windows(marker.len())
                .position(|w| w == marker)
            {
                let end = pos + marker.len();
                let before = self.rx_buf[..pos].to_vec();
                self.rx_buf.drain(..end);
                return Ok(before);
            }
            if Instant::now() >= deadline {
                return Err(format!(
                    "gadget console timed out waiting for marker '{}'",
                    String::from_utf8_lossy(marker)
                ));
            }
            match self.port.read(&mut chunk) {
                Ok(0) => {}
                Ok(n) => self.rx_buf.extend_from_slice(&chunk[..n]),
                Err(e) if e.kind() == ErrorKind::TimedOut || e.kind() == ErrorKind::WouldBlock => {}
                Err(e) => return Err(format!("gadget console read error: {e}")),
            }
        }
    }

    fn read_exact_raw(
        &mut self,
        len: usize,
        timeout: Duration,
        cancel: &AtomicBool,
        mut on_chunk: impl FnMut(&[u8]) -> Result<(), String>,
    ) -> Result<(), String> {
        let deadline = Instant::now() + timeout;
        let mut remaining = len;

        if !self.rx_buf.is_empty() {
            let take = remaining.min(self.rx_buf.len());
            let head: Vec<u8> = self.rx_buf.drain(..take).collect();
            on_chunk(&head)?;
            remaining -= take;
        }

        let mut buf = vec![0u8; PULL_CHUNK];
        while remaining > 0 {
            if cancel.load(Ordering::Relaxed) {
                return Err("transfer canceled".to_string());
            }
            if Instant::now() >= deadline {
                return Err(format!("gadget raw stream timed out ({remaining} B left)"));
            }
            let want = remaining.min(buf.len());
            match self.port.read(&mut buf[..want]) {
                Ok(0) => {}
                Ok(n) => {
                    on_chunk(&buf[..n])?;
                    remaining -= n;
                }
                Err(e) if e.kind() == ErrorKind::TimedOut || e.kind() == ErrorKind::WouldBlock => {}
                Err(e) => return Err(format!("gadget stream read error: {e}")),
            }
        }
        Ok(())
    }

    fn resync(&mut self) -> Result<(), String> {
        self.drain_rx();
        // Ensure raw non-echoing line discipline on ttyGS0
        self.port
            .write_all(b"\nstty raw -echo 2>/dev/null || true\n")
            .map_err(|e| format!("gadget write failed: {e}"))?;
        let _ = self.port.flush();
        std::thread::sleep(Duration::from_millis(120));
        self.drain_rx();
        let res = self.exec("echo ECHO64_OK", Duration::from_secs(5))?;
        if res.rc != 0 || !res.stdout.contains("ECHO64_OK") {
            return Err(format!("gadget shell sync failed: {:?}", res.stdout));
        }
        Ok(())
    }

    fn read_body_and_rc(&mut self, end_prefix: &str, timeout: Duration) -> Result<(Vec<u8>, i32), String> {
        let body = self.read_until(end_prefix.as_bytes(), timeout)?;
        let rc_tail = self.read_until(b"__\n", timeout.min(Duration::from_secs(10)))?;
        let rc = String::from_utf8_lossy(&rc_tail).trim().parse::<i32>().unwrap_or(-1);
        Ok((body, rc))
    }
}

/// Format a nonce-framed shell command for `/dev/ttyGS0`.
/// Wraps `cmd` in a newline-delimited subshell so background `&`, multi-line scripts,
/// and internal `exit` statements never cause `&;` syntax errors or terminate the console shell.
pub(crate) fn format_exec_line(begin: &str, cmd: &str, end_prefix: &str) -> String {
    format!(
        "printf '{begin}'; (\n{cmd}\n); __rc=$?; printf '\\n{end_prefix}%d__\\n' \"$__rc\"\n"
    )
}

/// Build the detached `ubiupdatevol` launch command using `/bin/busybox setsid`
/// (with `trap '' HUP` fallback), since stage-1 initramfs does not symlink `/bin/setsid`.
/// Writes a small wrapper script so `setsid sh <script>` needs no `-c` flag (avoiding
/// getopt `-c` / `--` differences across BusyBox and util-linux versions). Failing to write
/// the script exits the framed subshell with rc 1 so the launch error surfaces immediately.
pub(crate) fn format_detached_ubi_cmd(
    dev: &str,
    stage_path: &str,
    done_path: &str,
    log_path: &str,
) -> String {
    let tmp_done = format!("{done_path}.tmp");
    let script_path = format!("{stage_path}.sh");
    let script_body = format!(
        "ubiupdatevol {} {} >{} 2>&1\n__u=$?\nsync\necho \"$__u\" >{} && mv -f {} {}\nrm -f {}\n",
        sh_quote(dev),
        sh_quote(stage_path),
        sh_quote(log_path),
        sh_quote(&tmp_done),
        sh_quote(&tmp_done),
        sh_quote(done_path),
        sh_quote(&script_path),
    );
    let qscript = sh_quote(&script_path);
    let qbody = sh_quote(&script_body);
    format!(
        "rm -f {} {} {qscript} && printf '%s' {qbody} > {qscript} || exit 1\n(trap '' HUP; if /bin/busybox setsid true; then exec /bin/busybox setsid sh {qscript}; else exec sh {qscript}; fi) </dev/null >/dev/null 2>&1 &",
        sh_quote(done_path),
        sh_quote(log_path),
    )
}

impl GadgetSession for SerialGadgetSession {
    fn label(&self) -> &str {
        &self.label
    }

    fn exec(&mut self, cmd: &str, timeout: Duration) -> Result<ExecResult, String> {
        let nonce = random_nonce();
        let begin = format!("__E64_B_{nonce}__\n");
        let end_prefix = format!("__E64_E_{nonce}_");
        let line = format_exec_line(&begin, cmd, &end_prefix);
        self.port
            .write_all(line.as_bytes())
            .map_err(|e| format!("gadget exec write failed: {e}"))?;
        let _ = self.port.flush();

        let _ = self.read_until(begin.as_bytes(), timeout)?;
        let (body, rc) = self.read_body_and_rc(&end_prefix, timeout)?;
        let stdout = String::from_utf8_lossy(&body)
            .replace("\r\n", "\n")
            .trim_end_matches('\n')
            .to_string();
        Ok(ExecResult { rc, stdout })
    }

    fn push_bytes(
        &mut self,
        remote_path: &str,
        data: &[u8],
        expected_sha256: &str,
        cancel: &AtomicBool,
        on_progress: ProgressFn<'_>,
    ) -> Result<String, String> {
        let nonce = random_nonce();
        let ready = format!("__E64_RDY_{nonce}__\n");
        let done_prefix = format!("__E64_DONE_{nonce}_");
        let dir = remote_path
            .rsplit_once('/')
            .map(|(d, _)| d)
            .unwrap_or("/tmp/e64");

        let cmd = format!(
            "mkdir -p {} && printf '{ready}' && head -c {} > {} && sha256sum {} | awk '{{print $1}}'; printf '{done_prefix}%d__\\n' \"$?\"\n",
            sh_quote(dir),
            data.len(),
            sh_quote(remote_path),
            sh_quote(remote_path),
        );
        self.port
            .write_all(cmd.as_bytes())
            .map_err(|e| format!("gadget push init failed: {e}"))?;
        let _ = self.port.flush();
        self.read_until(ready.as_bytes(), Duration::from_secs(10))?;

        let mut sent = 0usize;
        for chunk in data.chunks(PUSH_CHUNK) {
            if cancel.load(Ordering::Relaxed) {
                return Err("push canceled".to_string());
            }
            self.port
                .write_all(chunk)
                .map_err(|e| format!("gadget push write failed at {sent} B: {e}"))?;
            sent += chunk.len();
            on_progress(sent as u64, data.len() as u64, &format!("Staging {remote_path}"));
        }
        let _ = self.port.flush();

        let (body, rc) = self.read_body_and_rc(&done_prefix, Duration::from_secs(120))?;
        if rc != 0 {
            return Err(format!("remote staging of {remote_path} failed (rc={rc})"));
        }
        let remote_sha = require_sha256_hex(&String::from_utf8_lossy(&body), remote_path)?;
        if remote_sha != expected_sha256 {
            return Err(format!(
                "staged SHA-256 mismatch on {remote_path}: remote={}, expected={}",
                &remote_sha[..16],
                &expected_sha256[..16]
            ));
        }
        Ok(remote_sha)
    }

    fn pull_volume(
        &mut self,
        dev: &str,
        size: u64,
        sink: &mut dyn Write,
        cancel: &AtomicBool,
        on_progress: ProgressFn<'_>,
    ) -> Result<(String, u64), String> {
        assert_ubi_dev_path(dev)?;
        let nonce = random_nonce();
        let begin = format!("__E64_PULL_{nonce}__\n");
        let end_prefix = format!("__E64_PEND_{nonce}_");

        let cmd = format!(
            "printf '{begin}' && head -c {size} {} && printf '{end_prefix}%d__\\n' \"$?\"\n",
            sh_quote(dev)
        );
        self.port
            .write_all(cmd.as_bytes())
            .map_err(|e| format!("gadget pull start failed: {e}"))?;
        let _ = self.port.flush();
        self.read_until(begin.as_bytes(), Duration::from_secs(15))?;

        let mut hasher = Sha256::new();
        let mut received = 0u64;
        self.read_exact_raw(size as usize, Duration::from_secs(180), cancel, |chunk| {
            sink.write_all(chunk)
                .map_err(|e| format!("backup disk write failed: {e}"))?;
            hasher.update(chunk);
            received += chunk.len() as u64;
            on_progress(received, size, &format!("Backing up {dev}"));
            Ok(())
        })?;
        let (_, rc) = self.read_body_and_rc(&end_prefix, Duration::from_secs(15))?;
        if rc != 0 {
            return Err(format!("pull from {dev} returned rc={rc}"));
        }

        // Cross-check pulled bytes against on-device sha256sum
        let local_sha = hex::encode(hasher.finalize());
        let dev_sha_out = self.checked(
            &format!("head -c {size} {} | sha256sum", sh_quote(dev)),
            &format!("verify {dev} sha256"),
            Duration::from_secs(60),
        )?;
        let dev_sha = require_sha256_hex(&dev_sha_out, dev)?;
        if local_sha != dev_sha {
            return Err(format!(
                "backup stream SHA-256 mismatch on {dev}: host={}, device={}",
                &local_sha[..16],
                &dev_sha[..16]
            ));
        }
        Ok((local_sha, received))
    }

    fn update_volume_detached(
        &mut self,
        dev: &str,
        stage_path: &str,
        timeout: Duration,
        cancel: &AtomicBool,
    ) -> Result<DetachedWriteResult, String> {
        assert_ubi_dev_path(dev)?;
        let done_path = format!("{stage_path}.rc");
        let log_path = format!("{stage_path}.log");
        let cmd = format_detached_ubi_cmd(dev, stage_path, &done_path, &log_path);
        self.checked(&cmd, &format!("launch detached ubiupdatevol {dev}"), Duration::from_secs(15))?;
        self.poll_detached_write(&done_path, &log_path, timeout, cancel)
    }

    fn poll_detached_write(
        &mut self,
        done_path: &str,
        log_path: &str,
        timeout: Duration,
        cancel: &AtomicBool,
    ) -> Result<DetachedWriteResult, String> {
        let deadline = Instant::now() + timeout;
        while Instant::now() < deadline {
            if cancel.load(Ordering::Relaxed) {
                break;
            }
            let res = self.exec(
                &format!("if [ -f {} ]; then cat {}; else echo PENDING; fi", sh_quote(done_path), sh_quote(done_path)),
                Duration::from_secs(10),
            )?;
            let trimmed = res.stdout.trim();
            if trimmed != "PENDING" && !trimmed.is_empty() {
                return Ok(DetachedWriteResult {
                    rc: trimmed.parse::<i32>().ok(),
                    timed_out: false,
                    done_path: done_path.to_string(),
                    log_path: log_path.to_string(),
                });
            }
            std::thread::sleep(Duration::from_millis(500));
        }

        Ok(DetachedWriteResult {
            rc: None,
            timed_out: true,
            done_path: done_path.to_string(),
            log_path: log_path.to_string(),
        })
    }

    fn cleanup_detached_write(&mut self, done_path: &str, log_path: &str) -> Result<(), String> {
        let _ = self.exec(
            &format!("rm -f {} {}", sh_quote(done_path), sh_quote(log_path)),
            Duration::from_secs(10),
        )?;
        Ok(())
    }

    fn run_interactive_shell(
        &mut self,
        poll_input: &mut dyn FnMut(Duration) -> Result<Option<Vec<u8>>, ()>,
        output: &mut dyn Write,
    ) -> Result<(), String> {
        self.drain_rx();
        // Restore cooked echo + prompt on the Echo's /dev/ttyGS0 shell
        let init = b"\nstty sane echo 2>/dev/null || stty echo 2>/dev/null || true; export PS1='echo64-rescue:\\w# '\n";
        self.port
            .write_all(init)
            .map_err(|e| format!("rescue shell init write failed: {e}"))?;
        let _ = self.port.flush();
        std::thread::sleep(Duration::from_millis(120));
        self.drain_rx();
        let _ = self.port.write_all(b"\n");
        let _ = self.port.flush();

        let prev_timeout = self.port.timeout();
        let _ = self.port.set_timeout(Duration::from_millis(10));
        let mut buf = [0u8; 4096];

        let loop_res: Result<(), String> = (|| {
            loop {
                // Drain any pending bytes from the Echo without blocking long
                loop {
                    match self.port.read(&mut buf) {
                        Ok(0) => break,
                        Ok(n) => {
                            output
                                .write_all(&buf[..n])
                                .map_err(|e| format!("terminal write failed: {e}"))?;
                            let _ = output.flush();
                            if n < buf.len() {
                                break;
                            }
                        }
                        Err(e) if e.kind() == ErrorKind::TimedOut || e.kind() == ErrorKind::WouldBlock => break,
                        Err(e) => return Err(format!("USB console disconnected: {e}")),
                    }
                }

                match poll_input(Duration::from_millis(15)) {
                    Ok(Some(bytes)) if !bytes.is_empty() => {
                        self.port
                            .write_all(&bytes)
                            .map_err(|e| format!("USB console write failed: {e}"))?;
                        let _ = self.port.flush();
                    }
                    Ok(_) => {}
                    Err(()) => break,
                }
            }
            Ok(())
        })();

        let _ = self.port.set_timeout(prev_timeout);
        // Best-effort restore framed raw mode so TUI commands (e.g. Reboot) still work afterwards
        if loop_res.is_ok() {
            let _ = self.resync();
        }
        loop_res
    }
}

pub fn wait_and_connect(
    wait_timeout: Duration,
    explicit_port: Option<&Path>,
    cancel: &AtomicBool,
    on_log: LogFn<'_>,
) -> Result<SerialGadgetSession, String> {
    let (port, label) = if let Some(p) = explicit_port {
        let label = p.display().to_string();
        on_log(LogLevel::Info, "gadget", &format!("Opening explicit USB gadget console {label}..."));
        let port = open_serial_port(&label, 115_200).map_err(|e| format!("failed to open {label}: {e}"))?;
        (port, label)
    } else {
        on_log(LogLevel::Info, "gadget", "Waiting for Linux 6.12 USB gadget console (0525:a4a7)...");
        let deadline = Instant::now() + wait_timeout;
        loop {
            if cancel.load(Ordering::Relaxed) {
                return Err("USB gadget wait canceled".to_string());
            }
            if Instant::now() >= deadline {
                return Err("Timed out waiting for Linux USB gadget console (0525:a4a7)".to_string());
            }
            let ports = find_usb_serial_ports(GADGET_USB_IDS);
            if ports.len() > 1 {
                return Err("Multiple USB gadget consoles detected; connect only the target Echo".to_string());
            }
            if let Some(name) = ports.into_iter().next() {
                if let Ok(p) = open_serial_port(&name, 115_200) {
                    on_log(LogLevel::Info, "gadget", &format!("Connected to {name}; syncing shell..."));
                    break (p, name);
                }
            }
            std::thread::sleep(Duration::from_millis(100));
        }
    };

    let mut sess = SerialGadgetSession {
        label,
        port,
        rx_buf: Vec::new(),
    };
    sess.resync()?;
    Ok(sess)
}

#[cfg(all(test, unix))]
mod tests {
    use super::*;
    use std::fs;
    use std::os::unix::fs::PermissionsExt;

    #[test]
    fn framed_exec_handles_detached_background_and_subshell_exit() {
        let dir = std::env::temp_dir().join(format!("echo64-gadget-test-{}", std::process::id()));
        let _ = fs::remove_dir_all(&dir);
        fs::create_dir_all(&dir).unwrap();

        let fake_ubi = dir.join("ubiupdatevol");
        fs::write(&fake_ubi, "#!/bin/sh\necho \"wrote $1 from $2\"\nexit 0\n").unwrap();
        fs::set_permissions(&fake_ubi, fs::Permissions::from_mode(0o755)).unwrap();
        let fake_sync = dir.join("sync");
        fs::write(&fake_sync, "#!/bin/sh\nexit 0\n").unwrap();
        fs::set_permissions(&fake_sync, fs::Permissions::from_mode(0o755)).unwrap();

        let done = dir.join("boot.rc");
        let log = dir.join("boot.log");
        let stage = dir.join("boot.itb");
        let cmd = format_detached_ubi_cmd(
            "/dev/ubi0_7",
            &stage.to_string_lossy(),
            &done.to_string_lossy(),
            &log.to_string_lossy(),
        );
        let line = format_exec_line("__E64_B_test__\n", &cmd, "__E64_E_test_");

        let path_env = format!(
            "{}:{}",
            dir.display(),
            std::env::var("PATH").unwrap_or_default()
        );
        let out = std::process::Command::new("sh")
            .env("PATH", path_env)
            .arg("-c")
            .arg(&line)
            .output()
            .expect("run sh");
        assert!(out.status.success(), "stderr: {}", String::from_utf8_lossy(&out.stderr));
        let stdout = String::from_utf8_lossy(&out.stdout);
        assert!(stdout.contains("__E64_B_test__\n"), "stdout: {stdout:?}");
        assert!(stdout.contains("__E64_E_test_0__\n"), "stdout: {stdout:?}");

        for _ in 0..60 {
            if done.is_file() {
                break;
            }
            std::thread::sleep(Duration::from_millis(50));
        }
        let entries: Vec<String> = fs::read_dir(&dir)
            .map(|rd| rd.flatten().map(|e| e.file_name().to_string_lossy().into_owned()).collect())
            .unwrap_or_default();
        assert!(
            done.is_file(),
            "detached write did not create {}; dir entries={entries:?}; log={:?}; stderr={:?}",
            done.display(),
            fs::read_to_string(&log).ok(),
            String::from_utf8_lossy(&out.stderr)
        );
        assert_eq!(fs::read_to_string(&done).unwrap().trim(), "0");
        assert!(fs::read_to_string(&log).unwrap().contains("wrote /dev/ubi0_7"));

        // Verify `exit 0` inside cmd does not kill the outer framing shell
        let exit_line = format_exec_line("__E64_B_ex__\n", "echo hi\nexit 0", "__E64_E_ex_");
        let out2 = std::process::Command::new("sh")
            .arg("-c")
            .arg(&exit_line)
            .output()
            .expect("run sh exit test");
        let stdout2 = String::from_utf8_lossy(&out2.stdout);
        assert!(stdout2.contains("hi"));
        assert!(stdout2.contains("__E64_E_ex_0__\n"));

        let _ = fs::remove_dir_all(&dir);
    }
}
